/**
 * @file        tests/unit/kernel/heap_allocation_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <thread>
#include <utility>

#include <rex/logging/log_category.h>
#include <rex/kernel/heap.h>
#include <rex/memory/virtual_memory.h>
#include <rex/utility.h>

#include "kernel/physical_heap_observer.h"
#include "test_memory.h"

namespace {

using rex::test::GetTestMemory;

rex::kernel::BaseHeap* MutableHeap(const rex::kernel::BaseHeap* heap) {
  return const_cast<rex::kernel::BaseHeap*>(heap);
}

constexpr u32 kViewRangeSize = 0x10000;
constexpr u32 kViewReserveCommit =
    rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;
constexpr u32 kViewReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
constexpr auto kCallTimeout = std::chrono::seconds(10);
constexpr auto kHeldWindow = std::chrono::milliseconds(200);

struct CompetingCall {
  explicit CompetingCall(rex::MoveOnlyFunction<bool()> competing) : call(std::move(competing)) {}

  rex::MoveOnlyFunction<bool()> call;
  std::future<bool> done;
  u32 starts = 0;
  bool finished_in_window = false;

  void Start(std::chrono::milliseconds window) {
    if (starts++ != 0) {
      return;
    }
    done = std::async(std::launch::async, [this] { return call(); });
    finished_in_window = done.wait_for(window) == std::future_status::ready;
  }

  bool Finish() {
    REQUIRE(starts == 1);
    REQUIRE(done.wait_for(kCallTimeout) == std::future_status::ready);
    return done.get();
  }
};

/** A view allocation started from a write listener, at an address known in advance. */
struct HeldAllocation {
  CompetingCall call;
  rex::kernel::BaseHeap* view = nullptr;
  u32 expected = 0;
  bool committed_in_window = false;
};

/** Starts the allocation, waits for its pages, then gives it a window to return. */
std::pair<u32, u32> StartAllocationFromInvalidation(void* context, u32 physical_address_start,
                                                    u32 length, bool) {
  auto& held = *static_cast<HeldAllocation*>(context);
  if (held.call.starts == 0) {
    held.call.Start(std::chrono::milliseconds(0));
    const auto deadline = std::chrono::steady_clock::now() + kCallTimeout;
    while (!held.committed_in_window && std::chrono::steady_clock::now() < deadline) {
      rex::kernel::HeapRegionInfo info{};
      held.committed_in_window = held.view->QueryRegionInfo(held.expected, &info) &&
                                 (info.state & rex::kernel::kMemoryAllocationCommit) != 0;
      if (!held.committed_in_window) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    held.call.finished_in_window =
        held.call.done.wait_for(kHeldWindow) == std::future_status::ready;
  }
  return {physical_address_start, length};
}

CompetingCall* g_observed_call = nullptr;

void StartFromObserver() {
  g_observed_call->Start(kHeldWindow);
}

class ObservedCallScope {
 public:
  explicit ObservedCallScope(CompetingCall& call) {
    g_observed_call = &call;
    rex::kernel::SetPhysicalHeapObserverForTest(&StartFromObserver);
  }
  ~ObservedCallScope() {
    rex::kernel::SetPhysicalHeapObserverForTest(nullptr);
    g_observed_call = nullptr;
  }
  ObservedCallScope(const ObservedCallScope&) = delete;
  ObservedCallScope& operator=(const ObservedCallScope&) = delete;
};

rex::kernel::PhysicalHeap& WriteCombinedView() {
  auto* view = static_cast<rex::kernel::PhysicalHeap*>(GetTestMemory().LookupHeap(0xE0000000));
  REQUIRE(view != nullptr);
  return *view;
}

u32 AllocViewRange(rex::kernel::PhysicalHeap& view) {
  u32 address = 0;
  REQUIRE(view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB, kViewReserveCommit, kViewReadWrite,
                     true, &address));
  return address;
}

struct Invalidations {
  u32 count = 0;
  u32 start = 0;
  u32 length = 0;
};

std::pair<u32, u32> CountInvalidation(void* context, u32 physical_address_start, u32 length, bool) {
  auto& invalidations = *static_cast<Invalidations*>(context);
  ++invalidations.count;
  invalidations.start = physical_address_start;
  invalidations.length = length;
  return {physical_address_start, length};
}

/** A 64 KiB range in the 0xA0000000 view, whose pages are whole host pages on every host. */
class CachedViewRange {
 public:
  CachedViewRange() {
    view_ = static_cast<rex::kernel::PhysicalHeap*>(GetTestMemory().LookupHeap(0xA0000000));
    REQUIRE(view_ != nullptr);
    REQUIRE(view_->Alloc(kViewRangeSize, kViewRangeSize, kViewReserveCommit, kViewReadWrite, true,
                         &address_));
    handle_ = GetTestMemory().RegisterPhysicalMemoryInvalidationCallback(CountInvalidation,
                                                                         &invalidations_);
  }
  ~CachedViewRange() {
    GetTestMemory().UnregisterPhysicalMemoryInvalidationCallback(handle_);
    if (address_) {
      view_->Release(address_);
    }
  }
  CachedViewRange(const CachedViewRange&) = delete;
  CachedViewRange& operator=(const CachedViewRange&) = delete;

