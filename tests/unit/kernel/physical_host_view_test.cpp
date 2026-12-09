/**
 * @file        tests/unit/kernel/physical_host_view_test.cpp
 * @brief       Host views of guest physical memory for GPU imports
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstdint>

#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>
#include <rex/memory/virtual_memory.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/title_state.h"

namespace {

using rex::kernel::GuestAddressSpace;

constexpr u32 kReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
constexpr u32 kReserveCommit =
    rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;

// Writes through one view and reads through the other, both ways.
void CheckShared(u8* a, u8* b, u8 value) {
  *a = value;
  CHECK(*b == value);
  *b = static_cast<u8>(~value);
  CHECK(*a == static_cast<u8>(~value));
}

}  // namespace

REX_TEST_CASE("A physical host view is importable only when pointer and size are aligned",
              "[kernel][physical_host_view]") {
  alignas(4096) static u8 storage[8192];
  GuestAddressSpace::PhysicalHostView view{storage, sizeof(storage)};
  CHECK(view.IsImportable(0));
  CHECK(view.IsImportable(1));
  CHECK(view.IsImportable(4096));
  CHECK_FALSE(view.IsImportable(16384));
  CHECK_FALSE(GuestAddressSpace::PhysicalHostView{storage + 64, 4096}.IsImportable(4096));
  CHECK_FALSE(GuestAddressSpace::PhysicalHostView{storage, 4096 + 64}.IsImportable(4096));
  CHECK_FALSE(GuestAddressSpace::PhysicalHostView{}.IsImportable(1));
  CHECK_FALSE(GuestAddressSpace::PhysicalHostView{storage, 0}.IsImportable(1));
}

REX_TEST_CASE("The raw physical host view covers guest physical memory at the physical membase",
              "[kernel][physical_host_view]") {
  rex::test::KernelFixture fixture;
  const GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  const GuestAddressSpace::PhysicalHostView view = memory.GetPhysicalHostView();
  CHECK(view.data == memory.GetPhysicalMembase());
  CHECK(view.data == memory.TranslatePhysical(0));
  CHECK(view.size == 0x20000000u);
  CHECK(view.IsImportable(rex::memory::GetPageSize()));
}

REX_TEST_CASE("A mapped physical host view shares pages with every guest view",
              "[kernel][physical_host_view]") {
  rex::test::KernelFixture fixture;
  GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  GuestAddressSpace::PhysicalHostView view = memory.MapPhysicalHostView();
  REQUIRE(view.data != nullptr);
  CHECK(view.size == GuestAddressSpace::kPhysicalHostViewSize);
  CHECK(view.data != memory.GetPhysicalMembase());
  CHECK(view.IsImportable(rex::memory::GetPageSize()));

  rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, 64 * 1024);
  REQUIRE(heap != nullptr);
  u32 address = 0;
  REQUIRE(heap->Alloc(0x20000, 0x10000, kReserveCommit, kReadWrite, false, &address));
  const u32 physical = memory.GetPhysicalAddress(address);
  REQUIRE(physical != UINT32_MAX);
  for (const u32 offset : {0u, 0xFFFu, 0x1FFFFu}) {
    CAPTURE(offset);
    CheckShared(memory.TranslateVirtual(address + offset), view.data + physical + offset, 0x5A);
    CheckShared(memory.TranslatePhysical(physical + offset), view.data + physical + offset, 0xC3);
  }
  CHECK(heap->Release(address));

  // Two mapped views are separate ranges over the same pages.
  GuestAddressSpace::PhysicalHostView second = memory.MapPhysicalHostView();
  REQUIRE(second.data != nullptr);
  CHECK(second.data != view.data);
  CheckShared(view.data + 0x123456, second.data + 0x123456, 0x7E);

  memory.UnmapPhysicalHostView(second);
  CHECK(second.data == nullptr);
  CHECK(second.size == 0);
  memory.UnmapPhysicalHostView(view);
  CHECK(view.data == nullptr);
  memory.UnmapPhysicalHostView(view);
}

REX_TEST_CASE("Guest protection, decommit and release leave both physical host views writable",
              "[kernel][physical_host_view]") {
  rex::test::KernelFixture fixture;
  GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  GuestAddressSpace::PhysicalHostView mapped = memory.MapPhysicalHostView();
  REQUIRE(mapped.data != nullptr);
  const GuestAddressSpace::PhysicalHostView raw = memory.GetPhysicalHostView();

  rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  u32 address = 0;
  REQUIRE(heap->Alloc(0x10000, 0x10000, kReserveCommit, kReadWrite, false, &address));
  const u32 physical = memory.GetPhysicalAddress(address);
  REQUIRE(physical != UINT32_MAX);

  REQUIRE(heap->Protect(address, 0x10000, rex::kernel::kMemoryProtectRead));
  CheckShared(raw.data + physical, mapped.data + physical, 0x11);
  REQUIRE(heap->Protect(address, 0x10000, rex::kernel::kMemoryProtectNoAccess));
  CheckShared(raw.data + physical + 0x8000, mapped.data + physical + 0x8000, 0x22);
  REQUIRE(heap->Decommit(address, 0x10000));
  CheckShared(raw.data + physical + 0xFFFF, mapped.data + physical + 0xFFFF, 0x33);
  REQUIRE(heap->Release(address));
  CheckShared(raw.data + physical, mapped.data + physical, 0x44);

  memory.UnmapPhysicalHostView(mapped);
}

REX_TEST_CASE("A commit over the raw physical heap keeps the bytes the host views hold",
              "[kernel][physical_host_view]") {
  rex::test::KernelFixture fixture;
  GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  GuestAddressSpace::PhysicalHostView mapped = memory.MapPhysicalHostView();
  REQUIRE(mapped.data != nullptr);
  const GuestAddressSpace::PhysicalHostView raw = memory.GetPhysicalHostView();

  rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, 64 * 1024);
  REQUIRE(heap != nullptr);
  u32 address = 0;
  REQUIRE(heap->Alloc(0x10000, 0x10000, rex::kernel::kMemoryAllocationReserve, kReadWrite, false,
                      &address));
  const u32 physical = memory.GetPhysicalAddress(address);
  REQUIRE(physical != UINT32_MAX);
  for (u32 offset = 0; offset < 0x10000; offset += 0x1000) {
    mapped.data[physical + offset] = static_cast<u8>(offset >> 12);
  }
  REQUIRE(heap->AllocFixed(address, 0x10000, 0x10000, rex::kernel::kMemoryAllocationCommit,
                           kReadWrite));
  for (u32 offset = 0; offset < 0x10000; offset += 0x1000) {
    CAPTURE(offset);
    CHECK(raw.data[physical + offset] == static_cast<u8>(offset >> 12));
    CHECK(*memory.TranslateVirtual(address + offset) == static_cast<u8>(offset >> 12));
  }
  CheckShared(raw.data + physical, mapped.data + physical, 0x55);
  CHECK(heap->Release(address));

  memory.UnmapPhysicalHostView(mapped);
}

REX_TEST_CASE("Unmapping the raw physical host view only clears it",
              "[kernel][physical_host_view]") {
  rex::test::KernelFixture fixture;
  GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  GuestAddressSpace::PhysicalHostView raw = memory.GetPhysicalHostView();
  REQUIRE(raw.data != nullptr);
  memory.UnmapPhysicalHostView(raw);
  CHECK(raw.data == nullptr);
  CHECK(raw.size == 0);

  rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  u32 address = 0;
  REQUIRE(heap->Alloc(0x1000, 0x1000, kReserveCommit, kReadWrite, false, &address));
  const u32 physical = memory.GetPhysicalAddress(address);
  REQUIRE(physical != UINT32_MAX);
  CheckShared(memory.TranslatePhysical(physical), memory.TranslateVirtual(address), 0x66);
  u8* const first = memory.TranslatePhysical(0);
  *first = 0x77;
  CHECK(*first == 0x77);
  CHECK(memory.GetPhysicalHostView().data == memory.GetPhysicalMembase());
  CHECK(heap->Release(address));
}
