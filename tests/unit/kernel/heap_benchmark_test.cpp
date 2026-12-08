/**
 * @file        tests/unit/kernel/heap_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <atomic>
#include <utility>

#include <rex/kernel/heap.h>
#include <rex/utility.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

namespace {

constexpr u32 kPairs = 10000;
constexpr u32 kRangeSize = 64 * 1024;
constexpr u32 kPhysicalPageSize = 64 * 1024;
constexpr u32 kProtectReadWrite =
    rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
constexpr u32 kReserveCommit =
    rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;

std::atomic<u64> g_invalidations{0};

std::pair<u32, u32> CountInvalidation(void*, u32 start, u32 length, bool) {
  g_invalidations.fetch_add(1, std::memory_order_relaxed);
  return {start, length};
}

/** Invalidation callbacks per heap call since the last call, which resets the count. */
double InvalidationsPerCall(u64 calls) {
  const u64 invalidations = g_invalidations.exchange(0, std::memory_order_relaxed);
  return calls ? static_cast<double>(invalidations) / static_cast<double>(calls) : 0.0;
}

}  // namespace

REX_TEST_CASE("heap lock cost", "[kernel][heap][benchmark]") {
  rex::test::KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](rex::test::Caller& c) {
    rex::kernel::GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    rex::kernel::BaseHeap* physical = memory.LookupHeapByType(true, kPhysicalPageSize);
    rex::kernel::BaseHeap* virtual_heap =
        memory.LookupHeapByType(false, rex::kernel::kPageSize4KiB);
    REQUIRE(physical != nullptr);
    REQUIRE(virtual_heap != nullptr);

    BENCHMARK("baseline: 10000 iterations with no heap call") {
      u32 sum = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        sum += i;
        Catch::Benchmark::keep_memory(&sum);
      }
      return sum;
    };

    u32 base = 0;
    REQUIRE(physical->Alloc(kRangeSize, kPhysicalPageSize, kReserveCommit, kProtectReadWrite, true,
                            &base));
    const u32 committed_before = memory.GetPhysicalHeap()->GetCommittedPages();
    BENCHMARK("PhysicalHeap::Decommit of one 64KB range, 10000 calls") {
      u32 done = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        done += physical->Decommit(base, kRangeSize) ? 1 : 0;
      }
      return done;
    };
    CHECK(memory.GetPhysicalHeap()->GetCommittedPages() ==
          committed_before - kRangeSize / memory.GetPhysicalHeap()->GetPageSize());
    REQUIRE(physical->Release(base));

    const u32 physical_committed = memory.GetPhysicalHeap()->GetCommittedPages();
    BENCHMARK("PhysicalHeap Alloc and Release of one 64KB range, 10000 pairs") {
      u32 done = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        u32 address = 0;
        if (physical->Alloc(kRangeSize, kPhysicalPageSize, kReserveCommit, kProtectReadWrite, true,
                            &address) &&
            physical->Release(address)) {
          ++done;
        }
      }
      return done;
    };
    CHECK(memory.GetPhysicalHeap()->GetCommittedPages() == physical_committed);

    BENCHMARK("BaseHeap Alloc and Release of 4KB, 10000 pairs") {
      u32 done = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        u32 address = 0;
        if (virtual_heap->Alloc(0x1000, 0x1000, kReserveCommit, kProtectReadWrite, false,
                                &address) &&
            virtual_heap->Release(address)) {
          ++done;
        }
      }
      return done;
    };

    void* handle = memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, nullptr);
    const rex::ScopeGuard unregister(
        [&memory, handle] { memory.UnregisterPhysicalMemoryInvalidationCallback(handle); });
    u32 watched_base = 0;
    REQUIRE(physical->Alloc(kRangeSize, kPhysicalPageSize, kReserveCommit, kProtectReadWrite, true,
                            &watched_base));
    g_invalidations = 0;

    u64 protect_calls = 0;
    BENCHMARK(
        "PhysicalHeap::Protect of one 64KB range to read write with a callback, 10000 calls") {
      u32 done = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        done += physical->Protect(watched_base, kRangeSize, kProtectReadWrite) ? 1 : 0;
      }
      protect_calls += kPairs;
      return done;
    };
    const double protect_invalidations = InvalidationsPerCall(protect_calls);

    u64 decommit_calls = 0;
    BENCHMARK("PhysicalHeap::Decommit of one 64KB range with a callback, 10000 calls") {
      u32 done = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        done += physical->Decommit(watched_base, kRangeSize) ? 1 : 0;
      }
      decommit_calls += kPairs;
      return done;
    };
    const double decommit_invalidations = InvalidationsPerCall(decommit_calls);
    REQUIRE(physical->Release(watched_base));
    g_invalidations = 0;

    u64 release_calls = 0;
    BENCHMARK("PhysicalHeap Alloc and Release of one 64KB range with a callback, 10000 pairs") {
      u32 done = 0;
      for (u32 i = 0; i < kPairs; ++i) {
        u32 address = 0;
        if (physical->Alloc(kRangeSize, kPhysicalPageSize, kReserveCommit, kProtectReadWrite, true,
                            &address) &&
            physical->Release(address)) {
          ++done;
        }
      }
      release_calls += kPairs;
      return done;
    };
    const double release_invalidations = InvalidationsPerCall(release_calls);
    WARN("invalidation callbacks per call: protect to read write "
         << protect_invalidations << ", decommit " << decommit_invalidations << ", release "
         << release_invalidations);
  });
}
