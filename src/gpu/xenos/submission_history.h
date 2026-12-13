/**
 * @file        gpu/xenos/submission_history.h
 * @brief       What the last submissions to the host GPU held, for the log of a lost device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>
#include <cstddef>
#include <format>
#include <string>
#include <vector>

#include <rex/types.h>

namespace rex::gpu {

/** What one submission held. */
struct SubmissionSummary {
  /** 0 for an unused slot. */
  u64 submission = 0;
  u64 frame = 0;
  u32 draws = 0;
  u32 resolves = 0;
  /** Ucode hashes of the last draw's shaders, 0 without a pixel shader. */
  u64 last_vertex_shader = 0;
  u64 last_pixel_shader = 0;
  u64 last_render_pass_key = 0;
};

/**
 * The summaries of the last kSize submitted submissions and of the one being recorded. Kept by the
 * command processor thread only.
 */
class SubmissionHistory {
 public:
  static constexpr size_t kSize = 16;

  /** Starts recording a submission. */
  void Begin(u64 submission, u64 frame) {
    current_ = SubmissionSummary{};
    current_.submission = submission;
    current_.frame = frame;
    open_ = true;
  }

  /** The submission being recorded. */
  SubmissionSummary& Current() { return current_; }

  /** Stores the recorded submission once it is submitted, dropping the oldest. */
  void End() {
    if (!open_) {
      return;
    }
    submitted_[next_] = current_;
    next_ = (next_ + 1) % kSize;
    open_ = false;
  }

  /** The submitted summaries, oldest first, then the one being recorded if any. */
  std::vector<SubmissionSummary> Recent(bool* last_in_progress = nullptr) const {
    std::vector<SubmissionSummary> recent;
    for (size_t i = 0; i < kSize; ++i) {
      const SubmissionSummary& summary = submitted_[(next_ + i) % kSize];
      if (summary.submission) {
        recent.push_back(summary);
      }
    }
    if (open_) {
      recent.push_back(current_);
    }
    if (last_in_progress) {
      *last_in_progress = open_;
    }
    return recent;
  }

  /** One log line per summary, oldest first, the one being recorded marked. */
  std::vector<std::string> FormatLines() const {
    bool last_in_progress = false;
    std::vector<SubmissionSummary> recent = Recent(&last_in_progress);
    std::vector<std::string> lines;
    for (size_t i = 0; i < recent.size(); ++i) {
      const SubmissionSummary& s = recent[i];
      lines.push_back(std::format(
          "submission {} frame {}{}: draws {} resolves {} VS {:016X} PS {:016X} render pass "
          "{:016X}",
          s.submission, s.frame, last_in_progress && i + 1 == recent.size() ? " (in progress)" : "",
          s.draws, s.resolves, s.last_vertex_shader, s.last_pixel_shader, s.last_render_pass_key));
    }
    return lines;
  }

 private:
  std::array<SubmissionSummary, kSize> submitted_{};
  size_t next_ = 0;
  SubmissionSummary current_{};
  bool open_ = false;
};

}  // namespace rex::gpu
