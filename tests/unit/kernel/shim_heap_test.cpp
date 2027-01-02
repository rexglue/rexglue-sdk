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

#include <atomic>
#include <latch>
#include <thread>

#include "kernel/shim/heap.h"
#include <rex/guest.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>

#include "kernel_fixture.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "kernel/title_state.h"

using rex::kernel::shim::GuestHeap;

REX_EXTERN(rexshim_RtlCreateHeap);
REX_EXTERN(rexshim_RtlDestroyHeap);
REX_EXTERN(rexshim_RtlAllocateHeap);
REX_EXTERN(rexshim_RtlFreeHeap);
REX_EXTERN(rexshim_RtlSizeHeap);
REX_EXTERN(rexshim_RtlReAllocateHeap);

namespace {

constexpr u32 kHeapBytes = 4 * 1024 * 1024;

constexpr u32 kGrowable = 0x00000002;
constexpr u32 kFirstHandle = 0x82000100;
constexpr u32 kNotABlock = 0xFFFFFFFF;

std::atomic<u32> g_next_handle{kFirstHandle};

REX_FUNC(OriginalCreateHeap) {
  ctx.r3.u64 = g_next_handle.fetch_add(0x10);
}

REX_FUNC(OriginalDestroyHeap) {
  ctx.r3.u64 = 0;
}

const rex::ppc::PPCOriginalFunction kHeapOriginals[] = {
    {"RtlCreateHeap", OriginalCreateHeap},
    {"RtlDestroyHeap", OriginalDestroyHeap},
    {nullptr, nullptr},
};

rex::ppc::PPCImage MakeHeapImage() {
  rex::ppc::PPCImage image = rex::test::MakeTitleImage();
  image.shim_heap = true;
  image.shim_originals = kHeapOriginals;
  return image;
}

u32 Call(PPCFunc* shim, u32 r3, u32 r4 = 0, u32 r5 = 0, u32 r6 = 0) {
  const rex::ppc::BoundContext bound = rex::ppc::GetBoundContext();
  bound.ctx->r3.u64 = r3;
  bound.ctx->r4.u64 = r4;
  bound.ctx->r5.u64 = r5;
  bound.ctx->r6.u64 = r6;
  shim(*bound.ctx, bound.base);
  return bound.ctx->r3.u32;
}

u32 CreateHeap(u32 flags, u32 reserve_size = 0, u32 commit_size = 0, u32 heap_base = 0) {
  return Call(rexshim_RtlCreateHeap, flags, heap_base, reserve_size, commit_size);
}

u32 AllocateBlock(u32 heap, u32 size) {
  return Call(rexshim_RtlAllocateHeap, heap, 0, size);
}

u32 GetBlockSize(u32 heap, u32 block) {
  return Call(rexshim_RtlSizeHeap, heap, 0, block);
}

u32 FreeBlock(u32 heap, u32 block) {
  return Call(rexshim_RtlFreeHeap, heap, 0, block);
}

u32 ResizeBlock(u32 heap, u32 block, u32 size) {
  return Call(rexshim_RtlReAllocateHeap, heap, 0, block, size);
}

/** Binds a guest thread of a runtime to the calling host thread. */
class BoundThread {
 public:
  explicit BoundThread(rex::kernel::TitleRuntime& runtime)
      : state_(0, 0, 0, StateOf(runtime).GetAddressSpace(), &runtime),
        previous_(rex::kernel::ThreadState::Get()) {
    rex::kernel::ThreadState::Bind(&state_);
  }

  ~BoundThread() { rex::kernel::ThreadState::Bind(previous_); }

 private:
  rex::kernel::ThreadState state_;
  rex::kernel::ThreadState* previous_;
};

/** A loaded title with the shim heap, a bound thread and its process heap created. */
class HeapTitle {
 public:
  HeapTitle()
      : image_(MakeHeapImage()),
        title_(&image_, false,
               [] { REQUIRE(rex::kernel::GetRuntimeSettings().shim_heap_segment_mb.Set(4)); }),
        thread_(title_.runtime) {
    g_next_handle = kFirstHandle;
    process_heap_ = CreateHeap(kGrowable);
  }

  rex::kernel::TitleRuntime& GetRuntime() { return title_.runtime; }

  GuestHeap& GetDefaultHeap() const { return StateOf(title_.runtime).heap; }

  u32 GetProcessHeap() const { return process_heap_; }

  bool IsReserved(u32 address) const {
    u32 protect = 0;
    u32 state = 0;
    REQUIRE(StateOf(title_.runtime)
                .GetAddressSpace()
                ->LookupHeap(address)
                ->QueryProtect(address, &protect, &state));
    return state != 0;
  }

