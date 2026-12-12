/**
 * @file        base/perf/run_limit.h
 * @brief       Seconds and frames limit that ends a measured run
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

namespace rex::platform::detail {

/** Counts frame ends and reports the one where every enabled limit is met. One thread. */
class RunLimit {
 public:
  /**
   * Sets the limits and starts counting again.
   *
   * @param seconds Seconds from the first frame end, 0 for no limit.
   * @param frames Frame ends, the first included, 0 for no limit.
   */
  constexpr void Configure(f64 seconds, u32 frames) {
    seconds_ = seconds > 0 ? seconds : 0;
    frames_ = frames;
    frames_seen_ = 0;
    first_ns_ = 0;
    last_ns_ = 0;
    fired_ = false;
  }

  /** Reports whether any limit is set. */
  constexpr bool IsEnabled() const { return seconds_ > 0 || frames_ > 0; }

  /**
   * Counts a frame end.
   *
   * @param now_ns A monotonic time in nanoseconds.
   * @return True once, at the first frame end where every enabled limit is met.
   */
  constexpr bool OnFrameEnd(u64 now_ns) {
    if (!IsEnabled() || fired_) {
      return false;
    }
    if (frames_seen_ == 0) {
      first_ns_ = now_ns;
    }
    ++frames_seen_;
    last_ns_ = now_ns;
    const bool frames_met = frames_ == 0 || frames_seen_ >= frames_;
    const bool seconds_met = seconds_ == 0 || GetElapsedSeconds() >= seconds_;
    fired_ = frames_met && seconds_met;
    return fired_;
  }

  /** Returns the frame ends counted. */
  constexpr u64 GetFrames() const { return frames_seen_; }

  /** Returns the seconds from the first frame end to the last. */
  constexpr f64 GetElapsedSeconds() const {
    return last_ns_ > first_ns_ ? static_cast<f64>(last_ns_ - first_ns_) / 1e9 : 0.0;
  }

 private:
  f64 seconds_ = 0;
  u32 frames_ = 0;
  u64 frames_seen_ = 0;
  u64 first_ns_ = 0;
  u64 last_ns_ = 0;
  bool fired_ = false;
};

}  // namespace rex::platform::detail
