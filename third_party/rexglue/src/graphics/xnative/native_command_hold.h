#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace rex::graphics::xnative {

// Xcompiler (Halo 4, rend42 = H6 of AUDITORIA_RENDIMIENTO_2026-12-01.md, 2026-12-03).
// A command pointed to what it reads (texture stages, vertex streams, index buffer, pipeline and
// shader snapshots) through shared_ptrs: an atomic increment where it was filled, and where it was
// retired every one of its 49 slots read and each one held an atomic decrement (simpleperf of
// rend41: ~20% of XpRetirer reading the slots of ~NativeCommand, ~8% its decrements; the worker
// copied the pipeline and shader snapshots for every draw on top). Now a command keeps plain
// pointers, and the thread that fills them owns each distinct resource once per block of commands
// (a frame, closed at Present): one reference per resource and frame instead of one per slot and
// draw. A block lives until the last command attached to it dies, so every pointer a command keeps
// stays valid at least as long as its shared_ptr did. xnative_command_hold_limit=1 gives each
// command a block of its own: the ownership before rend42.

// Marks a resource as owned by a writer's open block. Each held type has one writer thread (the
// capture's: textures and buffers; the render worker's: pipeline and shader snapshots), the only
// one that reads or writes the mark. It belongs to the object, not to its value: a copy starts
// unmarked, an assignment keeps the destination's mark, and comparisons ignore it.
struct NativeHoldMark {
  mutable uint64_t serial = 0;
  NativeHoldMark() = default;
  NativeHoldMark(const NativeHoldMark&) noexcept {}
  NativeHoldMark& operator=(const NativeHoldMark&) noexcept { return *this; }
  friend bool operator==(const NativeHoldMark&, const NativeHoldMark&) noexcept { return true; }
};

// A pointer a command reads without owning it: its hold block owns the object for as long as the
// command lives. Reads like the shared_ptr it replaces; it is never made from one, so every
// assignment of a command's slot goes through NativeHoldWriter::Hold.
template <typename T>
class NativeHeldPtr {
 public:
  using element_type = T;
  constexpr NativeHeldPtr() noexcept = default;
  constexpr NativeHeldPtr(std::nullptr_t) noexcept {}
  // A pointer the caller knows to be owned while this copy is read.
  static constexpr NativeHeldPtr Borrowed(T* pointer) noexcept {
    NativeHeldPtr held;
    held.pointer_ = pointer;
    return held;
  }
  constexpr T* get() const noexcept { return pointer_; }
  constexpr T* operator->() const noexcept { return pointer_; }
  constexpr T& operator*() const noexcept { return *pointer_; }
  constexpr explicit operator bool() const noexcept { return pointer_ != nullptr; }
  void reset() noexcept { pointer_ = nullptr; }
  friend constexpr bool operator==(const NativeHeldPtr&, const NativeHeldPtr&) noexcept = default;
  friend constexpr bool operator==(const NativeHeldPtr& held, std::nullptr_t) noexcept {
    return !held.pointer_;
  }

 private:
  T* pointer_ = nullptr;
};

// The references one writer took for a block of commands. Freed by whichever thread drops the
// last reference: the writer closing it, or a command's NativeHoldRef (usually XpRetirer).
struct NativeHoldBlock {
  // Attached commands (and the writer's unused reservation), plus 1 while the writer keeps it open.
  // Its own cache line: the retirer decrements it while the writer fills the fields below.
  alignas(64) std::atomic<uint64_t> live{1};
  alignas(64) uint64_t serial = 0;
  uint32_t commands = 0;                           // writer only
  std::vector<std::shared_ptr<const void>> owned;  // writer only (released with the block)
};

// A command's reference to its block. Copying a command (the recorder's debug probes) copies it.
class NativeHoldRef {
 public:
  NativeHoldRef() noexcept = default;
  NativeHoldRef(const NativeHoldRef& other) noexcept : block_(other.block_) { Retain(block_); }
  NativeHoldRef& operator=(const NativeHoldRef& other) noexcept {
    if (block_ != other.block_) {
      Retain(other.block_);
      Release(std::exchange(block_, other.block_));
    }
    return *this;
  }
  ~NativeHoldRef() { Release(block_); }
  void reset() noexcept { Release(std::exchange(block_, nullptr)); }
  bool attached() const noexcept { return block_ != nullptr; }
  const void* block() const noexcept { return block_; }

