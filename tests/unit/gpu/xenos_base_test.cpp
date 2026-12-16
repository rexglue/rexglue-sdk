/**
 * @file        tests/unit/gpu/xenos_base_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <catch2/benchmark/catch_benchmark.hpp>

#include <atomic>
#include <chrono>
#include <initializer_list>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <rex/kernel/heap.h>
#include <rex/logging/log_category.h>
#include <rex/xenos/register.h>
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>

#include "../kernel/kernel_fixture.h"
#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/shared_memory.h"
#include "kernel/title_context.h"
#include "kernel/title_state.h"
#include "test_memory.h"

namespace {

using rex::test::FakeDriverContext;
using rex::test::FakeTitleContext;
using rex::test::TestSharedMemory;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr rex::u32 kWritePointerRegister = 0x01C5;

void Put(rex::kernel::GuestAddressSpace& memory, rex::u32 physical, rex::u32 value) {
  *memory.TranslatePhysical<be_u32*>(physical) = value;
}

rex::u32 Get(rex::kernel::GuestAddressSpace& memory, rex::u32 physical) {
  return memory.TranslatePhysical<const be_u32*>(physical)->Load(std::memory_order_acquire);
}

template <typename Done>
bool WaitFor(Done done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return done();
}

struct Ring {
  rex::u32 base = 0;
  rex::u32 writeback = 0;
  rex::u32 target = 0;
  rex::u32 count = 0;
};

Ring Submit(rex::kernel::GuestAddressSpace& memory, rex::gpu::null::NullXenosGraphicsDriver& driver,
            rex::xenos::Endian endian) {
  const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
  Ring ring;
  ring.base = memory.GetPhysicalAddress(block);
  ring.writeback = ring.base + 0x1000;
  ring.target = ring.base + 0x1100;
  const auto swap = std::to_underlying(endian);
  const rex::u32 packets[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      ring.target | swap,
      0xCAFEF00D,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_SHD, 3),
      0,
      (ring.target + 4) | swap,
      0x12345678,
  };
  ring.count = static_cast<rex::u32>(std::size(packets));
  for (rex::u32 i = 0; i < ring.count; ++i) {
    Put(memory, ring.base + i * 4, packets[i]);
  }
  driver.InitializeRingBuffer(ring.base, 9);
  driver.EnableReadPointerWriteBack(ring.writeback, 6);
  driver.WriteRegister(kWritePointerRegister, ring.count);
  return ring;
}

/** One range requested through RequestRange and through RequestRanges on fresh shared memory. */
struct RequestOutcome {
  bool result = false;
  rex::u32 uploads = 0;
  rex::u64 pages = 0;
  std::vector<std::pair<rex::u32, rex::u32>> recorded;
  bool operator==(const RequestOutcome&) const = default;
};

RequestOutcome Outcome(FakeTitleContext& title, rex::u32 start, rex::u32 length, bool single) {
  TestSharedMemory shared(title);
  shared.record = true;
  RequestOutcome outcome;
  if (single) {
    outcome.result = shared.RequestRange(start, length);
  } else {
    const std::pair<rex::u32, rex::u32> range(start, length);
    outcome.result = shared.RequestRanges(&range, 1);
  }
  outcome.uploads = shared.uploads;
  outcome.pages = shared.pages;
  outcome.recorded = shared.recorded;
  return outcome;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "null command processor runs a ring", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const Ring ring = Submit(memory, driver, rex::xenos::Endian::k8in32);
  CHECK(WaitFor([&] { return Get(memory, ring.writeback) == ring.count; }));
  CHECK(Get(memory, ring.target) == 0xCAFEF00D);
  CHECK(Get(memory, ring.target + 4) == 0x12345678);

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "fence write is release ordered", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const Ring ring = Submit(memory, driver, rex::xenos::Endian::k8in32);
  REQUIRE(WaitFor([&] { return Get(memory, ring.writeback) == ring.count; }));
  driver.DetachTitle();

  const auto stores = title.GetStores();
  const rex::u32 fence_address = ring.target + 4;
  const auto fence = std::ranges::find_if(
      stores, [&](const FakeTitleContext::Store& store) { return store.address == fence_address; });
  REQUIRE(fence != stores.end());
  CHECK(fence->value == 0x12345678);
  const auto writeback = std::ranges::find_if(stores, [&](const FakeTitleContext::Store& store) {
    return store.address == ring.writeback && store.value == ring.count;
  });
  REQUIRE(writeback != stores.end());
  CHECK(writeback->value == ring.count);
  CHECK(fence < writeback);
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "write listener invalidates shared memory", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  REQUIRE(title.listeners.size() == 1);

  constexpr rex::u32 kStart = 0x10000;
  constexpr rex::u32 kLength = 0x1000;
  REQUIRE(shared.RequestRange(kStart, kLength));
  CHECK(shared.uploads == 1);
  REQUIRE(shared.RequestRange(kStart, kLength));
  CHECK(shared.uploads == 1);

  title.listeners[0]->OnPhysicalWrite({kStart, kLength}, true);
  REQUIRE(shared.RequestRange(kStart, kLength));
  CHECK(shared.uploads == 2);
}

REX_TEST_CASE_METHOD(Fixture, "a watch removed under the lock does not fire", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  REQUIRE(title.listeners.size() == 1);

  constexpr rex::u32 kStart = 0x10000;
  constexpr rex::u32 kLength = 0x1000;
  int fired = 0;
  const rex::gpu::SharedMemory::WatchCallback callback = [](void* context, void*, rex::u64, bool) {
    ++*static_cast<int*>(context);
  };
  {
    auto lock = shared.AcquireLock();
    auto handle = shared.WatchMemoryRange(lock, kStart, kLength, callback, &fired, nullptr, 0);
    REQUIRE(handle);
    shared.UnwatchMemoryRange(lock, handle);
  }
  title.listeners[0]->OnPhysicalWrite({kStart, kLength}, true);
  CHECK(fired == 0);

  // A watch left in place fires once, and the range it took from the free list is reused.
  {
    auto lock = shared.AcquireLock();
    REQUIRE(shared.WatchMemoryRange(lock, kStart, kLength, callback, &fired, nullptr, 0));
  }
  title.listeners[0]->OnPhysicalWrite({kStart, kLength}, true);
  CHECK(fired == 1);
  title.listeners[0]->OnPhysicalWrite({kStart, kLength}, true);
  CHECK(fired == 1);
}

