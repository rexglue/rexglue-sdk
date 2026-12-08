/**
 * @file        tests/unit/gpu/shared_memory_benchmark_test.cpp
 * @brief       Shared memory request and invalidation benchmarks with the work counted.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <rex/guest.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "benchmark_pool.h"
#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "test_memory.h"

namespace {

using rex::test::FakeTitleContext;
using rex::test::TestSharedMemory;
using rex::test::ThreadPool;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

/** Counts of the work the shared memory did, read before and after a row. */
struct Work {
  rex::u64 uploads = 0;
  rex::u64 pages = 0;
  rex::u64 locks = 0;
};

Work CountWork(const TestSharedMemory& shared, const FakeTitleContext& title) {
  return {shared.uploads, shared.pages, title.GetWriteWatchLockCount()};
}

/** The calls of one row and the work done during them. */
struct Row {
  rex::u64 calls = 0;
  rex::u64 failed = 0;
  Work work;
};

/**
 * Times body as one benchmark row and counts its calls, failures and work. report_locks is false
 * when other threads take the write-watch lock during the row.
 */
template <typename Body>
Row TimeRow(std::string_view name, const TestSharedMemory& shared, const FakeTitleContext& title,
            Body body, bool report_locks = true) {
  Row row;
  const Work before = CountWork(shared, title);
  BENCHMARK(std::string(name)) {
    ++row.calls;
    const bool ok = body();
    row.failed += ok ? 0 : 1;
    return ok;
  };
  const Work after = CountWork(shared, title);
  row.work = {after.uploads - before.uploads, after.pages - before.pages,
              after.locks - before.locks};
  if (report_locks) {
    const double locks_per_call =
        row.calls ? static_cast<double>(row.work.locks) / static_cast<double>(row.calls) : 0.0;
    WARN(name << ": " << row.calls << " calls, " << row.work.uploads << " uploads, "
              << row.work.pages << " pages, " << locks_per_call << " write-watch locks per call");
  } else {
    WARN(name << ": " << row.calls << " calls, " << row.work.uploads << " uploads, "
              << row.work.pages << " pages");
  }
  return row;
}

/** Single page watches on the first pages of a 64-page block, each with its own fired flag. */
class BlockWatches {
 public:
  static constexpr rex::u32 kPages = 64;

  BlockWatches(TestSharedMemory& shared, rex::u32 block_start)
      : shared_(shared), block_start_(block_start), page_size_log2_(shared.PageSizeLog2()) {}

  /** Watches pages 0 to count - 1 of the block. */
  void Watch(const rex::ScopeGuard& lock, rex::u32 count) {
    for (rex::u32 i = 0; i < count; ++i) {
      fired_[i] = false;
      handles_[i] = shared_.WatchMemoryRange(lock, block_start_ + (i << page_size_log2_),
                                             rex::u32{1} << page_size_log2_, &SetFired, &fired_[i],
                                             nullptr, 0);
    }
    count_ = count;
  }

  /** Removes the watches that did not fire and returns how many fired. */
  rex::u32 UnwatchUnfired(const rex::ScopeGuard& lock) {
    rex::u32 fired = 0;
    for (rex::u32 i = 0; i < count_; ++i) {
      if (fired_[i]) {
        ++fired;
      } else {
        shared_.UnwatchMemoryRange(lock, handles_[i]);
      }
    }
    count_ = 0;
    return fired;
  }

  rex::u32 FiredCount() const {
    rex::u32 fired = 0;
    for (const bool flag : fired_) {
      fired += flag ? 1 : 0;
    }
    return fired;
  }

  void ClearFired() {
    for (bool& flag : fired_) {
      flag = false;
    }
  }

 private:
  static void SetFired(void* context, void*, rex::u64, bool) {
    *static_cast<bool*>(context) = true;
  }

  TestSharedMemory& shared_;
  rex::u32 block_start_;
  rex::u32 page_size_log2_;
  bool fired_[kPages] = {};
  rex::gpu::SharedMemory::WatchHandle handles_[kPages] = {};
  rex::u32 count_ = 0;
};

