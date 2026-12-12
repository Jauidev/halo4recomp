#pragma once

// Xcompiler (Halo 4, 2026-11-29): the recorder's Vulkan calls run on a thread of their own.
//
// simpleperf of XpRecorder (2026-11-29): 24% of the recorder's time is
// inside the Mali driver (vkCmdDrawIndexed 7%, vkCmdBindPipeline 1.9%, the rest spread over the
// binds, dynamic state, barriers and copies), at 34-38 ms a frame where the game needs 33.
// While the frame's command buffer is being recorded (Begin..End), every vkCmd* call the recorder
// thread makes on it goes into a queue instead: its arguments are copied (arrays included) and
// XpRecDriver replays the same calls, in the same order, on the same command buffer, at the same
// time as the recorder goes on with the next draws. Nothing about what is recorded changes, only
// which thread hands it to the driver. The recorder waits for the queue to empty (Drain) before
// vkEndCommandBuffer, before anything that destroys or resets a Vulkan object (a queued call may
// still name it), and before a call this file cannot copy (a pNext chain, vkCmdBeginRenderPass):
// that one is then made directly, with XpRecDriver idle, so the command buffer is only ever used
// by one thread at a time.
//
// The stubs replace the entries of the device's function table (VulkanDevice::Functions) once;
// for any other command buffer, or any other thread, they call the driver directly.

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <tuple>
#include <time.h>
#if defined(__ANDROID__) || defined(__linux__)
#include <sys/prctl.h>
#endif
#include <type_traits>
#include <utility>

#include <rex/ui/vulkan/device.h>

#if defined(__ANDROID__) || defined(__linux__)
#include <pthread.h>
#endif

namespace rex::graphics::xnative::deferred {

using Functions = ui::vulkan::VulkanDevice::Functions;
using ReplayFn = void (*)(VkCommandBuffer, const uint8_t*);

constexpr size_t Align8(size_t n) { return (n + 7) & ~size_t(7); }

// rend47 (2026-12-05): XpRecDriver's busy time read from the CPU's own counter. steady_clock::now
// (the vDSO's clock_gettime) twice per batch was 13% of XpRecDriver in rend41's profile.
inline uint64_t CheapTicks() {
#if defined(__aarch64__)
  uint64_t ticks;
  asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
  return ticks;
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
#endif
}
inline uint64_t CheapTicksPerSecond() {
#if defined(__aarch64__)
  uint64_t frequency;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
  return frequency ? frequency : 1;
#else
  return 1000000000ull;
#endif
}

class Stream {
 public:
  static Stream& Get() {
    static Stream stream;
    return stream;
  }

  // The driver's entry points, copied before the stubs went into the table.
  Functions real{};

  bool installed() const { return installed_; }
  // Once, from the recorder: copies the table, starts XpRecDriver, puts the stubs in.
  bool Install(const ui::vulkan::VulkanDevice* device);

  // rend47: how XpRecDriver waits once it has caught up (see ConsumerMain). nap_us 0: as before.
  void SetNap(uint32_t nap_us, uint32_t budget_us) {
    nap_us_.store(nap_us, std::memory_order_relaxed);
    nap_budget_us_.store(budget_us, std::memory_order_relaxed);
  }

  // Recorder thread. From Begin, the stubs queue this thread's calls on command_buffer.
  void Begin(VkCommandBuffer command_buffer) {
    cb_ = command_buffer;
    t_active_ = true;
    ++frames_;
  }
  // Waits until XpRecDriver made every queued call; calls go to the driver again afterwards.
  void End() {
    if (!t_active_) return;
    Drain();
    t_active_ = false;
    cb_ = VK_NULL_HANDLE;
    // Both sides back at the start of the first chunk (warm in cache for the next frame).
    if (chunk_ != 0 || offset_ != 0) {
      WriteJump(0);
      Publish(true);
      WaitDone();
    }
  }

  bool Deferring(VkCommandBuffer command_buffer) const {
    return t_active_ && command_buffer == cb_;
  }
  bool DeferringHere() const { return t_active_; }

  // Recorder thread: the queue empty and XpRecDriver idle when it returns.
  void Drain() {
    if (!t_active_) return;
    ++drains_;
    Publish(true);
    WaitDone();
  }
  // A call made directly while deferring (after a Drain).
  void NoteDirect(const char* name) {
    ++direct_calls_;
    last_direct_ = name;
  }
  void NoteDestroyDrain() { ++destroy_drains_; }

  // Space for one call: returns where its payload (payload_bytes, a multiple of 8) goes.
  uint8_t* Reserve(ReplayFn fn, size_t payload_bytes) {
    const size_t need = sizeof(Header) + payload_bytes;
    if (offset_ + need + sizeof(Header) > kChunkBytes) NextChunk();
    uint8_t* at = chunks_[chunk_].get() + offset_;
    Header header{fn, uint32_t(payload_bytes), 0};
    std::memcpy(at, &header, sizeof(header));
    offset_ += need;
    written_ += need;
    ++calls_;
    return at + sizeof(Header);
  }
  // After the payload is written.
  void Commit() { Publish(written_ - notified_ >= kWakeBytes); }

  // Once every ~10 s, from the recorder after End: what the queue did.
  bool TakeReport(char* text, size_t size);

 private:
  struct Header {
    ReplayFn fn;  // nullptr: jump to chunk `bytes`
    uint32_t bytes;
    uint32_t reserved;
  };
  static_assert(sizeof(Header) == 16);
  static constexpr size_t kChunkBytes = size_t(1) << 20;
  static constexpr size_t kChunkCount = 16;
  // XpRecDriver is woken once this much is queued (or at a Drain), not for every call. At 16 KB
  // (rend38) the recorder waited 1-4 ms per frame at the end for the calls still queued.
  static constexpr uint64_t kWakeBytes = 4 * 1024;