REX_TEST_CASE_METHOD(Fixture,
                     "A CPU write fault widens to GPU written pages unless invalidation is exact",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  // The shutdown of shared memory fires the watch left on page 32, so the counter outlives it.
  int fired = 0;
  const rex::gpu::SharedMemory::WatchCallback callback = [](void* context, void*, rex::u64, bool) {
    ++*static_cast<int*>(context);
  };
  TestSharedMemory shared(title);
  const rex::u32 page = rex::u32{1} << shared.PageSizeLog2();
  constexpr rex::u32 kBlock = 0x04000000;
  REQUIRE(shared.RequestRange(kBlock, 64 * page));
  shared.RangeWrittenByGPU(kBlock + 40 * page, page);

  {
    auto lock = shared.AcquireLock();
    REQUIRE(shared.WatchMemoryRange(lock, kBlock + 32 * page, page, callback, &fired, nullptr, 0));
  }

  rex::u32 expected_start = kBlock;
  rex::u32 expected_pages = 40;
  int expected_fired = 1;
  SECTION("widening") {}
  SECTION("exact") {
    shared.SetExactWriteInvalidation(true);
    expected_start = kBlock + page;
    expected_pages = 1;
    expected_fired = 0;
  }

  rex::PhysicalRange invalidated;
  {
    auto lock = shared.AcquireLock();
    invalidated = shared.OnPhysicalWrite({kBlock + page + 8, 4}, false);
  }
  CHECK(invalidated.address == expected_start);
  CHECK(invalidated.length == expected_pages * page);
  CHECK(fired == expected_fired);
  {
    auto lock = shared.AcquireLock();
    CHECK(shared.IsRangeValid(lock, kBlock + 40 * page, page));
  }
  const rex::u64 pages_before = shared.pages;
  REQUIRE(shared.RequestRange(kBlock, 64 * page));
  CHECK(shared.pages - pages_before == expected_pages);
}

REX_TEST_CASE_METHOD(Fixture,
                     "GPU written data in a read only range stays valid until a CPU write after a "
                     "protect to read write",
                     "[gpu][xenos][shared_memory]") {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  // The 0xA0000000 view has 64 KiB pages, so the range is whole host pages on every host.
  constexpr rex::u32 kSize = 0x10000;
  constexpr rex::u32 kReadWrite =
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  rex::kernel::BaseHeap* view = memory.LookupHeap(0xA0000000);
  REQUIRE(view != nullptr);
  rex::u32 address = 0;
  REQUIRE(view->Alloc(kSize, kSize,
                      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                      kReadWrite, true, &address));
  const rex::ScopeGuard release([&] { view->Release(address); });
  REQUIRE(view->Protect(address, kSize, rex::kernel::kMemoryProtectRead));
  const rex::u32 physical = memory.GetPhysicalAddress(address);

  TestSharedMemory shared(context, context);
  // A resolve into the read only range.
  shared.RangeWrittenByGPU(physical, kSize);
  REQUIRE(view->Protect(address, kSize, kReadWrite));
  {
    auto lock = shared.AcquireLock();
    CHECK(shared.IsRangeValid(lock, physical, kSize));
  }
  REQUIRE(shared.RequestRange(physical, kSize));
  CHECK(shared.uploads == 0);

  CHECK(memory.HandleAccessViolation(memory.TranslateVirtual(address), true) ==
        rex::kernel::AccessViolationResult::kResumed);
  {
    auto lock = shared.AcquireLock();
    CHECK_FALSE(shared.IsRangeValid(lock, physical, kSize));
  }
}

REX_TEST_CASE_METHOD(Fixture, "RequestRange uploads the pages RequestRanges uploads for one range",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  constexpr rex::u32 kSize = rex::gpu::SharedMemory::kBufferSize;
  const std::pair<rex::u32, rex::u32> cases[] = {
      {0x10000, 0x10000},
      {0x10000, 0x1000},
      {0x10001, 1},
      {0x10FFF, 2},
      {0x20000, 0},
      {0, 0},
      {kSize, 0},
      {kSize + 1, 0},
      {kSize - 0x1000, 0x1000},
      {kSize - 0x1000, 0x1001},
      {kSize, 1},
      {kSize + 1, 1},
      {0x7FFFFFFF, 0x1000},
      {0xFFFFFFFF, 2},
      {kSize - 1, 1},
      {0x100, 0xFFFFFFFF},
  };
  for (const auto& [start, length] : cases) {
    INFO("start " << start << " length " << length);
    const RequestOutcome single = Outcome(title, start, length, true);
    const RequestOutcome vector_path = Outcome(title, start, length, false);
    CHECK(single == vector_path);
    CHECK(single.result == (length == 0 || (start <= kSize && kSize - start >= length)));
  }
}

REX_TEST_CASE_METHOD(Fixture, "RequestRange of valid and invalid ranges, with the work counted",
                     "[gpu][xenos][shared_memory][benchmark]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  constexpr rex::u32 kRange = 0x10000;
  constexpr rex::u32 kValidStart = 0x100000;
  constexpr rex::u32 kInvalidStart = 0x1000000;
  REQUIRE(shared.RequestRange(kValidStart, kRange));
  rex::u64 valid_calls = 0;
  const rex::u32 valid_uploads_before = shared.uploads;
  BENCHMARK("baseline: an empty call") {
    return valid_calls;
  };
  BENCHMARK("RequestRange, valid 64 KiB range") {
    ++valid_calls;
    return shared.RequestRange(kValidStart, kRange);
  };
  const rex::u32 valid_uploads = shared.uploads - valid_uploads_before;
  // The uploaded pages stay invalid, so every request below uploads its range again.
  shared.mark_valid = false;
  rex::u64 invalid_calls = 0;
  rex::u64 invalid_succeeded = 0;
  const rex::u64 invalid_pages_before = shared.pages;
  BENCHMARK("RequestRange, invalid 64 KiB range that uploads") {
    ++invalid_calls;
    const bool ok = shared.RequestRange(kInvalidStart, kRange);
    invalid_succeeded += ok;
    return ok;
  };
  const rex::u64 invalid_pages = shared.pages - invalid_pages_before;
  rex::u64 small_calls = 0;
  const rex::u64 small_pages_before = shared.pages;
  BENCHMARK("RequestRange, invalid 4 KiB range that uploads") {
    ++small_calls;
    return shared.RequestRange(kInvalidStart + 0x400000, 0x1000);
  };
  const rex::u64 small_pages = shared.pages - small_pages_before;
  WARN("valid range: " << valid_calls << " calls, " << valid_uploads << " uploads; invalid 64 KiB: "
                       << invalid_calls << " calls, " << invalid_succeeded << " succeeded, "
                       << invalid_pages << " pages uploaded; invalid 4 KiB: " << small_calls
                       << " calls, " << small_pages << " pages uploaded");
  CHECK(valid_uploads == 0);
  CHECK(invalid_succeeded == invalid_calls);
  CHECK(invalid_pages == invalid_calls * (kRange >> shared.PageSizeLog2()));
  // A request covers whole pages, so with 16 KiB host pages a 4 KiB range uploads one page.
  const rex::u32 page_size = rex::u32{1} << shared.PageSizeLog2();
  CHECK(small_pages == small_calls * ((0x1000 + page_size - 1) / page_size));
}

