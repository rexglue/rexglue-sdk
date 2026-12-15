/**
 * @file        tests/unit/gpu/submission_page_tracker_test.cpp
 * @brief       Shared memory uploads recorded ahead of a submission.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <utility>
#include <vector>

#include "fake_title_context.h"
#include "gpu/xenos/submission_page_tracker.h"
#include "gpu_test_double.h"
#include "test_memory.h"

using rex::u32;
using rex::gpu::SubmissionPageTracker;

namespace {

using Ranges = std::vector<std::pair<u32, u32>>;

/** Shared memory with byte addresses given as pages. */
class Pages {
 public:
  Pages() : title_(rex::test::GetTestMemory()), memory_(title_) {}

  void BeginSubmission() { memory_.BeginSubmission(); }

  void Request(u32 page, u32 count = 1) {
    REQUIRE(memory_.RequestRange(Address(page), Address(count)));
  }
  void Request(const Ranges& pages) {
    Ranges ranges;
    for (const auto& [page, count] : pages) {
      ranges.emplace_back(Address(page), Address(count));
    }
    REQUIRE(memory_.RequestRanges(ranges.data(), ranges.size()));
  }
  void WriteByGPU(u32 page, u32 count = 1) {
    memory_.RangeWrittenByGPU(Address(page), Address(count));
  }
  void WriteByCPU(u32 page, u32 count = 1) {
    auto lock = memory_.AcquireLock();
    memory_.OnPhysicalWrite({Address(page), Address(count)}, true);
  }

  /** Whether the uploads since the last call were early. */
  std::vector<bool> TakeEarly() { return std::exchange(memory_.early, {}); }

 private:
  u32 Address(u32 page) const { return page << memory_.PageSizeLog2(); }

  rex::test::FakeTitleContext title_;
  rex::test::TestSharedMemory memory_;
};

using Early = std::vector<bool>;

}  // namespace

REX_TEST_CASE("Submission pages are marked in ranges across blocks", "[gpu][early_upload]") {
  SubmissionPageTracker tracker(1024);
  const auto is_marked = [&](u32 page, u32 count) {
    return tracker.IsAnyMarked(std::array<std::pair<u32, u32>, 1>{{{page, count}}});
  };
  CHECK_FALSE(is_marked(0, 1024));
  tracker.Mark(60, 200);
  CHECK_FALSE(is_marked(0, 60));
  CHECK(is_marked(60, 1));
  CHECK(is_marked(0, 61));
  CHECK(is_marked(128, 64));
  CHECK(is_marked(259, 1));
  CHECK_FALSE(is_marked(260, 764));
  CHECK_FALSE(is_marked(100, 0));
  // Any range is enough.
  CHECK(tracker.IsAnyMarked(Ranges{{0, 10}, {400, 2}, {200, 1}}));
  CHECK_FALSE(tracker.IsAnyMarked(Ranges{{0, 10}, {400, 2}}));
  CHECK_FALSE(tracker.IsAnyMarked(Ranges{}));
  tracker.Mark(1023, 1);
  tracker.Mark(5, 0);
  CHECK(is_marked(1023, 1));
  CHECK_FALSE(is_marked(5, 1));
  tracker.Clear();
  CHECK_FALSE(is_marked(0, 1024));
  tracker.Clear();
  tracker.Mark(0, 1024);
  CHECK(is_marked(0, 1));
  CHECK(is_marked(1023, 1));
}

REX_TEST_CASE("Uploads of pages a submission has not used are early", "[gpu][early_upload]") {
  Pages pages;
  pages.BeginSubmission();
  pages.Request(10, 4);
  pages.Request(20);
  pages.Request({{30, 2}, {40, 2}});
  CHECK(pages.TakeEarly() == Early{true, true, true});
  // Read by the commands above, then changed by the CPU.
  pages.WriteByCPU(11);
  pages.Request(11);
  CHECK(pages.TakeEarly() == Early{false});
  // Not used again in a later submission.
  pages.BeginSubmission();
  pages.WriteByCPU(11);
  pages.Request(11);
  CHECK(pages.TakeEarly() == Early{true});
}

REX_TEST_CASE("A request of valid pages counts as a use", "[gpu][early_upload]") {
  Pages pages;
  pages.BeginSubmission();
  pages.Request(10, 8);
  pages.BeginSubmission();
  CHECK(pages.TakeEarly() == Early{true});
  // Nothing to upload, one range and several.
  pages.Request(10);
  pages.Request({{12, 1}, {14, 1}});
  CHECK(pages.TakeEarly().empty());
  for (u32 page : {10u, 12u, 14u}) {
    pages.WriteByCPU(page);
    pages.Request(page);
  }
  CHECK(pages.TakeEarly() == Early{false, false, false});
  // Between them, and not requested in this submission.
  pages.WriteByCPU(13);
  pages.Request(13);
  CHECK(pages.TakeEarly() == Early{true});
  // Valid pages of a request that uploads others.
  pages.BeginSubmission();
  pages.WriteByCPU(17);
  pages.Request(15, 3);
  pages.WriteByCPU(15);
  pages.Request(15);
  CHECK(pages.TakeEarly() == Early{true, false});
}

REX_TEST_CASE("One used page keeps every upload of a request in order", "[gpu][early_upload]") {
  Pages pages;
  pages.BeginSubmission();
  pages.Request(10);
  pages.WriteByCPU(10);
  pages.Request({{10, 1}, {50, 1}});
  CHECK(pages.TakeEarly() == Early{true, false});
  // The pages that are not uploaded do not matter.
  pages.Request({{10, 1}, {60, 1}});
  CHECK(pages.TakeEarly() == Early{true});
}

REX_TEST_CASE("Uploads over pages the GPU wrote in the submission stay in order",
              "[gpu][early_upload]") {
  Pages pages;
  pages.BeginSubmission();
  pages.WriteByGPU(10, 2);
  pages.WriteByCPU(11);
  pages.Request(11);
  CHECK(pages.TakeEarly() == Early{false});
  // Written in an earlier submission.
  pages.BeginSubmission();
  pages.WriteByCPU(10);
  pages.Request(10);
  CHECK(pages.TakeEarly() == Early{true});
}

REX_TEST_CASE("Uploads are never early without tracking", "[gpu][early_upload]") {
  Pages pages;
  pages.Request(10);
  pages.Request({{20, 1}, {30, 1}});
  CHECK(pages.TakeEarly() == Early{false, false});
}
