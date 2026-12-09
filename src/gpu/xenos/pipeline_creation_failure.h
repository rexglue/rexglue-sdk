/**
 * @file        gpu/xenos/pipeline_creation_failure.h
 * @brief       Failed state of a cached pipeline, so draws do not retry its creation.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>

#include <rex/types.h>

namespace rex::gpu {

/** What a draw does with a cached pipeline that has no pipeline object. */
enum class FailedPipelineAction : u8 {
  /** Not failed: still pending, created, or never attempted. */
  kNone,
  /** A stored pipeline that failed: create it once more from the draw's state. */
  kRebuild,
  /** Failed for the rest of the session: drop the draw without creating anything. */
  kFail,
};

/**
 * Whether creation of a cached pipeline failed. Any thread that creates the pipeline marks it,
 * before the pipeline stops being pending; the command processor thread resolves it. A pipeline
 * from the storage gets one rebuild, a pipeline a draw asked for fails once and for all.
 */
class PipelineCreationFailure {
 public:
  PipelineCreationFailure() = default;
  PipelineCreationFailure(const PipelineCreationFailure& other)
      : failed_(other.failed_.load(std::memory_order_acquire)),
        from_storage_(other.from_storage_) {}
  PipelineCreationFailure& operator=(const PipelineCreationFailure& other) {
    failed_.store(other.failed_.load(std::memory_order_acquire), std::memory_order_release);
    from_storage_ = other.from_storage_;
    return *this;
  }

  /** Command processor thread, before the stored pipeline is created or queued. */
  void MarkFromStorage() { from_storage_ = true; }
  /** Any thread, before it clears the pending flag, so a draw seeing it clear sees this. */
  void MarkFailed() { failed_.store(true, std::memory_order_release); }

  bool IsFailed() const { return failed_.load(std::memory_order_acquire); }
  bool IsFromStorage() const { return from_storage_; }

  /**
   * Command processor thread. pending and created are what the draw read of the pipeline, pending
   * first. A rebuild clears the failure and the storage mark, so a second failure is final.
   */
  FailedPipelineAction Resolve(bool pending, bool created) {
    if (pending || created || !failed_.load(std::memory_order_acquire)) {
      return FailedPipelineAction::kNone;
    }
    if (!from_storage_) {
      return FailedPipelineAction::kFail;
    }
    from_storage_ = false;
    failed_.store(false, std::memory_order_relaxed);
    return FailedPipelineAction::kRebuild;
  }

 private:
  std::atomic<bool> failed_{false};
  /** Only the command processor thread reads and writes it. */
  bool from_storage_ = false;
};

}  // namespace rex::gpu
