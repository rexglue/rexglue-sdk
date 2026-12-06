/**
 * @file        tests/unit/gpu/xenos_counters_test.cpp
 * @brief       Registration of the Xenos driver counters.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/platform/perf.h>

#include "gpu/xenos/xenos_counters.h"

using rex::gpu::kXenosCounters;
using rex::gpu::XenosCounter;
using rex::platform::FindCounter;
using rex::platform::RegisterCounter;

REX_TEST_CASE("RegisterXenosCounters registers every Xenos counter", "[gpu][perf]") {
  rex::gpu::RegisterXenosCounters();
  for (const XenosCounter& counter : kXenosCounters) {
    INFO(counter.name);
    const bool registered = FindCounter(counter.name).has_value();
    if (!registered && !RegisterCounter("test_counter_xenos_probe")) {
      SKIP("counter table full");
    }
    CHECK(registered);
  }
}

REX_TEST_CASE("Each Xenos counter keeps or resets its value as its type says", "[gpu][perf]") {
  rex::gpu::RegisterXenosCounters();
  for (const XenosCounter& counter : kXenosCounters) {
    INFO(counter.name);
    const auto id = FindCounter(counter.name);
    if (!id) {
      if (!RegisterCounter("test_counter_xenos_probe")) {
        SKIP("counter table full");
      }
      FAIL("the counter is not registered");
    }
    rex::platform::SetCounter(*id, 7);
  }
  rex::platform::ResetFrameCounters();
  for (const XenosCounter& counter : kXenosCounters) {
    INFO(counter.name);
    const auto id = FindCounter(counter.name);
    const bool gauge = counter.type == rex::platform::CounterType::kGauge;
    CHECK(rex::platform::GetCounter(*id) == (gauge ? 7 : 0));
    CHECK(rex::platform::GetSnapshotCounter(*id) == 7);
    rex::platform::SetCounter(*id, 0);
  }
  rex::platform::ResetFrameCounters();
}

REX_TEST_CASE("The live render target count keeps its value across frames", "[gpu][perf]") {
  rex::gpu::RegisterXenosCounters();
  const auto live = FindCounter("render_targets_live");
  if (!live) {
    if (!RegisterCounter("test_counter_xenos_probe")) {
      SKIP("counter table full");
    }
    FAIL("render_targets_live is not registered");
  }
  rex::platform::SetCounter(*live, 5);
  rex::platform::ResetFrameCounters();
  CHECK(rex::platform::GetCounter(*live) == 5);
  CHECK(rex::platform::GetSnapshotCounter(*live) == 5);
  rex::platform::SetCounter(*live, 0);
}
