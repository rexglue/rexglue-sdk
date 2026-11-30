/**
 * @file        tests/unit/kernel/memory_query_benchmark_test.cpp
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

constexpr u32 kMemCommit = 0x1000;
constexpr u32 kMemReserve = 0x2000;
constexpr u32 kMemRelease = 0x8000;
constexpr u32 kPageReadWrite = 0x04;
constexpr u32 kReserved = 16u << 20;
constexpr u32 kCommitted = 1u << 20;
constexpr u32 kProofCalls = 2000;

/** An export that does nothing, for the baseline of the call path. */
REX_FUNC(NoOp) {}

}  // namespace

REX_TEST_CASE("Querying guest pages", "[kernel][memory][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    // 16 MiB reserved in 4 KiB pages, the first MiB of them committed.
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, kReserved);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemReserve, kPageReadWrite, 0}) == 0);
    const u32 base = c.Load32(base_ptr);
    c.Store32(size_ptr, kCommitted);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit, kPageReadWrite, 0}) == 0);
    const u32 committed = base + kCommitted / 2 + 0x123;
    const u32 reserved = base + kReserved / 2 + 0x123;
    const u32 info = c.Alloc(28);
    const auto protect = Caller::Resolve("MmQueryAddressProtect");
    const auto query = Caller::Resolve("NtQueryVirtualMemory");
    const auto nothing = Caller::Resolve(&NoOp);
    BENCHMARK("baseline: 1 empty call through the same path") {
      return nothing(c, {committed});
    };
    BENCHMARK("MmQueryAddressProtect of a committed page") {
      return protect(c, {committed});
    };
    BENCHMARK("MmQueryAddressProtect of a reserved page") {
      return protect(c, {reserved});
    };
    BENCHMARK("NtQueryVirtualMemory in the middle of 1 MiB committed") {
      return query(c, {committed, info, 0});
    };
    BENCHMARK("NtQueryVirtualMemory in the middle of 15 MiB reserved") {
      return query(c, {reserved, info, 0});
    };
    u32 readable = 0;
    for (u32 n = 0; n < kProofCalls; ++n) {
      readable += protect(c, {committed}) == kPageReadWrite ? 1u : 0u;
    }
    WARN("committed page queries that returned read/write: " << readable << " of " << kProofCalls);
    CHECK(readable == kProofCalls);
    c.Store32(base_ptr, base);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
  });
}