 private:
  friend class NativeHoldWriter;
  static void Retain(NativeHoldBlock* block) noexcept {
    if (block) block->live.fetch_add(1, std::memory_order_relaxed);
  }
  static void Release(NativeHoldBlock* block) noexcept {
    if (block && block->live.fetch_sub(1, std::memory_order_acq_rel) == 1) delete block;
  }
  NativeHoldBlock* block_ = nullptr;
};

// One thread's blocks: the capture (under command_capture_mutex_) or the render worker.
class NativeHoldWriter {
 public:
  // For the 10 s xport-hold log line; added at each Close, read by the logging thread.
  struct Totals {
    std::atomic<uint64_t> blocks{0};
    std::atomic<uint64_t> commands{0};
    std::atomic<uint64_t> owned{0};
    std::atomic<uint64_t> misattached{0};
    std::atomic<uint64_t> checked{0};
    std::atomic<uint64_t> check_failures{0};
  };
  Totals totals;

  NativeHoldWriter() = default;
  NativeHoldWriter(const NativeHoldWriter&) = delete;
  NativeHoldWriter& operator=(const NativeHoldWriter&) = delete;
  ~NativeHoldWriter() { Close(); }

  // Commands per block before the next command opens a new one; 1 = a block per command.
  void SetLimit(uint32_t commands) noexcept { limit_ = commands ? commands : 1; }

  // The command (ref) points to resource from now on: its block owns it.
  template <typename T>
  NativeHeldPtr<const T> Hold(NativeHoldRef& ref, const std::shared_ptr<T>& resource) {
    if (!resource) return nullptr;
    NativeHoldBlock* block = Attach(ref);
    const NativeHoldMark& mark = resource->hold_mark;
    if (block != open_) {
      // A command attached to a block closed since (it never happens: blocks close only between
      // commands). Its own block takes the reference; the command keeps that block alive.
      block->owned.push_back(resource);
      totals.misattached.fetch_add(1, std::memory_order_relaxed);
    } else if (mark.serial != block->serial) {
      mark.serial = block->serial;
      block->owned.push_back(resource);
    }
    return NativeHeldPtr<const T>::Borrowed(resource.get());
  }

  // Whether the command's block owns pointer (xnative_validate_command_holds; writer thread only).
  bool Owns(const NativeHoldRef& ref, const void* pointer) {
    totals.checked.fetch_add(1, std::memory_order_relaxed);
    if (pointer && ref.block_) {
      for (const auto& owned : ref.block_->owned)
        if (owned.get() == pointer) return true;
    }
    totals.check_failures.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Ends the open block: the next command opens another. Its references go with its last command.
  void Close() noexcept {
    if (!open_) return;
    NativeHoldBlock* block = std::exchange(open_, nullptr);
    totals.blocks.fetch_add(1, std::memory_order_relaxed);
    totals.commands.fetch_add(block->commands, std::memory_order_relaxed);
    totals.owned.fetch_add(block->owned.size(), std::memory_order_relaxed);
    last_owned_ = block->owned.size();
    const uint64_t drop = reserved_ + 1;  // the unused reservation and the open bias
    reserved_ = 0;
    if (block->live.fetch_sub(drop, std::memory_order_acq_rel) == drop) delete block;
  }

 private:
  // The live count is reserved for a batch of commands at once: one atomic per batch here, one
  // per command where it dies.
  static constexpr uint64_t kReserve = 256;

  NativeHoldBlock* Attach(NativeHoldRef& ref) {
    if (ref.block_) return ref.block_;
    if (open_ && open_->commands >= limit_) Close();
    if (!open_) {
      open_ = new NativeHoldBlock;
      open_->serial = next_serial_.fetch_add(1, std::memory_order_relaxed) + 1;
      open_->owned.reserve(last_owned_ + last_owned_ / 4 + 16);
    }
    if (!reserved_) {
      open_->live.fetch_add(kReserve, std::memory_order_relaxed);
      reserved_ = kReserve;
    }
    --reserved_;
    ++open_->commands;
    ref.block_ = open_;
    return open_;
  }

  // Unique across writers, so no two blocks ever share a serial.
  static inline std::atomic<uint64_t> next_serial_{0};
  NativeHoldBlock* open_ = nullptr;
  uint64_t reserved_ = 0;
  uint32_t limit_ = 16384;
  size_t last_owned_ = 0;
};

}  // namespace rex::graphics::xnative
