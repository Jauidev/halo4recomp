#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace rex::graphics::xnative {

#if defined(__APPLE__)
// Metal may create autoreleased objects even during Vulkan resource teardown.
void WithNativeAutoreleasePool(const std::function<void()>& work);
#endif

// Accepts only resources whose GPU and descriptor lifetimes are already over.
// The bounds include the item currently being destroyed, not just the queue.
// A rejected enqueue leaves ownership with the caller for synchronous release.
template <typename Resource>
class NativeResourceReclaimer {
 public:
  using Destroy = std::function<void(Resource&)>;
  NativeResourceReclaimer(uint64_t byte_limit, size_t count_limit, Destroy destroy)
      : byte_limit_(byte_limit), count_limit_(count_limit), destroy_(std::move(destroy)),
        worker_([this] { Run(); }) {}
  ~NativeResourceReclaimer() {
    { std::lock_guard lock(mutex_); stopping_ = true; }
    condition_.notify_all();
    worker_.join();
  }
  NativeResourceReclaimer(const NativeResourceReclaimer&) = delete;
  NativeResourceReclaimer& operator=(const NativeResourceReclaimer&) = delete;

  bool TryEnqueue(Resource& resource, uint64_t bytes, uint32_t heap,
                  uint64_t last_submission, uint64_t completed_submission) {
#if XPORT_TITLE_ID == 0x4D530919
    // Xcompiler (Halo 4, 2026-11-29): the recorder retires its superseded texture images in a
    // burst at each frame's end. A notify per image, under the lock, was a futex syscall each
    // (bionic signals with no waiter too) and woke the worker into this lock, so each unlock was
    // another: 9.4% of XpRecorder in the 20 fps scene (simpleperf 2026-11-29 13:57). The worker
    // is woken only when it sleeps, once a burst, after the lock is released.
    bool wake = false;
    {
      std::lock_guard lock(mutex_);
      if (stopping_ || last_submission > completed_submission || heap >= heap_bytes_.size() ||
          count_ >= count_limit_ || bytes > byte_limit_ || bytes_ > byte_limit_ - bytes)
        return false;
      queue_.push_back({std::move(resource), bytes, heap});
      bytes_ += bytes;
      heap_bytes_[heap] += bytes;
      ++count_;
      wake = worker_idle_;
      worker_idle_ = false;
    }
    if (wake) condition_.notify_all();
    return true;
#else
    std::lock_guard lock(mutex_);
    if (stopping_ || last_submission > completed_submission || heap >= heap_bytes_.size() ||
        count_ >= count_limit_ || bytes > byte_limit_ || bytes_ > byte_limit_ - bytes)
      return false;
    queue_.push_back({std::move(resource), bytes, heap});
    bytes_ += bytes;
    heap_bytes_[heap] += bytes;
    ++count_;
    condition_.notify_all();
    return true;
#endif
  }
  // Exceptional allocation recovery may wait for already-detached memory.
  void Drain() {
    std::unique_lock lock(mutex_);
    condition_.wait(lock, [this] { return count_ == 0; });
  }
  struct Usage {
    uint64_t bytes = 0;
    size_t count = 0;
    std::array<uint64_t, 32> heaps{};
  };
  Usage usage() const {
    std::lock_guard lock(mutex_);
    return {bytes_, count_, heap_bytes_};
  }

 private:
  struct Entry { Resource resource; uint64_t bytes; uint32_t heap; };
  void Run() {
#if XPORT_TITLE_ID == 0x4D530919
    // Up to 16 entries a lock (each taken one at a time met the recorder's burst in the lock).
    std::vector<Entry> batch;
    batch.reserve(16);
    for (;;) {
      std::unique_lock lock(mutex_);
      while (!stopping_ && queue_.empty()) {
        worker_idle_ = true;
        condition_.wait(lock);
      }
      worker_idle_ = false;
      if (queue_.empty()) return;
      while (!queue_.empty() && batch.size() < 16) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
      lock.unlock();
      for (Entry& entry : batch) destroy_(entry.resource);
      lock.lock();
      for (const Entry& entry : batch) {
        bytes_ -= entry.bytes;
        heap_bytes_[entry.heap] -= entry.bytes;
        --count_;
      }
      batch.clear();
      if (!count_) condition_.notify_all();
    }
#else
    for (;;) {
      std::unique_lock lock(mutex_);
      condition_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) return;
      Entry entry = std::move(queue_.front());
      queue_.pop_front();
      lock.unlock();
      destroy_(entry.resource);
      lock.lock();
      bytes_ -= entry.bytes;
      heap_bytes_[entry.heap] -= entry.bytes;
      --count_;
      if (!count_) condition_.notify_all();
    }
#endif
  }
  const uint64_t byte_limit_;
  const size_t count_limit_;
  Destroy destroy_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::deque<Entry> queue_;
  uint64_t bytes_ = 0;
  size_t count_ = 0;
  std::array<uint64_t, 32> heap_bytes_{};
  bool stopping_ = false;
  bool worker_idle_ = false;  // Halo 4: the worker waits on condition_ (under mutex_)
  std::thread worker_;
};
}  // namespace rex::graphics::xnative