 private:
  rex::ppc::PPCImage image_;
  rex::test::LoadedTitle title_;
  BoundThread thread_;
  u32 process_heap_ = 0;
};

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

REX_TEST_CASE("RtlDestroyHeap releases the memory of a private heap", "[kernel][shim_heap]") {
  HeapTitle title;
  const u32 heap = CreateHeap(kGrowable);
  const u32 block = AllocateBlock(heap, 0x100);
  REQUIRE(block != 0);
  REQUIRE(title.IsReserved(block));

  CHECK(Call(rexshim_RtlDestroyHeap, heap) == 0);

  CHECK_FALSE(title.IsReserved(block));
}

REX_TEST_CASE("A heap without HEAP_GROWABLE refuses blocks beyond its limit",
              "[kernel][shim_heap]") {
  HeapTitle title;

  const u32 reserved = CreateHeap(0, 0x10000);
  const u32 block = AllocateBlock(reserved, 0x8000);
  REQUIRE(block != 0);
  CHECK(AllocateBlock(reserved, 0x8000) == 0);
  CHECK(ResizeBlock(reserved, block, 0x10000) == 0);
  CHECK(GetBlockSize(reserved, block) == 0x8000);
  FreeBlock(reserved, block);
  CHECK(AllocateBlock(reserved, 0x8000) != 0);

  const u32 committed = CreateHeap(0, 0, 0x1000);
  CHECK(AllocateBlock(committed, 0xF0000) != 0);
  CHECK(AllocateBlock(committed, 0x20000) == 0);

  const u32 unsized = CreateHeap(0);
  CHECK(AllocateBlock(unsized, 0x300000) != 0);
  CHECK(AllocateBlock(unsized, 0x200000) == 0);
}

REX_TEST_CASE("A heap with HEAP_GROWABLE grows beyond its reserve size", "[kernel][shim_heap]") {
  HeapTitle title;
  const u32 heap = CreateHeap(kGrowable, 0x10000);
  for (int i = 0; i < 4; ++i) {
    CHECK(AllocateBlock(heap, 0x8000) != 0);
  }
  CHECK(AllocateBlock(heap, 0x200000) != 0);
}

REX_TEST_CASE("The heap functions use the private heap of their handle", "[kernel][shim_heap]") {
  HeapTitle title;
  const u32 heap = CreateHeap(kGrowable);
  const u32 own = AllocateBlock(heap, 0x40);
  const u32 shared = AllocateBlock(title.GetProcessHeap(), 0x40);
  REQUIRE(own != 0);
  REQUIRE(shared != 0);

  CHECK(GetBlockSize(heap, own) == 0x40);
  CHECK(GetBlockSize(heap, shared) == kNotABlock);
  CHECK(GetBlockSize(title.GetProcessHeap(), own) == kNotABlock);
  CHECK(title.GetDefaultHeap().GetSize(own) == kNotABlock);

  CHECK(FreeBlock(heap, own) == 1);
  CHECK(AllocateBlock(heap, 0x40) == own);
  const u32 grown = ResizeBlock(heap, own, 0x200);
  REQUIRE(grown != 0);
  CHECK(GetBlockSize(heap, grown) == 0x200);
}

REX_TEST_CASE("A handle without a private heap uses the default heap", "[kernel][shim_heap]") {
  HeapTitle title;
  const u32 based = CreateHeap(kGrowable, 0, 0, 0x82000800);
  for (const u32 heap : {title.GetProcessHeap(), based, 0x82000F00u}) {
    INFO("handle " << heap);
    const u32 block = AllocateBlock(heap, 0x40);
    REQUIRE(block != 0);
    CHECK(title.GetDefaultHeap().GetSize(block) == 0x40);
    CHECK(Call(rexshim_RtlDestroyHeap, heap) == 0);
    CHECK(title.GetDefaultHeap().GetSize(block) == 0x40);
  }
}

REX_TEST_CASE("Threads create and destroy heaps while another uses its own heap",
              "[kernel][shim_heap]") {
  HeapTitle title;
  const u32 kept = CreateHeap(kGrowable);
  std::atomic<u32> failures{0};
  std::latch start{3};
  const auto create_and_destroy = [&] {
    const BoundThread thread(title.GetRuntime());
    start.arrive_and_wait();
    for (int i = 0; i < 50; ++i) {
      const u32 heap = CreateHeap(kGrowable);
      const u32 block = AllocateBlock(heap, 0x100);
      if (block == 0 || GetBlockSize(heap, block) != 0x100) {
        ++failures;
      }
      Call(rexshim_RtlDestroyHeap, heap);
    }
  };
  const auto allocate = [&] {
    const BoundThread thread(title.GetRuntime());
    start.arrive_and_wait();
    for (int i = 0; i < 500; ++i) {
      const u32 block = AllocateBlock(kept, 0x40);
      if (block == 0 || GetBlockSize(kept, block) != 0x40) {
        ++failures;
      }
      FreeBlock(kept, block);
    }
  };
  {
    const std::jthread first(create_and_destroy);
    const std::jthread second(create_and_destroy);
    const std::jthread third(allocate);
  }
  CHECK(failures == 0);
}