/** Writes a whole watch bucket and returns how many watches of the sets were registered. */
rex::u32 CountLeftoverWatches(TestSharedMemory& shared, rex::u32 bucket_start,
                              std::initializer_list<BlockWatches*> sets) {
  constexpr rex::u32 kBucketSize = 0x400000;
  for (BlockWatches* set : sets) {
    set->ClearFired();
  }
  {
    auto lock = shared.AcquireLock();
    shared.OnPhysicalWrite({bucket_start, kBucketSize}, true);
  }
  rex::u32 leftover = 0;
  for (const BlockWatches* set : sets) {
    leftover += set->FiredCount();
  }
  return leftover;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Shared memory requests of valid ranges and one invalid page",
                     "[gpu][benchmark]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  constexpr rex::u32 kRangeCount = 16;
  constexpr rex::u32 kRangeLength = 0x10000;
  constexpr rex::u32 kInvalidPage = 0x02000000;
  const rex::u32 page_size = rex::u32{1} << shared.PageSizeLog2();
  std::vector<std::pair<rex::u32, rex::u32>> ranges;
  ranges.reserve(kRangeCount);
  for (rex::u32 i = 0; i < kRangeCount; ++i) {
    ranges.emplace_back(0x01000000 + i * 0x100000, kRangeLength);
  }
  REQUIRE(shared.RequestRanges(ranges.data(), ranges.size()));

  const auto batched = [&](rex::u32 count) {
    return [&shared, &ranges, count] { return shared.RequestRanges(ranges.data(), count); };
  };
  const auto singles = [&](rex::u32 count) {
    return [&shared, &ranges, count] {
      bool ok = true;
      for (rex::u32 i = 0; i < count; ++i) {
        ok &= shared.RequestRange(ranges[i].first, ranges[i].second);
      }
      return ok;
    };
  };

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };
  const Row valid_4 = TimeRow("RequestRanges, 4 valid 64 KiB ranges", shared, title, batched(4));
  const Row valid_4_singles =
      TimeRow("4 x RequestRange, the same ranges", shared, title, singles(4));
  const Row valid_16 = TimeRow("RequestRanges, 16 valid 64 KiB ranges", shared, title, batched(16));
  const Row valid_16_singles =
      TimeRow("16 x RequestRange, the same ranges", shared, title, singles(16));

  // The invalid page stays invalid after its upload, so every call below uploads it again.
  shared.mark_valid = false;
  const auto with_invalid = [&](rex::u32 count) {
    std::vector<std::pair<rex::u32, rex::u32>> list(ranges.begin(), ranges.begin() + count);
    list.emplace_back(kInvalidPage, page_size);
    return list;
  };
  const auto invalid_4_list = with_invalid(4);
  const auto invalid_16_list = with_invalid(16);
  const auto batched_list = [&shared](const std::vector<std::pair<rex::u32, rex::u32>>& list) {
    return [&shared, &list] { return shared.RequestRanges(list.data(), list.size()); };
  };
  const auto singles_list = [&shared](const std::vector<std::pair<rex::u32, rex::u32>>& list) {
    return [&shared, &list] {
      bool ok = true;
      for (const auto& [start, length] : list) {
        ok &= shared.RequestRange(start, length);
      }
      return ok;
    };
  };
  const Row invalid_4 = TimeRow("RequestRanges, 4 valid ranges and one invalid page", shared, title,
                                batched_list(invalid_4_list));
  const Row invalid_4_singles = TimeRow("5 x RequestRange, 4 valid ranges and one invalid page",
                                        shared, title, singles_list(invalid_4_list));
  const Row invalid_16 = TimeRow("RequestRanges, 16 valid ranges and one invalid page", shared,
                                 title, batched_list(invalid_16_list));
  const Row invalid_16_singles = TimeRow("17 x RequestRange, 16 valid ranges and one invalid page",
                                         shared, title, singles_list(invalid_16_list));

  for (const Row* row : {&valid_4, &valid_4_singles, &valid_16, &valid_16_singles}) {
    CHECK(row->failed == 0);
    CHECK(row->work.uploads == 0);
  }
  for (const Row* row : {&invalid_4, &invalid_4_singles, &invalid_16, &invalid_16_singles}) {
    CHECK(row->failed == 0);
    CHECK(row->work.uploads == row->calls);
    CHECK(row->work.pages == row->calls);
  }
  CHECK(invalid_4.work.pages * invalid_4_singles.calls ==
        invalid_4_singles.work.pages * invalid_4.calls);
  CHECK(invalid_16.work.pages * invalid_16_singles.calls ==
        invalid_16_singles.work.pages * invalid_16.calls);
}

