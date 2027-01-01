/**
 * @file        tests/unit/kernel/shim_heap_test.cpp
 * @brief       The heap behind the shim Rtl heap routines
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "kernel/shim/heap.h"
#include <rex/kernel/title_runtime.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

using rex::kernel::shim::GuestHeap;

namespace {

constexpr u32 kHeapBytes = 4 * 1024 * 1024;

}  // namespace

REX_TEST_CASE("A heap rebuilt over the same memory reuses the range it released",
              "[kernel][shim_heap]") {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  GuestHeap heap;
  REQUIRE(heap.Init(kHeapBytes, memory));
  const u32 first = heap.Alloc(16);
  REQUIRE(first != 0);
  REQUIRE(heap.Init(kHeapBytes, memory));
  CHECK(heap.Alloc(16) == first);
}

REX_TEST_CASE("A heap rebuilt across 2 runtimes holds no stale pointers", "[kernel][shim_heap]") {
  GuestHeap heap;
  u32 first = 0;
  {
    rex::test::KernelFixture fixture;
    REQUIRE(heap.Init(kHeapBytes, StateOf(fixture.GetRuntime()).GetAddressSpace()));
    first = heap.Alloc(16);
    REQUIRE(first != 0);
    heap.Shutdown();
  }
  rex::test::KernelFixture fixture;
  REQUIRE(heap.Init(kHeapBytes, StateOf(fixture.GetRuntime()).GetAddressSpace()));
  CHECK(heap.Alloc(16) == first);
  heap.Shutdown();
}

REX_TEST_CASE("A block keeps its contents through Realloc and reports its size",
              "[kernel][shim_heap]") {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  GuestHeap heap;
  REQUIRE(heap.Init(kHeapBytes, memory));
  const u32 block = heap.Alloc(32, true);
  REQUIRE(block != 0);
  CHECK(heap.GetSize(block) == 32);
  *memory->TranslateVirtual<u8*>(block) = 0x5A;
  const u32 grown = heap.Realloc(block, 4096, true);
  REQUIRE(grown != 0);
  CHECK(heap.GetSize(grown) == 4096);
  CHECK(*memory->TranslateVirtual<u8*>(grown) == 0x5A);
  heap.Free(grown);
}

REX_TEST_CASE("A size that would wrap fails and leaves the heap as it was", "[kernel][shim_heap]") {
  rex::test::KernelFixture fixture;
  GuestHeap heap;
  REQUIRE(heap.Init(kHeapBytes, StateOf(fixture.GetRuntime()).GetAddressSpace()));
  const u32 block = heap.Alloc(32);
  REQUIRE(block != 0);
  for (const u32 size : {0xFFFF0000u, 0xFFFF0001u, 0xFFFFFFF0u, 0xFFFFFFFFu}) {
    INFO("size " << size);
    CHECK(heap.Alloc(size) == 0);
    CHECK(heap.Realloc(block, size) == 0);
    CHECK(heap.Realloc(0, size) == 0);
    CHECK(heap.GetSize(block) == 32);
  }
  CHECK(heap.Alloc(32) != 0);
  heap.Shutdown();
}

REX_TEST_CASE("An in place Realloc never moves the block", "[kernel][shim_heap]") {
  rex::test::KernelFixture fixture;
  GuestHeap heap;
  REQUIRE(heap.Init(kHeapBytes, StateOf(fixture.GetRuntime()).GetAddressSpace()));
  const u32 block = heap.Alloc(32);
  REQUIRE(heap.Alloc(32) != 0);
  CHECK(heap.Realloc(block, 4096, false, true) == 0);
  CHECK(heap.GetSize(block) == 32);
  CHECK(heap.Realloc(block, 16, false, true) == block);
  CHECK(heap.GetSize(block) == 16);
  heap.Shutdown();
}
