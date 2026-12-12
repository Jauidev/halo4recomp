#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rex::graphics::xnative {

// One compiler, with bounded admission including unconsumed results. Callers
// publish results on their owner thread. Stop joins the active driver calls;
// shader modules, layouts, caches and the device must outlive this object.
// `threads` workers take jobs from the one queue (Halo 3 on the Mali: with one, a pipeline that
// took minutes to compile held every other one behind it).
template <typename Key, typename Result, typename Hash>
class NativePipelineCompiler {
 public:
  using Compile = std::function<Result()>;
  // `started` runs on each worker before its first job, with the worker's index (the caller sets
  // the thread's priority and keeps its id).
  // `burst` (Xcompiler, Halo 4, rend73) is called with true and a worker's index when that worker
  // takes a job while at least kBurstQueued more wait (a loading screen, a new area), and with
  // false once the queue is empty again: the caller renames the thread so the runtime's placement
  // moves it to the big cores for the burst (runtime/os/thread_policy.cpp, XpPipeBurst).
  // rend74: also for an urgent job, one a draw waits for (Enqueue demanded, Take, TakeFor): its
  // frame is held, or its draw skipped, until it is done. Such a compile ran alone on a little
  // core: 2.3-3.1 s for the new pipelines of a firefight (2026-12-06 17:03, image frozen 1-7 s).
  // A worker already compiling the job when a draw starts waiting for it is moved then, from the
  // waiting thread. Calls are serialized and always carry the worker's latest state (ApplyBurst).
  static constexpr size_t kBurstQueued = 8;
  explicit NativePipelineCompiler(size_t capacity, std::function<void()> idle = {},
                                  size_t threads = 1, std::function<void(size_t)> started = {},
                                  std::function<void(bool, size_t)> burst = {})
      : capacity_(std::max<size_t>(capacity, 1)), idle_(std::move(idle)), burst_(std::move(burst)),
        workers_(std::max<size_t>(threads, 1)) {
    for (size_t i = 0; i < workers_.size(); ++i) {
      threads_.emplace_back([this, started, i] {
        if (started) {
          started(i);
        }
        Run(i);
      });
    }
  }
  ~NativePipelineCompiler() { Stop(); }
  NativePipelineCompiler(const NativePipelineCompiler&) = delete;
  NativePipelineCompiler& operator=(const NativePipelineCompiler&) = delete;

  bool Enqueue(const Key& key, Compile compile, bool demanded = false) {
    std::lock_guard lock(mutex_);
    if (stopping_) {
      return false;
    }
    if (jobs_.contains(key)) {
      return true;
    }
    if (jobs_.size() >= capacity_) {
      if (!demanded || queue_.empty()) {
        return false;
      }
      // Urgent jobs form the prefix, including recipes promoted by TakeFor.
      // A full queue of exact requests must make progress across frames.
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
      if (jobs_.at(queue_.back())->urgent) return false;
#endif
      jobs_.erase(queue_.back());
      queue_.pop_back();
    }
    auto job = std::make_shared<Job>();
    job->compile = std::move(compile);
    job->urgent = demanded;  // rend74: a draw waits for it
    jobs_.emplace(key, job);
    if (demanded) {
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
      queue_.insert(queue_.begin() + urgent_count_, key);
      ++urgent_count_;
#else
      queue_.push_front(key);
#endif
    } else {
      queue_.push_back(key);
    }
    changed_.notify_all();
    return true;
  }

  // Demand promotes an existing speculative job, preserving exact deduplication.
  // No renderer state or Vulkan lifetime is changed while waiting.
  std::optional<Result> Take(const Key& key, bool wait) {
    std::unique_lock lock(mutex_);
    const auto found = jobs_.find(key);
    if (found == jobs_.end()) {
      return std::nullopt;
    }
    const auto job = found->second;
    if (wait && !job->result) {
      Promote(key, *job, lock);
      changed_.wait(lock, [&] { return job->result.has_value() || stopping_; });
    }
    if (!job->result) {
      return std::nullopt;
    }
    Result result = std::move(*job->result);
    jobs_.erase(key);
    return result;
  }

  // Take(key, true) that gives up after `timeout` (xnative_async_pipelines): the job moves to the
  // front of the queue and, if it is not done by then, stays queued for a later Take/TakeCompleted.
  std::optional<Result> TakeFor(const Key& key, std::chrono::microseconds timeout) {
    std::unique_lock lock(mutex_);
    const auto found = jobs_.find(key);
    if (found == jobs_.end()) {
      return std::nullopt;
    }
    const auto job = found->second;
    if (!job->result) {
      Promote(key, *job, lock);
      if (timeout.count() > 0) {
        changed_.wait_for(lock, timeout, [&] { return job->result.has_value() || stopping_; });
      }
    }
    if (!job->result) {
      return std::nullopt;
    }
    Result result = std::move(*job->result);
    jobs_.erase(key);
    return result;
  }

  std::vector<std::pair<Key, Result>> TakeCompleted() {
    std::lock_guard lock(mutex_);
    std::vector<std::pair<Key, Result>> completed;
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
    // On a miss the recorder may call this repeatedly before a worker finishes.
    if (!std::exchange(results_changed_, false)) return completed;
#endif
    for (auto it = jobs_.begin(); it != jobs_.end();) {
      if (it->second->result) {
        completed.emplace_back(it->first, std::move(*it->second->result));
        it = jobs_.erase(it);
      } else {
        ++it;
      }
    }
    return completed;
  }