  Stream() = default;

  void WriteJump(uint32_t target) {
    uint8_t* at = chunks_[chunk_].get() + offset_;
    Header header{nullptr, target, 0};
    std::memcpy(at, &header, sizeof(header));
    written_ += sizeof(Header);
    chunk_ = target;
    offset_ = 0;
    if (!chunks_[chunk_]) chunks_[chunk_] = std::make_unique<uint8_t[]>(kChunkBytes);
  }
  void NextChunk() {
    if (chunk_ + 1 < kChunkCount) {
      WriteJump(uint32_t(chunk_ + 1));
      return;
    }
    // All chunks in use within one frame: wait for XpRecDriver, then start over at chunk 0.
    WriteJump(0);
    Publish(true);
    WaitDone();
    ++wraps_;
  }
  // A sleeping XpRecDriver is woken once kWakeBytes are queued since the last wake, or when
  // forced (a Drain): one futex call per batch of calls, not per call.
  void Publish(bool force) {
    committed_.store(written_, std::memory_order_seq_cst);
    if (!force && written_ - notified_ < kWakeBytes) return;
    notified_ = written_;
    if (consumer_sleeping_.load(std::memory_order_seq_cst)) {
      wake_.fetch_add(1, std::memory_order_seq_cst);
      wake_.notify_one();
      ++wakes_;  // a futex call on the recorder
    }
  }
  void WaitDone() {
    if (done_.load(std::memory_order_acquire) == written_) return;
    const auto begin = std::chrono::steady_clock::now();
    for (int spin = 0; spin < 2000; ++spin) {
      if (done_.load(std::memory_order_acquire) == written_) {
        drain_wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - begin).count());
        return;
      }
    }
    producer_waiting_.store(1, std::memory_order_seq_cst);
    for (;;) {
      const uint32_t seen = done_wake_.load(std::memory_order_seq_cst);
      if (done_.load(std::memory_order_seq_cst) == written_) break;
      done_wake_.wait(seen, std::memory_order_seq_cst);
    }
    producer_waiting_.store(0, std::memory_order_relaxed);
    drain_wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - begin).count());
  }

  void ConsumerMain();

  bool installed_ = false;
  std::array<std::unique_ptr<uint8_t[]>, kChunkCount> chunks_{};
  // Recorder thread.
  VkCommandBuffer cb_ = VK_NULL_HANDLE;
  size_t chunk_ = 0, offset_ = 0;
  uint64_t written_ = 0, notified_ = 0;
  uint64_t calls_ = 0, direct_calls_ = 0, drains_ = 0, destroy_drains_ = 0, wraps_ = 0;
  uint64_t frames_ = 0, drain_wait_ns_ = 0, wakes_ = 0, reported_wakes_ = 0;
  const char* last_direct_ = "";
  std::chrono::steady_clock::time_point last_report_{};
  uint64_t reported_calls_ = 0, reported_direct_ = 0, reported_drains_ = 0, reported_frames_ = 0;
  uint64_t reported_wait_ns_ = 0, reported_destroy_ = 0, reported_busy_ns_ = 0;
  static inline thread_local bool t_active_ = false;
  // Shared.
  std::atomic<uint64_t> committed_{0};  // recorder -> XpRecDriver: bytes queued
  std::atomic<uint64_t> done_{0};       // XpRecDriver -> recorder: bytes replayed
  std::atomic<uint32_t> consumer_sleeping_{0}, producer_waiting_{0};
  std::atomic<uint32_t> wake_{0}, done_wake_{0};
  std::atomic<uint64_t> busy_ns_{0};    // XpRecDriver's time replaying (CheapTicks since rend47)
  std::atomic<uint32_t> nap_us_{0}, nap_budget_us_{0};
  std::atomic<uint64_t> naps_{0}, sleeps_{0};  // XpRecDriver's naps and futex sleeps
  uint64_t reported_naps_ = 0, reported_sleeps_ = 0;
};

// ------------------------------------------------------------------ argument copies

template <typename T>
inline void Put(uint8_t*& p, const T& value) {
  std::memcpy(p, &value, sizeof(T));
  p += Align8(sizeof(T));
}
template <typename T>
inline T Take(const uint8_t*& p) {
  T value;
  std::memcpy(&value, p, sizeof(T));
  p += Align8(sizeof(T));
  return value;
}
template <typename T>
inline void PutArray(uint8_t*& p, const T* values, uint32_t count) {
  if (count) std::memcpy(p, values, sizeof(T) * count);
  p += Align8(sizeof(T) * count);
}
template <typename T>
inline const T* TakeArray(const uint8_t*& p, uint32_t count) {
  const T* values = count ? reinterpret_cast<const T*>(p) : nullptr;
  p += Align8(sizeof(T) * count);
  return values;
}
template <typename T>
constexpr size_t ArrayBytes(uint32_t count) {
  return Align8(sizeof(T) * count);
}
template <typename... A>
constexpr size_t PodBytes() {
  return (size_t(0) + ... + Align8(sizeof(A)));
}

// The name of a table entry, for the report of direct calls.
template <auto Member>
struct EntryName {
  static inline const char* value = "?";
};

// An argument the call reads through: Vulkan passes every input array or structure as a pointer
// to const. Handles (VkPipeline, VkBuffer...) are pointers too on 64-bit, to opaque non-const
// types, and are copied as values.
template <typename T>
constexpr bool kReadThrough = std::is_pointer_v<T> && std::is_const_v<std::remove_pointer_t<T>>;

