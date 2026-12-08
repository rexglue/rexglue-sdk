/**
 * @file        gpu/xenos/submission_release_queue.h
 * @brief       Objects added from any thread and released once their submission completes.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Objects that other threads hand over and that the owner thread releases after the GPU is done
 * with them. An object waits for the owner to stamp it with a submission index, then for that
 * submission to complete. Needs no device.
 */
template <typename T>
class SubmissionReleaseQueue {
 public:
  /** Queues an object until the next Stamp. Safe to call from any thread. */
  void Add(T object) {
    std::lock_guard<std::mutex> lock(unstamped_mutex_);
    unstamped_.push_back(std::move(object));
  }

  /**
   * Ties the objects added so far to a submission. Owner thread only.
   *
   * @param submission The submission that may still use them, never lower than an earlier stamp.
   */
  void Stamp(u64 submission) {
    std::lock_guard<std::mutex> lock(unstamped_mutex_);
    for (T& object : unstamped_) {
      stamped_.emplace_back(submission, std::move(object));
    }
    unstamped_.clear();
  }

  /**
   * Moves the releasable objects to the end of out, oldest first. Owner thread only.
   *
   * @param completed The last completed submission.
   * @param all Takes every object, stamped or not, for shutdown once the adding threads stopped.
   */
  void TakeReleasable(u64 completed, bool all, std::vector<T>& out) {
    while (!stamped_.empty() && (all || stamped_.front().first <= completed)) {
      out.push_back(std::move(stamped_.front().second));
      stamped_.pop_front();
    }
    if (all) {
      std::lock_guard<std::mutex> lock(unstamped_mutex_);
      for (T& object : unstamped_) {
        out.push_back(std::move(object));
      }
      unstamped_.clear();
    }
  }

 private:
  std::mutex unstamped_mutex_;
  std::vector<T> unstamped_;
  /** Pairs of submission index and object, in submission order. */
  std::deque<std::pair<u64, T>> stamped_;
};

}  // namespace rex::gpu
