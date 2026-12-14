/**
 * @file        gpu/xenos/early_submission.h
 * @brief       When a submission being recorded ends early so the host GPU keeps working.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

namespace rex::gpu::early_submission {

/** Draws between checks of the queued submissions, which polls fences. */
inline constexpr u32 kDrawsPerCheck = 16;
/** Earlier submissions that may still be queued, so the GPU has work while one is recorded. */
inline constexpr u64 kMaxQueuedSubmissions = 1;

/** Whether the submission's draw count is one at which the queued submissions are checked. */
constexpr bool IsCheckDue(u32 draw_count, u32 min_draws) {
  return min_draws != 0 && draw_count >= min_draws && draw_count % kDrawsPerCheck == 0;
}

/**
 * Whether the GPU is about to run out of queued work: at most kMaxQueuedSubmissions submissions
 * before the current one are not completed.
 */
constexpr bool IsGpuAboutToIdle(u64 completed_submission, u64 current_submission) {
  return completed_submission + kMaxQueuedSubmissions + 1 >= current_submission;
}

}  // namespace rex::gpu::early_submission
