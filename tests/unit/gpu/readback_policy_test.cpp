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
#include <array>
#include <random>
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

REX_TEST_CASE("The legacy readback resolve bool selects fast mode", "[gpu][readback]") {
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

REX_TEST_CASE("An evicted readback slot is not destroyed before its submission completes",
              "[gpu][readback]") {
  // Written in submission 7, only 5 has completed: destroy after 7.
  REQUIRE(GetSlotRetireSubmission(7, 5) == 7);
  REQUIRE_FALSE(IsSlotWriteComplete(7, 5));
  // Completed or never written: destroy now.
  REQUIRE(GetSlotRetireSubmission(7, 7) == 0);
  REQUIRE(GetSlotRetireSubmission(7, 9) == 0);
  REQUIRE(GetSlotRetireSubmission(0, 0) == 0);
}

REX_TEST_CASE("Readback eviction removes aged entries, then the least recently used",
              "[gpu][readback]") {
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

REX_TEST_CASE("Fast resolve readback never reads a slot whose submission is pending",
              "[gpu][readback]") {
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

REX_TEST_CASE("Resolve readback misses on an empty, small or unwritten previous slot",
              "[gpu][readback]") {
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

REX_TEST_CASE("Memexport readback reads only a completed and large enough slot",
              "[gpu][readback]") {
  REQUIRE(IsSlotReadable(WrittenSlot(256, 4), 256, 4));
  REQUIRE_FALSE(IsSlotReadable(WrittenSlot(256, 5), 256, 4));
  REQUIRE_FALSE(IsSlotReadable(WrittenSlot(128, 4), 256, 4));
  REQUIRE_FALSE(IsSlotReadable(WrittenSlot(256, 0), 256, 4));
  SlotView unmapped = WrittenSlot(256, 4);
  unmapped.mapped = false;
  REQUIRE_FALSE(IsSlotReadable(unmapped, 256, 4));
}

REX_TEST_CASE("A readback slot copy is ordered after the slot's previous write",
              "[gpu][readback]") {
  REQUIRE_FALSE(SlotWriteNeedsOrdering(0));
  REQUIRE(SlotWriteNeedsOrdering(1));
  REQUIRE(SlotWriteNeedsOrdering(42));
}

REX_TEST_CASE("Changed bytes readback writes only the bytes the draw changed",
              "[gpu][readback][memexport]") {
  // 19 bytes: two 8 byte runs and a tail. The CPU wrote bytes 1, 9 and 17 after the snapshot.
  std::vector<u8> snapshot(19, 0x11);
  std::vector<u8> output = snapshot;
  output[2] = 0x22;   // An 8 bit export inside the first run.
  output[10] = 0x33;  // A 16 bit export in the second run.
  output[11] = 0x44;
  output[18] = 0x55;  // The tail.
  std::vector<u8> guest = snapshot;
  guest[1] = 0xA1;
  guest[9] = 0xA9;
  guest[17] = 0xB1;

  REQUIRE(CopyChangedBytes(guest.data(), snapshot.data(), output.data(), 19) == 4);
  REQUIRE(guest[1] == 0xA1);
  REQUIRE(guest[9] == 0xA9);
  REQUIRE(guest[17] == 0xB1);
  REQUIRE(guest[2] == 0x22);
  REQUIRE(guest[10] == 0x33);
  REQUIRE(guest[11] == 0x44);
  REQUIRE(guest[18] == 0x55);
  REQUIRE(guest[0] == 0x11);

  // A whole copy would have undone the CPU writes.
  std::vector<u8> whole_copy = output;
  REQUIRE(whole_copy[1] != guest[1]);

  // An unchanged range writes nothing, an empty one too.
  std::vector<u8> untouched(19, 0x77);
  REQUIRE(CopyChangedBytes(untouched.data(), snapshot.data(), snapshot.data(), 19) == 0);
  REQUIRE(untouched == std::vector<u8>(19, 0x77));
  REQUIRE(CopyChangedBytes(untouched.data(), snapshot.data(), output.data(), 0) == 0);
}

REX_TEST_CASE("Changed bytes readback matches a per byte reference at any alignment",
              "[gpu][readback][memexport]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(1);
  std::uniform_int_distribution<u32> byte(0, 3);
  for (u32 offset = 0; offset < 8; ++offset) {
    for (u32 length = 0; length <= 41; ++length) {
      std::vector<u8> snapshot(offset + length), output(offset + length), guest(offset + length);
      for (u32 i = 0; i < offset + length; ++i) {
        snapshot[i] = static_cast<u8>(byte(random));
        output[i] = static_cast<u8>(byte(random));
        guest[i] = static_cast<u8>(0x80 | byte(random));
      }
      std::vector<u8> expected = guest;
      u32 expected_written = 0;
      for (u32 i = offset; i < offset + length; ++i) {
        if (output[i] != snapshot[i]) {
          expected[i] = output[i];
          ++expected_written;
        }
      }
      REQUIRE(CopyChangedBytes(guest.data() + offset, snapshot.data() + offset,
                               output.data() + offset, length) == expected_written);
      REQUIRE(guest == expected);
    }
  }
}

REX_TEST_CASE("Changed bytes slots hold the snapshot and the output apart from whole copies",
              "[gpu][readback][memexport]") {
  REQUIRE_FALSE(CanReadBackChangedBytes(0));
  REQUIRE(CanReadBackChangedBytes(16));
  REQUIRE(CanReadBackChangedBytes(kMaxChangedBytesReadbackSize));
  REQUIRE_FALSE(CanReadBackChangedBytes(kMaxChangedBytesReadbackSize + 1));
  REQUIRE(GetChangedBytesSlotSize(16) == 32);
  REQUIRE(GetChangedBytesSlotSize(kMaxChangedBytesReadbackSize) == 512u * 1024u * 1024u);

  // Memexport keys hold a 30 bit dword base above a 32 bit size, so bit 63 is free.
  const u64 key = (u64{0x3FFFFFFF} << 32) | 0xFFFFFFFFu;
  REQUIRE(GetChangedBytesReadbackKey(key) != key);
  REQUIRE((GetChangedBytesReadbackKey(key) & ~(u64{1} << 63)) == key);
  REQUIRE(GetChangedBytesReadbackKey(0) != 0);
}

REX_TEST_CASE("Changed bytes readback plans never skip or repeat a draw's changes",
              "[gpu][readback][memexport]") {
  const SlotView empty;
  const SlotView done = WrittenSlot(64, 3);
  const SlotView pending = WrittenSlot(64, 9);
  // A slot written by the whole copy readback holds no snapshot.
  SlotView small = WrittenSlot(64, 3);
  small.written_size = 32;

  // Full mode always awaits and writes this draw, after an earlier draw not yet written.
  ChangedBytesReadPlan plan = PlanChangedBytesRead(false, empty, false, 64, 5);
  REQUIRE_FALSE(plan.apply_previous);
  REQUIRE(plan.await_and_apply_written);
  plan = PlanChangedBytesRead(false, done, true, 64, 5);
  REQUIRE_FALSE(plan.apply_previous);
  REQUIRE(plan.await_and_apply_written);
  plan = PlanChangedBytesRead(false, pending, false, 64, 5);
  REQUIRE(plan.apply_previous);
  REQUIRE(plan.await_and_apply_written);

  // Fast mode writes a completed previous draw once and leaves this one for the next draw.
  plan = PlanChangedBytesRead(true, done, false, 64, 5);
  REQUIRE(plan.apply_previous);
  REQUIRE_FALSE(plan.await_and_apply_written);
  plan = PlanChangedBytesRead(true, done, true, 64, 5);
  REQUIRE_FALSE(plan.apply_previous);
  REQUIRE_FALSE(plan.await_and_apply_written);
  // A pending previous draw is awaited and written before this one.
  plan = PlanChangedBytesRead(true, pending, false, 64, 5);
  REQUIRE(plan.apply_previous);
  REQUIRE(plan.await_and_apply_written);
  // Nothing usable in the other slot: await and write this draw.
  plan = PlanChangedBytesRead(true, empty, false, 64, 5);
  REQUIRE_FALSE(plan.apply_previous);
  REQUIRE(plan.await_and_apply_written);
  plan = PlanChangedBytesRead(true, small, false, 64, 5);
  REQUIRE_FALSE(plan.apply_previous);
  REQUIRE(plan.await_and_apply_written);
}

REX_TEST_CASE("Changed bytes readback writes every draw once and in order",
              "[gpu][readback][memexport]") {
  struct Slot {
    u64 submission = 0;
    bool applied = false;
    int draw = -1;
  };
  for (u32 seed = 1; seed <= 32; ++seed) {
    std::mt19937 random(seed);
    std::array<Slot, 2> slots;
    u32 current_index = 0;
    u64 submission_current = 1, submission_completed = 0;
    std::vector<int> applied_draws;
    const bool fast = (seed & 1) != 0;
    const int draw_count = 40;
    for (int draw = 0; draw < draw_count; ++draw) {
      // Submissions end and complete at random between draws.
      if (random() % 2) {
        ++submission_current;
      }
      const u64 lag = 1 + random() % 3;
      if (submission_current > lag) {
        submission_completed = std::max(submission_completed, submission_current - lag);
      }

      const u32 write_index = current_index, read_index = 1 - write_index;
      slots[write_index] = {submission_current, false, draw};
      SlotView previous;
      if (slots[read_index].submission) {
        previous = WrittenSlot(64, slots[read_index].submission);
      }
      const ChangedBytesReadPlan plan =
          PlanChangedBytesRead(fast, previous, slots[read_index].applied, 64, submission_completed);
      if (plan.await_and_apply_written) {
        submission_completed = submission_current;
      }
      if (plan.apply_previous) {
        REQUIRE(slots[read_index].submission <= submission_completed);
        applied_draws.push_back(slots[read_index].draw);
        slots[read_index].applied = true;
      }
      if (plan.await_and_apply_written) {
        applied_draws.push_back(slots[write_index].draw);
        slots[write_index].applied = true;
      }
      // A slot is only rewritten after its changes were written.
      REQUIRE((slots[read_index].submission == 0 || slots[read_index].applied));
      current_index = read_index;
    }
    // Every draw but at most the last is written, once and in draw order.
    REQUIRE(applied_draws.size() + 1 >= static_cast<size_t>(draw_count));
    for (size_t i = 0; i < applied_draws.size(); ++i) {
      REQUIRE(applied_draws[i] == static_cast<int>(i));
    }
    if (!fast) {
      REQUIRE(applied_draws.size() == static_cast<size_t>(draw_count));
    }
  }
}