REX_TEST_CASE_METHOD(Fixture, "A request allocates the sparse memory of pages a resolve made valid",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title, 16);

  shared.RangeWrittenByGPU(0x200000, 0x10000);
  CHECK(shared.sparse_allocations == 0);
  REQUIRE(shared.RequestRange(0x200000, 0x10000));
  CHECK(shared.sparse_allocations == 1);
  CHECK(shared.uploads == 0);
}

REX_TEST_CASE_METHOD(Fixture,
                     "RequestRanges allocates the sparse memory of every range, valid or not",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title, 16);

  shared.RangeWrittenByGPU(0x400000, 0x10000);
  shared.RangeWrittenByGPU(0x600000, 0x10000);
  const std::pair<rex::u32, rex::u32> valid[] = {{0x400000, 0x10000}, {0x600000, 0x10000}};
  REQUIRE(shared.RequestRanges(valid, std::size(valid)));
  CHECK(shared.sparse_allocations == 2);
  CHECK(shared.uploads == 0);

  // The invalid range comes first, so the resolved range after it must still be allocated.
  shared.RangeWrittenByGPU(0xA00000, 0x10000);
  const std::pair<rex::u32, rex::u32> mixed[] = {{0x800000, 0x10000}, {0xA00000, 0x10000}};
  REQUIRE(shared.RequestRanges(mixed, std::size(mixed)));
  CHECK(shared.sparse_allocations == 4);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "An all-valid RequestRange takes no write-watch lock",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  REQUIRE(shared.RequestRange(0x100000, 0x10000));
  CHECK(shared.uploads == 1);
  const rex::u64 locks = title.GetWriteWatchLockCount();
  REQUIRE(shared.RequestRange(0x100000, 0x10000));
  CHECK(title.GetWriteWatchLockCount() == locks);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "One invalid page uploads only that page",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  shared.record = true;
  const rex::u32 page_size_log2 = shared.PageSizeLog2();
  constexpr rex::u32 kStart = 0x100000;

  REQUIRE(shared.RequestRange(kStart, 16 << page_size_log2));
  {
    auto lock = shared.AcquireLock();
    shared.OnPhysicalWrite({kStart + (5 << page_size_log2), 1}, true);
  }
  REQUIRE(shared.RequestRange(kStart, 16 << page_size_log2));
  CHECK(shared.uploads == 2);
  CHECK(shared.pages == 17);
  REQUIRE(shared.recorded.size() == 2);
  CHECK(shared.recorded[1] == std::pair<rex::u32, rex::u32>((kStart >> page_size_log2) + 5, 1));
}

REX_TEST_CASE_METHOD(Fixture, "Disjoint ranges sharing pages upload each page once",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  shared.record = true;
  const rex::u32 page_size_log2 = shared.PageSizeLog2();
  const rex::u32 page_size = rex::u32{1} << page_size_log2;
  constexpr rex::u32 kStart = 0x100000;
  // Three ranges in page 0, one crossing into page 1, one more in page 1 and one in page 4.
  const std::vector<std::pair<rex::u32, rex::u32>> ranges = {
      {kStart + 0x10, 0x10},
      {kStart + 0x100, 0x10},
      {kStart + 0x200, 0x10},
      {kStart + page_size - 0x10, 0x20},
      {kStart + page_size + 0x100, 0x10},
      {kStart + 4 * page_size, 0x10},
  };
  REQUIRE(shared.RequestRanges(ranges.data(), ranges.size()));
  const rex::u32 first_page = kStart >> page_size_log2;
  CHECK(shared.recorded ==
        std::vector<std::pair<rex::u32, rex::u32>>{{first_page, 2}, {first_page + 4, 1}});
  CHECK(shared.uploads == 1);
  CHECK(shared.pages == 3);
}

