/**
 * @file        tests/unit/kernel/zero_delay_priority_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/kernel/object/kernel_thread.h>
#include <rex/ppc/recompiled_code.h>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kUserMode = 1;
/** The guest priority increment -1, one step below normal. */
constexpr u32 kBelowNormal = 0xFFFFFFFF;

/** An export that does nothing, for the baseline of the call path. */
REX_FUNC(NoOp) {}

}  // namespace

REX_TEST_CASE("A zero delay at the normal and below normal guest priorities",
              "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 zero = c.AllocQuad(0);
    const u32 thread = rex::kernel::KernelThread::GetCallingThread()->GetGuestObject();
    const auto delay = Caller::Resolve("KeDelayExecutionThread");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {kUserMode, 0, zero});
    };
    BENCHMARK("KeDelayExecutionThread of 0 at the normal priority") {
      return delay(c, {kUserMode, 0, zero});
    };
    c.Kernel("KeSetBasePriorityThread", {thread, kBelowNormal});
    BENCHMARK("KeDelayExecutionThread of 0 below the normal priority") {
      return delay(c, {kUserMode, 0, zero});
    };
    c.Kernel("KeSetBasePriorityThread", {thread, 0});
    CHECK(delay(c, {kUserMode, 0, zero}) == 0);
  });
}
