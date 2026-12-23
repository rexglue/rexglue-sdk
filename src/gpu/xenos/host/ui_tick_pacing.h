/**
 * @file        gpu/xenos/host/ui_tick_pacing.h
 * @brief       Keeps the UI tick thread from spinning when a vertical blank wait does not wait
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Returns the sleep of the UI tick thread after each vertical blank wait. Only a run of short waits
 * gets one, as when the monitor sleeps.
 */
class UITickPacer {
 public:
  using Duration = std::chrono::steady_clock::duration;

  /** A wait below this did not wait for a blank. */
  static constexpr Duration kShortWait = std::chrono::milliseconds(1);
  /** Short waits in a row that pass without a sleep. */
  static constexpr u32 kShortWaitsAllowed = 4;
  /** The sleep for each further short wait, which is also the longest wait of a UI paint. */
  static constexpr Duration kPacedSleep = std::chrono::milliseconds(4);

  /** @return The sleep before the next wait, zero for none. */
  constexpr Duration OnWait(Duration waited) {
    if (waited >= kShortWait) {
      short_waits_ = 0;
      return Duration::zero();
    }
    if (short_waits_ < kShortWaitsAllowed) {
      ++short_waits_;
      return Duration::zero();
    }
    return kPacedSleep;
  }

 private:
  u32 short_waits_ = 0;
};

}  // namespace rex::gpu