// Every void vkCmd*(VkCommandBuffer, ...) of the table: queued when all its arguments are values,
// made directly (after a Drain) otherwise, unless a hand-written stub below replaces it.
template <typename F>
struct CommandTraits {
  static constexpr bool kCommand = false;
};
template <typename... A>
struct CommandTraits<void(VKAPI_PTR*)(VkCommandBuffer, A...)> {
  static constexpr bool kCommand = true;
  static constexpr bool kValues = (true && ... && !kReadThrough<A>);

  template <auto Member>
  static void Replay(VkCommandBuffer cb, const uint8_t* p) {
    std::tuple<A...> args{Take<A>(p)...};
    std::apply([cb](A... a) { (Stream::Get().real.*Member)(cb, a...); }, args);
  }
  template <auto Member>
  static void VKAPI_CALL Stub(VkCommandBuffer cb, A... a) {
    Stream& stream = Stream::Get();
    if (stream.Deferring(cb)) {
      if constexpr (kValues) {
        uint8_t* p = stream.Reserve(&Replay<Member>, PodBytes<A...>());
        (Put(p, a), ...);
        stream.Commit();
        return;
      } else {
        stream.Drain();
        stream.NoteDirect(EntryName<Member>::value);
      }
    }
    (stream.real.*Member)(cb, a...);
  }
};

// Destroying or resetting an object a queued call may still name: the queue empties first.
template <typename F>
struct DrainTraits;
template <typename R, typename... A>
struct DrainTraits<R(VKAPI_PTR*)(A...)> {
  template <auto Member>
  static R VKAPI_CALL Stub(A... a) {
    Stream& stream = Stream::Get();
    if (stream.DeferringHere()) {
      stream.Drain();
      stream.NoteDestroyDrain();
    }
    return (stream.real.*Member)(a...);
  }
};

template <auto Member>
using EntryType = std::remove_reference_t<decltype(std::declval<Functions&>().*Member)>;

template <auto Member>
inline void InstallCommand(Functions& table, const char* name) {
  using F = EntryType<Member>;
  if constexpr (CommandTraits<F>::kCommand) {
    EntryName<Member>::value = name;
    if (table.*Member) table.*Member = &CommandTraits<F>::template Stub<Member>;
  }
}
template <auto Member>
inline void InstallDrain(Functions& table) {
  using F = EntryType<Member>;
  if (table.*Member) table.*Member = &DrainTraits<F>::template Stub<Member>;
}

// ------------------------------------------------------------------ calls with arrays

#define XP_DEFERRED_BEGIN(name)                 \
  Stream& stream = Stream::Get();               \
  if (!stream.Deferring(cb)) {                  \
    return stream.real.name
#define XP_DEFERRED_DIRECT(name)                \
  {                                             \
    stream.Drain();                             \
    stream.NoteDirect(#name);                   \
    return stream.real.name

inline void ReplayBindDescriptorSets(VkCommandBuffer cb, const uint8_t* p) {
  const auto bind_point = Take<VkPipelineBindPoint>(p);
  const auto layout = Take<VkPipelineLayout>(p);
  const auto first = Take<uint32_t>(p);
  const auto count = Take<uint32_t>(p);
  const auto dynamic_count = Take<uint32_t>(p);
  const VkDescriptorSet* sets = TakeArray<VkDescriptorSet>(p, count);
  const uint32_t* offsets = TakeArray<uint32_t>(p, dynamic_count);
  Stream::Get().real.vkCmdBindDescriptorSets(cb, bind_point, layout, first, count, sets,
                                             dynamic_count, offsets);
}
inline void VKAPI_CALL StubBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bind_point,
                                             VkPipelineLayout layout, uint32_t first,
                                             uint32_t count, const VkDescriptorSet* sets,
                                             uint32_t dynamic_count, const uint32_t* offsets) {
  XP_DEFERRED_BEGIN(vkCmdBindDescriptorSets)(cb, bind_point, layout, first, count, sets,
                                             dynamic_count, offsets);
  }
  uint8_t* p = stream.Reserve(&ReplayBindDescriptorSets,
                              PodBytes<VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t,
                                       uint32_t>() +
                                  ArrayBytes<VkDescriptorSet>(count) +
                                  ArrayBytes<uint32_t>(dynamic_count));
  Put(p, bind_point);
  Put(p, layout);
  Put(p, first);
  Put(p, count);
  Put(p, dynamic_count);
  PutArray(p, sets, count);
  PutArray(p, offsets, dynamic_count);
  stream.Commit();
}

inline void ReplayPushConstants(VkCommandBuffer cb, const uint8_t* p) {
  const auto layout = Take<VkPipelineLayout>(p);
  const auto stages = Take<VkShaderStageFlags>(p);
  const auto offset = Take<uint32_t>(p);
  const auto size = Take<uint32_t>(p);
  const uint8_t* values = TakeArray<uint8_t>(p, size);
  Stream::Get().real.vkCmdPushConstants(cb, layout, stages, offset, size, values);
}
inline void VKAPI_CALL StubPushConstants(VkCommandBuffer cb, VkPipelineLayout layout,
                                        VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                                        const void* values) {
  XP_DEFERRED_BEGIN(vkCmdPushConstants)(cb, layout, stages, offset, size, values);
  }
  uint8_t* p = stream.Reserve(
      &ReplayPushConstants,
      PodBytes<VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t>() + ArrayBytes<uint8_t>(size));
  Put(p, layout);
  Put(p, stages);
  Put(p, offset);
  Put(p, size);
  PutArray(p, static_cast<const uint8_t*>(values), size);
  stream.Commit();
}