REX_TEST_CASE_METHOD(Fixture,
                     "An all-valid RequestRange stays valid while a neighbor page is invalidated",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);
  const rex::u32 page_size_log2 = shared.PageSizeLog2();
  constexpr rex::u32 kStart = 0x100000;
  const rex::u32 length = 2 << page_size_log2;
  // The neighbor page shares the 64-page word of valid bits with the requested pages.
  const rex::PhysicalRange neighbor{kStart + (8 << page_size_log2), 1};

  REQUIRE(shared.RequestRange(kStart, length));
  {
    auto lock = shared.AcquireLock();
    shared.OnPhysicalWrite(neighbor, true);
  }
  const rex::u64 locks = title.GetWriteWatchLockCount();
  REQUIRE(shared.RequestRange(kStart, length));
  CHECK(title.GetWriteWatchLockCount() == locks);
  CHECK(shared.uploads == 1);

  std::atomic<bool> stop = false;
  std::atomic<rex::u64> writes = 0;
  std::thread writer([&] {
    while (!stop.load(std::memory_order_acquire)) {
      auto lock = shared.AcquireLock();
      shared.OnPhysicalWrite(neighbor, true);
      writes.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const bool started = WaitFor([&] { return writes.load(std::memory_order_relaxed) != 0; });
  // Keep requesting until enough writes have landed during the requests.
  const rex::u64 writes_before = writes.load(std::memory_order_relaxed);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  int requests = 0;
  int failed = 0;
  while (requests < 10000 || (writes.load(std::memory_order_relaxed) - writes_before < 100 &&
                              std::chrono::steady_clock::now() < deadline)) {
    failed += shared.RequestRange(kStart, length) ? 0 : 1;
    ++requests;
  }
  const rex::u64 writes_during = writes.load(std::memory_order_relaxed) - writes_before;
  stop.store(true, std::memory_order_release);
  writer.join();
  REQUIRE(started);
  CHECK(writes_during > 0);
  CHECK(failed == 0);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "An all-valid RequestRanges takes no write-watch lock",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  // Overlapping, adjacent and empty ranges.
  const std::pair<rex::u32, rex::u32> ranges[] = {
      {0x110000, 0x10000}, {0x100000, 0x10000}, {0x108000, 0x10000}, {0x400000, 0}};
  REQUIRE(shared.RequestRanges(ranges, std::size(ranges)));
  CHECK(shared.uploads == 1);
  const rex::u64 locks = title.GetWriteWatchLockCount();
  REQUIRE(shared.RequestRanges(ranges, std::size(ranges)));
  CHECK(title.GetWriteWatchLockCount() == locks);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "RequestRanges fails for an out-of-bounds range after a valid one",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  constexpr rex::u32 kSize = rex::gpu::SharedMemory::kBufferSize;

  REQUIRE(shared.RequestRange(0x100000, 0x10000));
  const std::pair<rex::u32, rex::u32> ranges[] = {{0x100000, 0x10000}, {kSize - 0x1000, 0x2000}};
  CHECK_FALSE(shared.RequestRanges(ranges, std::size(ranges)));
  CHECK(shared.uploads == 1);
}

namespace {

struct WaitRings {
  rex::u32 first = 0;
  rex::u32 first_count = 0;
  rex::u32 second = 0;
  rex::u32 second_count = 0;
  rex::u32 gate = 0;
  rex::u32 reached_marker = 0;
  rex::u32 first_marker = 0;
  rex::u32 second_marker = 0;
};

constexpr rex::u32 kReachedValue = 0x0F0F0F0F;

// The first ring stores a reached marker, waits on memory the second step writes, then stores a
// marker. The second ring only stores a marker. The processor runs a ring up to its write pointer
// before it applies a pending ring change, so once the reached marker is stored the processor is
// in the wait.
WaitRings BuildWaitRings(rex::kernel::GuestAddressSpace& memory) {
  const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
  WaitRings rings;
  const rex::u32 base = memory.GetPhysicalAddress(block);
  rings.first = base;
  rings.second = base + 0x400;
  rings.gate = base + 0x1200;
  rings.first_marker = base + 0x1100;
  rings.second_marker = base + 0x1104;
  rings.reached_marker = base + 0x1108;
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  const rex::u32 first[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.reached_marker | swap,
      kReachedValue,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x13,
      rings.gate | swap,
      1,
      0xFFFFFFFF,
      0x0A,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.first_marker | swap,
      0x11111111,
  };
  const rex::u32 second[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.second_marker | swap,
      0x22222222,
  };
  rings.first_count = static_cast<rex::u32>(std::size(first));
  rings.second_count = static_cast<rex::u32>(std::size(second));
  for (rex::u32 i = 0; i < rings.first_count; ++i) {
    Put(memory, rings.first + i * 4, first[i]);
  }
  for (rex::u32 i = 0; i < rings.second_count; ++i) {
    Put(memory, rings.second + i * 4, second[i]);
  }
  return rings;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "a ring buffer set up while the processor waits on memory does not block the "
                     "caller",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  driver.InitializeRingBuffer(rings.first, 9);
  driver.WriteRegister(kWritePointerRegister, rings.first_count);
  REQUIRE(WaitFor([&] { return Get(memory, rings.reached_marker) == kReachedValue; }));

  std::atomic<bool> returned{false};
  std::thread guest([&] {
    driver.InitializeRingBuffer(rings.second, 9);
    returned.store(true);
    Put(memory, rings.gate, 1);
  });
  const bool call_returned = WaitFor([&] { return returned.load(); });
  CHECK(call_returned);
  if (!call_returned) {
    Put(memory, rings.gate, 1);
  }
  guest.join();
  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture,
                     "a ring buffer set up during a memory wait applies before the next packet",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  driver.InitializeRingBuffer(rings.first, 9);
  driver.WriteRegister(kWritePointerRegister, rings.first_count);
  REQUIRE(WaitFor([&] { return Get(memory, rings.reached_marker) == kReachedValue; }));

  driver.InitializeRingBuffer(rings.second, 9);
  driver.WriteRegister(kWritePointerRegister, rings.second_count);
  Put(memory, rings.gate, 1);

  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));
  CHECK(WaitFor([&] { return Get(memory, rings.second_marker) == 0x22222222; }));

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "IsRangeValid is false for a requested range after a CPU write",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  REQUIRE(title.listeners.size() == 1);

  constexpr rex::u32 kWritten = 0x100000;
  constexpr rex::u32 kUntouched = 0x200000;
  constexpr rex::u32 kNeverRequested = 0x300000;
  constexpr rex::u32 kLength = 0x10000;
  REQUIRE(shared.RequestRange(kWritten, kLength));
  REQUIRE(shared.RequestRange(kUntouched, kLength));

  {
    auto lock = shared.AcquireLock();
    CHECK(shared.IsRangeValid(lock, kWritten, kLength));
    CHECK(shared.IsRangeValid(lock, kUntouched, kLength));
    CHECK_FALSE(shared.IsRangeValid(lock, kNeverRequested, kLength));
  }

  title.listeners[0]->OnPhysicalWrite({kWritten + 0x8000, 0x10}, true);
  {
    auto lock = shared.AcquireLock();
    CHECK_FALSE(shared.IsRangeValid(lock, kWritten, kLength));
    CHECK(shared.IsRangeValid(lock, kUntouched, kLength));
  }

  REQUIRE(shared.RequestRange(kWritten, kLength));
  {
    auto lock = shared.AcquireLock();
    CHECK(shared.IsRangeValid(lock, kWritten, kLength));
  }
}

REX_TEST_CASE_METHOD(Fixture, "IsRangeGPUWritten is true for GPU written pages until a CPU write",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  const rex::u32 page = 1u << shared.PageSizeLog2();
  constexpr rex::u32 kUploaded = 0x100000;
  constexpr rex::u32 kResolved = 0x200000;
  REQUIRE(shared.RequestRange(kUploaded, 4 * page));
  shared.RangeWrittenByGPU(kResolved + page, page);

  {
    auto lock = shared.AcquireLock();
    CHECK_FALSE(shared.IsRangeGPUWritten(lock, kUploaded, 4 * page));
    CHECK(shared.IsRangeGPUWritten(lock, kResolved + page, page));
    CHECK(shared.IsRangeGPUWritten(lock, kResolved, 4 * page));
    CHECK(shared.IsRangeGPUWritten(lock, kResolved + 2 * page - 1, 2));
    CHECK_FALSE(shared.IsRangeGPUWritten(lock, kResolved, page));
    CHECK_FALSE(shared.IsRangeGPUWritten(lock, kResolved + 2 * page, page));
    CHECK_FALSE(shared.IsRangeGPUWritten(lock, kResolved + page, 0));
    CHECK_FALSE(shared.IsRangeGPUWritten(lock, rex::gpu::SharedMemory::kBufferSize, page));
  }

  title.listeners[0]->OnPhysicalWrite({kResolved + page + 0x10, 0x10}, true);
  {
    auto lock = shared.AcquireLock();
    CHECK_FALSE(shared.IsRangeGPUWritten(lock, kResolved, 4 * page));
  }
}

REX_TEST_CASE_METHOD(Fixture, "WasRangeWrittenByGPUSince tells the GPU writes after a count",
                     "[gpu][xenos][shared_memory]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  TestSharedMemory shared(title);
  const rex::u32 page = 1u << shared.PageSizeLog2();
  constexpr rex::u32 kUntouched = 0x100000;
  constexpr rex::u32 kResolved = 0x200000;
  constexpr rex::u32 kElsewhere = 0x300000;
  constexpr rex::u32 kHistorySize = 4096;
  auto written_since = [&](rex::u64 count, rex::u32 start, rex::u32 length) {
    auto lock = shared.AcquireLock();
    return shared.WasRangeWrittenByGPUSince(lock, count, start, length);
  };
  auto write_count = [&] {
    auto lock = shared.AcquireLock();
    return shared.GetGPUWriteCount(lock);
  };

  const rex::u64 before = write_count();
  shared.RangeWrittenByGPU(kResolved, page);
  const rex::u64 after = write_count();
  CHECK(after == before + 1);
  CHECK(written_since(before, kResolved, page));
  CHECK(written_since(before, kResolved - page, 2 * page));
  CHECK_FALSE(written_since(before, kResolved + page, page));
  CHECK_FALSE(written_since(before, kUntouched, page));
  CHECK_FALSE(written_since(before, kResolved, 0));
  CHECK_FALSE(written_since(after, kResolved, page));

  // A CPU write over the pages leaves the record.
  title.listeners[0]->OnPhysicalWrite({kResolved, page}, true);
  CHECK(written_since(before, kResolved, page));

  for (rex::u32 i = 1; i < kHistorySize; ++i) {
    shared.RangeWrittenByGPU(kElsewhere, page);
  }
  CHECK(written_since(before, kResolved, page));
  CHECK_FALSE(written_since(before, kUntouched, page));
  // Past the history, any range may have been written.
  shared.RangeWrittenByGPU(kElsewhere, page);
  CHECK(written_since(before, kUntouched, page));
  CHECK_FALSE(written_since(after, kUntouched, page));

  // ClearCache keeps GPU written data, as a GPU write over all of it.
  const rex::u64 before_clear = write_count();
  shared.ClearCache();
  CHECK(written_since(before_clear, kUntouched, page));
}

namespace {

// 1 << (9 + 3) bytes, 1024 dwords.
constexpr rex::u32 kPacketRingSizeLog2 = 9;
constexpr rex::u32 kPacketRingDwords = (1u << (kPacketRingSizeLog2 + 3)) / 4;

constexpr rex::u32 kShaderConstant =
    std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + 8;

// Packets written one after another into a ring, wrapping at its end. Run hands the new packets
// to the processor and waits until it executed them.
class PacketRing {
 public:
  PacketRing(rex::kernel::GuestAddressSpace& memory,
             rex::gpu::null::NullXenosGraphicsDriver& driver)
      : memory_(memory), driver_(driver) {
    const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
    base_ = memory.GetPhysicalAddress(block);
    driver.InitializeRingBuffer(base_, kPacketRingSizeLog2);
  }

  /** Guest memory after the ring, for the packets to store to. */
  rex::u32 Results() const { return base_ + 0x1000; }

  void Append(std::initializer_list<rex::u32> packets) {
    for (const rex::u32 packet : packets) {
      Put(memory_, base_ + (position_ % kPacketRingDwords) * 4, packet);
      ++position_;
    }
  }

  /** Appends type 2 packets until `position` dwords from the start of the ring. */
  void PadTo(rex::u32 position) {
    while (position_ < position) {
      Append({rex::xenos::BuildPacketType2()});
    }
  }

  /** Stores the register `index` at Results() + 4 * `slot`. */
  void ReadBack(rex::u32 index, rex::u32 slot) {
    Append({rex::xenos::BuildPacketType3(rex::xenos::PM4_REG_TO_MEM, 2), index,
            (Results() + slot * 4) | std::to_underlying(rex::xenos::Endian::k8in32)});
  }

  bool Run() {
    const rex::u32 done = Results() + 0xFFC;
    const rex::u32 run = ++runs_;
    Append({rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
            done | std::to_underlying(rex::xenos::Endian::k8in32), run});
    driver_.WriteRegister(kWritePointerRegister, position_ % kPacketRingDwords);
    return WaitFor([&] { return Get(memory_, done) == run; });
  }

  rex::u32 Result(rex::u32 slot) const { return Get(memory_, Results() + slot * 4); }

 private:
  rex::kernel::GuestAddressSpace& memory_;
  rex::gpu::null::NullXenosGraphicsDriver& driver_;
  rex::u32 base_ = 0;
  rex::u32 position_ = 0;
  rex::u32 runs_ = 0;
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "a type 0 packet writes consecutive registers", "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  PacketRing ring(memory, driver);
  ring.Append({rex::xenos::BuildPacketType0(kShaderConstant, 4), 1, 2, 3, 4});
  for (rex::u32 i = 0; i < 4; ++i) {
    ring.ReadBack(kShaderConstant + i, i);
  }
  REQUIRE(ring.Run());
  for (rex::u32 i = 0; i < 4; ++i) {
    CHECK(ring.Result(i) == i + 1);
  }

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "a one register type 0 packet writes every value to one register",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  PacketRing ring(memory, driver);
  ring.Append({rex::xenos::BuildPacketType0(kShaderConstant + 1, 1), 5});
  ring.Append({rex::xenos::BuildPacketType0(kShaderConstant, 3, true), 7, 8, 9});
  ring.ReadBack(kShaderConstant, 0);
  ring.ReadBack(kShaderConstant + 1, 1);
  REQUIRE(ring.Run());
  CHECK(ring.Result(0) == 9);
  CHECK(ring.Result(1) == 5);

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "a type 0 packet across the end of the ring writes every register",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  PacketRing ring(memory, driver);
  // Run appends three dwords, so the header lands four dwords before the end and the last value
  // wraps.
  ring.PadTo(kPacketRingDwords - 7);
  REQUIRE(ring.Run());
  ring.Append({rex::xenos::BuildPacketType0(kShaderConstant, 4), 1, 2, 3, 4});
  for (rex::u32 i = 0; i < 4; ++i) {
    ring.ReadBack(kShaderConstant + i, i);
  }
  REQUIRE(ring.Run());
  for (rex::u32 i = 0; i < 4; ++i) {
    CHECK(ring.Result(i) == i + 1);
  }

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture,
                     "a type 0 packet that ends at the end of the ring writes every register",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  PacketRing ring(memory, driver);
  // Run appends three dwords, so the header lands five dwords before the end and the last value
  // is the last dword of the ring.
  ring.PadTo(kPacketRingDwords - 8);
  REQUIRE(ring.Run());
  ring.Append({rex::xenos::BuildPacketType0(kShaderConstant, 4), 1, 2, 3, 4});
  for (rex::u32 i = 0; i < 4; ++i) {
    ring.ReadBack(kShaderConstant + i, i);
  }
  REQUIRE(ring.Run());
  for (rex::u32 i = 0; i < 4; ++i) {
    CHECK(ring.Result(i) == i + 1);
  }

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "a type 0 packet past the register file keeps extended registers",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  constexpr auto kFirst = static_cast<rex::u32>(rex::xenos::RegisterFile::kRegisterCount - 2);
  PacketRing ring(memory, driver);
  ring.Append({rex::xenos::BuildPacketType0(kFirst, 4), 1, 2, 3, 4});
  for (rex::u32 i = 0; i < 4; ++i) {
    ring.ReadBack(kFirst + i, i);
  }
  REQUIRE(ring.Run());
  for (rex::u32 i = 0; i < 4; ++i) {
    CHECK(ring.Result(i) == i + 1);
  }

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "a scratch register in a type 0 range is written back to memory",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  constexpr rex::u32 kScratch0 = std::to_underlying(rex::xenos::Register::SCRATCH_REG0);
  PacketRing ring(memory, driver);
  const rex::u32 scratch = ring.Results() + 0x800;
  ring.Append(
      {rex::xenos::BuildPacketType0(std::to_underlying(rex::xenos::Register::SCRATCH_ADDR), 1),
       scratch});
  ring.Append(
      {rex::xenos::BuildPacketType0(std::to_underlying(rex::xenos::Register::SCRATCH_UMSK), 1), 1});
  ring.Append({rex::xenos::BuildPacketType0(kScratch0 - 1, 3), 0x11, 0x22, 0x33});
  REQUIRE(ring.Run());
  CHECK(Get(memory, scratch) == 0x22);

  driver.DetachTitle();
  driver.Shutdown();
}

namespace {

struct WritebackRing {
  rex::u32 base = 0;
  rex::u32 dwords = 0;
  rex::u32 writeback = 0;
  rex::u32 target = 0;
};

// A ring with room for 1024 dwords, the write-back address and the MEM_WRITE targets.
WritebackRing AllocateWritebackRing(rex::kernel::GuestAddressSpace& memory, rex::u32 size_log2) {
  const rex::u32 block = memory.SystemHeapAlloc(0x2000, 0x1000, rex::kernel::kSystemHeapPhysical);
  WritebackRing ring;
  ring.base = memory.GetPhysicalAddress(block);
  ring.dwords = (1u << (size_log2 + 3)) / 4;
  ring.writeback = ring.base + 0x1000;
  ring.target = ring.base + 0x1100;
  return ring;
}

// Writes `count` three-dword MEM_WRITE packets from dword `first`, wrapping at the ring end.
void PutMemWrites(rex::kernel::GuestAddressSpace& memory, const WritebackRing& ring, rex::u32 first,
                  rex::u32 count) {
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  for (rex::u32 i = 0; i < count; ++i) {
    const rex::u32 packet[] = {rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
                               (ring.target + (i % 64) * 4) | swap, i};
    for (rex::u32 j = 0; j < 3; ++j) {
      Put(memory, ring.base + ((first + i * 3 + j) % ring.dwords) * 4, packet[j]);
    }
  }
}

std::vector<rex::u32> WritebackValues(FakeTitleContext& title, rex::u32 address) {
  std::vector<rex::u32> values;
  for (const auto& store : title.GetStores()) {
    if (store.address == address) {
      values.push_back(store.value);
    }
  }
  return values;
}

// Runs 40 MEM_WRITE packets, 120 dwords, in one burst and returns the write-back stores.
std::vector<rex::u32> RunMemWrites(rex::u32 block_size_log2) {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));
  const WritebackRing ring = AllocateWritebackRing(memory, 9);
  PutMemWrites(memory, ring, 0, 40);
  driver.InitializeRingBuffer(ring.base, 9);
  driver.EnableReadPointerWriteBack(ring.writeback, block_size_log2);
  REQUIRE(WaitFor([&] { return !WritebackValues(title, ring.writeback).empty(); }));
  driver.WriteRegister(kWritePointerRegister, 120);
  CHECK(WaitFor([&] { return Get(memory, ring.writeback) == 120; }));
  driver.DetachTitle();
  driver.Shutdown();
  return WritebackValues(title, ring.writeback);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "the read pointer is written back every RB_BLKSZ block of a burst",
                     "[gpu][xenos]") {
  // Block log2 4 is 16 quadwords, 32 dwords: each store is at the first packet end 32 dwords on.
  CHECK(RunMemWrites(4) == std::vector<rex::u32>{0, 33, 66, 99, 120});
}

REX_TEST_CASE_METHOD(Fixture, "a burst shorter than RB_BLKSZ writes the read pointer back once",
                     "[gpu][xenos]") {
  CHECK(RunMemWrites(6) == std::vector<rex::u32>{0, 120});
}

REX_TEST_CASE_METHOD(Fixture, "the read pointer write-back steps across the end of the ring",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));
  // 128 dwords.
  const WritebackRing ring = AllocateWritebackRing(memory, 6);
  PutMemWrites(memory, ring, 0, 30);
  driver.InitializeRingBuffer(ring.base, 6);
  driver.EnableReadPointerWriteBack(ring.writeback, 4);
  REQUIRE(WaitFor([&] { return !WritebackValues(title, ring.writeback).empty(); }));
  driver.WriteRegister(kWritePointerRegister, 90);
  REQUIRE(WaitFor([&] { return Get(memory, ring.writeback) == 90; }));
  PutMemWrites(memory, ring, 90, 30);
  driver.WriteRegister(kWritePointerRegister, 180 % ring.dwords);
  CHECK(WaitFor([&] { return Get(memory, ring.writeback) == 180 % ring.dwords; }));
  driver.DetachTitle();
  driver.Shutdown();
  CHECK(WritebackValues(title, ring.writeback) ==
        std::vector<rex::u32>{0, 33, 66, 90, 123, 156 % 128, 180 % 128});
}

