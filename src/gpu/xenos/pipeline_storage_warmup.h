/**
 * @file        gpu/xenos/pipeline_storage_warmup.h
 * @brief       Creates the stored pipelines on background threads while the title runs.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>

namespace rex::gpu::pipeline_storage {

/**
 * Whether a draw may be skipped while its pipeline is still being created. Draws wait for it with
 * async compilation off, and while the storage warm-up runs.
 */
constexpr bool MayDrawSkipPendingPipeline(bool async_compilation, bool warm_up_running) {
  return async_compilation && !warm_up_running;
}

/**
 * Creation thread side of a queued pipeline: creates it unless a draw took it first. pending is
 * cleared after create() and waiters are woken.
 *
 * @return True if this call created the pipeline.
 */
template <typename Create>
bool CreateQueuedOnce(std::atomic<bool>& pending, std::atomic<bool>& taken, Create&& create) {
  if (taken.exchange(true, std::memory_order_acq_rel)) {
    return false;
  }
  create();
  pending.store(false, std::memory_order_release);
  pending.notify_all();
  return true;
}

/**
 * Draw side of a pending pipeline: creates it on the calling thread if no creation thread took it
 * yet, else waits until that thread is done. Returns at once when nothing is pending.
 *
 * @return True if this call created the pipeline.
 */
template <typename Create>
bool AwaitQueuedCreation(std::atomic<bool>& pending, std::atomic<bool>& taken, Create&& create) {
  if (!pending.load(std::memory_order_acquire)) {
    return false;
  }
  if (CreateQueuedOnce(pending, taken, std::forward<Create>(create))) {
    return true;
  }
  while (pending.load(std::memory_order_acquire)) {
    pending.wait(true, std::memory_order_acquire);
  }
  return false;
}

/**
 * Threads that create the queued stored pipelines and leave once the queue is empty, so the
 * command processor does not wait for the warm-up. Owned and joined by the command processor
 * thread. Other threads that pop the same queue may hold stored pipelines after the warm-up
 * threads left, so each stored pipeline is counted until the thread that popped it is done.
 */
class StorageWarmUp {
 public:
  StorageWarmUp() = default;
  StorageWarmUp(const StorageWarmUp&) = delete;
  StorageWarmUp& operator=(const StorageWarmUp&) = delete;
  ~StorageWarmUp() { Join(); }

  /**
   * Starts thread_count threads (at least one). Each calls make_create_next() once and then the
   * callable it returns until that returns false or a stop is requested. The callable creates one
   * queued pipeline, or returns false when none is left. Without any thread, the caller runs the
   * warm-up itself.
   */
  template <typename MakeCreateNext>
  void Start(size_t thread_count, const char* thread_name, MakeCreateNext make_create_next) {
    Join();
    stop_.store(false, std::memory_order_relaxed);
    thread_count = std::max<size_t>(thread_count, 1);
    // Raised first so the warm-up reads as running before any thread can leave.
    running_.store(thread_count, std::memory_order_release);
    threads_.reserve(thread_count);
    for (size_t i = 0; i < thread_count; ++i) {
      std::unique_ptr<platform::Thread> thread =
          platform::Thread::Create({}, [this, make_create_next]() { Work(make_create_next); });
      if (!thread) {
        running_.fetch_sub(1, std::memory_order_acq_rel);
        continue;
      }
      thread->SetName(thread_name);
      threads_.push_back(std::move(thread));
    }
    if (threads_.empty()) {
      running_.fetch_add(1, std::memory_order_acq_rel);
      Work(make_create_next);
    }
  }

  /** Counts a stored pipeline about to be queued. Call before queueing it. */
  void AddPending() { pending_.fetch_add(1, std::memory_order_acq_rel); }

  /**
   * Called once by the thread that popped a counted pipeline, after creating it or finding it taken
   * by a draw.
   */
  void FinishPending() {
    [[maybe_unused]] size_t previous = pending_.fetch_sub(1, std::memory_order_acq_rel);
    REX_ASSERT(previous != 0);
  }

  /** Stored pipelines queued and not yet done. */
  size_t GetPendingCount() const { return pending_.load(std::memory_order_acquire); }

  /**
   * True until every thread has left and every counted pipeline is done. Readable from any thread.
   */
  bool IsRunning() const {
    return running_.load(std::memory_order_acquire) != 0 ||
           pending_.load(std::memory_order_acquire) != 0;
  }

  /** Makes the threads leave after the pipeline each is creating. */
  void RequestStop() { stop_.store(true, std::memory_order_release); }

  /** Waits for every thread to leave, then forgets them. */
  void Join() {
    for (const std::unique_ptr<platform::Thread>& thread : threads_) {
      platform::Wait(thread.get(), false);
    }
    threads_.clear();
  }

  /** Stops the threads and waits for them. */
  void Stop() {
    RequestStop();
    Join();
  }

  /**
   * Forgets the threads once all have left and every counted pipeline is done, without waiting.
   *
   * @return True when the warm-up is over.
   */
  bool JoinIfFinished() {
    if (IsRunning()) {
      return false;
    }
    Join();
    return true;
  }

  size_t GetThreadCount() const { return threads_.size(); }

 private:
  template <typename MakeCreateNext>
  void Work(const MakeCreateNext& make_create_next) {
    auto create_next = make_create_next();
    while (!stop_.load(std::memory_order_acquire) && create_next()) {}
    running_.fetch_sub(1, std::memory_order_acq_rel);
  }

  std::atomic<size_t> running_{0};
  std::atomic<size_t> pending_{0};
  std::atomic<bool> stop_{false};
  std::vector<std::unique_ptr<platform::Thread>> threads_;
};

}  // namespace rex::gpu::pipeline_storage
