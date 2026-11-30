/**
 * @file        tests/unit/kernel/timer_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/ppc/recompiled_code.h>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kNotificationTimer = 0;
/** An hour from now, in 100 ns units, so the timer never fires during the run. */
constexpr i64 kAnHourAway = -36'000'000'000;

/** An export that does nothing, for the baseline of the call path. */
REX_FUNC(NoOp) {}

}  // namespace

REX_TEST_CASE("Cancelling a guest timer", "[kernel][timers][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateTimer", {handle_ptr, 0, kNotificationTimer}) == 0);
    const u32 timer = c.Load32(handle_ptr);
    const u32 state = c.Alloc(4);
    const u32 due = c.AllocQuad(kAnHourAway);
    const auto set = Caller::Resolve("NtSetTimerEx");
    const auto cancel = Caller::Resolve("NtCancelTimer");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {timer, state});
    };
    BENCHMARK("NtCancelTimer of an idle timer, no current state") {
      return cancel(c, {timer, 0});
    };
    BENCHMARK("NtCancelTimer of an idle timer, with the current state") {
      return cancel(c, {timer, state});
    };
    BENCHMARK("NtSetTimerEx then NtCancelTimer with the current state") {
      set(c, {timer, due, 0, 1, 0, 0, 0, 0});
      return cancel(c, {timer, state});
    };
    CHECK(set(c, {timer, due, 0, 1, 0, 0, 0, 0}) == 0);
    CHECK(cancel(c, {timer, state}) == 0);
    CHECK(c.Kernel("NtClose", {timer}) == 0);
  });
}