REX_TEST_CASE_METHOD(Fixture, "a new ring buffer restarts the read pointer write-back steps",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));
  const WritebackRing first = AllocateWritebackRing(memory, 9);
  PutMemWrites(memory, first, 0, 40);
  driver.InitializeRingBuffer(first.base, 9);
  driver.EnableReadPointerWriteBack(first.writeback, 4);
  driver.WriteRegister(kWritePointerRegister, 120);
  REQUIRE(WaitFor([&] { return Get(memory, first.writeback) == 120; }));
  const size_t first_stores = WritebackValues(title, first.writeback).size();

  // The write pointer stays at 120, so the new ring runs as soon as it is set up. Write-back stays
  // enabled at the same address.
  const WritebackRing second = AllocateWritebackRing(memory, 9);
  PutMemWrites(memory, second, 0, 40);
  driver.InitializeRingBuffer(second.base, 9);
  CHECK(
      WaitFor([&] { return WritebackValues(title, first.writeback).size() >= first_stores + 4; }));
  driver.DetachTitle();
  driver.Shutdown();
  const std::vector<rex::u32> values = WritebackValues(title, first.writeback);
  CHECK(std::vector<rex::u32>(values.begin() + static_cast<std::ptrdiff_t>(first_stores),
                              values.end()) == std::vector<rex::u32>{33, 66, 99, 120});
}

