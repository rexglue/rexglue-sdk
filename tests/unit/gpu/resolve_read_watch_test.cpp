/**
 * @file        tests/unit/gpu/resolve_read_watch_test.cpp
 * @brief       Resolve output copied into guest memory when the CPU first accesses it.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <format>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include <rex/guest.h>
#include "gpu/xenos/resolve_read_watch.h"

using rex::PhysicalRange;
using rex::PhysicalReadAccess;
using rex::u32;
using rex::gpu::ResolveReadWatch;

using Ranges = std::vector<std::vector<PhysicalRange>>;

template <>
struct Catch::StringMaker<PhysicalRange> {
  static std::string convert(const PhysicalRange& range) {
    return std::format("{{{:08X}, {:X}}}", range.address, range.length);
  }
};

namespace rex {
bool operator==(const PhysicalRange& a, const PhysicalRange& b) {
  return a.address == b.address && a.length == b.length;
}
}  // namespace rex

namespace {

constexpr u32 kBufferSize = 512 * 1024 * 1024;

/** A watch whose copies are recorded, succeeding unless told otherwise. */
struct RecordedWatch {
  Ranges copies;
  bool copy_succeeds = true;
  std::function<void()> during_copy;
  ResolveReadWatch watch{kBufferSize, [this](std::span<const PhysicalRange> ranges) {
                           copies.emplace_back(ranges.begin(), ranges.end());
                           if (during_copy) {
                             during_copy();
                           }
                           return copy_succeeds;
                         }};
};

}  // namespace

REX_TEST_CASE("A read of submitted resolve output copies the resolve's pages once",
              "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x3000, 5, true);
  CHECK(recorded.watch.HasUnsubmittedOutput());
  CHECK(recorded.watch.OnSubmitted(5).empty());
  CHECK_FALSE(recorded.watch.HasUnsubmittedOutput());
  recorded.watch.OnAccess({0x11000, 0x4000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies == Ranges{{{0x10000, 0x3000}}});
  recorded.watch.OnAccess({0x10000, 0x4000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.size() == 1);
}

REX_TEST_CASE("A read before the submission copies nothing and arms the range once it is submitted",
              "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x3000, 6, true);
  recorded.watch.OnSubmitted(5);
  recorded.watch.OnAccess({0x10000, 0x4000}, PhysicalReadAccess::kRead);
  recorded.watch.OnAccess({0x12000, 0x4000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.empty());
  CHECK(recorded.watch.OnSubmitted(6) == std::vector<PhysicalRange>{{0x10000, 0x3000}});
  CHECK(recorded.watch.OnSubmitted(7).empty());
  recorded.watch.OnAccess({0x10000, 0x4000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies == Ranges{{{0x10000, 0x3000}}});
}

REX_TEST_CASE("A later resolve takes over the pages it writes", "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x4000, 1, true);
  recorded.watch.NoteResolve(0x12000, 0x1000, 1, true);
  recorded.watch.OnSubmitted(1);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies == Ranges{{{0x10000, 0x2000}, {0x13000, 0x1000}}});
  recorded.watch.OnAccess({0x12000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies == Ranges{{{0x10000, 0x2000}, {0x13000, 0x1000}}, {{0x12000, 0x1000}}});
}

REX_TEST_CASE("A discard drops the output of its pages", "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x3000, 1, true);
  recorded.watch.OnSubmitted(1);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kDiscard);
  CHECK(recorded.copies.empty());
  recorded.watch.OnAccess({0x10000, 0x4000}, PhysicalReadAccess::kWrite);
  CHECK(recorded.copies == Ranges{{{0x11000, 0x2000}}});
}

REX_TEST_CASE("A write ahead of the copy keeps the CPU bytes of the edge page it hit",
              "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10800, 0x1000, 2, true);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kWrite);
  CHECK(recorded.copies.empty());
  CHECK(recorded.watch.OnSubmitted(2) == std::vector<PhysicalRange>{{0x10800, 0x1000}});
  recorded.watch.OnAccess({0x11000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies == Ranges{{{0x10800, 0x1800}}});
}

REX_TEST_CASE("A read of a destination asks the next resolve of it to be submitted at once",
              "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x1000, 1, true);
  CHECK_FALSE(recorded.watch.TakeSubmitRequest());
  recorded.watch.OnSubmitted(1);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  recorded.watch.NoteResolve(0x10000, 0x1000, 2, true);
  CHECK(recorded.watch.TakeSubmitRequest());
  CHECK_FALSE(recorded.watch.TakeSubmitRequest());
  // Still read recently without a read since.
  for (u32 i = 0; i < ResolveReadWatch::kReadRecentFrames; ++i) {
    recorded.watch.NoteFrame();
  }
  recorded.watch.NoteResolve(0x10000, 0x1000, 3, true);
  CHECK(recorded.watch.TakeSubmitRequest());
  recorded.watch.NoteFrame();
  recorded.watch.NoteResolve(0x10000, 0x1000, 4, true);
  CHECK_FALSE(recorded.watch.TakeSubmitRequest());
}

REX_TEST_CASE("A failed copy arms the range again", "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.copy_succeeds = false;
  recorded.watch.NoteResolve(0x10000, 0x2000, 1, true);
  recorded.watch.OnSubmitted(1);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.size() == 1);
  CHECK(recorded.watch.OnSubmitted(2) == std::vector<PhysicalRange>{{0x10000, 0x2000}});
  recorded.copy_succeeds = true;
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.size() == 2);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.size() == 2);
}

REX_TEST_CASE("Output resolved again during its copy is not taken as copied",
              "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x1000, 1, true);
  recorded.watch.OnSubmitted(1);
  recorded.during_copy = [&] {
    recorded.during_copy = nullptr;
    recorded.watch.NoteResolve(0x10000, 0x1000, 2, true);
  };
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.size() == 1);
  recorded.watch.OnSubmitted(2);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.size() == 2);
}

REX_TEST_CASE("Output outside the shared memory buffer is never copied",
              "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x1000, 1, false);
  CHECK_FALSE(recorded.watch.HasUnsubmittedOutput());
  recorded.watch.OnSubmitted(1);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.empty());
  CHECK(recorded.watch.OnSubmitted(2).empty());
}

REX_TEST_CASE("A reset forgets every resolve", "[gpu][resolve_read_watch]") {
  RecordedWatch recorded;
  recorded.watch.NoteResolve(0x10000, 0x1000, 1, true);
  recorded.watch.Reset();
  CHECK_FALSE(recorded.watch.HasUnsubmittedOutput());
  recorded.watch.OnSubmitted(1);
  recorded.watch.OnAccess({0x10000, 0x1000}, PhysicalReadAccess::kRead);
  CHECK(recorded.copies.empty());
}
