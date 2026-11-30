/**
 * @file        tests/unit/kernel/event_benchmark_test.cpp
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

constexpr u32 kNotificationEvent = 0;
constexpr u32 kSynchronizationEvent = 1;
constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;

/** An export that does nothing, for the baseline of the call path. */
REX_FUNC(NoOp) {}

}  // namespace

REX_TEST_CASE("Setting, resetting and pulsing a guest event", "[kernel][events][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 notification = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {notification, kNotificationEvent, 0});
    const u32 synchronization = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {synchronization, kSynchronizationEvent, 0});
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, kNotificationEvent, 0}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    const u32 previous = c.Alloc(4);
    const u32 poll = c.AllocQuad(0);
    const auto set = Caller::Resolve("KeSetEvent");
    const auto reset = Caller::Resolve("KeResetEvent");
    const auto pulse = Caller::Resolve("KePulseEvent");
    const auto nt_set = Caller::Resolve("NtSetEvent");
    const auto nt_clear = Caller::Resolve("NtClearEvent");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {notification, 0, 0});
    };
    BENCHMARK("KeSetEvent of a signaled notification event") {
      return set(c, {notification, 0, 0});
    };
    BENCHMARK("KeResetEvent of a clear notification event") {
      return reset(c, {notification});
    };
    BENCHMARK("KeSetEvent then KeResetEvent of a notification event") {
      set(c, {notification, 0, 0});
      return reset(c, {notification});
    };
    BENCHMARK("KeSetEvent then KeResetEvent of a synchronization event") {
      set(c, {synchronization, 0, 0});
      return reset(c, {synchronization});
    };
    BENCHMARK("KePulseEvent of a synchronization event") {
      return pulse(c, {synchronization, 0, 0});
    };
    BENCHMARK("NtSetEvent with the previous state, then NtClearEvent, by handle") {
      nt_set(c, {handle, previous});
      return nt_clear(c, {handle});
    };
    set(c, {notification, 0, 0});
    CHECK(c.Kernel("KeWaitForSingleObject", {notification, 0, 0, 0, poll}) == 0);
    reset(c, {notification});
    CHECK(c.Kernel("KeWaitForSingleObject", {notification, 0, 0, 0, poll}) == kTimeout);
    CHECK(c.Kernel("KeWaitForSingleObject", {synchronization, 0, 0, 0, poll}) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}