namespace {

// MEM_WRITE of the reached marker at dwords 0-2, a NOP up to dword `wait`, a WAIT_REG_MEM on the
// gate at `wait` to `wait` + 5, then `tail` MEM_WRITEs of the first marker. Returns the dword
// count.
rex::u32 BuildGateRing(rex::kernel::GuestAddressSpace& memory, const WaitRings& rings,
                       rex::u32 wait, rex::u32 tail) {
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  std::vector<rex::u32> packets = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.reached_marker | swap,
      kReachedValue,
  };
  if (wait > 3) {
    packets.push_back(rex::xenos::BuildPacketType3(rex::xenos::PM4_NOP, wait - 4));
    packets.resize(wait, 0);
  }
  packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
                                 0x13, rings.gate | swap, 1, 0xFFFFFFFF, 0x0A});
  for (rex::u32 i = 0; i < tail; ++i) {
    packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
                                   rings.first_marker | swap, 0x11111111});
  }
  for (size_t i = 0; i < packets.size(); ++i) {
    Put(memory, rings.first + static_cast<rex::u32>(i) * 4, packets[i]);
  }
  return static_cast<rex::u32>(packets.size());
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "a WAIT_REG_MEM writes the read pointer back before it waits, so a guest that "
                     "waits for ring space can release it",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  const rex::u32 count = BuildGateRing(memory, rings, 40, 1);
  const rex::u32 writeback = rings.first + 0x1300;
  driver.InitializeRingBuffer(rings.first, 9);
  driver.EnableReadPointerWriteBack(writeback, 4);
  REQUIRE(WaitFor([&] { return !WritebackValues(title, writeback).empty(); }));
  driver.WriteRegister(kWritePointerRegister, count);

  // The guest frees ring space only once the processor has read past the wait, dword 46.
  const bool released = WaitFor([&] { return Get(memory, writeback) >= 46; });
  CHECK(released);
  CHECK(Get(memory, writeback) >= 46);
  Put(memory, rings.gate, 1);
  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture,
                     "a WAIT_REG_MEM in an indirect buffer writes the read pointer back only up to "
                     "the INDIRECT_BUFFER packet",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  const rex::u32 list = rings.first + 0x1400;
  const rex::u32 list_packets[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.reached_marker | swap,
      kReachedValue,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x13,
      rings.gate | swap,
      1,
      0xFFFFFFFF,
      0x0A,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.second_marker | swap,
      0x22222222,
  };
  for (rex::u32 i = 0; i < std::size(list_packets); ++i) {
    Put(memory, list + i * 4, list_packets[i]);
  }
  // A NOP to dword 40, the INDIRECT_BUFFER at 40-42, then a MEM_WRITE at 43-45.
  std::vector<rex::u32> packets = {rex::xenos::BuildPacketType3(rex::xenos::PM4_NOP, 39)};
  packets.resize(40, 0);
  packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_INDIRECT_BUFFER, 2),
                                 list, static_cast<rex::u32>(std::size(list_packets)),
                                 rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
                                 rings.first_marker | swap, 0x11111111});
  for (size_t i = 0; i < packets.size(); ++i) {
    Put(memory, rings.first + static_cast<rex::u32>(i) * 4, packets[i]);
  }
  const auto count = static_cast<rex::u32>(packets.size());
  const rex::u32 writeback = rings.first + 0x1300;
  driver.InitializeRingBuffer(rings.first, 9);
  // Block log2 6 is 128 dwords, so only the wait writes back inside the burst.
  driver.EnableReadPointerWriteBack(writeback, 6);
  REQUIRE(WaitFor([&] { return !WritebackValues(title, writeback).empty(); }));
  driver.WriteRegister(kWritePointerRegister, count);

  REQUIRE(WaitFor([&] { return WritebackValues(title, writeback).size() >= 2; }));
  CHECK(WritebackValues(title, writeback)[1] == 40);
  CHECK(Get(memory, rings.second_marker) != 0x22222222);
  Put(memory, rings.gate, 1);
  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));
  CHECK(WaitFor([&] { return Get(memory, writeback) == count; }));
  CHECK(Get(memory, rings.second_marker) == 0x22222222);

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture,
                     "a WAIT_REG_MEM at the end of the ring writes back the write pointer while it "
                     "waits",
                     "[gpu][xenos]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const WaitRings rings = BuildWaitRings(memory);
  const rex::u32 count = BuildGateRing(memory, rings, 3, 0);
  const rex::u32 writeback = rings.first + 0x1300;
  driver.InitializeRingBuffer(rings.first, 9);
  driver.EnableReadPointerWriteBack(writeback, 6);
  REQUIRE(WaitFor([&] { return !WritebackValues(title, writeback).empty(); }));
  driver.WriteRegister(kWritePointerRegister, count);
  REQUIRE(WaitFor([&] { return Get(memory, rings.reached_marker) == kReachedValue; }));

  // The processor is still blocked in the wait, yet the read pointer equals the write pointer.
  CHECK(WaitFor([&] { return Get(memory, writeback) == count; }));
  Put(memory, rings.gate, 1);

  driver.DetachTitle();
  driver.Shutdown();
}

