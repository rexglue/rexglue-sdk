/**
 * @file        tests/unit/gpu/readback_policy_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <vector>

#include "gpu/xenos/readback_policy.h"

using namespace rex;
using namespace rex::gpu;
using namespace rex::gpu::readback;

namespace {

SlotView WrittenSlot(u32 size, u64 submission) {
  SlotView slot;
  slot.mapped = true;
  slot.size = size;
  slot.written_size = size;
  slot.submission_written = submission;
  return slot;
}

bool Contains(const std::vector<u64>& keys, u64 key) {
  return std::find(keys.begin(), keys.end(), key) != keys.end();
}

}  // namespace

REX_TEST_CASE("The legacy readback resolve bool selects fast mode", "[gpu]") {
  REQUIRE(SelectResolveMode(ReadbackResolveMode::kDisabled, false, true) ==
          ReadbackResolveMode::kFast);
  REQUIRE(SelectResolveMode(ReadbackResolveMode::kDisabled, false, false) ==
          ReadbackResolveMode::kDisabled);
  // A shared setting set to none overrides the legacy bool.
  REQUIRE(SelectResolveMode(ReadbackResolveMode::kDisabled, true, true) ==
          ReadbackResolveMode::kDisabled);
  REQUIRE(SelectResolveMode(ReadbackResolveMode::kFull, false, true) == ReadbackResolveMode::kFull);
  REQUIRE(ParseResolveMode("fast") == ReadbackResolveMode::kFast);
  REQUIRE(ParseResolveMode("some") == ReadbackResolveMode::kSome);
  REQUIRE(ParseResolveMode("full") == ReadbackResolveMode::kFull);
  REQUIRE(ParseResolveMode("none") == ReadbackResolveMode::kDisabled);
  REQUIRE(ParseResolveMode("bogus") == ReadbackResolveMode::kDisabled);
}

REX_TEST_CASE("On access resolve readback is planned as fast by a backend reading it back",
              "[gpu][readback]") {
  REQUIRE(ParseResolveMode("on_access") == ReadbackResolveMode::kOnAccess);
  constexpr u32 kLength = 4096;
  for (const SlotView& slot :
       {SlotView{}, WrittenSlot(kLength, 3), WrittenSlot(kLength, 6), WrittenSlot(kLength, 9)}) {
    const ResolveReadPlan on_access =
        PlanResolveRead(ReadbackResolveMode::kOnAccess, slot, kLength, 5, 9);
    const ResolveReadPlan fast = PlanResolveRead(ReadbackResolveMode::kFast, slot, kLength, 5, 9);
    CHECK(on_access.source == fast.source);
    CHECK(on_access.await_submission == fast.await_submission);
  }
}

REX_TEST_CASE("An evicted readback slot is not destroyed before its submission completes",
              "[gpu]") {
  // Written in submission 7, only 5 has completed: destroy after 7.
  REQUIRE(GetSlotRetireSubmission(7, 5) == 7);
  REQUIRE_FALSE(IsSlotWriteComplete(7, 5));
  // Completed or never written: destroy now.
  REQUIRE(GetSlotRetireSubmission(7, 7) == 0);
  REQUIRE(GetSlotRetireSubmission(7, 9) == 0);
  REQUIRE(GetSlotRetireSubmission(0, 0) == 0);
}

REX_TEST_CASE("Readback eviction removes aged entries, then the least recently used", "[gpu]") {
  std::vector<EvictionCandidate> candidates = {
      {1, 100}, {2, 30}, {3, 99}, {4, 98}, {5, 100}, {6, 97},
  };
  // Frame 100, age 60: entry 2 (frame 30) is aged out.
  std::vector<u64> evicted = SelectEvictions(candidates, 100, 8, 60);
  REQUIRE(evicted == std::vector<u64>{2});

  // A cap of 3 also drops the two least recently used of the rest (6 then 4).
  evicted = SelectEvictions(candidates, 100, 3, 60);
  REQUIRE(evicted.size() == 3);
  REQUIRE(Contains(evicted, 2));
  REQUIRE(Contains(evicted, 6));
  REQUIRE(Contains(evicted, 4));
  REQUIRE_FALSE(Contains(evicted, 1));
  REQUIRE_FALSE(Contains(evicted, 5));
  REQUIRE_FALSE(Contains(evicted, 3));

  // Early frames never underflow the age floor.
  REQUIRE(SelectEvictions(candidates, 10, 8, 60).empty());
}

REX_TEST_CASE("Fast resolve readback never reads a slot whose submission is pending", "[gpu]") {
  constexpr u32 kLength = 4096;
  constexpr u64 kCurrent = 10;

  // Previous write completed: read it without waiting.
  ResolveReadPlan plan =
      PlanResolveRead(ReadbackResolveMode::kFast, WrittenSlot(kLength, 8), kLength, 8, kCurrent);
  REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
  REQUIRE(plan.await_submission == 0);

  // Previous write submitted but pending: await that submission only.
  plan = PlanResolveRead(ReadbackResolveMode::kFast, WrittenSlot(kLength, 9), kLength, 8, kCurrent);
  REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
  REQUIRE(plan.await_submission == 9);

  // Previous write in the open submission: full await, read the new slot.
  plan = PlanResolveRead(ReadbackResolveMode::kFast, WrittenSlot(kLength, kCurrent), kLength, 8,
                         kCurrent);
  REQUIRE(plan.source == ResolveReadSource::kWrittenSlot);

  // Whatever the state, a pending previous slot is never read without an await covering it.
  for (u64 written = 1; written <= kCurrent; ++written) {
    for (u64 completed = 0; completed < kCurrent; ++completed) {
      plan = PlanResolveRead(ReadbackResolveMode::kFast, WrittenSlot(kLength, written), kLength,
                             completed, kCurrent);
      if (plan.source == ResolveReadSource::kPreviousSlot && written > completed) {
        REQUIRE(plan.await_submission >= written);
        REQUIRE(plan.await_submission < kCurrent);
      }
    }
  }
}

REX_TEST_CASE("Resolve readback misses on an empty, small or unwritten previous slot", "[gpu]") {
  constexpr u32 kLength = 4096;
  SlotView empty;
  SlotView small = WrittenSlot(kLength / 2, 3);
  SlotView unwritten = WrittenSlot(kLength, 0);
  for (const SlotView& slot : {empty, small, unwritten}) {
    REQUIRE(PlanResolveRead(ReadbackResolveMode::kFast, slot, kLength, 5, 6).source ==
            ResolveReadSource::kWrittenSlot);
    REQUIRE(PlanResolveRead(ReadbackResolveMode::kSome, slot, kLength, 5, 6).source ==
            ResolveReadSource::kWrittenSlot);
  }
  // Some copies only on a miss.
  REQUIRE(
      PlanResolveRead(ReadbackResolveMode::kSome, WrittenSlot(kLength, 3), kLength, 5, 6).source ==
      ResolveReadSource::kNone);
  // Full always awaits and reads the new slot; disabled reads nothing.
  REQUIRE(
      PlanResolveRead(ReadbackResolveMode::kFull, WrittenSlot(kLength, 3), kLength, 5, 6).source ==
      ResolveReadSource::kWrittenSlot);
  REQUIRE(PlanResolveRead(ReadbackResolveMode::kDisabled, WrittenSlot(kLength, 3), kLength, 5, 6)
              .source == ResolveReadSource::kNone);
}

REX_TEST_CASE("Memexport readback reads only a completed and large enough slot", "[gpu]") {
  REQUIRE(IsSlotReadable(WrittenSlot(256, 4), 256, 4));
  REQUIRE_FALSE(IsSlotReadable(WrittenSlot(256, 5), 256, 4));
  REQUIRE_FALSE(IsSlotReadable(WrittenSlot(128, 4), 256, 4));
  REQUIRE_FALSE(IsSlotReadable(WrittenSlot(256, 0), 256, 4));
  SlotView unmapped = WrittenSlot(256, 4);
  unmapped.mapped = false;
  REQUIRE_FALSE(IsSlotReadable(unmapped, 256, 4));
}

REX_TEST_CASE("Fast memexport readback awaits only the submission of the slot it reads",
              "[gpu][readback][memexport]") {
  constexpr u32 kLength = 256;
  constexpr u64 kCurrent = 10;

  // Completed previous output is read without a wait.
  ResolveReadPlan plan = PlanMemexportFastRead(WrittenSlot(kLength, 7), kLength, 8, kCurrent);
  REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
  REQUIRE(plan.await_submission == 0);

  // Submitted but pending: that submission only, so the open one keeps recording.
  plan = PlanMemexportFastRead(WrittenSlot(kLength, 9), kLength, 8, kCurrent);
  REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
  REQUIRE(plan.await_submission == 9);

  // Written in the open submission, or nothing usable: the slot just written, after the open one.
  SlotView small = WrittenSlot(kLength, 3);
  small.written_size = kLength / 2;
  for (const SlotView& slot :
       {WrittenSlot(kLength, kCurrent), SlotView(), small, WrittenSlot(kLength, 0)}) {
    REQUIRE(PlanMemexportFastRead(slot, kLength, 8, kCurrent).source ==
            ResolveReadSource::kWrittenSlot);
  }

  // A read never awaits the open submission for an older slot, and never reads a pending one.
  for (u64 written = 1; written <= kCurrent; ++written) {
    for (u64 completed = 0; completed < kCurrent; ++completed) {
      plan = PlanMemexportFastRead(WrittenSlot(kLength, written), kLength, completed, kCurrent);
      if (plan.source != ResolveReadSource::kPreviousSlot) {
        REQUIRE(written == kCurrent);
        continue;
      }
      REQUIRE(plan.await_submission < kCurrent);
      if (written > completed) {
        REQUIRE(plan.await_submission == written);
      } else {
        REQUIRE(plan.await_submission == 0);
      }
    }
  }
}

REX_TEST_CASE("Changed bytes readback awaits only as far as the pending copies it writes",
              "[gpu][readback][memexport]") {
  const SlotView done = WrittenSlot(64, 3);
  const u64 key = 0x8000000000000001ull, other_key = 0x8000000000000002ull;
  ChangedBytesQueue pending;
  REQUIRE(pending.GetNewestSubmission() == 0);
  REQUIRE(pending.GetAwaitSubmission(4, 0) == 0);

  pending.Push({other_key, 0, 4, 32, {{0, 32}}});
  pending.Push({key, 1, 6, 32, {{0, 32}}});
  pending.Push({other_key, 1, 7, 32, {{64, 32}}});
  pending.Push({key, 0, 9, 32, {{0, 32}}});
  REQUIRE(pending.GetNewestSubmission() == 9);
  REQUIRE(pending.GetAwaitSubmission(2, 3) == 6);
  REQUIRE(pending.GetAwaitSubmission(2, 6) == 0);
  REQUIRE(pending.GetAwaitSubmission(9, 3) == 9);

  // The other slot's copy was submitted: await its submission, not the open one.
  ChangedBytesApplyPlan plan = PlanChangedBytesApply(true, done, 64, pending, key, 1, 3, 9);
  REQUIRE_FALSE(plan.await_all);
  REQUIRE(plan.await_submission == 6);
  // Once it completes, the entries through it are written and the newer ones stay.
  REQUIRE(pending.CountReady(plan.await_submission) == 2);

  // The other slot's copy is in the open submission: only a full await covers it.
  pending.Clear();
  pending.Push({key, 1, 9, 32, {{0, 32}}});
  pending.Push({key, 0, 9, 32, {{0, 32}}});
  plan = PlanChangedBytesApply(true, WrittenSlot(64, 9), 64, pending, key, 1, 3, 9);
  REQUIRE(plan.await_all);

  // Nothing to await when the other slot is written.
  pending.Clear();
  pending.Push({key, 1, 3, 32, {{0, 32}}});
  pending.Push({key, 0, 9, 32, {{0, 32}}});
  plan = PlanChangedBytesApply(true, done, 64, pending, key, 1, 3, 9);
  REQUIRE_FALSE(plan.await_all);
  REQUIRE(plan.await_submission == 0);
  REQUIRE(plan.apply_count == 1);
}

REX_TEST_CASE("A readback slot copy is ordered after the slot's previous write", "[gpu]") {
  REQUIRE_FALSE(SlotWriteNeedsOrdering(0));
  REQUIRE(SlotWriteNeedsOrdering(1));
  REQUIRE(SlotWriteNeedsOrdering(42));
}
