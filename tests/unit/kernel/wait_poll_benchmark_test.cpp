/**
 * @file        tests/unit/kernel/wait_poll_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/kernel/types/status.h>
#include <rex/ppc/recompiled_code.h>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;

/** An export that does nothing, for the baseline of the call path. */
REX_FUNC(NoOp) {}

constexpr u32 kProofCalls = 2000;

/** Runs a call outside the timed loop and returns how many of the calls returned expected. */
template <typename Call>
u32 CountResults(Call&& call, u32 expected) {
  u32 matched = 0;
  for (u32 n = 0; n < kProofCalls; ++n) {
    matched += call() == expected ? 1u : 0u;
  }
  return matched;
}

}  // namespace

REX_TEST_CASE("A zero timeout poll of an unsignaled event", "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 poll = c.AllocQuad(0);
    const auto wait = Caller::Resolve("KeWaitForSingleObject");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {event, 0, 0, 0, poll});
    };
    BENCHMARK("zero timeout poll, 1 thread") {
      return wait(c, {event, 0, 0, 0, poll});
    };
    const u32 timed_out = CountResults([&] { return wait(c, {event, 0, 0, 0, poll}); }, kTimeout);
    WARN("zero timeout polls that returned timeout: " << timed_out << " of " << kProofCalls);
    CHECK(timed_out == kProofCalls);
  });
}

REX_TEST_CASE("A wait on a signaled manual reset event", "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 1});
    const u32 poll = c.AllocQuad(0);
    const auto wait = Caller::Resolve("KeWaitForSingleObject");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {event, 0, 0, 0, poll});
    };
    BENCHMARK("wait on a signaled manual reset event, 1 thread") {
      return wait(c, {event, 0, 0, 0, poll});
    };
    const u32 succeeded = CountResults([&] { return wait(c, {event, 0, 0, 0, poll}); }, 0);
    WARN("signaled waits that returned success: " << succeeded << " of " << kProofCalls);
    CHECK(succeeded == kProofCalls);
  });
}

REX_TEST_CASE("A wait for all of signaled manual reset events", "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    constexpr u32 kMaxObjects = 64;
    const u32 handles = c.Alloc(4 * kMaxObjects);
    const u32 handle_ptr = c.Alloc(4);
    for (u32 n = 0; n < kMaxObjects; ++n) {
      REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0);
      c.Store32(handles + 4 * n, c.Load32(handle_ptr));
    }
    const u32 poll = c.AllocQuad(0);
    const auto wait = Caller::Resolve("NtWaitForMultipleObjectsEx");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {2, handles, 0, 1, 0, poll});
    };
    BENCHMARK("wait for all of 2 signaled manual reset events, 1 thread") {
      return wait(c, {2, handles, 0, 1, 0, poll});
    };
    BENCHMARK("wait for all of 8 signaled manual reset events, 1 thread") {
      return wait(c, {8, handles, 0, 1, 0, poll});
    };
    BENCHMARK("wait for all of 64 signaled manual reset events, 1 thread") {
      return wait(c, {kMaxObjects, handles, 0, 1, 0, poll});
    };
    const u32 succeeded =
        CountResults([&] { return wait(c, {kMaxObjects, handles, 0, 1, 0, poll}); }, 0);
    WARN("waits for all that returned success: " << succeeded << " of " << kProofCalls);
    CHECK(succeeded == kProofCalls);
    for (u32 n = 0; n < kMaxObjects; ++n) {
      c.Kernel("NtClose", {c.Load32(handles + 4 * n)});
    }
  });
}
