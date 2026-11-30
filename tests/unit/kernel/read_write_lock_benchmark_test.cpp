/**
 * @file        tests/unit/kernel/read_write_lock_benchmark_test.cpp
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

/** The lock_count of a free X_ERWLOCK. */
constexpr u32 kFree = 0xFFFFFFFF;

}  // namespace

REX_TEST_CASE("Acquiring and releasing a guest read/write lock",
              "[kernel][read_write_locks][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const u32 lock = c.Alloc(0x38);
    c.Kernel("ExInitializeReadWriteLock", {lock});
    const auto exclusive = Caller::Resolve("ExAcquireReadWriteLockExclusive");
    const auto shared = Caller::Resolve("ExAcquireReadWriteLockShared");
    const auto release = Caller::Resolve("ExReleaseReadWriteLock");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 2 empty calls through the same path") {
      nothing(c, {lock});
      return nothing(c, {lock});
    };
    BENCHMARK("exclusive acquire and release, 1 thread") {
      exclusive(c, {lock});
      return release(c, {lock});
    };
    BENCHMARK("shared acquire and release, 1 thread") {
      shared(c, {lock});
      return release(c, {lock});
    };
    BENCHMARK("2 shared acquires and 2 releases, 1 thread") {
      shared(c, {lock});
      shared(c, {lock});
      release(c, {lock});
      return release(c, {lock});
    };
    CHECK(c.Load32(lock) == kFree);
  });
}
