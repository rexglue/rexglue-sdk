/**
 * @file        gpu/xenos/pipeline_creation_queue.h
 * @brief       Priority queue of pipeline creation requests that a draw can claim ahead of turn.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <utility>
#include <vector>

namespace rex::gpu {

/**
 * Max-heap of creation requests, like std::priority_queue, that can also give up one request so
 * the thread that needs it now creates it. Not synchronized: the backend guards it with its
 * creation request lock.
 */
template <typename T, typename Compare>
class PipelineCreationQueue {
 public:
  bool empty() const { return heap_.empty(); }
  size_t size() const { return heap_.size(); }

  void push(T request) {
    heap_.push_back(std::move(request));
    std::push_heap(heap_.begin(), heap_.end(), compare_);
  }

  /** The request with the highest priority. The queue must not be empty. */
  const T& top() const { return heap_.front(); }

  void pop() {
    std::pop_heap(heap_.begin(), heap_.end(), compare_);
    heap_.pop_back();
  }

  void clear() { heap_.clear(); }

  /**
   * Removes the first request |match| picks and moves it to |claimed|.
   *
   * @return False if no queued request matches.
   */
  template <typename Match>
  bool Claim(Match&& match, T* claimed) {
    auto it = std::find_if(heap_.begin(), heap_.end(), match);
    if (it == heap_.end()) {
      return false;
    }
    *claimed = std::move(*it);
    heap_.erase(it);
    std::make_heap(heap_.begin(), heap_.end(), compare_);
    return true;
  }

  /**
   * Applies |update| to the first request |match| picks, then restores the priority order.
   *
   * @return False if no queued request matches.
   */
  template <typename Match, typename Update>
  bool UpdateQueued(Match&& match, Update&& update) {
    auto it = std::find_if(heap_.begin(), heap_.end(), match);
    if (it == heap_.end()) {
      return false;
    }
    update(*it);
    std::make_heap(heap_.begin(), heap_.end(), compare_);
    return true;
  }

 private:
  std::vector<T> heap_;
  Compare compare_;
};

enum class PipelineExpedite : u8 {
  /** Removed from the queue: the caller creates it, counted as a busy creation thread. */
  kClaimed,
  /** A creation thread was building it, and it is stored now. */
  kAwaited,
  /** Neither queued nor being created. */
  kNotPending,
};

/**
 * Claims the queued request |match| picks, or else waits until |pending| turns false. Creation
 * threads notify |created_cond| after storing a pipeline and dropping |busy| under |lock|. The
 * wait also ends once no thread is creating, so a request that is lost never hangs the draw.
 *
 * @param lock Holds the lock guarding |queue| and |busy| on entry and on return.
 */
template <typename T, typename Compare, typename Match, typename Pending>
PipelineExpedite ClaimOrAwaitPipelineCreation(PipelineCreationQueue<T, Compare>& queue,
                                              std::unique_lock<std::mutex>& lock,
                                              std::condition_variable& created_cond,
                                              const size_t& busy, Match&& match, Pending&& pending,
                                              T* claimed) {
  if (!pending()) {
    return PipelineExpedite::kNotPending;
  }
  if (queue.Claim(match, claimed)) {
    return PipelineExpedite::kClaimed;
  }
  if (busy == 0) {
    return PipelineExpedite::kNotPending;
  }
  created_cond.wait(lock, [&]() { return !pending() || busy == 0; });
  return pending() ? PipelineExpedite::kNotPending : PipelineExpedite::kAwaited;
}

}  // namespace rex::gpu