inline void ReplaySetViewport(VkCommandBuffer cb, const uint8_t* p) {
  const auto first = Take<uint32_t>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdSetViewport(cb, first, count, TakeArray<VkViewport>(p, count));
}
inline void VKAPI_CALL StubSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t count,
                                      const VkViewport* viewports) {
  XP_DEFERRED_BEGIN(vkCmdSetViewport)(cb, first, count, viewports);
  }
  uint8_t* p = stream.Reserve(&ReplaySetViewport,
                              PodBytes<uint32_t, uint32_t>() + ArrayBytes<VkViewport>(count));
  Put(p, first);
  Put(p, count);
  PutArray(p, viewports, count);
  stream.Commit();
}

inline void ReplaySetScissor(VkCommandBuffer cb, const uint8_t* p) {
  const auto first = Take<uint32_t>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdSetScissor(cb, first, count, TakeArray<VkRect2D>(p, count));
}
inline void VKAPI_CALL StubSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count,
                                     const VkRect2D* scissors) {
  XP_DEFERRED_BEGIN(vkCmdSetScissor)(cb, first, count, scissors);
  }
  uint8_t* p = stream.Reserve(&ReplaySetScissor,
                              PodBytes<uint32_t, uint32_t>() + ArrayBytes<VkRect2D>(count));
  Put(p, first);
  Put(p, count);
  PutArray(p, scissors, count);
  stream.Commit();
}

inline void ReplayBindVertexBuffers(VkCommandBuffer cb, const uint8_t* p) {
  const auto first = Take<uint32_t>(p);
  const auto count = Take<uint32_t>(p);
  const VkBuffer* buffers = TakeArray<VkBuffer>(p, count);
  const VkDeviceSize* offsets = TakeArray<VkDeviceSize>(p, count);
  Stream::Get().real.vkCmdBindVertexBuffers(cb, first, count, buffers, offsets);
}
inline void VKAPI_CALL StubBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t count,
                                            const VkBuffer* buffers, const VkDeviceSize* offsets) {
  XP_DEFERRED_BEGIN(vkCmdBindVertexBuffers)(cb, first, count, buffers, offsets);
  }
  uint8_t* p = stream.Reserve(&ReplayBindVertexBuffers, PodBytes<uint32_t, uint32_t>() +
                                                            ArrayBytes<VkBuffer>(count) +
                                                            ArrayBytes<VkDeviceSize>(count));
  Put(p, first);
  Put(p, count);
  PutArray(p, buffers, count);
  PutArray(p, offsets, count);
  stream.Commit();
}

inline void ReplaySetBlendConstants(VkCommandBuffer cb, const uint8_t* p) {
  Stream::Get().real.vkCmdSetBlendConstants(cb, TakeArray<float>(p, 4));
}
inline void VKAPI_CALL StubSetBlendConstants(VkCommandBuffer cb, const float constants[4]) {
  XP_DEFERRED_BEGIN(vkCmdSetBlendConstants)(cb, constants);
  }
  uint8_t* p = stream.Reserve(&ReplaySetBlendConstants, ArrayBytes<float>(4));
  PutArray(p, constants, 4);
  stream.Commit();
}

inline void ReplayPipelineBarrier(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkPipelineStageFlags>(p);
  const auto dst = Take<VkPipelineStageFlags>(p);
  const auto flags = Take<VkDependencyFlags>(p);
  const auto memory_count = Take<uint32_t>(p);
  const auto buffer_count = Take<uint32_t>(p);
  const auto image_count = Take<uint32_t>(p);
  const VkMemoryBarrier* memory = TakeArray<VkMemoryBarrier>(p, memory_count);
  const VkBufferMemoryBarrier* buffers = TakeArray<VkBufferMemoryBarrier>(p, buffer_count);
  const VkImageMemoryBarrier* images = TakeArray<VkImageMemoryBarrier>(p, image_count);
  Stream::Get().real.vkCmdPipelineBarrier(cb, src, dst, flags, memory_count, memory, buffer_count,
                                          buffers, image_count, images);
}
inline void VKAPI_CALL StubPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src,
                                          VkPipelineStageFlags dst, VkDependencyFlags flags,
                                          uint32_t memory_count, const VkMemoryBarrier* memory,
                                          uint32_t buffer_count,
                                          const VkBufferMemoryBarrier* buffers,
                                          uint32_t image_count, const VkImageMemoryBarrier* images) {
  XP_DEFERRED_BEGIN(vkCmdPipelineBarrier)(cb, src, dst, flags, memory_count, memory, buffer_count,
                                          buffers, image_count, images);
  }
  bool chained = false;
  for (uint32_t i = 0; i < memory_count; ++i) chained |= memory[i].pNext != nullptr;
  for (uint32_t i = 0; i < buffer_count; ++i) chained |= buffers[i].pNext != nullptr;
  for (uint32_t i = 0; i < image_count; ++i) chained |= images[i].pNext != nullptr;
  if (chained) XP_DEFERRED_DIRECT(vkCmdPipelineBarrier)(cb, src, dst, flags, memory_count, memory,
                                                        buffer_count, buffers, image_count, images);
  }
  uint8_t* p = stream.Reserve(
      &ReplayPipelineBarrier,
      PodBytes<VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, uint32_t,
               uint32_t>() +
          ArrayBytes<VkMemoryBarrier>(memory_count) +
          ArrayBytes<VkBufferMemoryBarrier>(buffer_count) +
          ArrayBytes<VkImageMemoryBarrier>(image_count));
  Put(p, src);
  Put(p, dst);
  Put(p, flags);
  Put(p, memory_count);
  Put(p, buffer_count);
  Put(p, image_count);
  PutArray(p, memory, memory_count);
  PutArray(p, buffers, buffer_count);
  PutArray(p, images, image_count);
  stream.Commit();
}

