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

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>

#include "fake_title_context.h"
#include "gpu_test_doubles.h"
#include "test_memory.h"

namespace {

using rex::test::FakeTitleContext;
using rex::test::TestSharedMemory;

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

/** Times body as one benchmark row and counts its calls, failures and work. */
template <typename Body>
Row TimeRow(std::string_view name, const TestSharedMemory& shared, const FakeTitleContext& title,
            Body body) {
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
  const double locks_per_call =
      row.calls ? static_cast<double>(row.work.locks) / static_cast<double>(row.calls) : 0.0;
  WARN(name << ": " << row.calls << " calls, " << row.work.uploads << " uploads, " << row.work.pages
            << " pages, " << locks_per_call << " write-watch locks per call");
  return row;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Shared memory requests of valid ranges and one invalid page",
                     "[gpu][xenos][shared_memory][benchmark]") {
  auto& memory = rex::test::GetTestMemory();
  FakeTitleContext title(memory);
  title.SetLockingWriteWatches(true);
  TestSharedMemory shared(title);

  constexpr rex::u32 kRangeCount = 16;
  constexpr rex::u32 kRangeLength = 0x10000;
  constexpr rex::u32 kInvalidPage = 0x02000000;
  const rex::u32 page_size = rex::u32{1} << shared.PageSizeLog2();
  std::vector<std::pair<rex::u32, rex::u32>> ranges;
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
