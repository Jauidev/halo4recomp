#include "gles_graphics_system.h"

#include <GLES3/gl32.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#ifdef __ANDROID__
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <rex/graphics/xnative/gpu_pass_origin.h>
#include <rex/graphics/xnative/shader_translator.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>

#include "gles_capture.h"
#include "gles_context.h"
#include "gles_renderer.h"
#include "gles_shader.h"
#include "xd3d_device.h"

#ifdef __ANDROID__
// The port's frame counter and thread placement (runtime/os/perf_hint.cpp, thread_policy.cpp), as
// the Vulkan renderer reports them, when linked in.
extern "C" void xport_perf_hint_report_frame(int64_t interval_ns) __attribute__((weak));
extern "C" void xport_thread_policy_set_recorder(int tid) __attribute__((weak));
#endif

namespace rex::graphics::gles {

using namespace rex::graphics::xnative;

namespace {

// Up to this many frames queued ahead of the render thread before the game waits.
constexpr uint32_t kMaximumQueuedPresents = 2;
constexpr size_t kMaximumQueuedCommands = 65536;
constexpr uint32_t kMaximumUpPayloadSize = 0x400000;

template <typename Command>
bool ReadCommand(const std::vector<uint8_t>& bytes, Command& command) {
  if (bytes.size() != sizeof(Command)) return false;
  std::memcpy(&command, bytes.data(), sizeof(Command));
  return true;
}

// The size each command type must have (its title_commands.h struct). DeviceCommand covers both
// device lifetime commands, SetShaderCommand both shader stages.
size_t ExpectedCommandSize(CommandType type) {
  switch (type) {
    case CommandType::kDeviceCreated:
    case CommandType::kDeviceDestroyed: return sizeof(DeviceCommand);
    case CommandType::kRegisterShader: return sizeof(RegisterShaderCommand);
    case CommandType::kRegisterVertexDeclaration: return sizeof(RegisterVertexDeclarationCommand);
    case CommandType::kSetRenderState: return sizeof(SetRenderStateCommand);
    case CommandType::kSetPixelShader:
    case CommandType::kSetVertexShader: return sizeof(SetShaderCommand);
    case CommandType::kSetVertexDeclaration: return sizeof(SetVertexDeclarationCommand);
    case CommandType::kSetTexture: return sizeof(SetTextureCommand);
    case CommandType::kResourceUnlock: return sizeof(ResourceUnlockCommand);
    case CommandType::kSetDepthStencil: return sizeof(SetDepthStencilCommand);
    case CommandType::kSetRenderTarget: return sizeof(SetRenderTargetCommand);
    case CommandType::kSetVertexStream: return sizeof(SetVertexStreamCommand);
    case CommandType::kSetIndexBuffer: return sizeof(SetIndexBufferCommand);
    case CommandType::kDrawPrimitive: return sizeof(DrawPrimitiveCommand);
    case CommandType::kDrawPrimitiveUp: return sizeof(DrawPrimitiveUpCommand);
    case CommandType::kDrawIndexedPrimitive: return sizeof(DrawIndexedPrimitiveCommand);
    case CommandType::kResolve: return sizeof(ResolveCommand);
    case CommandType::kTextureLock: return sizeof(TextureLockCommand);
    case CommandType::kClear: return sizeof(ClearCommand);
    case CommandType::kPresent: return sizeof(PresentCommand);
    case CommandType::kQueryDeviceCapabilities: return sizeof(QueryDeviceCapabilitiesCommand);
    case CommandType::kReleaseResource: return sizeof(ReleaseResourceCommand);
    case CommandType::kDepthSurfaceHandoff: return sizeof(DepthSurfaceHandoffCommand);
    case CommandType::kRegisterVirtualResource: return sizeof(RegisterVirtualResourceCommand);
  }
  return 0;
}

// XPORT_GLES_SWAP_INTERVAL: 0 presents without waiting for the display, 1 (default) at most once
// per refresh.
int32_t SwapInterval() {
  if (const char* value = std::getenv("XPORT_GLES_SWAP_INTERVAL"); value && *value) {
    return std::clamp(std::atoi(value), 0, 4);
  }
  return 1;
}

}  // namespace

GlesGraphicsSystem::QueuedCommand::QueuedCommand() = default;
GlesGraphicsSystem::QueuedCommand::~QueuedCommand() = default;

GlesGraphicsSystem::GlesGraphicsSystem() = default;

GlesGraphicsSystem::~GlesGraphicsSystem() { Shutdown(); }

X_STATUS GlesGraphicsSystem::SetupPresentation(ui::WindowedAppContext* app_context) {
  (void)app_context;
  return X_STATUS_SUCCESS;
}

X_STATUS GlesGraphicsSystem::SetupGuestGpu(runtime::FunctionDispatcher* function_dispatcher,
                                           system::KernelState* kernel_state) {
  (void)function_dispatcher;
  (void)kernel_state;
  // Only the port's own setup (SetupGuestGpuWithMemory) is supported.
  return memory_ ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

X_STATUS GlesGraphicsSystem::SetupGuestGpuWithMemory(memory::Memory* memory) {
  if (running_) return X_STATUS_SUCCESS;
  if (!memory) return X_STATUS_UNSUCCESSFUL;
  memory_ = memory;
  // Every shader translated for OpenGL ES from here on (the hooks register them after this).
  xnative::SetShaderTarget(xnative::ShaderTarget::kGles);
  memexport_ranges_ = std::make_shared<GlesMemExportRanges>();
  {
    std::lock_guard lock(render_mutex_);
    running_ = true;
    stop_ = false;
  }
  render_thread_ = std::thread([this] { RenderThreadMain(); });
  std::unique_lock lock(startup_mutex_);
  startup_condition_.wait(lock, [this] { return startup_done_; });
  if (!startup_ok_) {
    lock.unlock();
    Shutdown();
    memory_ = nullptr;
    xnative::SetShaderTarget(xnative::ShaderTarget::kVulkan);
    xnative::SetGlesVertexHeapTexels(false);
    return X_STATUS_UNSUCCESSFUL;
  }
  // The producer's capture, once the context said whether DXT can stay compressed.
  {
    std::lock_guard submit_lock(submit_mutex_);
    capture_ = std::make_unique<GlesCapture>(memory_, s3tc_, memexport_ranges_);
  }
  return X_STATUS_SUCCESS;
}

uint32_t GlesGraphicsSystem::GetTitleCommandAbi(uint32_t title_id) const {
  (void)title_id;
  return kTitleCommandAbi;
}

void GlesGraphicsSystem::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                 uint32_t title_id, bool blocking) {
  (void)title_id;
  (void)blocking;
  cache_root_ = cache_root;
}

bool GlesGraphicsSystem::CopyUpPayload(const DrawPrimitiveUpCommand& draw,
                                       std::vector<uint8_t>& payload) const {
  const uint8_t* vertices = memory_->TranslateVirtual<const uint8_t*>(draw.vertex_data);
  if (!vertices || draw.vertex_data_size > kMaximumUpPayloadSize) return false;
  if (!draw.index_data) {
    payload.assign(vertices, vertices + draw.vertex_data_size);
    return true;
  }
  const uint8_t* indices = memory_->TranslateVirtual<const uint8_t*>(draw.index_data);
  if (!indices || !draw.stride) return false;
  // One vertex per index, in index order (graphics_system.cpp CopyUpPayload).
  payload.assign(draw.vertex_data_size, 0);
  for (uint32_t i = 0; i < draw.vertex_count; ++i) {
    uint32_t index;
    if (draw.index_32bit) {
      std::memcpy(&index, indices + size_t(i) * 4, 4);
      index = __builtin_bswap32(index);
    } else {
      uint16_t index16;
      std::memcpy(&index16, indices + size_t(i) * 2, 2);
      index = __builtin_bswap16(index16);
    }
    const int64_t vertex = int64_t(index) + draw.base_vertex;
    if (vertex < 0 || vertex >= int64_t(draw.source_vertex_count) ||
        size_t(i + 1) * draw.stride > payload.size()) {
      continue;
    }
    std::memcpy(payload.data() + size_t(i) * draw.stride, vertices + size_t(vertex) * draw.stride,
                draw.stride);
  }
  return true;
}

void GlesGraphicsSystem::CompleteDeferredUpPayload() {
  if (!deferred_up_command_) return;
  CopyUpPayload(deferred_up_draw_, deferred_up_command_->up_payload);
  // Publishes the vertices to the render thread, which stopped before this command.
  deferred_up_command_->payload_pending.store(false, std::memory_order_release);
  deferred_up_command_ = nullptr;
  // Under render_mutex_, so the render thread cannot miss it between its check and its wait.
  { std::lock_guard lock(render_mutex_); }
  render_condition_.notify_one();
}

void GlesGraphicsSystem::SignalGuestFrameComplete(uint32_t device, uint32_t frame) {
#if XPORT_TITLE_ID == 0x4D530919
  // Xcompiler (Halo 4, 2026-11-25): DeviceOffset(16552) is D3D's flip counter (device+16976) in this
  // XDK, which its vblank handler (8309F1E8) and swap callback (8309F318) keep with the flip queue
  // (+16980..17112) and the write-back word the GPU's Swap waits on (WAIT_REG_MEM on
  // [device+11028]+4). Writing the renderer's frame number there ran it ahead of the frames
  // presented (Swap's unsigned wait never ended: black screen), and holding it back desynchronised
  // the queue (intermittent hang in the intro). D3D counts its flips itself here.
  (void)device;
  (void)frame;
  return;
#endif
  if constexpr (!xd3d::HasDeviceOffset(16552)) {
    return;
  }
  auto* completed = memory_->TranslateVirtual<uint32_t*>(device + kCompletedFrameOffset);
  if (!completed) return;
  const uint32_t current = __builtin_bswap32(*completed);
  if (int32_t(frame - current) > 0 || current == 0) {
    *completed = __builtin_bswap32(frame);
  }
}

bool GlesGraphicsSystem::SubmitTitleCommand(uint32_t title_id, uint32_t abi_version,
                                            const void* command, size_t command_size) {
  (void)title_id;
  if (!command || !memory_) return false;
  if (abi_version == kGpuPassEnvelopeAbi) {
    GpuPassOrigin origin{};
    if (!UnpackGpuPassEnvelope(command, command_size, abi_version, origin)) return false;
  }
  if (abi_version != kTitleCommandAbi || command_size < sizeof(CommandHeader)) return false;
  CommandHeader header;
  std::memcpy(&header, command, sizeof(header));
  if (header.size != command_size || ExpectedCommandSize(header.type) != command_size) {
    return false;
  }

  std::unique_lock submit_lock(submit_mutex_);
  // The title has finished the previous DrawPrimitiveUp's vertices by its next D3D call.
  CompleteDeferredUpPayload();

  auto queued = std::make_unique<QueuedCommand>();
  queued->type = header.type;
  queued->bytes.assign(static_cast<const uint8_t*>(command),
                       static_cast<const uint8_t*>(command) + command_size);
  if (header.type == CommandType::kDrawPrimitiveUp) {
    DrawPrimitiveUpCommand draw;
    std::memcpy(&draw, command, sizeof(draw));
    if (draw.payload_deferred) {
      queued->payload_pending.store(true, std::memory_order_relaxed);
      deferred_up_command_ = queued.get();
      deferred_up_draw_ = draw;
    } else if (!CopyUpPayload(draw, queued->up_payload)) {
      return false;
    }
  }
  // What the command needs from guest memory, copied now (gles_capture.h).
  if (capture_) {
    switch (header.type) {
      case CommandType::kDrawPrimitive:
      case CommandType::kDrawIndexedPrimitive:
      case CommandType::kDrawPrimitiveUp: {
        const bool deferred = queued->payload_pending.load(std::memory_order_relaxed);
        queued->draw = capture_->CaptureDraw(
            header.type, command,
            deferred ? std::vector<uint8_t>() : std::move(queued->up_payload));
        if (!queued->draw) {
          // Not drawable (a shader still translating, no buffer...): accepted, not drawn.
          if (deferred_up_command_ == queued.get()) deferred_up_command_ = nullptr;
          return true;
        }
        break;
      }
      case CommandType::kClear:
        queued->clear = capture_->CaptureClear(*static_cast<const ClearCommand*>(command));
        if (!queued->clear) return true;
        break;
      case CommandType::kResolve:
        queued->resolve = capture_->CaptureResolve(*static_cast<const ResolveCommand*>(command));
        break;
      case CommandType::kPresent:
        capture_->EndFrame();
        break;
      default:
        capture_->Observe(header.type, command);
        break;
    }
  }
  const bool present = header.type == CommandType::kPresent;
  {
    std::unique_lock lock(render_mutex_);
    producer_condition_.wait(lock, [this] {
      return !running_ || (queue_.size() < kMaximumQueuedCommands &&
                           queued_presents_ < kMaximumQueuedPresents);
    });
    if (!running_) {
      if (deferred_up_command_ == queued.get()) deferred_up_command_ = nullptr;
      return false;
    }
    if (present) ++queued_presents_;
    // A deferred DrawPrimitiveUp is queued now with payload_pending set; its vertices are copied
    // when the next command comes (CompleteDeferredUpPayload, under submit_mutex_), and the render
    // thread does not take it before then.
    queue_.push_back(std::move(queued));
  }
  render_condition_.notify_one();
  return true;
}

bool GlesGraphicsSystem::ExecuteTitleCommand(uint32_t title_id, uint32_t abi_version,
                                             const void* command, size_t command_size,
                                             void* result, size_t result_size) {
  (void)title_id;
  if (abi_version != kTitleCommandAbi || !command || !result ||
      command_size < sizeof(CommandHeader) || !memory_) {
    return false;
  }
  CommandHeader header;
  std::memcpy(&header, command, sizeof(header));
  if (header.size != command_size) return false;

  if (header.type == CommandType::kQueryDeviceCapabilities) {
    if (command_size != sizeof(QueryDeviceCapabilitiesCommand) ||
        result_size != sizeof(DeviceCapabilitiesResult)) {
      return false;
    }
    DeviceCapabilitiesResult capabilities{};
    capabilities.max_image_dimension_2d = max_texture_size_;
    std::memcpy(result, &capabilities, sizeof(capabilities));
    return true;
  }
  if (header.type == CommandType::kTextureLock) {
    if (command_size != sizeof(TextureLockCommand) || result_size != sizeof(TextureLockResult)) {
      return false;
    }
    TextureLockCommand lock_command;
    std::memcpy(&lock_command, command, sizeof(lock_command));
    std::unique_lock submit_lock(submit_mutex_);
    CompleteDeferredUpPayload();
    // A texture the GPU never wrote: every queued draw holds its own copy of what it reads, so the
    // title may write it at once (graphics_system.cpp's fast lock path).
    TextureInfo info{};
    if (!capture_ || !lock_command.texture || !capture_->FindResolved(lock_command.texture, info)) {
      TextureLockResult lock_result{};
      std::memcpy(result, &lock_result, sizeof(lock_result));
      return true;
    }
    // A resolve wrote it: the render thread reads it back into guest memory, after every command
    // queued before this lock, while the title waits.
    auto queued = std::make_unique<QueuedCommand>();
    queued->type = CommandType::kTextureLock;
    queued->bytes.assign(static_cast<const uint8_t*>(command),
                         static_cast<const uint8_t*>(command) + command_size);
    queued->lock_info = info;
    queued->lock_sync = std::make_shared<QueuedCommand::LockSync>();
    const auto sync = queued->lock_sync;
    {
      std::unique_lock lock(render_mutex_);
      producer_condition_.wait(lock, [this] {
        return !running_ || queue_.size() < kMaximumQueuedCommands;
      });
      if (!running_) return false;
      queue_.push_back(std::move(queued));
    }
    render_condition_.notify_one();
    submit_lock.unlock();
    std::unique_lock completion(sync->mutex);
    sync->condition.wait(completion, [&sync] { return sync->done; });
    std::memcpy(result, &sync->result, sizeof(sync->result));
    return sync->succeeded;
  }
  return false;
}

void GlesGraphicsSystem::SetNativeWindow(ANativeWindow* window) {
  uint64_t serial;
  {
    std::lock_guard lock(window_mutex_);
    window_requested_ = window;
    serial = ++window_request_serial_;
  }
  bool running;
  {
    // Taken after the request is written: the render thread either checks after this (and sees
    // it) or is already waiting (and gets the notification).
    std::lock_guard render_lock(render_mutex_);
    running = running_;
  }
  if (!running) {
    return;  // No render thread (yet): it reads the request when it starts.
  }
  render_condition_.notify_one();
  // The caller releases the old window when this returns: wait for the render thread to drop it.
  // Bounded, so a render thread stuck in the driver cannot hang the activity.
  std::unique_lock lock(window_mutex_);
  window_condition_.wait_for(lock, std::chrono::seconds(2),
                             [this, serial] { return window_applied_serial_ >= serial || stop_; });
}

void GlesGraphicsSystem::ApplyWindowRequest() {
  ANativeWindow* window = nullptr;
  uint64_t serial = 0;
  {
    std::lock_guard lock(window_mutex_);
    if (window_applied_serial_ == window_request_serial_) return;
    window = window_requested_;
    serial = window_request_serial_;
  }
  context_->RequestWindow(window);
  context_->UpdateWindow();
  {
    std::lock_guard lock(window_mutex_);
    window_applied_serial_ = serial;
  }
  window_condition_.notify_all();
}

void GlesGraphicsSystem::RenderThreadMain() {
#ifdef __ANDROID__
  pthread_setname_np(pthread_self(), "XpRecorder");
  if (xport_thread_policy_set_recorder) xport_thread_policy_set_recorder(int(gettid()));
#endif
  context_ = std::make_unique<GlesContext>();
  bool ok = context_->Initialize();
  if (ok) {
    max_texture_size_ = uint32_t(std::max(context_->limits().max_texture_size, 2048));
    s3tc_ = context_->limits().texture_compression_s3tc;
    // Before the first shader is prepared (the game registers them once setup returns).
    xnative::SetGlesVertexHeapTexels(context_->limits().max_vertex_storage_blocks < 1);
    context_->SetSwapInterval(SwapInterval());
    shaders_ = std::make_unique<GlesShaderCache>();
    // Linked programs next to the Vulkan pipeline cache, per driver.
    const GlesLimits& limits = context_->limits();
    shaders_->SetDiskCache(cache_root_.empty() ? cache_root_ : cache_root_ / "gles-programs",
                           limits.vendor + "|" + limits.renderer + "|" + limits.version);
    // Programs compiled and linked off this thread (XPORT_GLES_ASYNC_PROGRAMS=0: here).
    shaders_->StartCompiler(*context_);
    renderer_ = std::make_unique<GlesRenderer>(*context_, *shaders_, memory_, memexport_ranges_);
    ok = renderer_->Initialize();
  }
  {
    std::lock_guard lock(startup_mutex_);
    startup_done_ = true;
    startup_ok_ = ok;
  }
  startup_condition_.notify_all();
  if (!ok) {
    renderer_.reset();
    shaders_.reset();
    context_.reset();
    return;
  }
  REXLOG_INFO("gles: renderer started");

  std::vector<std::unique_ptr<QueuedCommand>> batch;
  while (true) {
    {
      std::unique_lock lock(render_mutex_);
      const auto idle_start = std::chrono::steady_clock::now();
      // Counted when the wait returns, however it ends.
      struct IdleTime {
        std::chrono::steady_clock::time_point start;
        uint64_t& total;
        ~IdleTime() {
          total += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
        }
      } idle_time{idle_start, idle_ns_};
      // Lock order: render_mutex_, then window_mutex_ (SetNativeWindow never holds both).
      render_condition_.wait(lock, [this] {
        bool window_pending;
        {
          std::lock_guard window_lock(window_mutex_);
          window_pending = window_applied_serial_ != window_request_serial_;
        }
        const bool work = !queue_.empty() &&
                          !queue_.front()->payload_pending.load(std::memory_order_acquire);
        return stop_ || work || window_pending;
      });
      if (stop_) break;
      // Everything up to a DrawPrimitiveUp whose vertices are still to come (the last one
      // queued): it waits for the command after it.
      while (!queue_.empty() &&
             !queue_.front()->payload_pending.load(std::memory_order_acquire)) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
    }
    ApplyWindowRequest();
    uint32_t presents = 0;
    for (auto& command : batch) {
      ExecuteCommand(*command);
      presents += command->type == CommandType::kPresent ? 1 : 0;
    }
    batch.clear();
    if (presents) {
      {
        std::lock_guard lock(render_mutex_);
        queued_presents_ -= std::min(queued_presents_, presents);
      }
      producer_condition_.notify_all();
    }
  }

  renderer_.reset();
  shaders_.reset();
  context_.reset();
  REXLOG_INFO("gles: renderer stopped after {} frames", presented_frames_);
}

void GlesGraphicsSystem::ExecuteCommand(QueuedCommand& command) {
  switch (command.type) {
    case CommandType::kPresent: {
      PresentCommand present;
      if (ReadCommand(command.bytes, present)) ExecutePresent(present);
      break;
    }
    case CommandType::kDrawPrimitive:
    case CommandType::kDrawIndexedPrimitive:
    case CommandType::kDrawPrimitiveUp:
      if (command.draw) {
        // A deferred DrawPrimitiveUp's vertices arrived after its capture.
        if (command.type == CommandType::kDrawPrimitiveUp && command.draw->up_payload.empty()) {
          command.draw->up_payload = std::move(command.up_payload);
        }
        renderer_->Draw(*command.draw);
      }
      break;
    case CommandType::kClear:
      if (command.clear) renderer_->Clear(*command.clear);
      break;
    case CommandType::kResolve:
      if (command.resolve) renderer_->Resolve(*command.resolve);
      break;
    case CommandType::kReleaseResource: {
      ReleaseResourceCommand release;
      if (ReadCommand(command.bytes, release)) renderer_->ReleaseResource(release.resource);
      break;
    }
    case CommandType::kTextureLock: {
      TextureLockCommand lock;
      bool succeeded = false;
      TextureLockResult lock_result{};
      if (ReadCommand(command.bytes, lock) && !lock.array_index &&
          lock.dimension == TextureLockDimension::k2D) {
        succeeded = renderer_->ReadbackToGuest(lock.texture, command.lock_info, lock.level);
        lock_result.copied_to_guest = succeeded ? 1u : 0u;
      }
      if (const auto& sync = command.lock_sync) {
        {
          std::lock_guard completion(sync->mutex);
          sync->result = lock_result;
          sync->succeeded = succeeded;
          sync->done = true;
        }
        sync->condition.notify_all();
      }
      break;
    }
    default:
      // State commands: the producer folded them into the packets.
      break;
  }
}

void GlesGraphicsSystem::ExecutePresent(const PresentCommand& present) {
  ApplyWindowRequest();
  if (context_->UpdateWindow()) {
    renderer_->Present(present.frontbuffer_texture, present.frontbuffer_fetch, context_->window_width(),
                       context_->window_height());
    const auto swap_start = std::chrono::steady_clock::now();
    context_->SwapBuffers();
    swap_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - swap_start)
                             .count());
  } else {
    // No window: the frame still completes, so the game keeps running.
    glFlush();
  }
  renderer_->EndFrame();
  ++presented_frames_;
  // Where the render thread's time went, every 300 frames.
  {
    const auto now = std::chrono::steady_clock::now();
    if (stats_start_.time_since_epoch().count() == 0) {
      stats_start_ = now;
      idle_ns_ = swap_ns_ = 0;
    } else if (presented_frames_ % 300 == 0) {
      const double frames = 300.0;
      const double wall = double(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     now - stats_start_)
                                     .count()) /
                          frames / 1e6;
      const double idle = double(idle_ns_) / frames / 1e6;
      const double swap = double(swap_ns_) / frames / 1e6;
      REXLOG_INFO("gles: render thread per frame: {:.1f} ms ({:.1f} fps): waiting for the game "
                  "{:.1f} ms, eglSwapBuffers {:.1f} ms, working {:.1f} ms",
                  wall, wall > 0.0 ? 1000.0 / wall : 0.0, idle, swap, wall - idle - swap);
      stats_start_ = now;
      idle_ns_ = swap_ns_ = 0;
    }
  }
  SignalGuestFrameComplete(present.device, present.submitted_frame);