inline void ReplayBeginRendering(VkCommandBuffer cb, const uint8_t* p) {
  VkRenderingInfo info = Take<VkRenderingInfo>(p);
  const auto has_depth = Take<uint32_t>(p);
  const auto has_stencil = Take<uint32_t>(p);
  info.pColorAttachments = TakeArray<VkRenderingAttachmentInfo>(p, info.colorAttachmentCount);
  info.pDepthAttachment = has_depth ? TakeArray<VkRenderingAttachmentInfo>(p, 1) : nullptr;
  info.pStencilAttachment = has_stencil ? TakeArray<VkRenderingAttachmentInfo>(p, 1) : nullptr;
  Stream::Get().real.vkCmdBeginRendering(cb, &info);
}
inline void VKAPI_CALL StubBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* info) {
  XP_DEFERRED_BEGIN(vkCmdBeginRendering)(cb, info);
  }
  bool chained = info->pNext != nullptr;
  for (uint32_t i = 0; i < info->colorAttachmentCount; ++i)
    chained |= info->pColorAttachments[i].pNext != nullptr;
  if (info->pDepthAttachment) chained |= info->pDepthAttachment->pNext != nullptr;
  if (info->pStencilAttachment) chained |= info->pStencilAttachment->pNext != nullptr;
  if (chained) XP_DEFERRED_DIRECT(vkCmdBeginRendering)(cb, info);
  }
  const uint32_t has_depth = info->pDepthAttachment ? 1u : 0u;
  const uint32_t has_stencil = info->pStencilAttachment ? 1u : 0u;
  uint8_t* p = stream.Reserve(
      &ReplayBeginRendering,
      PodBytes<VkRenderingInfo, uint32_t, uint32_t>() +
          ArrayBytes<VkRenderingAttachmentInfo>(info->colorAttachmentCount + has_depth +
                                                has_stencil) +
          // ArrayBytes of the three parts separately may round up more than of their sum.
          3 * 8);
  Put(p, *info);
  Put(p, has_depth);
  Put(p, has_stencil);
  PutArray(p, info->pColorAttachments, info->colorAttachmentCount);
  if (has_depth) PutArray(p, info->pDepthAttachment, 1);
  if (has_stencil) PutArray(p, info->pStencilAttachment, 1);
  stream.Commit();
}

// vkCmdCopyBuffer / CopyImage / CopyBufferToImage / CopyImageToBuffer / BlitImage / ResolveImage:
// handles and layouts, then the regions.
inline void ReplayCopyBuffer(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkBuffer>(p);
  const auto dst = Take<VkBuffer>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdCopyBuffer(cb, src, dst, count, TakeArray<VkBufferCopy>(p, count));
}
inline void VKAPI_CALL StubCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t count,
                                     const VkBufferCopy* regions) {
  XP_DEFERRED_BEGIN(vkCmdCopyBuffer)(cb, src, dst, count, regions);
  }
  uint8_t* p = stream.Reserve(&ReplayCopyBuffer,
                              PodBytes<VkBuffer, VkBuffer, uint32_t>() + ArrayBytes<VkBufferCopy>(count));
  Put(p, src);
  Put(p, dst);
  Put(p, count);
  PutArray(p, regions, count);
  stream.Commit();
}

inline void ReplayCopyImage(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkImage>(p);
  const auto src_layout = Take<VkImageLayout>(p);
  const auto dst = Take<VkImage>(p);
  const auto dst_layout = Take<VkImageLayout>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdCopyImage(cb, src, src_layout, dst, dst_layout, count,
                                    TakeArray<VkImageCopy>(p, count));
}
inline void VKAPI_CALL StubCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout,
                                    VkImage dst, VkImageLayout dst_layout, uint32_t count,
                                    const VkImageCopy* regions) {
  XP_DEFERRED_BEGIN(vkCmdCopyImage)(cb, src, src_layout, dst, dst_layout, count, regions);
  }
  uint8_t* p = stream.Reserve(
      &ReplayCopyImage,
      PodBytes<VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t>() + ArrayBytes<VkImageCopy>(count));
  Put(p, src);
  Put(p, src_layout);
  Put(p, dst);
  Put(p, dst_layout);
  Put(p, count);
  PutArray(p, regions, count);
  stream.Commit();
}

inline void ReplayCopyBufferToImage(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkBuffer>(p);
  const auto dst = Take<VkImage>(p);
  const auto layout = Take<VkImageLayout>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdCopyBufferToImage(cb, src, dst, layout, count,
                                            TakeArray<VkBufferImageCopy>(p, count));
}
inline void VKAPI_CALL StubCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst,
                                            VkImageLayout layout, uint32_t count,
                                            const VkBufferImageCopy* regions) {
  XP_DEFERRED_BEGIN(vkCmdCopyBufferToImage)(cb, src, dst, layout, count, regions);
  }
  uint8_t* p = stream.Reserve(&ReplayCopyBufferToImage,
                              PodBytes<VkBuffer, VkImage, VkImageLayout, uint32_t>() +
                                  ArrayBytes<VkBufferImageCopy>(count));
  Put(p, src);
  Put(p, dst);
  Put(p, layout);
  Put(p, count);
  PutArray(p, regions, count);
  stream.Commit();
}

