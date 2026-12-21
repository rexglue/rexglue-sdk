/**
 * @file        tests/unit/gpu/ui_tick_pacing_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>

#include "gpu/xenos/host/ui_tick_pacing.h"

using namespace std::chrono_literals;
using rex::gpu::UITickPacer;
using Duration = UITickPacer::Duration;

namespace {

struct Totals {
  int waits = 0;
  int sleeps = 0;
};

/** Runs the tick loop on a simulated clock. wait(now) returns how long one blank wait takes. */
template <typename Wait>
Totals RunLoop(UITickPacer& pacer, Duration length, const Wait& wait,
               Duration start = Duration::zero()) {
  Totals totals;
  for (Duration now = start; now < start + length;) {
    const Duration waited = wait(now);
    ++totals.waits;
    const Duration sleep = pacer.OnWait(waited);
    if (sleep > Duration::zero()) {
      ++totals.sleeps;
    }
    now += waited + sleep;
  }
  return totals;
}

/** The wait on a monitor that runs: until the next multiple of the period, plus a late wake. */
Duration UntilBlank(Duration now, Duration period) {
  return period - now % period;
}

}  // namespace

REX_TEST_CASE("Blank waits that return at once are paced and do not spin", "[gpu][ui_tick]") {
  UITickPacer pacer;
  // The time measured while the monitors slept. Unpaced, a second of these is 3.3 million waits.
  const Totals totals = RunLoop(pacer, 1s, [](Duration) -> Duration { return 300ns; });
  CHECK(totals.waits == 254);
  CHECK(totals.sleeps == 250);
}

REX_TEST_CASE("Waits on a monitor that runs are never paced", "[gpu][ui_tick]") {
  for (const Duration period : {16'666'667ns, 6'944'444ns, 4'166'667ns, 1'666'667ns}) {
    UITickPacer pacer;
    const Totals totals =
        RunLoop(pacer, 10s, [&](Duration now) { return UntilBlank(now, period); });
    CHECK(totals.sleeps == 0);
    CHECK(totals.waits == (10s + period - 1ns) / period);
  }
}

REX_TEST_CASE("Short waits after a late wake are not paced", "[gpu][ui_tick]") {
  UITickPacer pacer;
  for (int i = 0; i < 100; ++i) {
    for (int k = 0; k < 4; ++k) {
      CHECK(pacer.OnWait(20us) == Duration::zero());
    }
    CHECK(pacer.OnWait(16ms) == Duration::zero());
  }
}

REX_TEST_CASE("The fifth short wait in a row and each one after it sleep", "[gpu][ui_tick]") {
  UITickPacer pacer;
  for (int k = 0; k < 4; ++k) {
    CHECK(pacer.OnWait(999us) == Duration::zero());
  }
  CHECK(pacer.OnWait(999us) == 4ms);
  CHECK(pacer.OnWait(0ns) == 4ms);
  // One real wait, exactly at the limit, ends it and gives the whole allowance back.
  CHECK(pacer.OnWait(1ms) == Duration::zero());
  for (int k = 0; k < 4; ++k) {
    CHECK(pacer.OnWait(0ns) == Duration::zero());
  }
  CHECK(pacer.OnWait(0ns) == 4ms);
}

REX_TEST_CASE("A monitor that wakes gets its own rate back", "[gpu][ui_tick]") {
  constexpr Duration kPeriod = 6'944'444ns;
  UITickPacer pacer;
  CHECK(RunLoop(pacer, 1s, [](Duration) -> Duration { return 300ns; }).sleeps > 0);
  // It takes a sleep or two to see a wait of more than 1 ms, then every blank is waited for.
  RunLoop(pacer, 100ms, [&](Duration now) { return UntilBlank(now, kPeriod); }, 1s);
  const Totals totals =
      RunLoop(pacer, 10s, [&](Duration now) { return UntilBlank(now, kPeriod); }, 1100ms);
  CHECK(totals.sleeps == 0);
  CHECK(totals.waits >= 1440);
}
