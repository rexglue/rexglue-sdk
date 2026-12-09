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

#include <rex/kernel/heap.h>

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
  });
}