inline void ReplayCopyImageToBuffer(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkImage>(p);
  const auto layout = Take<VkImageLayout>(p);
  const auto dst = Take<VkBuffer>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdCopyImageToBuffer(cb, src, layout, dst, count,
                                            TakeArray<VkBufferImageCopy>(p, count));
}
inline void VKAPI_CALL StubCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout layout,
                                            VkBuffer dst, uint32_t count,
                                            const VkBufferImageCopy* regions) {
  XP_DEFERRED_BEGIN(vkCmdCopyImageToBuffer)(cb, src, layout, dst, count, regions);
  }
  uint8_t* p = stream.Reserve(&ReplayCopyImageToBuffer,
                              PodBytes<VkImage, VkImageLayout, VkBuffer, uint32_t>() +
                                  ArrayBytes<VkBufferImageCopy>(count));
  Put(p, src);
  Put(p, layout);
  Put(p, dst);
  Put(p, count);
  PutArray(p, regions, count);
  stream.Commit();
}

inline void ReplayBlitImage(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkImage>(p);
  const auto src_layout = Take<VkImageLayout>(p);
  const auto dst = Take<VkImage>(p);
  const auto dst_layout = Take<VkImageLayout>(p);
  const auto count = Take<uint32_t>(p);
  const auto filter = Take<VkFilter>(p);
  Stream::Get().real.vkCmdBlitImage(cb, src, src_layout, dst, dst_layout, count,
                                    TakeArray<VkImageBlit>(p, count), filter);
}
inline void VKAPI_CALL StubBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout,
                                    VkImage dst, VkImageLayout dst_layout, uint32_t count,
                                    const VkImageBlit* regions, VkFilter filter) {
  XP_DEFERRED_BEGIN(vkCmdBlitImage)(cb, src, src_layout, dst, dst_layout, count, regions, filter);
  }
  uint8_t* p = stream.Reserve(
      &ReplayBlitImage, PodBytes<VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, VkFilter>() +
                            ArrayBytes<VkImageBlit>(count));
  Put(p, src);
  Put(p, src_layout);
  Put(p, dst);
  Put(p, dst_layout);
  Put(p, count);
  Put(p, filter);
  PutArray(p, regions, count);
  stream.Commit();
}

inline void ReplayResolveImage(VkCommandBuffer cb, const uint8_t* p) {
  const auto src = Take<VkImage>(p);
  const auto src_layout = Take<VkImageLayout>(p);
  const auto dst = Take<VkImage>(p);
  const auto dst_layout = Take<VkImageLayout>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdResolveImage(cb, src, src_layout, dst, dst_layout, count,
                                       TakeArray<VkImageResolve>(p, count));
}
inline void VKAPI_CALL StubResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout,
                                       VkImage dst, VkImageLayout dst_layout, uint32_t count,
                                       const VkImageResolve* regions) {
  XP_DEFERRED_BEGIN(vkCmdResolveImage)(cb, src, src_layout, dst, dst_layout, count, regions);
  }
  uint8_t* p = stream.Reserve(&ReplayResolveImage,
                              PodBytes<VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t>() +
                                  ArrayBytes<VkImageResolve>(count));
  Put(p, src);
  Put(p, src_layout);
  Put(p, dst);
  Put(p, dst_layout);
  Put(p, count);
  PutArray(p, regions, count);
  stream.Commit();
}

inline void ReplayClearAttachments(VkCommandBuffer cb, const uint8_t* p) {
  const auto count = Take<uint32_t>(p);
  const auto rect_count = Take<uint32_t>(p);
  const VkClearAttachment* attachments = TakeArray<VkClearAttachment>(p, count);
  const VkClearRect* rects = TakeArray<VkClearRect>(p, rect_count);
  Stream::Get().real.vkCmdClearAttachments(cb, count, attachments, rect_count, rects);
}
inline void VKAPI_CALL StubClearAttachments(VkCommandBuffer cb, uint32_t count,
                                           const VkClearAttachment* attachments,
                                           uint32_t rect_count, const VkClearRect* rects) {
  XP_DEFERRED_BEGIN(vkCmdClearAttachments)(cb, count, attachments, rect_count, rects);
  }
  uint8_t* p = stream.Reserve(&ReplayClearAttachments, PodBytes<uint32_t, uint32_t>() +
                                                           ArrayBytes<VkClearAttachment>(count) +
                                                           ArrayBytes<VkClearRect>(rect_count));
  Put(p, count);
  Put(p, rect_count);
  PutArray(p, attachments, count);
  PutArray(p, rects, rect_count);
  stream.Commit();
}

inline void ReplayClearColorImage(VkCommandBuffer cb, const uint8_t* p) {
  const auto image = Take<VkImage>(p);
  const auto layout = Take<VkImageLayout>(p);
  const auto color = Take<VkClearColorValue>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdClearColorImage(cb, image, layout, &color, count,
                                          TakeArray<VkImageSubresourceRange>(p, count));
}
inline void VKAPI_CALL StubClearColorImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout,
                                          const VkClearColorValue* color, uint32_t count,
                                          const VkImageSubresourceRange* ranges) {
  XP_DEFERRED_BEGIN(vkCmdClearColorImage)(cb, image, layout, color, count, ranges);
  }
  uint8_t* p = stream.Reserve(&ReplayClearColorImage,
                              PodBytes<VkImage, VkImageLayout, VkClearColorValue, uint32_t>() +
                                  ArrayBytes<VkImageSubresourceRange>(count));
  Put(p, image);
  Put(p, layout);
  Put(p, *color);
  Put(p, count);
  PutArray(p, ranges, count);
  stream.Commit();
}

