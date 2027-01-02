/**
 * @file        tests/unit/kernel/memory_budget_test.cpp
 * @brief       The title memory budget at heap level and at the kernel exports
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <latch>
#include <thread>

#include "kernel/kernel_init.h"
#include <rex/kernel/types/status.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/module.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/guest_memory.h>

#include "base/xex_builder.h"
#include "kernel/kernel_fixture.h"
#include "kernel/title_fixture.h"
#include "test_memory.h"
#include "kernel/title_state.h"

using rex::u32;
using rex::kernel::BaseHeap;
using rex::kernel::GuestAddressSpace;
using rex::kernel::HeapRegionInfo;
using rex::kernel::PhysicalHeap;
using rex::kernel::X_STATUS;
using rex::test::Caller;
using rex::test::GetTestMemory;
using rex::test::KernelFixture;

namespace {

constexpr u32 kRW = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
constexpr u32 kCommit =
    rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;
constexpr u32 kTitle = kCommit | rex::kernel::kMemoryAllocationTitle;

BaseHeap* VirtualHeap4K(GuestAddressSpace& memory) {
  return memory.LookupHeap(0x10000000);
}

u32 RoomAfter(GuestAddressSpace& memory, u32 room_pages) {
  memory.SetBudget(memory.GetTitlePages() / 256 + 1);
  const u32 room = memory.GetBudgetPages() - memory.GetTitlePages();
  REQUIRE(room >= room_pages);
  u32 filler = 0;
  if (room > room_pages) {
    REQUIRE(VirtualHeap4K(memory)->Alloc((room - room_pages) * 4096, 4096, kTitle, kRW, false,
                                         &filler));
  }
  REQUIRE(memory.GetBudgetPages() - memory.GetTitlePages() == room_pages);
  return filler;
}

void ReleaseFiller(GuestAddressSpace& memory, u32 filler) {
  if (filler) {
    VirtualHeap4K(memory)->Release(filler);
  }
  memory.SetBudget(0);
}

}  // namespace

REX_TEST_CASE("A title commit counts its pages and a release returns them", "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  memory.SetBudget(0);
  const u32 before = memory.GetTitlePages();
  u32 address = 0;
  REQUIRE(VirtualHeap4K(memory)->Alloc(0x10000, 4096, kTitle, kRW, false, &address));
  CHECK(memory.GetTitlePages() == before + 16);
  REQUIRE(VirtualHeap4K(memory)->Release(address));
  CHECK(memory.GetTitlePages() == before);
}

REX_TEST_CASE("A kTitle allocation counts its pages, a system allocation does not",
              "[kernel][budget]") {
  KernelFixture fixture;
  rex::kernel::GuestMemory& guest = fixture.GetRuntime().GetGuestMemory();
  GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  const u32 before = memory.GetTitlePages();
  auto title = guest.Allocate(0x10000, 0x10000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(title.has_value());
  CHECK(memory.GetTitlePages() == before + 16);
  auto system = guest.Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite,
                               rex::kernel::GuestHeap::kSystem);
  REQUIRE(system.has_value());
  CHECK(memory.GetTitlePages() == before + 16);
  REQUIRE(guest.Free(*system).has_value());
  REQUIRE(guest.Free(*title).has_value());
  CHECK(memory.GetTitlePages() == before);

  const u32 filler = RoomAfter(memory, 8);
  CHECK_FALSE(guest.Allocate(0x10000, 0x10000, rex::kernel::GuestProtect::kReadWrite).has_value());
  ReleaseFiller(memory, filler);
}

REX_TEST_CASE("Commits without the title flag and system heap blocks are not counted",
              "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  memory.SetBudget(0);
  const u32 before = memory.GetTitlePages();
  u32 address = 0;
  REQUIRE(VirtualHeap4K(memory)->Alloc(0x10000, 4096, kCommit, kRW, false, &address));
  const u32 system = memory.Alloc(0x10000);
  CHECK(memory.GetTitlePages() == before);
  memory.Free(system);
  REQUIRE(VirtualHeap4K(memory)->Release(address));
}

REX_TEST_CASE("The commit that crosses the budget fails with nothing committed",
              "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  const u32 filler = RoomAfter(memory, 8);
  BaseHeap* heap = VirtualHeap4K(memory);
  const u32 unreserved = heap->GetUnreservedPageCount();
  const u32 used = memory.GetTitlePages();
  u32 address = 0;
  CHECK_FALSE(heap->Alloc(9 * 4096, 4096, kTitle, kRW, false, &address));
  CHECK(memory.GetTitlePages() == used);
  CHECK(heap->GetUnreservedPageCount() == unreserved);
  REQUIRE(heap->Alloc(8 * 4096, 4096, kTitle, kRW, false, &address));
  CHECK(memory.GetTitlePages() == memory.GetBudgetPages());
  REQUIRE(heap->Release(address));
  ReleaseFiller(memory, filler);
}

REX_TEST_CASE("A commit in pieces counts each page once and a decommit returns it",
              "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  memory.SetBudget(0);
  BaseHeap* heap = VirtualHeap4K(memory);
  const u32 before = memory.GetTitlePages();
  u32 address = 0;
  REQUIRE(heap->Alloc(0x10000, 4096, rex::kernel::kMemoryAllocationReserve, kRW, false, &address));
  CHECK(memory.GetTitlePages() == before);
  const u32 commit = rex::kernel::kMemoryAllocationCommit | rex::kernel::kMemoryAllocationTitle;
  REQUIRE(heap->AllocFixed(address, 0x2000, 4096, commit, kRW));
  CHECK(memory.GetTitlePages() == before + 2);
  REQUIRE(heap->AllocFixed(address, 0x4000, 4096, commit, kRW));
  CHECK(memory.GetTitlePages() == before + 4);
  REQUIRE(heap->Decommit(address, 0x1000));
  CHECK(memory.GetTitlePages() == before + 3);
  REQUIRE(heap->Release(address));
  CHECK(memory.GetTitlePages() == before);
}

REX_TEST_CASE("A physical commit counts its parent pages", "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  memory.SetBudget(0);
  BaseHeap* alias = memory.LookupHeapByType(true, 0x10000);
  const u32 before = memory.GetTitlePages();
  u32 address = 0;
  REQUIRE(alias->Alloc(0x10000, 0x10000, kTitle, kRW, true, &address));
  CHECK(memory.GetTitlePages() == before + 16);
  REQUIRE(alias->Release(address));
  CHECK(memory.GetTitlePages() == before);
}

REX_TEST_CASE("2 threads racing at the budget pass at most once", "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  for (int round = 0; round < 50; ++round) {
    const u32 filler = RoomAfter(memory, 16);
    std::latch start(2);
    std::atomic<u32> addresses[2] = {0, 0};
    auto attempt = [&](int index) {
      start.arrive_and_wait();
      u32 address = 0;
      if (VirtualHeap4K(memory)->Alloc(0x10000, 4096, kTitle, kRW, false, &address)) {
        addresses[index] = address;
      }
    };
    std::thread first(attempt, 0);
    std::thread second(attempt, 1);
    first.join();
    second.join();
    const int passed = (addresses[0] != 0) + (addresses[1] != 0);
    CHECK(passed == 1);
    for (auto& address : addresses) {
      if (address) {
        VirtualHeap4K(memory)->Release(address);
      }
    }
    ReleaseFiller(memory, filler);
  }
}

REX_TEST_CASE("A budget of 0 removes the cap", "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  const u32 filler = RoomAfter(memory, 0);
  u32 address = 0;
  CHECK_FALSE(VirtualHeap4K(memory)->Alloc(0x10000, 4096, kTitle, kRW, false, &address));
  memory.SetBudget(0);
  CHECK(memory.GetBudgetPages() == 0);
  REQUIRE(VirtualHeap4K(memory)->Alloc(0x10000, 4096, kTitle, kRW, false, &address));
  REQUIRE(VirtualHeap4K(memory)->Release(address));
  ReleaseFiller(memory, filler);
}

REX_TEST_CASE("A failed alias pin returns the parent pages", "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  memory.SetBudget(0);
  auto* alias = static_cast<PhysicalHeap*>(memory.LookupHeapByType(true, 0x10000));
  BaseHeap* parent = memory.GetPhysicalHeap();
  const u32 reserve = rex::kernel::kMemoryAllocationReserve;
  u32 address = 0;
  REQUIRE(alias->Alloc(0x10000, 0x10000, reserve, kRW, true, &address));
  const u32 physical = alias->GetPhysicalAddress(address);
  REQUIRE(parent->Release(physical));
  HeapRegionInfo info{};

  CHECK_FALSE(alias->AllocFixed(address, 0x10000, 0x10000, reserve, kRW));
  REQUIRE(parent->QueryRegionInfo(physical, &info));
  CHECK(info.state == 0);

  u32 ranged = 0;
  CHECK_FALSE(
      alias->AllocRange(address, address + 0xFFFF, 0x10000, 0x10000, reserve, kRW, false, &ranged));
  REQUIRE(parent->QueryRegionInfo(physical, &info));
  CHECK(info.state == 0);

  REQUIRE(parent->AllocFixed(physical, 0x10000, 0x10000, reserve, kRW));
  REQUIRE(alias->Release(address));
}

REX_TEST_CASE("A fixed physical allocation over a partly used range fails", "[kernel][budget]") {
  GuestAddressSpace& memory = GetTestMemory();
  memory.SetBudget(0);
  auto* alias = static_cast<PhysicalHeap*>(memory.LookupHeapByType(true, 0x1000));
  BaseHeap* parent = memory.GetPhysicalHeap();
  const u32 reserve = rex::kernel::kMemoryAllocationReserve;
  u32 address = 0;
  REQUIRE(alias->Alloc(0x2000, 0x1000, reserve, kRW, true, &address));
  const u32 physical = alias->GetPhysicalAddress(address);
  REQUIRE(alias->Release(address));
  REQUIRE(parent->AllocFixed(physical, 0x1000, 0x1000, reserve, kRW));
  const u32 before = memory.GetTitlePages();

  CHECK_FALSE(alias->AllocFixed(address, 0x2000, 0x1000, reserve, kRW));
  HeapRegionInfo info{};
  REQUIRE(parent->QueryRegionInfo(physical + 0x1000, &info));
  CHECK(info.state == 0);
  REQUIRE(parent->QueryRegionInfo(physical, &info));
  CHECK(info.region_size == 0x1000);
  CHECK(memory.GetTitlePages() == before);

  REQUIRE(parent->Release(physical));
}

namespace {

u32 CommitVirtual(Caller& c, u32 size, u32* out_status) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  c.Store32(size_ptr, size);
  *out_status = c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, 0x3000, 0x04, 0});
  return c.Load32(base_ptr);
}

void FreeVirtual(Caller& c, u32 address) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  c.Store32(base_ptr, address);
  CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, 0x8000, 0}) == 0);
}

u32 AvailablePages(Caller& c) {
  const u32 stats = c.Alloc(104);
  c.Store32(stats, 104);
  CHECKED_ELSE(c.Kernel("MmQueryStatistics", {stats}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  CHECK(c.Load32(stats + 4) == 0x20000);
  CHECK(c.Load32(stats + 8) == 0x2000);
  return c.Load32(stats + 12);
}

}  // namespace

REX_TEST_CASE("NtAllocateVirtualMemory counts its commit and fails past the budget",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    const u32 before = memory.GetTitlePages();
    u32 status = 0;
    const u32 address = CommitVirtual(c, 0x100000, &status);
    CHECKED_ELSE(status == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(memory.GetTitlePages() == before + 256);
    memory.SetBudget(memory.GetTitlePages() / 256);
    CommitVirtual(c, 0x100000, &status);
    CHECK(status == 0xC0000017);
    FreeVirtual(c, address);
    CHECK(memory.GetTitlePages() == before);
    memory.SetBudget(480);
  });
}

REX_TEST_CASE("MmAllocatePhysicalMemoryEx counts the parent pages", "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    const u32 before = memory.GetTitlePages();
    const u32 address =
        c.Kernel("MmAllocatePhysicalMemoryEx", {0, 0x10000, 0x04, 0, 0xFFFFFFFF, 0});
    CHECKED_ELSE(address != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(memory.GetTitlePages() == before + 16);
    c.Kernel("MmFreePhysicalMemory", {0, address});
    CHECK(memory.GetTitlePages() == before);
  });
}

REX_TEST_CASE("MmQueryStatistics available pages track the title pages", "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    const u32 first = AvailablePages(c);
    CHECK(first == memory.GetBudgetPages() - memory.GetTitlePages());
    u32 status = 0;
    const u32 address = CommitVirtual(c, 0x100000, &status);
    CHECKED_ELSE(status == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(AvailablePages(c) == first - 256);
    FreeVirtual(c, address);
    CHECK(AvailablePages(c) == first);
  });
}

REX_TEST_CASE("MmQueryStatistics without a cap reports the free physical pages",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    memory.SetBudget(0);
    const u32 first = AvailablePages(c);
    const u32 address =
        c.Kernel("MmAllocatePhysicalMemoryEx", {0, 0x10000, 0x04, 0, 0xFFFFFFFF, 0});
    CHECKED_ELSE(address != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(AvailablePages(c) == first - 16);
    c.Kernel("MmFreePhysicalMemory", {0, address});
    CHECK(AvailablePages(c) == first);
    memory.SetBudget(480);
  });
}

REX_TEST_CASE("SetBudget saturates instead of wrapping", "[kernel][budget]") {
  KernelFixture fixture;
  GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  memory.SetBudget(0x01000000);
  CHECK(memory.GetBudgetPages() == UINT32_MAX);
  memory.SetBudget(480);
  CHECK(memory.GetBudgetPages() == 480 * 256);
}

REX_TEST_CASE("Loading an XEX keeps the other allocations in its heap", "[kernel][budget]") {
  KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  GuestAddressSpace& memory = *StateOf(runtime).GetAddressSpace();
  BaseHeap* heap = memory.LookupHeap(0x82000000);
  REQUIRE(heap == memory.LookupHeap(0x80000000));
  REQUIRE(heap == memory.LookupHeap(0x8F100000));
  HeapRegionInfo startup{};
  HeapRegionInfo table{};
  REQUIRE(heap->QueryRegionInfo(0x80000000, &startup));
  REQUIRE(heap->QueryRegionInfo(0x8F100000, &table));
  REQUIRE(startup.state != 0);
  REQUIRE(table.state != 0);

  rex::test::XEXSpec spec;
  spec.image = rex::test::TestImage(0x1000);
  const auto file = rex::test::BuildXEX(spec);
  const u32 before = memory.GetTitlePages();
  rex::kernel::XEXModule module(StateOf(runtime).GetFunctionDispatcher(), runtime);
  REQUIRE(module.Load("budget", "game:\\budget.xex", file.data(), file.size()));

  HeapRegionInfo info{};
  REQUIRE(heap->QueryRegionInfo(0x80000000, &info));
  CHECK(info.state == startup.state);
  REQUIRE(heap->QueryRegionInfo(0x8F100000, &info));
  CHECK(info.state == table.state);
  REQUIRE(heap->QueryRegionInfo(0x82000000, &info));
  CHECK(memory.GetTitlePages() == before + info.allocation_size / 4096);
  REQUIRE(heap->Release(0x82000000));
  CHECK(memory.GetTitlePages() == before);
}

namespace {

u32 DecommitVirtual(Caller& c, u32 address, u32 size, u32* out_address, u32* out_size) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  c.Store32(base_ptr, address);
  c.Store32(size_ptr, size);
  const u32 status = c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, 0x4000, 0});
  *out_address = c.Load32(base_ptr);
  *out_size = c.Load32(size_ptr);
  return status;
}

u32 PageState(BaseHeap* heap, u32 address) {
  HeapRegionInfo info{};
  CHECKED_ELSE(heap->QueryRegionInfo(address, &info)) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return info.state;
}

}  // namespace

REX_TEST_CASE("NtAllocateVirtualMemory past the budget leaves a fixed base unreserved",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    BaseHeap* heap = memory.LookupHeap(0x40000000);
    CHECKED_ELSE(PageState(heap, 0x40000000) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const auto allocate = [&] {
      c.Store32(base_ptr, 0x40000000);
      c.Store32(size_ptr, 0x200000);
      return c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, 0x3000, 0x04, 0});
    };
    const u32 before = memory.GetTitlePages();
    memory.SetBudget(before / 256 + 1);
    CHECK(allocate() == 0xC0000017);
    CHECK(PageState(heap, 0x40000000) == 0);
    CHECK(memory.GetTitlePages() == before);
    memory.SetBudget(0);
    CHECK(allocate() == 0);
    CHECK(PageState(heap, 0x40000000) == kCommit);
    FreeVirtual(c, 0x40000000);
    memory.SetBudget(480);
  });
}

REX_TEST_CASE("A decommit of size 0 at a region base succeeds and changes nothing",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    BaseHeap* heap = memory.LookupHeap(0x40000000);
    CHECKED_ELSE(PageState(heap, 0x40000000) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(PageState(heap, 0x40100000) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(heap->AllocFixed(0x40000000, 0x20000, 0x10000, kTitle, kRW)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(heap->AllocFixed(0x40100000, 0x10000, 0x10000, kTitle, kRW)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 before = memory.GetTitlePages();

    u32 address = 0;
    u32 size = 0;
    CHECK(DecommitVirtual(c, 0x40000000, 0, &address, &size) == 0);
    CHECK(address == 0x40000000);
    CHECK(size == 0);
    CHECK(PageState(heap, 0x40000000) == kCommit);
    CHECK(PageState(heap, 0x40010000) == kCommit);
    CHECK(PageState(heap, 0x40100000) == kCommit);
    CHECK(memory.GetTitlePages() == before);

    CHECKED_ELSE(heap->Release(0x40000000)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(heap->Release(0x40100000)) {
      FAIL_CHECK("the check above failed");
      return;
    }
  });
}

REX_TEST_CASE("A decommit of size 0 inside a region succeeds and changes nothing",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    BaseHeap* heap = VirtualHeap4K(memory);
    u32 region = 0;
    CHECKED_ELSE(heap->Alloc(0x3000, 4096, kTitle, kRW, false, &region)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 before = memory.GetTitlePages();

    u32 address = 0;
    u32 size = 0;
    CHECK(DecommitVirtual(c, region + 0x1000, 0, &address, &size) == 0);
    CHECK(PageState(heap, region) == kCommit);
    CHECK(PageState(heap, region + 0x1000) == kCommit);
    CHECK(PageState(heap, region + 0x2000) == kCommit);
    CHECK(memory.GetTitlePages() == before);

    CHECKED_ELSE(heap->Release(region)) {
      FAIL_CHECK("the check above failed");
      return;
    }
  });
}

REX_TEST_CASE("A decommit starts at the next page and stays inside its region",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    BaseHeap* heap = VirtualHeap4K(memory);
    u32 region = 0;
    CHECKED_ELSE(heap->Alloc(0x3000, 4096, kTitle, kRW, false, &region)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 before = memory.GetTitlePages();

    u32 address = 0;
    u32 size = 0;
    CHECK(DecommitVirtual(c, region + 0xFFF, 2, &address, &size) == 0);
    CHECK(address == region + 0x1000);
    CHECK(size == 0x1000);
    CHECK(DecommitVirtual(c, region + 0x2000, 0x2000, &address, &size) == 0xC000001A);
    CHECK(DecommitVirtual(c, region, 0xFFFFF000, &address, &size) == 0xC000000D);
    CHECK(PageState(heap, region) == kCommit);
    CHECK(PageState(heap, region + 0x1000) == rex::kernel::kMemoryAllocationReserve);
    CHECK(PageState(heap, region + 0x2000) == kCommit);
    CHECK(memory.GetTitlePages() == before - 1);

    CHECKED_ELSE(heap->Release(region)) {
      FAIL_CHECK("the check above failed");
      return;
    }
  });
}

namespace {

u32 BudgetPagesFor(u32 megabytes) {
  rex::test::TitleBoot boot;
  REQUIRE(rex::kernel::GetRuntimeSettings().title_memory_mb.Set(megabytes));
  rex::kernel::TitleRuntime runtime;
  REQUIRE(runtime.Load());
  const u32 pages = StateOf(runtime).GetAddressSpace()->GetBudgetPages();
  runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  REQUIRE(rex::kernel::GetRuntimeSettings().title_memory_mb.Reset());
  return pages;
}

}  // namespace

REX_TEST_CASE("The title memory setting rejects a budget above 512 MB", "[kernel][budget]") {
  {
    rex::test::TitleBoot boot;
    CHECK_FALSE(rex::kernel::GetRuntimeSettings().title_memory_mb.Set(513));
  }
  CHECK(BudgetPagesFor(512) == 512 * 256);
  CHECK(BudgetPagesFor(0) == 0);
}

REX_TEST_CASE("A release of the free first page of a heap fails and changes nothing",
              "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    BaseHeap* heap = memory.LookupHeap(0x40000000);
    CHECKED_ELSE(PageState(heap, 0x40000000) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 before = memory.GetTitlePages();

    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0x40000000);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, 0x8000, 0}) != 0);
    CHECK(PageState(heap, 0x40000000) == 0);
    CHECK(memory.GetTitlePages() == before);
  });
}

REX_TEST_CASE("A release with a nonzero size frees that range", "[kernel][budget]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    GuestAddressSpace& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    BaseHeap* heap = VirtualHeap4K(memory);
    u32 region = 0;
    CHECKED_ELSE(heap->Alloc(0x3000, 4096, kTitle, kRW, false, &region)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 before = memory.GetTitlePages();

    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const auto release = [&](u32 address, u32 size) {
      c.Store32(base_ptr, address);
      c.Store32(size_ptr, size);
      return c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, 0x8000, 0});
    };
    CHECK(release(region + 0x2000, 0x2000) == 0xC000001A);
    CHECK(release(region + 0x1000, 0) == 0xC000009F);
    CHECK(release(region + 0xFFF, 2) == 0);
    CHECK(c.Load32(base_ptr) == region + 0x1000);
    CHECK(c.Load32(size_ptr) == 0x1000);
    CHECK(PageState(heap, region) == kCommit);
    CHECK(PageState(heap, region + 0x1000) == 0);
    CHECK(PageState(heap, region + 0x2000) == kCommit);
    CHECK(memory.GetTitlePages() == before - 1);
    CHECK(release(region + 0x1000, 0) == 0xC00000A0);
    CHECK(release(region + 0xFFF, 0) == 0xC00000A0);
    CHECK(release(region, 0xFFFFF000) == 0xC000000D);
    u32 address = 0;
    u32 size = 0;
    CHECK(DecommitVirtual(c, region + 0x1000, 0x1000, &address, &size) == 0xC00000A0);

    CHECKED_ELSE(heap->Release(region)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(heap->Release(region + 0x2000)) {
      FAIL_CHECK("the check above failed");
      return;
    }
  });
}
