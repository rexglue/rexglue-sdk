/**
 * @file        gpu/xenos/gpu_completion_queue.h
 * @brief       Work that runs on the command processor thread once a GPU submission completes.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <utility>

#include <rex/types.h>
#include <rex/utility.h>

namespace rex::gpu {

/**
 * Work items keyed by the submission index they wait for, run in the order they were queued.
 *
 * A backend calls Retire whenever its completed submission advances. Work queued for a submission
 * lower than an earlier item's runs after that item, so the run order always follows the queue
 * order. Work may queue more work while it runs; a nested Retire does nothing.
 */
class GpuCompletionQueue {
 public:
  /** completed is false when the submission will never be known to complete, as on device loss. */
  using Work = rex::MoveOnlyFunction<void(bool completed)>;

  bool empty() const { return items_.empty(); }
  size_t size() const { return items_.size(); }
  /** The submission the first item waits for, or 0 when empty. */
  u64 GetOldestSubmission() const { return items_.empty() ? 0 : items_.front().first; }
  /** The submission the last item waits for, or 0 when empty. */
  u64 GetNewestSubmission() const { return items_.empty() ? 0 : items_.back().first; }

  void Enqueue(u64 submission, Work work) {
    if (!items_.empty()) {
      submission = std::max(submission, items_.back().first);
    }
    items_.emplace_back(submission, std::move(work));
  }

  /** Runs every item whose submission is at most completed_submission. */
  size_t Retire(u64 completed_submission) { return RunWhile(true, completed_submission); }

  /** Runs every item with completed false. */
  size_t Cancel() { return RunWhile(false, ~u64(0)); }

  /** Drops every item without running it. */
  void Clear() { items_.clear(); }

 private:
  size_t RunWhile(bool completed, u64 completed_submission) {
    if (running_) {
      return 0;
    }
    running_ = true;
    size_t count = 0;
    while (!items_.empty() && items_.front().first <= completed_submission) {
      Work work = std::move(items_.front().second);
      items_.pop_front();
      ++count;
      if (work) {
        work(completed);
      }
    }
    running_ = false;
    return count;
  }

  std::deque<std::pair<u64, Work>> items_;
  bool running_ = false;
};

/**
 * Awaits queued submissions, oldest first, until ready holds. The open submission is never
 * awaited, since awaiting it would end it.
 *
 * @param open_submission The submission commands are being recorded into, or 0 when none is open.
 * @param await Awaits a submission and retires the queue; called with the oldest queued one.
 * @return Whether ready holds.
 */
template <typename Await, typename Ready>
bool AwaitGpuCompletionsUntil(const GpuCompletionQueue& queue, u64 open_submission, Await&& await,
                              Ready&& ready) {
  while (!ready()) {
    const u64 oldest = queue.GetOldestSubmission();
    if (!oldest || (open_submission && oldest >= open_submission)) {
      return false;
    }
    const size_t size_before = queue.size();
    await(oldest);
    if (queue.size() >= size_before && queue.GetOldestSubmission() == oldest) {
      // The wait failed, as on device loss.
      return false;
    }
  }
  return true;
}

/**
 * Awaits the newest queued submission, then runs what is still queued with completed false, so no
 * work queued now runs after a later guest-visible write.
 *
 * @param await Awaits a submission, ending it first when it is open, and retires the queue.
 */
template <typename Await>
void AwaitAllGpuCompletions(GpuCompletionQueue& queue, Await&& await) {
  if (queue.empty()) {
    return;
  }
  await(queue.GetNewestSubmission());
  queue.Cancel();
}

}  // namespace rex::gpu