inline void ReplayClearDepthStencilImage(VkCommandBuffer cb, const uint8_t* p) {
  const auto image = Take<VkImage>(p);
  const auto layout = Take<VkImageLayout>(p);
  const auto value = Take<VkClearDepthStencilValue>(p);
  const auto count = Take<uint32_t>(p);
  Stream::Get().real.vkCmdClearDepthStencilImage(cb, image, layout, &value, count,
                                                 TakeArray<VkImageSubresourceRange>(p, count));
}
inline void VKAPI_CALL StubClearDepthStencilImage(VkCommandBuffer cb, VkImage image,
                                                 VkImageLayout layout,
                                                 const VkClearDepthStencilValue* value,
                                                 uint32_t count,
                                                 const VkImageSubresourceRange* ranges) {
  XP_DEFERRED_BEGIN(vkCmdClearDepthStencilImage)(cb, image, layout, value, count, ranges);
  }
  uint8_t* p = stream.Reserve(&ReplayClearDepthStencilImage,
                              PodBytes<VkImage, VkImageLayout, VkClearDepthStencilValue, uint32_t>() +
                                  ArrayBytes<VkImageSubresourceRange>(count));
  Put(p, image);
  Put(p, layout);
  Put(p, *value);
  Put(p, count);
  PutArray(p, ranges, count);
  stream.Commit();
}

#undef XP_DEFERRED_BEGIN
#undef XP_DEFERRED_DIRECT

// ------------------------------------------------------------------ install and XpRecDriver

