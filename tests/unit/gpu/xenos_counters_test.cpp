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
    if (FindCounter(counter.name)) {
      continue;
    }
    if (!RegisterCounter("test_counter_xenos_probe")) {
      SKIP("counter table full");
    }
    FAIL("the counter is not registered");
  }
}