namespace {

constexpr rex::u32 kVCounterRegister =
    static_cast<rex::u32>(rex::xenos::Register::D1MODE_V_COUNTER);

// Reads D1MODE_V_COUNTER for about a quarter second and returns every distinct value seen.
std::vector<rex::u32> ReadVCounterValues(bool scanout, const rex::VideoMode& mode) {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.v_counter_scanout.Set(scanout));
  rex::TitleInfo info;
  info.video_mode = mode;
  REQUIRE(driver.AttachTitle(info, title, title, title));

  std::vector<rex::u32> values;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (std::chrono::steady_clock::now() < deadline) {
    const rex::u32 value = driver.ReadRegister(kVCounterRegister);
    if (std::find(values.begin(), values.end(), value) == values.end()) {
      values.push_back(value);
    }
    std::this_thread::yield();
  }
  driver.DetachTitle();
  REQUIRE(driver.v_counter_scanout.Reset());
  driver.Shutdown();
  return values;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "D1MODE_V_COUNTER reads the first blank line by default",
                     "[gpu][xenos][vblank]") {
  const std::vector<rex::u32> values = ReadVCounterValues(false, rex::VideoMode{});
  CHECK(values == std::vector<rex::u32>{720});
}

REX_TEST_CASE_METHOD(Fixture, "D1MODE_V_COUNTER runs through the frame with scanout",
                     "[gpu][xenos][vblank]") {
  const rex::VideoMode mode{720, 576, 50.0f};
  const std::vector<rex::u32> values = ReadVCounterValues(true, mode);
  CAPTURE(values);
  for (const rex::u32 value : values) {
    CHECK(value < 625);
  }
  // Twelve frames pass at 50 Hz; reads land on many lines, active and blank.
  CHECK(values.size() > 20);
  CHECK(std::any_of(values.begin(), values.end(), [](rex::u32 v) { return v < 576; }));
}