#ifdef __ANDROID__
  if (xport_perf_hint_report_frame) {
    static std::chrono::steady_clock::time_point previous{};
    const auto now = std::chrono::steady_clock::now();
    if (previous.time_since_epoch().count() != 0) {
      xport_perf_hint_report_frame(
          std::chrono::duration_cast<std::chrono::nanoseconds>(now - previous).count());
    }
    previous = now;
  }
#endif
}

void GlesGraphicsSystem::Shutdown() {
  {
    std::lock_guard lock(render_mutex_);
    if (!running_ && !render_thread_.joinable()) return;
    stop_ = true;
    running_ = false;
  }
  render_condition_.notify_all();
  producer_condition_.notify_all();
  window_condition_.notify_all();
  if (render_thread_.joinable()) render_thread_.join();
  std::lock_guard submit_lock(submit_mutex_);
  deferred_up_command_ = nullptr;  // owned by the queue, freed below
  std::lock_guard lock(render_mutex_);
  // Locks still waiting for a readback that will not happen: answered (failed).
  for (const auto& queued : queue_) {
    if (const auto& sync = queued->lock_sync) {
      {
        std::lock_guard completion(sync->mutex);
        sync->done = true;
      }
      sync->condition.notify_all();
    }
  }
  queue_.clear();
  queued_presents_ = 0;
}

}  // namespace rex::graphics::gles
