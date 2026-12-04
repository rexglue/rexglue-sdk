/**
 * @file        tests/unit/kernel/mutant_benchmark_test.cpp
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

/** An export that does nothing, for the baseline of the call path. */
REX_FUNC(NoOp) {}

constexpr u32 kProofCalls = 2000;

}  // namespace

REX_TEST_CASE("Acquiring and releasing a guest mutant", "[kernel][mutants][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateMutant", {handle_ptr, 0, 0}) == 0);
    const u32 mutant = c.Load32(handle_ptr);
    const u32 poll = c.AllocQuad(0);
    const auto wait = Caller::Resolve("NtWaitForSingleObjectEx");
    const auto release = Caller::Resolve("NtReleaseMutant");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 2 empty calls through the same path") {
      nothing(c, {mutant, 1, 0, poll});
      return nothing(c, {mutant, 0});
    };
    BENCHMARK("NtWaitForSingleObjectEx then NtReleaseMutant, 1 thread") {
      wait(c, {mutant, 1, 0, poll});
      return release(c, {mutant, 0});
    };
    u32 released = 0;
    for (u32 n = 0; n < kProofCalls; ++n) {
      wait(c, {mutant, 1, 0, poll});
      released += release(c, {mutant, 0}) == 0 ? 1u : 0u;
    }
    WARN("releases that returned success: " << released << " of " << kProofCalls);
    CHECK(released == kProofCalls);
    CHECK(c.Kernel("NtClose", {mutant}) == 0);
  });
}