REX_TEST_CASE_METHOD(Fixture, "a register WAIT_REG_MEM sees D1MODE_V_COUNTER run with scanout",
                     "[gpu][xenos][vblank]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.v_counter_scanout.Set(true));
  rex::TitleInfo info;
  info.video_mode = rex::VideoMode{720, 576, 50.0f};
  REQUIRE(driver.AttachTitle(info, title, title, title));

  // Wait for a blank line, then for an early active line, then store the marker.
  const WaitRings rings = BuildWaitRings(memory);
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  const rex::u32 packets[] = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x05,
      kVCounterRegister,
      600,
      0xFFF,
      0x0A,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x01,
      kVCounterRegister,
      100,
      0xFFF,
      0x0A,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.first_marker | swap,
      0x11111111,
  };
  for (rex::u32 i = 0; i < std::size(packets); ++i) {
    Put(memory, rings.first + i * 4, packets[i]);
  }
  driver.InitializeRingBuffer(rings.first, 9);
  driver.WriteRegister(kWritePointerRegister, static_cast<rex::u32>(std::size(packets)));

  CHECK(WaitFor([&] { return Get(memory, rings.first_marker) == 0x11111111; }));

  driver.DetachTitle();
  REQUIRE(driver.v_counter_scanout.Reset());
  driver.Shutdown();
}

namespace {

constexpr rex::u32 kHsioAlignerRegister =
    static_cast<rex::u32>(rex::xenos::Register::RB_HSIO_INTERFACE_ALIGNER_VALUE);
constexpr rex::u32 kBcControlRegister = static_cast<rex::u32>(rex::xenos::Register::RB_BC_CONTROL);

}  // namespace

REX_TEST_CASE("RB_HSIO_INTERFACE_ALIGNER_VALUE is a known register that reads the trained value",
              "[gpu][xenos][registers]") {
  CHECK(kHsioAlignerRegister == 0x0F2Du);
  const auto* info = rex::xenos::RegisterFile::GetRegisterInfo(kHsioAlignerRegister);
  REQUIRE(info != nullptr);
  CHECK(std::string_view(info->name) == "RB_HSIO_INTERFACE_ALIGNER_VALUE");
  CHECK(rex::xenos::ReadConstantRegister(kHsioAlignerRegister) == 0x00BBBBBBu);
  CHECK(rex::xenos::ReadFixedRegister(kHsioAlignerRegister, rex::VideoMode{1280, 720, 60.0f}) ==
        0x00BBBBBBu);
  // Each of the six mux selects has its override bit set and value 3; bits 24-31 stay clear.
  for (rex::u32 shift = 0; shift < 24; shift += 4) {
    CHECK(((rex::xenos::kHsioInterfaceAlignerValue >> shift) & 0xF) == 0xBu);
  }
  CHECK((rex::xenos::kHsioInterfaceAlignerValue >> 24) == 0u);
  // Registers that follow the display mode are not constant.
  CHECK_FALSE(rex::xenos::ReadConstantRegister(kVCounterRegister));
  CHECK_FALSE(rex::xenos::ReadConstantRegister(
      static_cast<rex::u32>(rex::xenos::Register::AVIVO_D1MODE_VIEWPORT_SIZE)));
}

REX_TEST_CASE_METHOD(Fixture,
                     "RB_HSIO_INTERFACE_ALIGNER_VALUE reads the trained value after a write",
                     "[gpu][xenos][registers]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  rex::TitleInfo info;
  info.video_mode = rex::VideoMode{1280, 720, 60.0f};
  REQUIRE(driver.AttachTitle(info, title, title, title));

  CHECK(driver.ReadRegister(kHsioAlignerRegister) == 0x00BBBBBBu);
  driver.WriteRegister(kHsioAlignerRegister, 0x12345678);
  CHECK(driver.ReadRegister(kHsioAlignerRegister) == 0x00BBBBBBu);
  driver.WriteRegister(kBcControlRegister, 0);
  CHECK(driver.ReadRegister(kBcControlRegister) == 0x0000200Eu);

  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture,
                     "REG_TO_MEM and WAIT_REG_MEM read constant registers as the CPU reads them",
                     "[gpu][xenos][registers]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  rex::TitleInfo info;
  info.video_mode = rex::VideoMode{1280, 720, 60.0f};
  REQUIRE(driver.AttachTitle(info, title, title, title));

  // Overwrite both registers from the ring, copy them out, wait on the aligner value, then mark.
  const WaitRings rings = BuildWaitRings(memory);
  const auto swap = std::to_underlying(rex::xenos::Endian::k8in32);
  const rex::u32 packets[] = {
      rex::xenos::BuildPacketType0(static_cast<rex::u16>(kHsioAlignerRegister), 1),
      0x12345678,
      rex::xenos::BuildPacketType0(static_cast<rex::u16>(kBcControlRegister), 1),
      0,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_REG_TO_MEM, 2),
      kHsioAlignerRegister,
      rings.first_marker | swap,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_REG_TO_MEM, 2),
      kBcControlRegister,
      rings.second_marker | swap,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x03,
      kHsioAlignerRegister,
      0x00BBBBBB,
      0xFFFFFFFF,
      0x0A,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      rings.reached_marker | swap,
      kReachedValue,
  };
  for (rex::u32 i = 0; i < std::size(packets); ++i) {
    Put(memory, rings.first + i * 4, packets[i]);
  }
  driver.InitializeRingBuffer(rings.first, 9);
  driver.WriteRegister(kWritePointerRegister, static_cast<rex::u32>(std::size(packets)));

  REQUIRE(WaitFor([&] { return Get(memory, rings.reached_marker) == kReachedValue; }));
  CHECK(Get(memory, rings.first_marker) == 0x00BBBBBBu);
  CHECK(Get(memory, rings.second_marker) == 0x0000200Eu);

  driver.DetachTitle();
  driver.Shutdown();
}
