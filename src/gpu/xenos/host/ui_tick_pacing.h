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
 * Decides how long the UI tick thread sleeps after a vertical blank wait.
 *
 * IDXGIOutput::WaitForVBlank succeeds at once while the monitor sleeps, so a loop on it alone takes
 * a whole core. A wait can also be short on a monitor that runs, when the thread woke late from the
 * blank before. Those do not come in a row, so only a run of short waits is paced.
 */
class UITickPacer {
 public:
  using Duration = std::chrono::steady_clock::duration;

  /** A shorter wait did not wait for a blank. The fastest monitors have 1.6 ms between two. */
  static constexpr Duration kShortWait = std::chrono::milliseconds(1);
  /** Short waits in a row that pass without a sleep. */
  static constexpr u32 kShortWaitsAllowed = 4;
  /**
   * The sleep for each further short wait. A paint with overlays waits for a tick, so this is also
   * the longest it waits: a remote display without blanks keeps 60 frames a second and more.
   */
  static constexpr Duration kPacedSleep = std::chrono::milliseconds(4);

  /** @return How long to sleep before the next wait, zero to wait again at once. */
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