  bool Contains(const Key& key) const {
    std::lock_guard lock(mutex_);
    return jobs_.contains(key);
  }
  void WaitUntilIdle() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return active_ == 0 && queue_.empty(); });
  }
  void Stop() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      queue_.clear();
      changed_.notify_all();
    }
    for (std::thread& thread : threads_) {
      if (thread.joinable()) {
        thread.join();
      }
    }
  }

 private:
  static constexpr size_t kNoWorker = size_t(-1);
  struct Job {
    Compile compile;
    std::optional<Result> result;
    bool urgent = false;          // rend74: a draw waits for it (under mutex_)
    size_t worker = kNoWorker;    // rend74: the worker compiling it (under mutex_)
  };
  void Promote(const Key& key, Job& job, std::unique_lock<std::mutex>& lock) {
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
    if (job.urgent) return;
    if (job.worker == kNoWorker) {
      const auto first = queue_.begin() + urgent_count_;
      const auto queued = std::find(first, queue_.end(), key);
      if (queued != queue_.end()) {
        std::rotate(first, queued, queued + 1);
        ++urgent_count_;
      }
    }
#else
    const auto queued = std::find(queue_.begin(), queue_.end(), key);
    if (queued != queue_.end() && queued != queue_.begin()) {
      queue_.erase(queued);
      queue_.push_front(key);
    }
#endif
    MakeUrgent(job, lock);
    changed_.notify_all();
  }
  // rend74: a worker's burst state. `want` is what it should be (under mutex_), `applied` what the
  // last burst_ call set (under burst_mutex_).
  struct WorkerState {
    bool want = false;
    bool applied = false;
  };
  // rend74: brings the worker's placement to its wanted state. Called without mutex_ held, by the
  // worker or by a thread that starts waiting for the worker's job; serialized, and reading `want`
  // inside, so that the last call leaves the latest state whatever order the threads ran in.
  void ApplyBurst(size_t index) {
    if (!burst_) return;
    std::lock_guard apply(burst_mutex_);
    bool want;
    {
      std::lock_guard lock(mutex_);
      want = workers_[index].want;
    }
    if (workers_[index].applied == want) return;
    workers_[index].applied = want;
    burst_(want, index);
  }
  // rend74: `job` is waited for (`lock` holds mutex_): it is urgent from now on, and the worker
  // already compiling it, if any, moves to the big cores (`lock` is released meanwhile).
  void MakeUrgent(Job& job, std::unique_lock<std::mutex>& lock) {
    job.urgent = true;
    if (!burst_ || job.worker == kNoWorker || workers_[job.worker].want) return;
    const size_t index = job.worker;
    workers_[index].want = true;
    lock.unlock();
    ApplyBurst(index);
    lock.lock();
  }
  void Run(size_t index) {
    std::unique_lock lock(mutex_);
    for (;;) {
      // rend73: out of a burst once nothing waits, before sleeping.
      if (workers_[index].want && queue_.empty()) {
        workers_[index].want = false;
        lock.unlock();
        ApplyBurst(index);
        lock.lock();
      }
      changed_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_) {
        return;
      }
      // rend73: many waiting; rend74: or the next one is waited for by a draw.
      if (!workers_[index].want && burst_ &&
          (queue_.size() >= kBurstQueued || jobs_.at(queue_.front())->urgent)) {
        workers_[index].want = true;
        lock.unlock();
        ApplyBurst(index);
        lock.lock();
        if (stopping_ || queue_.empty()) continue;
      }
      const Key key = queue_.front();
      queue_.pop_front();
      const auto job = jobs_.at(key);
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
      if (job->urgent) --urgent_count_;
#endif
      job->worker = index;
      ++active_;
      lock.unlock();
      Result result{};
      try {
        result = job->compile();
      } catch (...) {
        // Allocation/cache I/O failure is an unsuccessful job, never process
        // termination on a background thread. The owner retains exact fallback.
      }
      lock.lock();
      job->result = std::move(result);
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
      results_changed_ = true;
#endif
      job->compile = {};
      job->worker = kNoWorker;
      --active_;
      changed_.notify_all();
      // The idle callback runs once every worker is done and nothing is queued.
      if (!stopping_ && queue_.empty() && active_ == 0 && idle_) {
        ++active_;
        lock.unlock();
        try {
          idle_();
        } catch (...) {
        }
        lock.lock();
        --active_;
        changed_.notify_all();
      }
    }
  }

  const size_t capacity_;
  std::function<void()> idle_;
  std::function<void(bool, size_t)> burst_;  // rend73; rend74: with the worker's index
  std::vector<WorkerState> workers_;         // rend74: one per thread, sized before they start
  std::mutex burst_mutex_;                   // rend74: ApplyBurst; taken before mutex_
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  bool stopping_ = false;
  size_t active_ = 0;
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
  size_t urgent_count_ = 0;
  bool results_changed_ = false;
#endif
  std::deque<Key> queue_;
  std::unordered_map<Key, std::shared_ptr<Job>, Hash> jobs_;
  std::vector<std::thread> threads_;
};

}  // namespace rex::graphics::xnative
