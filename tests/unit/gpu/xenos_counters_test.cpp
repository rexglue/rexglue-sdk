/**
 * @file        tests/unit/gpu/xenos_counters_test.cpp
 * @brief       Registration of the Xenos driver counters and the GPU time counters.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <string_view>

#include <rex/platform/perf.h>

#include "gpu/xenos/xenos_counters.h"

using rex::gpu::kXenosCounters;
using rex::gpu::XenosCounter;
using rex::platform::FindCounter;
using rex::platform::RegisterCounter;

REX_TEST_CASE("RegisterXenosCounters registers every Xenos counter", "[gpu]") {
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

REX_TEST_CASE("The Xenos counter table holds both extent estimator counters", "[gpu]") {
  for (std::string_view name : {"extent_estimator_vs_indices", "extent_estimator_vs_executions"}) {
    INFO(name);
    CHECK(std::ranges::any_of(
        kXenosCounters, [name](const XenosCounter& counter) { return counter.name == name; }));
  }
}

REX_TEST_CASE("The Xenos counter table counts whole memory memexport draws", "[gpu]") {
  CHECK(std::ranges::any_of(kXenosCounters, [](const XenosCounter& counter) {
    return std::string_view(counter.name) == "memexport_whole_memory_draws";
  }));
}

REX_TEST_CASE("The Xenos counter table counts memexport readback changed bytes", "[gpu]") {
  CHECK(std::ranges::any_of(kXenosCounters, [](const XenosCounter& counter) {
    return std::string_view(counter.name) == "memexport_readback_changed_bytes";
  }));
}

REX_TEST_CASE("The Xenos counter table counts memexport index snapshots", "[gpu]") {
  CHECK(std::ranges::any_of(kXenosCounters, [](const XenosCounter& counter) {
    return std::string_view(counter.name) == "memexport_index_snapshots";
  }));
}

REX_TEST_CASE("Each Xenos counter keeps or resets its value by its type", "[gpu]") {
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
    if (!id) {
      FAIL("the counter is not registered");
    }
    const bool gauge = counter.type == rex::platform::CounterType::kGauge;
    CHECK(rex::platform::GetCounter(*id) == (gauge ? 7 : 0));
    CHECK(rex::platform::GetSnapshotCounter(*id) == 7);
    rex::platform::SetCounter(*id, 0);
  }
  rex::platform::ResetFrameCounters();
}

REX_TEST_CASE("The live render target count keeps its value across frames", "[gpu]") {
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

REX_TEST_CASE("GPU timing stops when most of the first results are untimed", "[gpu]") {
  using Totals = rex::gpu::GPUTimestampRing::Totals;
  rex::gpu::RegisterXenosCounters();
  rex::gpu::GPUTimeCounters plausible;
  CHECK(plausible.Add(Totals{0.0, 32, 0}));
  // Exactly half untimed is plausible.
  CHECK(plausible.Add(Totals{0.0, 0, 32}));
  // Later results are not checked.
  CHECK(plausible.Add(Totals{0.0, 0, 64}));

  rex::gpu::GPUTimeCounters implausible;
  CHECK(implausible.Add(Totals{0.0, 10, 33}));
  CHECK_FALSE(implausible.Add(Totals{0.0, 21, 0}));
  // It reports once.
  CHECK(implausible.Add(Totals{0.0, 0, 10}));
  rex::platform::ResetFrameCounters();
}

REX_TEST_CASE("GPU busy time below a microsecond carries over", "[gpu]") {
  using Totals = rex::gpu::GPUTimestampRing::Totals;
  rex::gpu::RegisterXenosCounters();
  const auto busy = FindCounter("gpu_busy_us");
  if (!busy) {
    if (!RegisterCounter("test_counter_xenos_probe")) {
      SKIP("counter table full");
    }
    FAIL("gpu_busy_us is not registered");
  }
  rex::platform::ResetFrameCounters();
  rex::gpu::GPUTimeCounters counters;
  counters.Add(Totals{600.0, 1, 0});
  CHECK(rex::platform::GetCounter(*busy) == 0);
  counters.Add(Totals{600.0, 1, 0});
  CHECK(rex::platform::GetCounter(*busy) == 1);
  counters.Add(Totals{2800.0, 1, 0});
  CHECK(rex::platform::GetCounter(*busy) == 4);
  rex::platform::ResetFrameCounters();
}

REX_TEST_CASE("Submissions without a timestamp slot do not stop GPU timing", "[gpu]") {
  using Totals = rex::gpu::GPUTimestampRing::Totals;
  rex::gpu::RegisterXenosCounters();
  const auto untimed = FindCounter("gpu_untimed_submissions");
  if (!untimed) {
    if (!RegisterCounter("test_counter_xenos_probe")) {
      SKIP("counter table full");
    }
    FAIL("gpu_untimed_submissions is not registered");
  }
  rex::platform::ResetFrameCounters();
  rex::gpu::GPUTimeCounters counters;
  // 64 submissions found the ring full. They are counted but not checked.
  CHECK(counters.Add(Totals{0.0, 0, 64, 64}));
  CHECK(rex::platform::GetCounter(*untimed) == 64);
  CHECK(counters.Add(Totals{0.0, 40, 30, 30}));
  // The check sees the results that came back.
  CHECK(counters.Add(Totals{0.0, 0, 24, 0}));
  CHECK(rex::platform::GetCounter(*untimed) == 118);

  rex::gpu::GPUTimeCounters implausible;
  CHECK(implausible.Add(Totals{0.0, 0, 64, 64}));
  CHECK(implausible.Add(Totals{0.0, 10, 33, 0}));
  CHECK_FALSE(implausible.Add(Totals{0.0, 21, 0, 0}));
  rex::platform::ResetFrameCounters();
}