inline bool Stream::Install(const ui::vulkan::VulkanDevice* device) {
  if (installed_) return true;
  if (!device) return false;
  // The table is the device's own (functions() hands out a reference to it everywhere); the
  // entries are replaced one pointer at a time and every stub calls the driver for anything that
  // is not this recorder's frame command buffer, so a thread reading the table meanwhile is fine.
  Functions& table = const_cast<Functions&>(device->functions());
  real = table;
  for (auto& chunk : chunks_) chunk.reset();
  chunks_[0] = std::make_unique<uint8_t[]>(kChunkBytes);
  std::thread([this] { ConsumerMain(); }).detach();

#define XE_UI_VULKAN_FUNCTION(name) InstallCommand<&Functions::name>(table, #name);
#define XE_UI_VULKAN_FUNCTION_PROMOTED(extension_name, core_name) \
  InstallCommand<&Functions::core_name>(table, #core_name);
#include <rex/ui/vulkan/functions/device_1_0.inc>
#include <rex/ui/vulkan/functions/device_1_3_khr_dynamic_rendering.inc>
#undef XE_UI_VULKAN_FUNCTION_PROMOTED
#undef XE_UI_VULKAN_FUNCTION
  InstallCommand<&Functions::vkCmdWriteBufferMarkerAMD>(table, "vkCmdWriteBufferMarkerAMD");

  // The calls with arrays, copied by hand.
  const auto put = [](auto& entry, auto stub) {
    if (entry) entry = stub;
  };
  put(table.vkCmdBindDescriptorSets, &StubBindDescriptorSets);
  put(table.vkCmdPushConstants, &StubPushConstants);
  put(table.vkCmdSetViewport, &StubSetViewport);
  put(table.vkCmdSetScissor, &StubSetScissor);
  put(table.vkCmdBindVertexBuffers, &StubBindVertexBuffers);
  put(table.vkCmdSetBlendConstants, &StubSetBlendConstants);
  put(table.vkCmdPipelineBarrier, &StubPipelineBarrier);
  put(table.vkCmdBeginRendering, &StubBeginRendering);
  put(table.vkCmdCopyBuffer, &StubCopyBuffer);
  put(table.vkCmdCopyImage, &StubCopyImage);
  put(table.vkCmdCopyBufferToImage, &StubCopyBufferToImage);
  put(table.vkCmdCopyImageToBuffer, &StubCopyImageToBuffer);
  put(table.vkCmdBlitImage, &StubBlitImage);
  put(table.vkCmdResolveImage, &StubResolveImage);
  put(table.vkCmdClearAttachments, &StubClearAttachments);
  put(table.vkCmdClearColorImage, &StubClearColorImage);
  put(table.vkCmdClearDepthStencilImage, &StubClearDepthStencilImage);

  // Objects a queued call may name.
  InstallDrain<&Functions::vkDestroyBuffer>(table);
  InstallDrain<&Functions::vkDestroyBufferView>(table);
  InstallDrain<&Functions::vkDestroyCommandPool>(table);
  InstallDrain<&Functions::vkDestroyDescriptorPool>(table);
  InstallDrain<&Functions::vkDestroyDescriptorSetLayout>(table);
  InstallDrain<&Functions::vkDestroyFramebuffer>(table);
  InstallDrain<&Functions::vkDestroyImage>(table);
  InstallDrain<&Functions::vkDestroyImageView>(table);
  InstallDrain<&Functions::vkDestroyPipeline>(table);
  InstallDrain<&Functions::vkDestroyPipelineLayout>(table);
  InstallDrain<&Functions::vkDestroyQueryPool>(table);
  InstallDrain<&Functions::vkDestroyRenderPass>(table);
  InstallDrain<&Functions::vkDestroySampler>(table);
  InstallDrain<&Functions::vkFreeMemory>(table);
  InstallDrain<&Functions::vkResetCommandPool>(table);
  InstallDrain<&Functions::vkResetDescriptorPool>(table);
  InstallDrain<&Functions::vkEndCommandBuffer>(table);
  installed_ = true;
  return true;
}

inline void Stream::ConsumerMain() {
#if defined(__ANDROID__) || defined(__linux__)
  pthread_setname_np(pthread_self(), "XpRecDriver");
  // rend47: the naps below are tens of microseconds; Android's default slack (50 us) would double them.
  prctl(PR_SET_TIMERSLACK, 2000UL, 0, 0, 0);
#endif
  size_t chunk = 0, offset = 0;
  uint64_t read = 0;
  uint32_t naps_left = 0;
  for (;;) {
    const uint64_t available = committed_.load(std::memory_order_acquire);
    if (read != available) {
      const uint64_t begin = CheapTicks();
      VkCommandBuffer cb = cb_;  // set before the first call of the frame was published
      while (read != available) {
        const uint8_t* at = chunks_[chunk].get() + offset;
        Header header;
        std::memcpy(&header, at, sizeof(header));
        if (!header.fn) {
          read += sizeof(Header);
          chunk = header.bytes;
          offset = 0;
          continue;
        }
        header.fn(cb, at + sizeof(Header));
        offset += sizeof(Header) + header.bytes;
        read += sizeof(Header) + header.bytes;
      }
      busy_ns_.fetch_add(CheapTicks() - begin, std::memory_order_relaxed);
      done_.store(read, std::memory_order_seq_cst);
      // rend47: work came in: naps again before the next futex sleep.
      const uint32_t nap = nap_us_.load(std::memory_order_relaxed);
      naps_left = nap ? nap_budget_us_.load(std::memory_order_relaxed) / nap : 0;
      if (producer_waiting_.load(std::memory_order_seq_cst)) {
        done_wake_.fetch_add(1, std::memory_order_seq_cst);
        done_wake_.notify_one();
      }
      continue;
    }
    // Caught up: a short spin for the next calls, then sleep until woken.
    bool more = false;
    for (int spin = 0; spin < 1000 && !more; ++spin)
      more = committed_.load(std::memory_order_acquire) != read;
    if (more) continue;
    // rend47 (rend41's profile: 9.4% of the recorder, the thread that limits the frame, was the
    // futex call that woke this thread every 4 KB of calls; it fell asleep after a ~2 us spin):
    // after work, short naps (nanosleep) for up to the budget before the futex sleep. While it
    // naps it is not "sleeping", so the recorder only stores and never calls the kernel; this
    // thread pays the naps instead, on its own core. A Drain still finds it within a nap.
    if (naps_left) {
      --naps_left;
      const uint32_t nap = nap_us_.load(std::memory_order_relaxed);
      if (nap) {
#ifdef _WIN32
        // No microsecond sleep on Windows (sleep_for rounds up to the ~1 ms timer): a yield is the nap.
        std::this_thread::yield();
#else
        timespec duration{0, long(nap) * 1000L};
        nanosleep(&duration, nullptr);
#endif
        naps_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
    }
    sleeps_.fetch_add(1, std::memory_order_relaxed);
    const uint32_t seen = wake_.load(std::memory_order_seq_cst);
    consumer_sleeping_.store(1, std::memory_order_seq_cst);
    if (committed_.load(std::memory_order_seq_cst) == read) wake_.wait(seen, std::memory_order_seq_cst);
    consumer_sleeping_.store(0, std::memory_order_seq_cst);
  }
}

inline bool Stream::TakeReport(char* text, size_t size) {
  const auto now = std::chrono::steady_clock::now();
  if (last_report_.time_since_epoch().count() == 0) last_report_ = now;
  if (now - last_report_ < std::chrono::seconds(10)) return false;
  const double seconds = std::chrono::duration<double>(now - last_report_).count();
  const uint64_t frames = frames_ - reported_frames_;
  const double per_frame = frames ? 1.0 / double(frames) : 0.0;
  const uint64_t busy = busy_ns_.load(std::memory_order_relaxed);
  const uint64_t naps = naps_.load(std::memory_order_relaxed);
  const uint64_t sleeps = sleeps_.load(std::memory_order_relaxed);
  std::snprintf(text, size,
                "xport-recdriver: %.1f s, %llu frames: %.0f calls/frame queued, %.1f direct/frame "
                "(last %s), %.1f drains/frame (%.1f for destroys), recorder waited %.2f ms/frame, "
                "XpRecDriver busy %.2f ms/frame, chunk wraps %llu; recorder wakes %.1f/frame, "
                "XpRecDriver naps %.1f/frame (%u us), sleeps %.1f/frame",
                seconds, (unsigned long long)frames, double(calls_ - reported_calls_) * per_frame,
                double(direct_calls_ - reported_direct_) * per_frame, last_direct_,
                double(drains_ - reported_drains_) * per_frame,
                double(destroy_drains_ - reported_destroy_) * per_frame,
                double(drain_wait_ns_ - reported_wait_ns_) * per_frame / 1e6,
                double(busy - reported_busy_ns_) * 1e3 / double(CheapTicksPerSecond()) * per_frame,
                (unsigned long long)wraps_, double(wakes_ - reported_wakes_) * per_frame,
                double(naps - reported_naps_) * per_frame, nap_us_.load(std::memory_order_relaxed),
                double(sleeps - reported_sleeps_) * per_frame);
  reported_wakes_ = wakes_;
  reported_naps_ = naps;
  reported_sleeps_ = sleeps;
  last_report_ = now;
  reported_calls_ = calls_;
  reported_direct_ = direct_calls_;
  reported_drains_ = drains_;
  reported_destroy_ = destroy_drains_;
  reported_frames_ = frames_;
  reported_wait_ns_ = drain_wait_ns_;
  reported_busy_ns_ = busy;
  return true;
}

}  // namespace rex::graphics::xnative::deferred