  rex::kernel::PhysicalHeap& View() { return *view_; }
  u32 Address() const { return address_; }
  u32 Physical() const { return view_->GetPhysicalAddress(address_); }
  const Invalidations& Seen() const { return invalidations_; }

  /** Releases the range with the callback still registered. */
  bool Release() {
    const bool released = view_->Release(address_);
    if (released) {
      address_ = 0;
    }
    return released;
  }

 private:
  rex::kernel::PhysicalHeap* view_ = nullptr;
  u32 address_ = 0;
  void* handle_ = nullptr;
  Invalidations invalidations_;
};

rex::kernel::HeapRegionInfo QueryRegion(rex::kernel::BaseHeap& heap, u32 address) {
  rex::kernel::HeapRegionInfo info{};
  REQUIRE(heap.QueryRegionInfo(address, &info));
  return info;
}

}  // namespace

REX_TEST_CASE("Heap allocation rounds size up to page size", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  // 0x10000000 is served by the v00000000 heap with 4KB pages.
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  SECTION("Size smaller than page size rounds to page size") {
    u32 addr = 0;
    bool result = heap->Alloc(
        100, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);
    REQUIRE(addr != 0);

    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096);

    heap->Release(addr, nullptr);
  }

  SECTION("Size of 4 bytes rounds to 4096") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096);

    heap->Release(addr, nullptr);
  }

  SECTION("Size exactly page size stays unchanged") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096);

    heap->Release(addr, nullptr);
  }

  SECTION("Allocation of several pages") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096 * 4, 4096,
        rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 4096 * 4);

    heap->Release(addr, nullptr);
  }
}

REX_TEST_CASE("Heap allocation rounds alignment up to page size", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  SECTION("Small alignment rounds to page size") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 32, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    CHECK((addr % 4096) == 0);

    heap->Release(addr, nullptr);
  }

  SECTION("Large alignment is respected") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    CHECK((addr % 65536) == 0);

    heap->Release(addr, nullptr);
  }
}

REX_TEST_CASE("Bottom-up allocation starts after reserved first 64KB", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  // The first 64KB (0x10000) is reserved, so allocations start at 0x10000 or later.
  CHECK(addr >= 0x10000);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Top-down allocation returns high addresses", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr_bottom = 0;
  u32 addr_top = 0;

  heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr_bottom);

  heap->Alloc(4096, 4096,
              rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
              rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, true, &addr_top);

  CHECK(addr_top > addr_bottom);
  // The heap ends near 0x40000000.
  CHECK(addr_top > 0x1F000000);

  heap->Release(addr_bottom, nullptr);
  heap->Release(addr_top, nullptr);
}