REX_TEST_CASE_METHOD(Fixture, "Shared memory write invalidations with watched pages",
                     "[gpu][benchmark]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  // Blocks K and K + 1 share one 4 MiB watch bucket with 4 KiB and 16 KiB pages.
  constexpr rex::u32 kBucket = 0x04000000;
  const rex::u32 page_size_log2 = shared.PageSizeLog2();
  const rex::u32 page_size = rex::u32{1} << page_size_log2;
  const rex::u32 block_k = kBucket;
  const rex::u32 block_k1 = block_k + (BlockWatches::kPages << page_size_log2);
  BlockWatches watches(shared, block_k);
  BlockWatches elsewhere(shared, block_k1);

  const auto write_page_0 = [&] {
    auto lock = shared.AcquireLock();
    return shared.OnPhysicalWrite({block_k, page_size}, false).length;
  };
  const auto watch_then_unwatch = [&] {
    auto lock = shared.AcquireLock();
    watches.Watch(lock, BlockWatches::kPages);
    return watches.UnwatchUnfired(lock);
  };
  const auto watch_then_write = [&](rex::u32 count) {
    auto lock = shared.AcquireLock();
    watches.Watch(lock, count);
    shared.OnPhysicalWrite({block_k, page_size}, false);
    return watches.UnwatchUnfired(lock);
  };

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };
  BENCHMARK("OnPhysicalWrite of one page, no watches") {
    return write_page_0();
  };

  {
    auto lock = shared.AcquireLock();
    elsewhere.Watch(lock, BlockWatches::kPages);
  }
  write_page_0();
  CHECK(elsewhere.FiredCount() == 0);
  BENCHMARK("OnPhysicalWrite of one page, 64 watches elsewhere in the bucket") {
    return write_page_0();
  };
  {
    auto lock = shared.AcquireLock();
    CHECK(elsewhere.UnwatchUnfired(lock) == 0);
  }
  CHECK(CountLeftoverWatches(shared, kBucket, {&watches, &elsewhere}) == 0);

  CHECK(watch_then_unwatch() == 0);
  BENCHMARK("64 one-page watches in one block, then unwatch all") {
    return watch_then_unwatch();
  };
  CHECK(CountLeftoverWatches(shared, kBucket, {&watches, &elsewhere}) == 0);

  // With no GPU-written page in block K, the write widens to the whole block.
  CHECK(watch_then_write(BlockWatches::kPages) == 64);
  BENCHMARK("64 one-page watches in one block, no GPU-written page, then a write to page 0") {
    return watch_then_write(BlockWatches::kPages);
  };
  CHECK(CountLeftoverWatches(shared, kBucket, {&watches, &elsewhere}) == 0);

  // Page 32 is never invalidated below, so it stays GPU-written and stops the widening at page 31.
  shared.RangeWrittenByGPU(block_k + (32 << page_size_log2), page_size);
  CHECK(watch_then_write(32) == 32);
  BENCHMARK("32 one-page watches on pages 0-31, a GPU-written page at 32, then a write to page 0") {
    return watch_then_write(32);
  };
  CHECK(CountLeftoverWatches(shared, kBucket, {&watches, &elsewhere}) == 0);

  shared.SetExactWriteInvalidation(true);
  CHECK(watch_then_write(BlockWatches::kPages) == 1);
  BENCHMARK("64 one-page watches in one block, exact invalidation, then a write to page 0") {
    return watch_then_write(BlockWatches::kPages);
  };
  CHECK(CountLeftoverWatches(shared, kBucket, {&watches, &elsewhere}) == 0);
}
REX_TEST_CASE_METHOD(Fixture, "Shared memory requests while other threads take write faults",
                     "[gpu][benchmark]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  constexpr int kFaultThreads = 3;
  constexpr rex::u32 kRangeStart = 0x01000000;
  constexpr rex::u32 kRangeLength = 0x10000;
  constexpr rex::u32 kInvalidPage = 0x02000000;
  const rex::u32 page_size = rex::u32{1} << shared.PageSizeLog2();
  REQUIRE(shared.RequestRange(kRangeStart, kRangeLength));

  // Each fault thread writes one page of its own block, a 4 MiB bucket apart from the others and
  // far from the requested ranges, so no widening reaches them.
  std::atomic<bool> stop{false};
  std::array<std::atomic<rex::u64>, kFaultThreads> writes{};
  ThreadPool pool(kFaultThreads, [&](int index, rex::test::Caller*) {
    const rex::PhysicalRange page{0x10000000 + static_cast<rex::u32>(index) * 0x400000, page_size};
    std::atomic<rex::u64>& count = writes[static_cast<size_t>(index)];
    while (!stop.load(std::memory_order_acquire)) {
      auto lock = shared.AcquireLock();
      shared.OnPhysicalWrite(page, false);
      count.fetch_add(1, std::memory_order_relaxed);
    }
  });
  const rex::ScopeGuard stop_on_exit([&stop] { stop.store(true, std::memory_order_release); });

  // A contended row starts once every fault thread has taken a fault.
  const auto start_faults = [&] {
    for (std::atomic<rex::u64>& count : writes) {
      count.store(0, std::memory_order_relaxed);
    }
    stop.store(false, std::memory_order_release);
    pool.Start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (const std::atomic<rex::u64>& count : writes) {
      while (count.load(std::memory_order_relaxed) == 0 &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
    }
  };
  const auto stop_faults = [&](std::string_view row) {
    stop.store(true, std::memory_order_release);
    pool.Wait();
    std::array<rex::u64, kFaultThreads> counts{};
    for (size_t i = 0; i < counts.size(); ++i) {
      counts[i] = writes[i].load(std::memory_order_relaxed);
    }
    WARN(row << ": the fault threads wrote " << counts[0] << ", " << counts[1] << " and "
             << counts[2] << " times");
    for (const rex::u64 count : counts) {
      CHECK(count > 0);
    }
  };

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };
  const auto request_valid = [&] { return shared.RequestRange(kRangeStart, kRangeLength); };
  const Row valid = TimeRow("RequestRange, valid 64 KiB range, no faulting threads", shared, title,
                            request_valid);
  start_faults();
  const Row valid_faults = TimeRow("RequestRange, valid 64 KiB range, 3 faulting threads", shared,
                                   title, request_valid, false);
  stop_faults("RequestRange, valid 64 KiB range, 3 faulting threads");

  // The invalid page stays invalid after its upload, so every call uploads it again.
  shared.mark_valid = false;
  const auto request_invalid = [&] { return shared.RequestRange(kInvalidPage, page_size); };
  const Row invalid = TimeRow("RequestRange, one invalid page, no faulting threads", shared, title,
                              request_invalid);
  start_faults();
  const Row invalid_faults = TimeRow("RequestRange, one invalid page, 3 faulting threads", shared,
                                     title, request_invalid, false);
  stop_faults("RequestRange, one invalid page, 3 faulting threads");
  WARN("the fault threads ran together for " << pool.GetOverlap() * 100.0 << " percent of a round");

  for (const Row* row : {&valid, &valid_faults}) {
    CHECK(row->failed == 0);
    CHECK(row->work.uploads == 0);
  }
  for (const Row* row : {&invalid, &invalid_faults}) {
    CHECK(row->failed == 0);
    CHECK(row->work.uploads == row->calls);
    CHECK(row->work.pages == row->calls);
  }
}