/**
 * @file        tests/unit/base/run_limit_test.cpp
 * @brief       Seconds and frames limit that ends a measured run
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <rex/types.h>

#include "base/perf/run_limit.h"

using rex::u64;
using rex::platform::detail::RunLimit;

namespace {

constexpr u64 kMs = 1'000'000;

}  // namespace

REX_TEST_CASE("A seconds limit fires once at the first frame end past it", "[base][perf]") {
  RunLimit limit;
  limit.Configure(1.0, 0);
  REQUIRE(limit.IsEnabled());
  const u64 start = 5000 * kMs;
  CHECK_FALSE(limit.OnFrameEnd(start));
  CHECK_FALSE(limit.OnFrameEnd(start + 600 * kMs));
  CHECK_FALSE(limit.OnFrameEnd(start + 999 * kMs));
  CHECK(limit.OnFrameEnd(start + 1200 * kMs));
  CHECK(limit.GetFrames() == 4);
  CHECK(limit.GetElapsedSeconds() == Catch::Approx(1.2));
  CHECK_FALSE(limit.OnFrameEnd(start + 1800 * kMs));
  CHECK_FALSE(limit.OnFrameEnd(start + 5000 * kMs));
}

REX_TEST_CASE("A frame limit fires at the Nth frame end", "[base][perf]") {
  RunLimit limit;
  limit.Configure(0.0, 3);
  CHECK_FALSE(limit.OnFrameEnd(0));
  CHECK_FALSE(limit.OnFrameEnd(16 * kMs));
  CHECK(limit.OnFrameEnd(32 * kMs));
  CHECK_FALSE(limit.OnFrameEnd(48 * kMs));

  limit.Configure(0.0, 1);
  CHECK(limit.OnFrameEnd(100 * kMs));
}

REX_TEST_CASE("With both limits the later one decides", "[base][perf]") {
  SECTION("frames after seconds") {
    RunLimit limit;
    limit.Configure(1.0, 5);
    CHECK_FALSE(limit.OnFrameEnd(0));
    CHECK_FALSE(limit.OnFrameEnd(600 * kMs));
    CHECK_FALSE(limit.OnFrameEnd(1200 * kMs));
    CHECK_FALSE(limit.OnFrameEnd(1800 * kMs));
    CHECK(limit.OnFrameEnd(2400 * kMs));
    CHECK(limit.GetFrames() == 5);
  }
  SECTION("seconds after frames") {
    RunLimit limit;
    limit.Configure(1.0, 2);
    CHECK_FALSE(limit.OnFrameEnd(0));
    CHECK_FALSE(limit.OnFrameEnd(500 * kMs));
    CHECK(limit.OnFrameEnd(1000 * kMs));
    CHECK(limit.GetFrames() == 3);
  }
}

REX_TEST_CASE("No limit never fires", "[base][perf]") {
  RunLimit limit;
  CHECK_FALSE(limit.IsEnabled());
  limit.Configure(0.0, 0);
  CHECK_FALSE(limit.IsEnabled());
  for (u64 i = 0; i < 1000; ++i) {
    CHECK_FALSE(limit.OnFrameEnd(i * 1000 * kMs));
  }
  CHECK(limit.GetFrames() == 0);
}
