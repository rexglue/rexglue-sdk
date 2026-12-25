/**
 * @file        gpu/xenos/async_pipeline_creation.h
 * @brief       Ownership of a pipeline queued for asynchronous creation.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Who creates a pipeline queued for a creation thread. A draw that cannot be skipped claims a
 * queued pipeline and creates it itself; a creation thread that pops a claimed pipeline drops
 * it. Exactly one side creates it.
 */
class AsyncPipelineCreation {
 public:
  enum class State : u8 {
    /** Created, failed, or never queued. */
    kDone,
    kQueued,
    kWorker,
    kDrawThread,
  };

  AsyncPipelineCreation() = default;
  AsyncPipelineCreation(const AsyncPipelineCreation& other) : state_(other.GetState()) {}
  AsyncPipelineCreation& operator=(const AsyncPipelineCreation& other) {
    state_.store(other.GetState(), std::memory_order_release);
    return *this;
  }

  State GetState() const { return state_.load(std::memory_order_acquire); }
  bool IsPending() const { return GetState() != State::kDone; }

  /** Before the pipeline is pushed to the creation queue. */
  void MarkQueued() { state_.store(State::kQueued, std::memory_order_release); }
  /** A creation thread popped the pipeline. False when a draw already claimed it. */
  bool TakeForWorker() { return Take(State::kWorker); }
  /** A draw needs the pipeline now. False when a creation thread has it or it is done. */
  bool ClaimForDrawThread() { return Take(State::kDrawThread); }
  /** After the result (pipeline or failure) is stored. Hold the lock waiters use. */
  void MarkDone() { state_.store(State::kDone, std::memory_order_release); }

 private:
  bool Take(State owner) {
    State expected = State::kQueued;
    return state_.compare_exchange_strong(expected, owner, std::memory_order_acq_rel);
  }

  std::atomic<State> state_{State::kDone};
};

/** Marks creation done under the lock and wakes the threads waiting on the condition. */
inline void FinishAsyncPipelineCreation(AsyncPipelineCreation& creation, std::mutex& lock,
                                        std::condition_variable& done) {
  {
    std::lock_guard<std::mutex> guard(lock);
    creation.MarkDone();
  }
  done.notify_all();
}

/**
 * Makes a pending pipeline ready for a draw that cannot be skipped: creates it on this thread if
 * still queued, otherwise waits for the creation thread that has it.
 *
 * @param create Stores the pipeline or its failure; called at most once.
 * @return Whether the pipeline was pending.
 */
template <typename Create>
bool AwaitAsyncPipelineForDraw(AsyncPipelineCreation& creation, std::mutex& lock,
                               std::condition_variable& done, Create&& create) {
  if (!creation.IsPending()) {
    return false;
  }
  if (creation.ClaimForDrawThread()) {
    create();
    FinishAsyncPipelineCreation(creation, lock, done);
    return true;
  }
  std::unique_lock<std::mutex> guard(lock);
  done.wait(guard, [&creation]() { return !creation.IsPending(); });
  return true;
}

}  // namespace rex::gpu