REX_TEST_CASE("AllocFixed allocates at exact address", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x20000000;

  bool result =
      heap->AllocFixed(target, 4096, 4096,
                       rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(result);

  rex::kernel::HeapRegionInfo info{};
  REQUIRE(heap->QueryRegionInfo(target, &info));
  CHECK(info.base_address == target);
  CHECK(info.state != 0);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("AllocFixed reserve only fails on a reserved region", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x21000000;

  bool first = heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationReserve,
                                rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(first);

  bool second =
      heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationReserve,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  CHECK_FALSE(second);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("AllocFixed commit on reserved region succeeds", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x21100000;

  bool reserve =
      heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationReserve,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(reserve);

  bool commit =
      heap->AllocFixed(target, 4096, 4096, rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  CHECK(commit);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("Protect changes page protection and returns old value", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  SECTION("Change to read-only") {
    u32 old_protect = 0;
    bool protect_result = heap->Protect(addr, 4096, rex::kernel::kMemoryProtectRead, &old_protect);
    REQUIRE(protect_result);

    CHECK(old_protect == (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));

    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.protect == rex::kernel::kMemoryProtectRead);
  }

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("QueryRegionInfo returns correct allocation info", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096 * 4, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  SECTION("Query at allocation base") {
    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));

    CHECK(info.base_address == addr);
    CHECK(info.allocation_size == 4096 * 4);
    CHECK(info.region_size == 4096 * 4);
    CHECK(info.protect == (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));
    CHECK(info.state != 0);
  }

  SECTION("Query in middle of allocation") {
    u32 mid = addr + 4096 * 2;
    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(mid, &info));

    CHECK(info.base_address == mid);
    CHECK(info.allocation_size == 4096 * 4);
    CHECK(info.region_size == 4096 * 2);
  }

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Release frees memory for reallocation", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x22000000));
  REQUIRE(heap != nullptr);

  u32 target = 0x22000000;

  bool alloc1 =
      heap->AllocFixed(target, 4096, 4096,
                       rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(alloc1);

  u32 released_size = 0;
  bool release = heap->Release(target, &released_size);
  REQUIRE(release);
  CHECK(released_size == 4096);

  bool alloc2 =
      heap->AllocFixed(target, 4096, 4096,
                       rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  CHECK(alloc2);

  heap->Release(target, nullptr);
}

REX_TEST_CASE("LookupHeap returns correct heap for address", "[kernel][heap]") {
  auto& memory = GetTestMemory();

  SECTION("Address in v00000000 range") {
    auto* heap = memory.LookupHeap(0x10000000);
    REQUIRE(heap != nullptr);
  }

  SECTION("Address in v40000000 range") {
    auto* heap = memory.LookupHeap(0x50000000);
    REQUIRE(heap != nullptr);
  }

  SECTION("Address in v80000000 range (XEX)") {
    auto* heap = memory.LookupHeap(0x82000000);
    REQUIRE(heap != nullptr);
  }

  SECTION("Address in the 0x7F000000 register range returns null") {
    auto* heap = memory.LookupHeap(0x7F000000);
    CHECK(heap == nullptr);
  }
}

REX_TEST_CASE("64KB page heap rounds to 64KB boundaries", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  SECTION("Small size rounds to 64KB") {
    u32 addr = 0;
    bool result = heap->Alloc(
        4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
    REQUIRE(result);

    rex::kernel::HeapRegionInfo info{};
    REQUIRE(heap->QueryRegionInfo(addr, &info));
    CHECK(info.allocation_size == 65536);

    CHECK((addr % 65536) == 0);

    heap->Release(addr, nullptr);
  }
}

REX_TEST_CASE("Decommit removes commit flag but keeps reservation", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  rex::kernel::HeapRegionInfo info_before{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_before));
  CHECK((info_before.state & rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK((info_before.state & rex::kernel::kMemoryAllocationReserve) != 0);

  bool decommit = heap->Decommit(addr, 4096);
  REQUIRE(decommit);

  rex::kernel::HeapRegionInfo info_after{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_after));
  CHECK((info_after.state & rex::kernel::kMemoryAllocationCommit) == 0);
  CHECK((info_after.state & rex::kernel::kMemoryAllocationReserve) != 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Decommit partial region", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096 * 4, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  bool decommit = heap->Decommit(addr + 4096, 4096 * 2);
  REQUIRE(decommit);

  rex::kernel::HeapRegionInfo info_first{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_first));
  CHECK((info_first.state & rex::kernel::kMemoryAllocationCommit) != 0);

  rex::kernel::HeapRegionInfo info_mid{};
  REQUIRE(heap->QueryRegionInfo(addr + 4096, &info_mid));
  CHECK((info_mid.state & rex::kernel::kMemoryAllocationCommit) == 0);

  rex::kernel::HeapRegionInfo info_last{};
  REQUIRE(heap->QueryRegionInfo(addr + 4096 * 3, &info_last));
  CHECK((info_last.state & rex::kernel::kMemoryAllocationCommit) != 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Decommit and recommit cycle on 64KB heap (real usage pattern)", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  // 0x50000000 is served by the v40000000 heap with 64KB pages.
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      65536, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  // Decommit with type 0x4000 as NtFreeVirtualMemory does.
  bool decommit = heap->Decommit(addr, 65536);
  REQUIRE(decommit);

  rex::kernel::HeapRegionInfo info{};
  REQUIRE(heap->QueryRegionInfo(addr, &info));
  CHECK(info.state == rex::kernel::kMemoryAllocationReserve);

  // Recommit with type 0x60001000 as NtAllocateVirtualMemory does.
  bool recommit =
      heap->AllocFixed(addr, 65536, 65536, rex::kernel::kMemoryAllocationCommit,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
  REQUIRE(recommit);

  rex::kernel::HeapRegionInfo info_after{};
  REQUIRE(heap->QueryRegionInfo(addr, &info_after));
  CHECK((info_after.state & rex::kernel::kMemoryAllocationCommit) != 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Repeated decommit of same page succeeds (idempotent)", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      65536, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  bool decommit1 = heap->Decommit(addr, 65536);
  REQUIRE(decommit1);

  bool decommit2 = heap->Decommit(addr, 65536);
  CHECK(decommit2);

  bool decommit3 = heap->Decommit(addr, 65536);
  CHECK(decommit3);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Decommit on 64KB heap uses 64KB granularity", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x50000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      65536, 65536, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  bool decommit = heap->Decommit(addr, 4096);
  REQUIRE(decommit);

  rex::kernel::HeapRegionInfo info{};
  REQUIRE(heap->QueryRegionInfo(addr, &info));
  CHECK((info.state & rex::kernel::kMemoryAllocationCommit) == 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("TranslatePhysical masks to 29 bits", "[kernel][translation]") {
  auto& memory = GetTestMemory();

  // Physical addresses are masked with 0x1FFFFFFF, which is 29 bits.
  u8* ptr_low = memory.TranslatePhysical(0x00001000);
  u8* ptr_high = memory.TranslatePhysical(0xA0001000);

  CHECK(ptr_low == ptr_high);
}

REX_TEST_CASE("Physical heap vA0000000 (64KB pages, cached)", "[kernel][physical]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0xA0000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  CHECK(addr >= 0xA0000000);
  CHECK(addr < 0xC0000000);

  CHECK((addr % 65536) == 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Physical heap vC0000000 (16MB pages, uncached)", "[kernel][physical]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0xC0000000));
  REQUIRE(heap != nullptr);

  // The first 16MB is preallocated for GPU writeback.

  u32 addr = 0;
  bool result =
      heap->Alloc(16 * 1024 * 1024, 16 * 1024 * 1024,
                  rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                  rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  CHECK(addr >= 0xC0000000);
  CHECK(addr < 0xE0000000);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Physical heap vE0000000 (4KB pages, write-combine)", "[kernel][physical]") {
  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0xE0000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  bool result = heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &addr);
  REQUIRE(result);

  CHECK(addr >= 0xE0000000);
  CHECK(addr < 0xFFD00000);

  CHECK((addr % 4096) == 0);

  heap->Release(addr, nullptr);
}

REX_TEST_CASE("A physical view allocation made from a release callback stays committed",
              "[kernel][physical]") {
  if (rex::memory::GetPageSize() > rex::kernel::kPageSize4KiB) {
    SKIP("Alloc waits for the watch lock that Release holds during the callbacks");
  }
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 released = AllocViewRange(view);
  // Allocation runs top down, so the next one takes the range freed here.
  const u32 expected = AllocViewRange(view);
  REQUIRE(view.Release(expected));

  u32 allocated = 0;
  HeldAllocation held{.call = CompetingCall([&view, &allocated] {
                        return view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB,
                                          kViewReserveCommit, kViewReadWrite, true, &allocated);
                      }),
                      .view = &view,
                      .expected = expected};
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(StartAllocationFromInvalidation, &held);
  view.EnableAccessCallbacks(view.GetPhysicalAddress(released), kViewRangeSize, true, false);
  const bool release_result = view.Release(released);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);

  REQUIRE(release_result);
  REQUIRE(held.committed_in_window);
  // The new pages go to the write listeners, which wait for the watch lock the release holds.
  CHECK_FALSE(held.call.finished_in_window);
  REQUIRE(held.call.Finish());
  CHECK(allocated == expected);
  CHECK(allocated != released);
  const rex::kernel::HeapRegionInfo view_info = QueryRegion(view, allocated);
  CHECK((view_info.state & rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view_info.allocation_base == allocated);
  CHECK(view_info.allocation_size == kViewRangeSize);
  CHECK((QueryRegion(parent, view.GetPhysicalAddress(allocated)).state &
         rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view.Release(allocated));
}

REX_TEST_CASE("A physical view release holds off an allocation until both heaps are released",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 released = AllocViewRange(view);

  u32 allocated = 0;
  CompetingCall competing([&view, &allocated] {
    return view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB, kViewReserveCommit,
                      kViewReadWrite, true, &allocated);
  });
  bool release_result = false;
  {
    ObservedCallScope observed(competing);
    release_result = view.Release(released);
  }

  REQUIRE(release_result);
  REQUIRE(competing.Finish());
  CHECK_FALSE(competing.finished_in_window);
  const rex::kernel::HeapRegionInfo view_info = QueryRegion(view, allocated);
  CHECK((view_info.state & rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view_info.allocation_base == allocated);
  CHECK(view_info.allocation_size == kViewRangeSize);
  CHECK((QueryRegion(parent, view.GetPhysicalAddress(allocated)).state &
         rex::kernel::kMemoryAllocationCommit) != 0);
  CHECK(view.Release(allocated));
}

REX_TEST_CASE("A physical view decommit holds off a commit until both heaps are decommitted",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 address = AllocViewRange(view);

  CompetingCall competing([&view, address] {
    return view.AllocFixed(address, kViewRangeSize, rex::kernel::kPageSize4KiB,
                           rex::kernel::kMemoryAllocationCommit, kViewReadWrite);
  });
  bool decommit_result = false;
  {
    ObservedCallScope observed(competing);
    decommit_result = view.Decommit(address, kViewRangeSize);
  }

  REQUIRE(decommit_result);
  REQUIRE(competing.Finish());
  CHECK_FALSE(competing.finished_in_window);
  CHECK((QueryRegion(view, address).state & rex::kernel::kMemoryAllocationCommit) ==
        (QueryRegion(parent, view.GetPhysicalAddress(address)).state &
         rex::kernel::kMemoryAllocationCommit));
  CHECK(view.Release(address));
}

REX_TEST_CASE("A physical view protect holds off a commit until both heaps are protected",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  rex::kernel::BaseHeap& parent = *memory.GetPhysicalHeap();
  const u32 address = AllocViewRange(view);

  CompetingCall competing([&view, address] {
    return view.AllocFixed(address, kViewRangeSize, rex::kernel::kPageSize4KiB,
                           rex::kernel::kMemoryAllocationCommit, kViewReadWrite);
  });
  bool protect_result = false;
  {
    ObservedCallScope observed(competing);
    protect_result = view.Protect(address, kViewRangeSize, rex::kernel::kMemoryProtectRead);
  }

  REQUIRE(protect_result);
  REQUIRE(competing.Finish());
  CHECK_FALSE(competing.finished_in_window);
  u32 view_protect = 0;
  u32 parent_protect = 0;
  REQUIRE(view.QueryProtect(address, &view_protect));
  REQUIRE(parent.QueryProtect(view.GetPhysicalAddress(address), &parent_protect));
  CHECK(view_protect == parent_protect);
  CHECK(view.Release(address));
}

REX_TEST_CASE("A protect to read only write-combine invalidates a watched physical range",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  const u32 address = AllocViewRange(view);
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  const rex::ScopeGuard cleanup([&] {
    memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
    view.Release(address);
  });

  view.EnableAccessCallbacks(view.GetPhysicalAddress(address), kViewRangeSize, true, false);
  REQUIRE(view.Protect(address, kViewRangeSize,
                       rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWriteCombine));
  CHECK(invalidations.count == 1);
}

REX_TEST_CASE("A protect to write-combine without read does not invalidate a watched range",
              "[kernel][physical]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  const u32 address = AllocViewRange(view);
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  const rex::ScopeGuard cleanup([&] {
    memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
    view.Release(address);
  });

  view.EnableAccessCallbacks(view.GetPhysicalAddress(address), kViewRangeSize, true, false);
  // The host pages get no access, so no CPU write can reach them.
  REQUIRE(view.Protect(address, kViewRangeSize, rex::kernel::kMemoryProtectWriteCombine));
  CHECK(invalidations.count == 0);
}

REX_TEST_CASE("A decommit invalidates an unwatched physical range", "[kernel][physical]") {
  CachedViewRange range;
  REQUIRE(range.View().Decommit(range.Address(), kViewRangeSize));
  CHECK(range.Seen().count == 1);
  CHECK(range.Seen().start == range.Physical());
  CHECK(range.Seen().length == kViewRangeSize);
}

REX_TEST_CASE("A release invalidates an unwatched physical range", "[kernel][physical]") {
  CachedViewRange range;
  const u32 physical = range.Physical();
  REQUIRE(range.Release());
  CHECK(range.Seen().count == 1);
  CHECK(range.Seen().start == physical);
  CHECK(range.Seen().length == kViewRangeSize);
}

REX_TEST_CASE("A physical view commit invalidates its unwatched range", "[kernel]") {
  auto& memory = GetTestMemory();
  auto& view = *static_cast<rex::kernel::PhysicalHeap*>(memory.LookupHeap(0xA0000000));
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  u32 address = 0;
  const bool allocated = view.Alloc(kViewRangeSize, kViewRangeSize, kViewReserveCommit,
                                    kViewReadWrite, true, &address);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
  REQUIRE(allocated);
  const rex::ScopeGuard cleanup([&] { view.Release(address); });

  CHECK(invalidations.count == 1);
  CHECK(invalidations.start == view.GetPhysicalAddress(address));
  CHECK(invalidations.length == kViewRangeSize);
}

REX_TEST_CASE("A physical view range commit invalidates its unwatched range", "[kernel]") {
  auto& memory = GetTestMemory();
  auto& view = *static_cast<rex::kernel::PhysicalHeap*>(memory.LookupHeap(0xA0000000));
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  u32 address = 0;
  const bool allocated = view.AllocRange(0xA0000000, 0xBFFFFFFF, kViewRangeSize, kViewRangeSize,
                                         kViewReserveCommit, kViewReadWrite, true, &address);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
  REQUIRE(allocated);
  const rex::ScopeGuard cleanup([&] { view.Release(address); });

  CHECK(invalidations.count == 1);
  CHECK(invalidations.start == view.GetPhysicalAddress(address));
  CHECK(invalidations.length == kViewRangeSize);
}

REX_TEST_CASE("A physical view reserve leaves its range valid until a commit", "[kernel]") {
  auto& memory = GetTestMemory();
  auto& view = *static_cast<rex::kernel::PhysicalHeap*>(memory.LookupHeap(0xA0000000));
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  u32 address = 0;
  const bool reserved =
      view.Alloc(kViewRangeSize, kViewRangeSize, rex::kernel::kMemoryAllocationReserve,
                 kViewReadWrite, true, &address);
  const rex::ScopeGuard cleanup([&] {
    memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
    if (address) {
      view.Release(address);
    }
  });
  REQUIRE(reserved);
  CHECK(invalidations.count == 0);

  REQUIRE(view.AllocFixed(address, kViewRangeSize, kViewRangeSize,
                          rex::kernel::kMemoryAllocationCommit, kViewReadWrite));
  CHECK(invalidations.count == 1);
  CHECK(invalidations.start == view.GetPhysicalAddress(address));
  CHECK(invalidations.length == kViewRangeSize);
}

REX_TEST_CASE("A physical view commit over committed pages keeps them valid", "[kernel]") {
  CachedViewRange range;
  REQUIRE(range.View().AllocFixed(range.Address(), kViewRangeSize, kViewRangeSize,
                                  rex::kernel::kMemoryAllocationCommit, kViewReadWrite));
  CHECK(range.Seen().count == 0);
}

REX_TEST_CASE("A physical view commit over watched pages keeps their watch", "[kernel]") {
  CachedViewRange range;
  range.View().EnableAccessCallbacks(range.Physical(), kViewRangeSize, true, false);
  REQUIRE(range.View().AllocFixed(range.Address(), kViewRangeSize, kViewRangeSize,
                                  rex::kernel::kMemoryAllocationCommit, kViewReadWrite));
  CHECK(range.Seen().count == 0);

  auto* host = GetTestMemory().TranslateVirtual<u8*>(range.Address());
  size_t length = kViewRangeSize;
  rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
  REQUIRE(rex::memory::QueryProtect(host, length, access));
  CHECK(access == rex::memory::PageAccess::kReadOnly);
  CHECK(GetTestMemory().HandleAccessViolation(host, true) ==
        rex::kernel::AccessViolationResult::kResumed);
  CHECK(range.Seen().count == 1);
  CHECK(range.Seen().start == range.Physical());
}

REX_TEST_CASE("A writable physical view commit arms a range watched while read only", "[kernel]") {
  CachedViewRange range;
  REQUIRE(range.View().Protect(range.Address(), kViewRangeSize, rex::kernel::kMemoryProtectRead));
  range.View().EnableAccessCallbacks(range.Physical(), kViewRangeSize, true, false);
  REQUIRE(range.View().AllocFixed(range.Address(), kViewRangeSize, kViewRangeSize,
                                  rex::kernel::kMemoryAllocationCommit, kViewReadWrite));
  CHECK(range.Seen().count == 0);

  auto* host = GetTestMemory().TranslateVirtual<u8*>(range.Address());
  size_t length = kViewRangeSize;
  rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
  REQUIRE(rex::memory::QueryProtect(host, length, access));
  CHECK(access == rex::memory::PageAccess::kReadOnly);
  CHECK(GetTestMemory().HandleAccessViolation(host, true) ==
        rex::kernel::AccessViolationResult::kResumed);
  CHECK(range.Seen().count == 1);
  CHECK(range.Seen().start == range.Physical());
}

REX_TEST_CASE("A physical view commit over a partly committed range invalidates the new pages",
              "[kernel]") {
  auto& memory = GetTestMemory();
  auto& view = *static_cast<rex::kernel::PhysicalHeap*>(memory.LookupHeap(0xA0000000));
  u32 address = 0;
  REQUIRE(view.Alloc(2 * kViewRangeSize, kViewRangeSize, rex::kernel::kMemoryAllocationReserve,
                     kViewReadWrite, true, &address));
  Invalidations invalidations;
  void* handle = nullptr;
  const rex::ScopeGuard cleanup([&] {
    if (handle) {
      memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
    }
    view.Release(address);
  });
  REQUIRE(view.AllocFixed(address, kViewRangeSize, kViewRangeSize,
                          rex::kernel::kMemoryAllocationCommit, kViewReadWrite));

  handle = memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  REQUIRE(view.AllocFixed(address, 2 * kViewRangeSize, kViewRangeSize,
                          rex::kernel::kMemoryAllocationCommit, kViewReadWrite));
  CHECK(invalidations.count == 1);
  CHECK(invalidations.start == view.GetPhysicalAddress(address) + kViewRangeSize);
  CHECK(invalidations.length == kViewRangeSize);
}

REX_TEST_CASE("A physical view commit in the 0xE0000000 view invalidates its pages", "[kernel]") {
  auto& memory = GetTestMemory();
  rex::kernel::PhysicalHeap& view = WriteCombinedView();
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  u32 address = 0;
  const bool allocated = view.Alloc(kViewRangeSize, rex::kernel::kPageSize4KiB, kViewReserveCommit,
                                    kViewReadWrite, true, &address);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
  REQUIRE(allocated);
  const rex::ScopeGuard cleanup([&] { view.Release(address); });

  // Host pages larger than 4 KiB widen the range.
  const u32 physical = view.GetPhysicalAddress(address);
  CHECK(invalidations.count == 1);
  CHECK(invalidations.start <= physical);
  CHECK(u64{invalidations.start} + invalidations.length >= u64{physical} + kViewRangeSize);
}

namespace {

/** Allocates in the 0xA0000000 view and counts the invalidations the allocation runs. */
Invalidations CountAllocInvalidations(u32* out_address, u32* out_physical) {
  auto& memory = GetTestMemory();
  auto* view = static_cast<rex::kernel::PhysicalHeap*>(memory.LookupHeap(0xA0000000));
  REQUIRE(view != nullptr);
  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  u32 address = 0;
  const bool allocated = view->Alloc(kViewRangeSize, kViewRangeSize, kViewReserveCommit,
                                     kViewReadWrite, true, &address);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
  REQUIRE(allocated);
  *out_address = address;
  *out_physical = view->GetPhysicalAddress(address);
  CHECK(view->Release(address));
  return invalidations;
}

}  // namespace

REX_TEST_CASE("A physical allocation invalidates the pages it commits", "[kernel]") {
  u32 address = 0;
  u32 physical = 0;
  const Invalidations seen = CountAllocInvalidations(&address, &physical);
  CHECK(seen.count == 1);
  CHECK(seen.start == physical);
  CHECK(seen.length == kViewRangeSize);
}

REX_TEST_CASE("A fixed commit over a decommitted page invalidates only that page", "[kernel]") {
  auto& memory = GetTestMemory();
  auto* view = static_cast<rex::kernel::PhysicalHeap*>(memory.LookupHeap(0xA0000000));
  REQUIRE(view != nullptr);
  u32 address = 0;
  REQUIRE(view->Alloc(2 * kViewRangeSize, kViewRangeSize, kViewReserveCommit, kViewReadWrite, true,
                      &address));
  const rex::ScopeGuard cleanup([&] { view->Release(address); });
  REQUIRE(view->Decommit(address + kViewRangeSize, kViewRangeSize));

  Invalidations invalidations;
  void* handle =
      memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &invalidations);
  const bool committed = view->AllocFixed(address, 2 * kViewRangeSize, kViewRangeSize,
                                          rex::kernel::kMemoryAllocationCommit, kViewReadWrite);
  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
  REQUIRE(committed);
  // The first page stayed committed, so its GPU data stays valid.
  CHECK(invalidations.count == 1);
  CHECK(invalidations.start == view->GetPhysicalAddress(address) + kViewRangeSize);
  CHECK(invalidations.length == kViewRangeSize);
}

REX_TEST_CASE("A protect to read write keeps the other watched host pages of its page read only",
              "[kernel][physical]") {
  CachedViewRange range;
  range.View().EnableAccessCallbacks(range.Physical(), kViewRangeSize, true, false);
  // One byte invalidates its host page only, but the protect sets the whole 64 KiB page.
  REQUIRE(range.View().Protect(range.Address(), 1, kViewReadWrite));
  CHECK(range.Seen().count == 1);

  auto* host = GetTestMemory().TranslateVirtual<u8*>(range.Address());
  const u32 host_page_size = static_cast<u32>(rex::memory::GetPageSize());
  const auto host_access = [](u8* page) {
    size_t length = 1;
    rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
    REQUIRE(rex::memory::QueryProtect(page, length, access));
    return access;
  };
  CHECK(host_access(host) == rex::memory::PageAccess::kReadWrite);
  CHECK(host_access(host + host_page_size) == rex::memory::PageAccess::kReadOnly);
  CHECK(host_access(host + kViewRangeSize - host_page_size) == rex::memory::PageAccess::kReadOnly);
  CHECK(GetTestMemory().HandleAccessViolation(host + host_page_size, true) ==
        rex::kernel::AccessViolationResult::kResumed);
  CHECK(range.Seen().count == 2);
  CHECK(range.Seen().start == range.Physical() + host_page_size);
}

REX_TEST_CASE("A protect to read write arms a physical range watched while read only",
              "[kernel][physical]") {
  CachedViewRange range;
  REQUIRE(range.View().Protect(range.Address(), kViewRangeSize, rex::kernel::kMemoryProtectRead));
  // A read only page is not armed.
  range.View().EnableAccessCallbacks(range.Physical(), kViewRangeSize, true, false);
  REQUIRE(range.View().Protect(range.Address(), kViewRangeSize, kViewReadWrite));
  CHECK(range.Seen().count == 0);

  auto* host = GetTestMemory().TranslateVirtual<u8*>(range.Address());
  size_t length = kViewRangeSize;
  rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
  REQUIRE(rex::memory::QueryProtect(host, length, access));
  CHECK(access == rex::memory::PageAccess::kReadOnly);
  CHECK(GetTestMemory().HandleAccessViolation(host, true) ==
        rex::kernel::AccessViolationResult::kResumed);
  CHECK(range.Seen().count == 1);
  CHECK(range.Seen().start == range.Physical());
  CHECK(range.Seen().length == static_cast<u32>(rex::memory::GetPageSize()));
}

REX_TEST_CASE("LookupHeapByType selects correct heap", "[kernel][heap]") {
  auto& memory = GetTestMemory();

  SECTION("Virtual heap with 4KB pages") {
    auto* heap = memory.LookupHeapByType(false, 4096);
    REQUIRE(heap != nullptr);
  }

  SECTION("Virtual heap with 64KB pages") {
    auto* heap = memory.LookupHeapByType(false, 65536);
    REQUIRE(heap != nullptr);
  }

  SECTION("Physical heap with 4KB pages") {
    auto* heap = memory.LookupHeapByType(true, 4096);
    REQUIRE(heap != nullptr);
  }

  SECTION("Physical heap with 64KB pages") {
    auto* heap = memory.LookupHeapByType(true, 65536);
    REQUIRE(heap != nullptr);
  }

  SECTION("Physical heap with 16MB pages") {
    auto* heap = memory.LookupHeapByType(true, 16 * 1024 * 1024);
    REQUIRE(heap != nullptr);
  }
}

REX_TEST_CASE("Heap queries reject the page past the heap end", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  auto* heap = memory.LookupHeap(0x10000000);
  REQUIRE(heap != nullptr);
  const u32 past_end = heap->GetHeapBase() + heap->GetHeapSize();

  u32 size = 0xFFFFFFFF;
  CHECK_FALSE(heap->QuerySize(past_end, &size));
  CHECK(size == 0);

  u32 protect = 0xFFFFFFFF;
  CHECK_FALSE(heap->QueryProtect(past_end, &protect));
  CHECK(protect == 0);

  rex::kernel::HeapRegionInfo info{};
  CHECK_FALSE(heap->QueryRegionInfo(past_end, &info));
}

REX_TEST_CASE("The title range of a virtual heap ends below its system range", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  constexpr u32 kFlags =
      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;
  constexpr u32 kProtect = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  for (const u32 inside : {0x10000000u, 0x40000000u}) {
    auto* heap = MutableHeap(memory.LookupHeap(inside));
    REQUIRE(heap != nullptr);
    u32 title = 0;
    u32 system = 0;
    REQUIRE(heap->Alloc(0x10000, 0x10000, kFlags, kProtect, true, &title));
    REQUIRE(heap->AllocSystemRange(0x10000, 0x10000, kFlags, kProtect, false, &system));
    CHECK(system >= title + 0x10000);
    heap->Release(title, nullptr);
    heap->Release(system, nullptr);
  }
}

REX_TEST_CASE("QueryProtect reads a whole entry while Protect changes it", "[kernel][heap]") {
  constexpr u32 kToggles = 100000;
  constexpr u32 kReadOnly = rex::kernel::kMemoryProtectRead;
  constexpr u32 kReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;

  auto& memory = GetTestMemory();
  auto* heap = MutableHeap(memory.LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);

  u32 addr = 0;
  REQUIRE(heap->Alloc(4096, 4096,
                      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                      kReadWrite, false, &addr));

  std::atomic<bool> done{false};
  std::atomic<u32> unexpected{0};
  std::thread reader([&] {
    while (!done.load(std::memory_order_acquire)) {
      u32 protect = 0;
      if (!heap->QueryProtect(addr, &protect) || (protect != kReadOnly && protect != kReadWrite)) {
        unexpected.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });

  for (u32 i = 0; i < kToggles; ++i) {
    heap->Protect(addr, 4096, (i & 1) ? kReadWrite : kReadOnly, nullptr);
  }
  done.store(true, std::memory_order_release);
  reader.join();

  CHECK(unexpected.load() == 0);
  heap->Release(addr, nullptr);
}

REX_TEST_CASE("Each access byte holds the protection of a committed page and 0 of any other",
              "[kernel][heap]") {
  auto& memory = GetTestMemory();
  const std::atomic<u8>* access = memory.GetMapping().page_access;
  const auto count_wrong_bytes = [&] {
    u32 wrong = 0;
    for (u32 page = 0; page < (1u << 20); ++page) {
      auto* heap = MutableHeap(memory.LookupHeap(page << 12));
      u32 protect = 0;
      u32 state = 0;
      if (heap != nullptr) {
        heap->QueryProtect(page << 12, &protect, &state);
      }
      const u32 expected = (state & rex::kernel::kMemoryAllocationCommit) ? protect : 0;
      wrong += access[page].load(std::memory_order_acquire) != expected ? 1 : 0;
    }
    return wrong;
  };
  for (const u32 inside : {0x10000000u, 0x50000000u, 0x80000000u, 0x90000000u, 0xA0000000u,
                           0xC0000000u, 0xE0000000u}) {
    CAPTURE(inside);
    auto* heap = MutableHeap(memory.LookupHeap(inside));
    REQUIRE(heap != nullptr);
    const u32 size = heap->GetPageSize();
    u32 address = 0;
    REQUIRE(heap->Alloc(size, size, kViewReserveCommit, kViewReadWrite, false, &address));
    CHECK(count_wrong_bytes() == 0);
    REQUIRE(heap->Protect(address, size, rex::kernel::kMemoryProtectRead));
    CHECK(count_wrong_bytes() == 0);
    REQUIRE(heap->Decommit(address, size));
    CHECK(count_wrong_bytes() == 0);
    REQUIRE(heap->Release(address));
    CHECK(count_wrong_bytes() == 0);
    REQUIRE(heap->Alloc(size, size, rex::kernel::kMemoryAllocationReserve, kViewReadWrite, false,
                        &address));
    CHECK(count_wrong_bytes() == 0);
    REQUIRE(heap->Release(address));
  }
}

REX_TEST_CASE("A heap allocation of a size within a page of 4 GiB fails", "[kernel][heap]") {
  auto& memory = GetTestMemory();
  constexpr u32 kNear4GiB = 0xFFFFFFF0;
  for (auto* heap : {MutableHeap(memory.LookupHeap(0x50000000)),
                     MutableHeap(memory.LookupHeapByType(true, 0x10000))}) {
    const u32 base = heap->GetHeapBase();
    const u32 page_size = heap->GetPageSize();
    u32 address = 0;
    CHECK_FALSE(
        heap->Alloc(kNear4GiB, page_size, kViewReserveCommit, kViewReadWrite, false, &address));
    CHECK_FALSE(heap->AllocSystemRange(kNear4GiB, page_size, kViewReserveCommit, kViewReadWrite,
                                       false, &address));
    CHECK_FALSE(heap->AllocFixed(base, kNear4GiB, page_size, kViewReserveCommit, kViewReadWrite));
    CHECK_FALSE(heap->AllocRange(base, base + heap->GetHeapSize() - 1, kNear4GiB, page_size,
                                 kViewReserveCommit, kViewReadWrite, false, &address));
    CHECK(address == 0);
  }
}
