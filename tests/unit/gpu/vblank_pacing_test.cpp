/**
 * @file        tests/unit/gpu/vblank_pacing_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <limits>

#include "gpu/xenos/vblank_pacing.h"

using namespace rex::gpu;

namespace {

constexpr rex::u64 kInterval = 100;

}  // namespace

REX_TEST_CASE("Nothing is due before one interval has passed", "[gpu][vblank]") {
  rex::u64 last = 1000;
  rex::u32 marks = 0;
  const rex::u32 delivered = DeliverVblanks(
      1099, last, kInterval, kMaxVblankCatchUp, [&] { ++marks; }, [] { return true; });
  CHECK(delivered == 0);
  CHECK(marks == 0);
  CHECK(last == 1000);
}

REX_TEST_CASE("Each interval that has passed delivers one blank", "[gpu][vblank]") {
  rex::u64 last = 1000;
  rex::u32 marks = 0;
  const rex::u32 delivered = DeliverVblanks(
      1250, last, kInterval, kMaxVblankCatchUp, [&] { ++marks; }, [] { return true; });
  CHECK(delivered == 2);
  CHECK(marks == 2);
  CHECK(last == 1200);
}

REX_TEST_CASE("A pass far behind delivers the limit and restarts the schedule", "[gpu][vblank]") {
  rex::u64 last = 0;
  rex::u32 marks = 0;
  const rex::u32 delivered = DeliverVblanks(
      1'000'000, last, kInterval, kMaxVblankCatchUp, [&] { ++marks; }, [] { return true; });
  CHECK(delivered == kMaxVblankCatchUp);
  CHECK(marks == kMaxVblankCatchUp);
  CHECK(last == 1'000'000);
}

REX_TEST_CASE("A slow blank handler does not extend the pass", "[gpu][vblank]") {
  rex::u64 last = 0;
  rex::u64 clock = 1'000;
  rex::u32 marks = 0;
  DeliverVblanks(
      clock, last, kInterval, kMaxVblankCatchUp,
      [&] {
        ++marks;
        clock += 10 * kInterval;
      },
      [] { return true; });
  CHECK(marks == kMaxVblankCatchUp);
}

REX_TEST_CASE("A pass stops as soon as the worker is told to stop", "[gpu][vblank]") {
  rex::u64 last = 0;
  rex::u32 marks = 0;
  bool running = true;
  DeliverVblanks(
      1'000, last, kInterval, 100,
      [&] {
        if (++marks == 2) {
          running = false;
        }
      },
      [&] { return running; });
  CHECK(marks == 2);
}

REX_TEST_CASE("The vblank interval follows the configured rate or the refresh rate",
              "[gpu][vblank]") {
  constexpr rex::u64 kFrequency = 50'000'000;
  CHECK(GetVblankIntervalTicks(0.0, 60.0, kFrequency) == kFrequency / 60);
  CHECK(GetVblankIntervalTicks(30.0, 60.0, kFrequency) == kFrequency / 30);
  CHECK(GetVblankIntervalTicks(-5.0, 60.0, kFrequency) == kFrequency / 60);
  CHECK(GetVblankIntervalTicks(std::numeric_limits<rex::f64>::quiet_NaN(), 60.0, kFrequency) ==
        kFrequency / 60);
  CHECK(GetVblankIntervalTicks(0.25, 60.0, kFrequency) == kFrequency);
  CHECK(GetVblankIntervalTicks(5000.0, 60.0, kFrequency) == kFrequency / 1000);
  CHECK(GetVblankIntervalTicks(0.0, 0.0, kFrequency) == kFrequency);
}

REX_TEST_CASE("A changed vblank interval restarts the schedule without a burst", "[gpu][vblank]") {
  rex::u64 last = 0;
  rex::u64 scheduled = 0;
  ApplyVblankInterval(1'000, last, scheduled, kInterval);
  CHECK(scheduled == kInterval);
  CHECK(last == 0);

  ApplyVblankInterval(1'050, last, scheduled, kInterval);
  CHECK(last == 0);

  ApplyVblankInterval(1'050, last, scheduled, 10);
  CHECK(scheduled == 10);
  CHECK(last == 1'040);
  rex::u32 marks = 0;
  DeliverVblanks(1'050, last, 10, kMaxVblankCatchUp, [&] { ++marks; }, [] { return true; });
  CHECK(marks == 1);
}

REX_TEST_CASE("A frame has the standard scanline total for its active lines", "[gpu][vblank]") {
  CHECK(GetFrameScanlines(480) == 525);
  CHECK(GetFrameScanlines(576) == 625);
  CHECK(GetFrameScanlines(720) == 750);
  CHECK(GetFrameScanlines(1080) == 1125);
  CHECK(GetFrameScanlines(768) == 800);
  CHECK(GetFrameScanlines(1) == 2);
  CHECK(GetFrameScanlines(0) == 1);
}

REX_TEST_CASE("The V counter starts the blank past the active lines and wraps at the frame end",
              "[gpu][vblank]") {
  constexpr rex::u64 kFrame = 750'000;
  CHECK(GetVCounter(0, kFrame, 720) == 720);
  CHECK(GetVCounter(29'000, kFrame, 720) == 749);
  CHECK(GetVCounter(30'000, kFrame, 720) == 0);
  CHECK(GetVCounter(30'000 + 360'000, kFrame, 720) == 360);
  CHECK(GetVCounter(kFrame - 1, kFrame, 720) == 719);
  // A late read stays on the last active line until the next blank.
  CHECK(GetVCounter(kFrame, kFrame, 720) == 719);
  CHECK(GetVCounter(10 * kFrame, kFrame, 720) == 719);
  // A zero interval does not divide by zero.
  CHECK(GetVCounter(5, 0, 720) == 720);
}

REX_TEST_CASE("The V counter only moves forward within a frame and stays in range",
              "[gpu][vblank]") {
  constexpr rex::u64 kFrame = 50'000'000 / 50;
  rex::u32 previous = GetVCounter(0, kFrame, 576);
  bool wrapped = false;
  for (rex::u64 elapsed = 1; elapsed < kFrame; elapsed += 997) {
    const rex::u32 line = GetVCounter(elapsed, kFrame, 576);
    REQUIRE(line < 625);
    if (line < previous) {
      CHECK_FALSE(wrapped);
      CHECK(previous == 624);
      CHECK(line == 0);
      wrapped = true;
    }
    previous = line;
  }
  CHECK(wrapped);
}
