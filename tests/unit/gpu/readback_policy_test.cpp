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

REX_TEST_CASE("Transfer resolve readback awaits a running slot copy on the transfer queue",
              "[gpu][readback]") {
  constexpr u32 kLength = 4096;
  constexpr u64 kCurrent = 10;
  const SlotView previous = WrittenSlot(kLength, 8);

  // The copy completed: read it without waiting, even before its graphics fence is checked.
  ResolveReadPlan plan =
      PlanTransferResolveRead(ReadbackResolveMode::kFast, previous, kLength, 7, kCurrent, 4, 4);
  REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
  REQUIRE(plan.await_submission == 0);
  REQUIRE_FALSE(plan.await_transfer);

  // The copy is running: await its transfer submission.
  plan = PlanTransferResolveRead(ReadbackResolveMode::kFast, previous, kLength, 7, kCurrent, 5, 4);
  REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
  REQUIRE(plan.await_submission == 5);
  REQUIRE(plan.await_transfer);

  // The copy is not submitted yet: full await, read the slot just written.
  plan = PlanTransferResolveRead(ReadbackResolveMode::kFast, WrittenSlot(kLength, kCurrent),
                                 kLength, 7, kCurrent, kTransferCopyPending, 4);
  REQUIRE(plan.source == ResolveReadSource::kWrittenSlot);
  REQUIRE_FALSE(plan.await_transfer);

  // A slot the graphics queue wrote is planned as without a transfer queue.
  for (const SlotView& slot :
       {SlotView{}, WrittenSlot(kLength, 3), WrittenSlot(kLength, 9), WrittenSlot(kLength, 10)}) {
    for (ReadbackResolveMode mode : {ReadbackResolveMode::kFast, ReadbackResolveMode::kSome,
                                     ReadbackResolveMode::kFull, ReadbackResolveMode::kOnAccess}) {
      const ResolveReadPlan transfer =
          PlanTransferResolveRead(mode, slot, kLength, 5, kCurrent, 0, 4);
      const ResolveReadPlan graphics = PlanResolveRead(mode, slot, kLength, 5, kCurrent);
      CHECK(transfer.source == graphics.source);
      CHECK(transfer.await_submission == graphics.await_submission);
      CHECK_FALSE(transfer.await_transfer);
    }
  }

  // Whatever the state, a transfer copy is never read before an await covering it.
  for (u64 transfer = 1; transfer <= 6; ++transfer) {
    for (u64 completed = 0; completed <= 6; ++completed) {
      plan = PlanTransferResolveRead(ReadbackResolveMode::kFast, previous, kLength, 7, kCurrent,
                                     transfer, completed);
      REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
      if (transfer > completed) {
        REQUIRE(plan.await_transfer);
        REQUIRE(plan.await_submission == transfer);
      } else {
        REQUIRE(plan.await_submission == 0);
      }
    }
  }
}

REX_TEST_CASE("Transfer resolve readback keeps the miss, some and full choices",
              "[gpu][readback]") {
  constexpr u32 kLength = 4096;
  SlotView small = WrittenSlot(kLength / 2, 3);
  for (const SlotView& slot : {SlotView{}, small, WrittenSlot(kLength, 0)}) {
    for (u64 transfer : {u64{2}, u64{6}, kTransferCopyPending}) {
      REQUIRE(PlanTransferResolveRead(ReadbackResolveMode::kFast, slot, kLength, 5, 6, transfer, 4)
                  .source == ResolveReadSource::kWrittenSlot);
      REQUIRE(PlanTransferResolveRead(ReadbackResolveMode::kSome, slot, kLength, 5, 6, transfer, 4)
                  .source == ResolveReadSource::kWrittenSlot);
    }
  }
  for (u64 transfer : {u64{2}, u64{6}, kTransferCopyPending}) {
    const SlotView held = WrittenSlot(kLength, 5);
    REQUIRE(PlanTransferResolveRead(ReadbackResolveMode::kSome, held, kLength, 5, 6, transfer, 4)
                .source == ResolveReadSource::kNone);
    const ResolveReadPlan full =
        PlanTransferResolveRead(ReadbackResolveMode::kFull, held, kLength, 5, 6, transfer, 4);
    REQUIRE(full.source == ResolveReadSource::kWrittenSlot);
    REQUIRE_FALSE(full.await_transfer);
    REQUIRE(
        PlanTransferResolveRead(ReadbackResolveMode::kDisabled, held, kLength, 5, 6, transfer, 4)
            .source == ResolveReadSource::kNone);
  }
}

REX_TEST_CASE("Only a read of the previous slot leaves the new output to the transfer queue",
              "[gpu][readback]") {
  REQUIRE(PlanTransferResolveWrite({ResolveReadSource::kNone, 0}) == ResolveSlotWrite::kNone);
  REQUIRE(PlanTransferResolveWrite({ResolveReadSource::kWrittenSlot, 0}) ==
          ResolveSlotWrite::kGraphics);
  REQUIRE(PlanTransferResolveWrite({ResolveReadSource::kPreviousSlot, 0}) ==
          ResolveSlotWrite::kTransfer);
  REQUIRE(PlanTransferResolveWrite({ResolveReadSource::kPreviousSlot, 5, true}) ==
          ResolveSlotWrite::kTransfer);
}

REX_TEST_CASE("A readback slot is written again only after its transfer copy", "[gpu][readback]") {
  // Running: await it. Completed or never copied: nothing to await.
  REQUIRE(GetSlotTransferAwait(5, 4) == 5);
  REQUIRE(GetSlotTransferAwait(5, 5) == 0);
  REQUIRE(GetSlotTransferAwait(0, 0) == 0);
  // Not submitted: dropped, not awaited.
  REQUIRE(GetSlotTransferAwait(kTransferCopyPending, 4) == 0);

  REQUIRE(IsSlotTransferBusy(5, 4));
  REQUIRE(IsSlotTransferBusy(kTransferCopyPending, 4));
  REQUIRE_FALSE(IsSlotTransferBusy(5, 5));
  REQUIRE_FALSE(IsSlotTransferBusy(0, 0));
}

REX_TEST_CASE("Transfer copies keep one copy per slot in push order", "[gpu][readback]") {
  TransferCopyQueue copies;
  REQUIRE(copies.empty());
  copies.Push({1, 0, 256});
  copies.Push({2, 1, 512});
  copies.Push({1, 1, 128});
  REQUIRE(copies.size() == 3);
  REQUIRE(copies.Contains(2));
  REQUIRE_FALSE(copies.Contains(3));

  // The same slot again replaces its copy and moves it to the back.
  copies.Push({1, 0, 1024});
  REQUIRE(copies.GetEntries() == std::vector<TransferCopy>{{2, 1, 512}, {1, 1, 128}, {1, 0, 1024}});

  REQUIRE(copies.Remove(2, 1));
  REQUIRE_FALSE(copies.Remove(2, 1));
  REQUIRE_FALSE(copies.Contains(2));

  REQUIRE(copies.Take() == std::vector<TransferCopy>{{1, 1, 128}, {1, 0, 1024}});
  REQUIRE(copies.empty());
}

REX_TEST_CASE("Transfer resolve readback never reads a slot before its copy completes",
              "[gpu][readback]") {
  constexpr u32 kLength = 4096;
  constexpr u64 kKey = 7;
  struct Slot {
    SlotView view;
    u64 transfer = 0;
  };
  struct InFlight {
    u64 transfer;
    u64 graphics;
  };
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 rng(11);
  for (int run = 0; run < 64; ++run) {
    Slot slots[2];
    u32 current_index = 0;
    u64 current = 1, graphics_completed = 0;
    u64 transfer_next = 1, transfer_completed = 0;
    std::vector<InFlight> in_flight;
    TransferCopyQueue pending;
    u32 transfer_reads = 0;

    // A transfer submission runs after its graphics submission.
    auto complete_transfer = [&](u64 transfer) {
      for (const InFlight& submission : in_flight) {
        if (submission.transfer <= transfer) {
          graphics_completed = std::max(graphics_completed, submission.graphics);
        }
      }
      transfer_completed = std::max(transfer_completed, transfer);
    };
    auto end_submission = [&]() {
      if (!pending.empty()) {
        const u64 transfer = transfer_next++;
        for (const TransferCopy& copy : pending.Take()) {
          slots[copy.index].transfer = transfer;
        }
        in_flight.push_back({transfer, current});
      }
      ++current;
    };

    for (int step = 0; step < 200; ++step) {
      // NOLINTNEXTLINE(bugprone-switch-missing-default-case): the cases cover the remainders
      switch (rng() % 4) {
        case 0:
        case 1: {
          const u32 w = current_index, p = 1 - current_index;
          const ResolveReadPlan plan = PlanTransferResolveRead(
              ReadbackResolveMode::kFast, slots[p].view, kLength, graphics_completed, current,
              slots[p].transfer, transfer_completed);
          const ResolveSlotWrite write = PlanTransferResolveWrite(plan);
          REQUIRE(write != ResolveSlotWrite::kNone);
          // The slot is free to write once its copy is dropped or awaited.
          if (pending.Remove(kKey, w)) {
            REQUIRE(slots[w].transfer == kTransferCopyPending);
            slots[w].transfer = 0;
          }
          if (const u64 await = GetSlotTransferAwait(slots[w].transfer, transfer_completed)) {
            complete_transfer(await);
          }
          REQUIRE_FALSE(IsSlotTransferBusy(slots[w].transfer, transfer_completed));
          slots[w].view = WrittenSlot(kLength, current);
          slots[w].transfer = 0;
          if (write == ResolveSlotWrite::kTransfer) {
            slots[w].transfer = kTransferCopyPending;
            pending.Push({kKey, w, kLength});
          }
          current_index = p;

          u32 read = w;
          if (plan.source == ResolveReadSource::kWrittenSlot) {
            end_submission();
            graphics_completed = current - 1;
          } else {
            REQUIRE(plan.source == ResolveReadSource::kPreviousSlot);
            read = p;
            if (plan.await_transfer) {
              complete_transfer(plan.await_submission);
            } else if (plan.await_submission) {
              REQUIRE(plan.await_submission < current);
              graphics_completed = std::max(graphics_completed, plan.await_submission);
            }
          }
          if (slots[read].transfer) {
            REQUIRE(slots[read].transfer != kTransferCopyPending);
            REQUIRE(slots[read].transfer <= transfer_completed);
            ++transfer_reads;
          } else {
            REQUIRE(slots[read].view.submission_written <= graphics_completed);
          }
          break;
        }
        case 2:
          end_submission();
          break;
        case 3: {
          graphics_completed += rng() % (current - graphics_completed);
          for (const InFlight& submission : in_flight) {
            if (submission.graphics <= graphics_completed && rng() % 2) {
              transfer_completed = std::max(transfer_completed, submission.transfer);
            }
          }
          break;
        }
      }
    }
    REQUIRE(transfer_reads != 0);
  }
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
  // A slot written by the whole copy readback holds no snapshot.
  SlotView small = WrittenSlot(64, 3);
  small.written_size = 32;
  const u64 key = 0x8000000000000001ull, other_key = 0x8000000000000002ull;

  // Full mode always awaits and writes every pending slot.
  ChangedBytesQueue pending;
  pending.Push({key, 0, 9, 32, {{0, 32}}});
  ChangedBytesApplyPlan plan = PlanChangedBytesApply(false, done, 64, pending, key, 1, 5, 9);
  REQUIRE(plan.await_all);

  // Fast mode with nothing usable in the other slot awaits too.
  plan = PlanChangedBytesApply(true, empty, 64, pending, key, 1, 5, 9);
  REQUIRE(plan.await_all);
  plan = PlanChangedBytesApply(true, small, 64, pending, key, 1, 5, 9);
  REQUIRE(plan.await_all);

  // Fast mode writes the completed oldest slots and leaves this draw's.
  pending.Clear();
  pending.Push({other_key, 0, 2, 32, {{0, 32}}});
  pending.Push({key, 1, 3, 32, {{0, 32}}});
  pending.Push({key, 0, 9, 32, {{0, 32}}});
  plan = PlanChangedBytesApply(true, done, 64, pending, key, 1, 5, 9);
  REQUIRE_FALSE(plan.await_all);
  REQUIRE(plan.apply_count == 2);
  // A slot behind a copy in flight is never written without awaiting its submission.
  plan = PlanChangedBytesApply(true, done, 64, pending, key, 1, 2, 9);
  REQUIRE_FALSE(plan.await_all);
  REQUIRE(plan.await_submission == 3);
  // Another key's slot in flight is left pending, in order.
  pending.Clear();
  pending.Push({other_key, 0, 8, 32, {{0, 32}}});
  pending.Push({key, 0, 9, 32, {{0, 32}}});
  plan = PlanChangedBytesApply(true, done, 64, pending, key, 1, 5, 9);
  REQUIRE_FALSE(plan.await_all);
  REQUIRE(plan.apply_count == 0);
  REQUIRE(pending.Contains(other_key));
  REQUIRE(pending.Contains(key, 0));
  REQUIRE_FALSE(pending.Contains(key, 1));
  REQUIRE(pending.TakeFront(1).front().key == other_key);
  REQUIRE(pending.size() == 1);
}

REX_TEST_CASE("Changed bytes readback never writes a draw's changes after newer data",
              "[gpu][readback][memexport]") {
  // Layouts 0 and 1 share their first range and total, so they share a slot key.
  const std::vector<std::vector<DeferredRange>> layouts = {
      {{0, 16}, {32, 16}}, {{0, 16}, {48, 16}}, {{8, 16}}, {{0, 48}}};
  struct Slot {
    std::vector<u8> data;
    u64 submission = 0;
  };
  struct Key {
    std::array<Slot, 2> slots;
    u32 current_index = 0;
  };
  for (u32 seed = 1; seed <= 64; ++seed) {
    std::mt19937 random(seed);
    std::array<u8, 64> gpu{}, guest{};
    std::array<bool, 64> gpu_written{};
    std::vector<std::pair<u64, Key>> keys;
    auto find_key = [&keys](u64 key) -> Key& {
      for (auto& entry : keys) {
        if (entry.first == key) {
          return entry.second;
        }
      }
      return keys.emplace_back(key, Key()).second;
    };
    ChangedBytesQueue pending;
    u64 submission_current = 1, submission_completed = 0;
    std::array<u8, 64> guest_before{};
    auto write = [&](size_t count) {
      for (const PendingChangedBytes& entry : pending.TakeFront(count)) {
        const Slot& slot = find_key(entry.key).slots[entry.index];
        REQUIRE(slot.submission <= submission_completed);
        WriteReadbackRanges(entry.ranges, entry.total_size, true, slot.data.data(),
                            [&](u32 address, u32) -> u8* { return guest.data() + address; });
      }
    };
    auto flush = [&]() {
      submission_completed = submission_current++;
      write(pending.size());
    };
    for (int draw = 0; draw < 60; ++draw) {
      if (random() % 2) {
        ++submission_current;
      }
      const u64 lag = random() % 3;
      if (submission_current > lag) {
        submission_completed = std::max(submission_completed, submission_current - 1 - lag);
      }
      guest_before = guest;
      const std::vector<DeferredRange>& ranges = layouts[random() % layouts.size()];
      u32 total = 0;
      for (const DeferredRange& range : ranges) {
        total += range.length;
      }
      // The export writes some bytes of its ranges, always to a newer value.
      auto run_export = [&]() {
        for (const DeferredRange& range : ranges) {
          for (u32 i = range.address; i < range.address + range.length; ++i) {
            if (random() % 4 == 0) {
              gpu[i] = static_cast<u8>(gpu[i] + 1);
              gpu_written[i] = true;
            }
          }
        }
      };
      // A quarter of the draws use the whole copy path, as with the setting off.
      if (random() % 4 == 0) {
        run_export();
        flush();
        for (const DeferredRange& range : ranges) {
          std::copy_n(gpu.begin() + range.address, range.length, guest.begin() + range.address);
        }
      } else {
        const u64 key = GetChangedBytesReadbackKey(ranges.front().address | (u64{total} << 32));
        Key& slots = find_key(key);
        const u32 write_index = slots.current_index, read_index = 1 - write_index;
        // The slot a snapshot goes into is never pending.
        REQUIRE_FALSE(pending.Contains(key, write_index));
        Slot& slot = slots.slots[write_index];
        slot.data.assign(size_t{total} * 2, 0);
        u32 offset = 0;
        for (const DeferredRange& range : ranges) {
          std::copy_n(gpu.begin() + range.address, range.length, slot.data.begin() + offset);
          offset += range.length;
        }
        run_export();
        for (const DeferredRange& range : ranges) {
          std::copy_n(gpu.begin() + range.address, range.length, slot.data.begin() + offset);
          offset += range.length;
        }
        slot.submission = submission_current;
        pending.Push({key, write_index, submission_current, total, ranges});
        SlotView previous;
        if (slots.slots[read_index].submission) {
          previous = WrittenSlot(total * 2, slots.slots[read_index].submission);
        }
        const ChangedBytesApplyPlan plan =
            PlanChangedBytesApply((seed & 1) != 0, previous, total * 2, pending, key, read_index,
                                  submission_completed, submission_current);
        slots.current_index = read_index;
        if (plan.await_all) {
          flush();
        } else if (plan.await_submission) {
          // Only a submitted copy is awaited alone.
          REQUIRE(plan.await_submission < submission_current);
          submission_completed = std::max(submission_completed, plan.await_submission);
          write(pending.CountReady(submission_completed));
          REQUIRE_FALSE(pending.Contains(key, read_index));
        } else {
          write(plan.apply_count);
        }
      }
      // Guest bytes only move forward, toward what the GPU holds.
      for (size_t i = 0; i < gpu.size(); ++i) {
        REQUIRE(guest[i] >= guest_before[i]);
        REQUIRE(guest[i] <= gpu[i]);
      }
    }
    flush();
    for (size_t i = 0; i < gpu.size(); ++i) {
      if (gpu_written[i]) {
        REQUIRE(guest[i] == gpu[i]);
      }
    }
  }
}

REX_TEST_CASE("Staged memexport readback is written at the sync points its stages ask for",
              "[gpu][readback][memexport]") {
  REQUIRE(IsDeferredExportAwaited(false, true, false));
  REQUIRE(IsDeferredExportAwaited(true, true, false));
  REQUIRE(IsDeferredExportAwaited(true, false, true));
  REQUIRE_FALSE(IsDeferredExportAwaited(true, false, false));
  REQUIRE_FALSE(IsDeferredExportAwaited(false, false, true));

  const GuestSync syncs[] = {GuestSync::kFence, GuestSync::kInterrupt, GuestSync::kCoherency,
                             GuestSync::kFrameEnd};
  DeferredReadbackQueue queue;
  for (GuestSync sync : syncs) {
    REQUIRE_FALSE(queue.ShouldFlush(sync));
  }

  // Output only the frame end writes.
  queue.Stage({1, 5, 4, false, false, {{0x100, 4}}});
  REQUIRE_FALSE(queue.ShouldFlush(GuestSync::kFence));
  REQUIRE_FALSE(queue.ShouldFlush(GuestSync::kInterrupt));
  REQUIRE_FALSE(queue.ShouldFlush(GuestSync::kCoherency));
  REQUIRE(queue.ShouldFlush(GuestSync::kFrameEnd));

  // One awaited entry makes every sync point write.
  queue.Stage({2, 6, 4, false, true, {{0x200, 4}}});
  for (GuestSync sync : syncs) {
    REQUIRE(queue.ShouldFlush(sync));
  }
  REQUIRE(queue.GetFlushSubmission() == 6);
  const std::vector<DeferredReadback> taken = queue.Take();
  REQUIRE(taken.size() == 2);
  REQUIRE(queue.empty());
  REQUIRE(queue.GetFlushSubmission() == 0);
}

REX_TEST_CASE("Ranges staged again move to the back and stay awaited",
              "[gpu][readback][memexport]") {
  DeferredReadbackQueue queue;
  queue.Stage({10, 3, 8, true, true, {{0x0, 8}}});
  queue.Stage({20, 4, 8, false, false, {{0x4, 8}}});
  // Staged again, newer and not awaited by itself.
  queue.Stage({10, 5, 8, true, false, {{0x0, 8}}});
  REQUIRE(queue.size() == 2);
  REQUIRE(queue.GetEntries()[0].key == 20);
  REQUIRE(queue.GetEntries()[1].key == 10);
  REQUIRE(queue.GetEntries()[1].submission == 5);
  REQUIRE(queue.GetEntries()[1].awaited);
  REQUIRE(queue.ShouldFlush(GuestSync::kFence));
  REQUIRE(queue.GetFlushSubmission() == 5);

  // Only a changed bytes entry with the same ranges keeps its snapshot.
  const DeferredRange same[] = {{0x0, 8}};
  const DeferredRange other[] = {{0x0, 4}, {0x4, 4}};
  REQUIRE(queue.CanReuseSnapshot(10, same));
  REQUIRE_FALSE(queue.CanReuseSnapshot(10, other));
  const DeferredRange whole_copy[] = {{0x4, 8}};
  REQUIRE_FALSE(queue.CanReuseSnapshot(20, whole_copy));
  REQUIRE_FALSE(queue.CanReuseSnapshot(30, same));
  queue.Clear();
  REQUIRE(queue.empty());
}

REX_TEST_CASE("A staged snapshot is not kept when a later staged entry overlaps its ranges",
              "[gpu][readback][memexport]") {
  const std::vector<DeferredRange> r1 = {{0x0, 8}};
  const std::vector<DeferredRange> r2 = {{0x4, 8}};
  const std::vector<DeferredRange> r3 = {{0x8, 8}};
  const u64 k1 = BuildDeferredReadbackKey(r1, true);
  const u64 k2 = BuildDeferredReadbackKey(r2, false);
  const u64 k3 = BuildDeferredReadbackKey(r3, true);
  DeferredReadbackQueue queue;
  queue.Stage({k1, 1, 8, true, true, r1});
  REQUIRE(queue.CanReuseSnapshot(k1, r1));
  // A later entry that does not overlap keeps the snapshot.
  queue.Stage({k3, 1, 8, true, true, r3});
  REQUIRE(queue.CanReuseSnapshot(k1, r1));
  REQUIRE(queue.CanReuseSnapshot(k3, r3));
  // A later overlapping entry, whole or changed bytes, does not.
  queue.Stage({k2, 1, 8, false, true, r2});
  REQUIRE_FALSE(queue.CanReuseSnapshot(k1, r1));
  REQUIRE_FALSE(queue.CanReuseSnapshot(k3, r3));
  // An overlapping entry before the key does not matter.
  queue.Stage({k3, 2, 8, true, true, r3});
  REQUIRE(queue.CanReuseSnapshot(k3, r3));

  // A byte set back to its snapshot value after an overlapping entry is still written.
  std::array<u8, 16> guest{}, gpu{};
  DeferredReadbackQueue byte_queue;
  // Draw A, ranges r1, writes byte 5 = 1 over a snapshot of 0.
  std::vector<u8> slot_a(16, 0);
  gpu[5] = 1;
  std::copy_n(gpu.begin(), 8, slot_a.begin() + 8);
  byte_queue.Stage({k1, 1, 8, true, true, r1});
  // Draw B, ranges r2, writes byte 5 = 2 as a whole copy.
  gpu[5] = 2;
  std::vector<u8> slot_b(gpu.begin() + 4, gpu.begin() + 12);
  byte_queue.Stage({k2, 1, 8, false, true, r2});
  // Draw C, ranges r1, sets byte 5 back to 0: the snapshot of A may not be kept.
  REQUIRE_FALSE(byte_queue.CanReuseSnapshot(k1, r1));
  gpu[5] = 0;
  const u64 k1_whole = BuildDeferredReadbackKey(r1, false);
  std::vector<u8> slot_c(gpu.begin(), gpu.begin() + 8);
  byte_queue.Stage({k1_whole, 1, 8, false, true, r1});
  for (const DeferredReadback& entry : byte_queue.Take()) {
    const u8* slot = entry.key == k1   ? slot_a.data()
                     : entry.key == k2 ? slot_b.data()
                                       : slot_c.data();
    WriteDeferredReadback(entry, slot,
                          [&guest](u32 address, u32) -> u8* { return guest.data() + address; });
  }
  REQUIRE(guest == gpu);
}

REX_TEST_CASE("Staged readback is written before a draw reads its ranges from guest memory",
              "[gpu][readback][memexport]") {
  REQUIRE(RangesOverlap(0x10, 0x10, 0x1F, 1));
  REQUIRE_FALSE(RangesOverlap(0x10, 0x10, 0x20, 1));
  REQUIRE_FALSE(RangesOverlap(0x10, 0x10, 0x0, 0x10));
  REQUIRE_FALSE(RangesOverlap(0x10, 0x10, 0x18, 0));
  REQUIRE(RangesOverlap(0xFFFFFFF0u, 0x10, 0xFFFFFFFFu, 1));

  auto all_valid = [](u32, u32) { return true; };
  DeferredReadbackQueue queue;
  REQUIRE_FALSE(queue.MustFlushBeforeGuestRead(0x1000, 0x100, [](u32, u32) { return false; }));

  queue.Stage({1, 1, 0x20, false, true, {{0x1000, 0x10}, {0x3000, 0x10}}});
  REQUIRE(queue.Overlaps(0x300F, 4));
  REQUIRE_FALSE(queue.Overlaps(0x2000, 0x1000));
  // Indices the CPU may read from a staged range.
  REQUIRE(queue.MustFlushBeforeGuestRead(0x1008, 0x100, all_valid));
  REQUIRE_FALSE(queue.MustFlushBeforeGuestRead(0x2000, 0x100, all_valid));
  REQUIRE_FALSE(queue.MustFlushBeforeGuestRead(0, 0, all_valid));
  // A staged range a CPU write invalidated in GPU memory.
  std::vector<DeferredRange> checked;
  REQUIRE(queue.MustFlushBeforeGuestRead(0, 0, [&checked](u32 address, u32 length) {
    checked.push_back({address, length});
    return address != 0x3000;
  }));
  REQUIRE(checked.size() == 2);
  REQUIRE(checked[1] == DeferredRange{0x3000, 0x10});
}

REX_TEST_CASE("Staged readback keys cover every range", "[gpu][readback][memexport]") {
  const DeferredRange a[] = {{0x1000, 0x100}, {0x2000, 0x100}};
  const DeferredRange b[] = {{0x1000, 0x100}, {0x3000, 0x100}};
  const DeferredRange c[] = {{0x1000, 0x80}, {0x2000, 0x180}};
  const u64 key_a = BuildDeferredReadbackKey(a, false);
  REQUIRE(key_a == BuildDeferredReadbackKey(a, false));
  // The same first range and total as a, with other ranges.
  REQUIRE(key_a != BuildDeferredReadbackKey(b, false));
  REQUIRE(key_a != BuildDeferredReadbackKey(c, false));
  // Apart from the slots read at the draw (bit 62 clear) and from changed bytes slots.
  REQUIRE((key_a >> 62) == 1);
  REQUIRE(BuildDeferredReadbackKey(a, true) == GetChangedBytesReadbackKey(key_a));
  REQUIRE((BuildDeferredReadbackKey(a, true) >> 62) == 3);
  // Keys read at the draw never set bit 62: dword bases are 30 bits.
  REQUIRE((((u64{0x3FFFFFFF} << 32) | 0xFFFFFFFFu) >> 62) == 0);
}

REX_TEST_CASE("A staged slot writes whole ranges or only the changed bytes",
              "[gpu][readback][memexport]") {
  std::array<u8, 32> guest{};
  guest.fill(0xEE);
  auto destination = [&guest](u32 address, u32 length) -> u8* {
    // The second range is not writable guest memory.
    return address + length <= guest.size() ? guest.data() + address : nullptr;
  };

  DeferredReadback whole{1, 1, 6, false, true, {{2, 4}, {100, 2}}};
  const u8 whole_slot[] = {1, 2, 3, 4, 5, 6};
  REQUIRE(WriteDeferredReadback(whole, whole_slot, destination) == 4);
  REQUIRE(guest[1] == 0xEE);
  REQUIRE(guest[2] == 1);
  REQUIRE(guest[5] == 4);
  REQUIRE(guest[6] == 0xEE);

  // The skipped first range still advances the slot offset.
  DeferredReadback changed{2, 1, 6, true, true, {{100, 2}, {10, 4}}};
  const u8 changed_slot[] = {0, 0, 7, 7, 7, 7, 9, 9, 7, 8, 7, 1};
  REQUIRE(WriteDeferredReadback(changed, changed_slot, destination) == 2);
  REQUIRE(guest[10] == 0xEE);
  REQUIRE(guest[11] == 8);
  REQUIRE(guest[12] == 0xEE);
  REQUIRE(guest[13] == 1);
}

REX_TEST_CASE("Staged memexport readback leaves guest memory as the GPU wrote it at every flush",
              "[gpu][readback][memexport]") {
  // Three overlapping range sets, two with the same first range and total.
  const std::vector<std::vector<DeferredRange>> layouts = {
      {{0, 16}, {32, 16}}, {{0, 16}, {48, 16}}, {{8, 32}}};
  for (u32 seed = 1; seed <= 64; ++seed) {
    std::mt19937 random(seed);
    const bool changed_bytes = (seed & 1) != 0;
    std::array<u8, 64> gpu{}, guest{};
    // whole_staged: a whole copy staged since the last flush covers the byte.
    std::array<bool, 64> whole_staged{}, cpu_written{};
    DeferredReadbackQueue queue;
    // Slot contents by key, as the GPU copies would leave them.
    std::vector<std::pair<u64, std::vector<u8>>> slots;
    auto find_slot = [&slots](u64 key) -> std::vector<u8>& {
      for (auto& slot : slots) {
        if (slot.first == key) {
          return slot.second;
        }
      }
      return slots.emplace_back(key, std::vector<u8>()).second;
    };
    u64 submission = 1;
    auto flush = [&]() {
      for (const DeferredReadback& entry : queue.Take()) {
        WriteDeferredReadback(entry, find_slot(entry.key).data(),
                              [&](u32 address, u32) -> u8* { return guest.data() + address; });
      }
      for (size_t i = 0; i < gpu.size(); ++i) {
        // Whole copies write the GPU's bytes over CPU writes.
        if (whole_staged[i]) {
          cpu_written[i] = false;
        }
        // CPU writes the exports never touch are kept.
        if (cpu_written[i]) {
          REQUIRE(guest[i] == static_cast<u8>(0xC0 | i));
        } else {
          REQUIRE(guest[i] == gpu[i]);
        }
      }
      whole_staged.fill(false);
    };
    for (int draw = 0; draw < 40; ++draw) {
      const std::vector<DeferredRange>& ranges = layouts[random() % layouts.size()];
      u32 total = 0;
      for (const DeferredRange& range : ranges) {
        total += range.length;
      }
      // As the backends: a staged snapshot is kept when it may be, a new one is taken when the
      // ranges have none staged, and otherwise the draw is staged as a whole copy.
      bool snapshot = false, reuse = false;
      if (changed_bytes) {
        const u64 changed_key = BuildDeferredReadbackKey(ranges, true);
        reuse = queue.CanReuseSnapshot(changed_key, ranges);
        snapshot = reuse || !queue.Find(changed_key);
      }
      const u64 key = BuildDeferredReadbackKey(ranges, snapshot);
      std::vector<u8>& slot = find_slot(key);
      auto copy_ranges = [&](u32 offset) {
        slot.resize(snapshot ? total * 2 : total);
        for (const DeferredRange& range : ranges) {
          std::copy_n(gpu.begin() + range.address, range.length, slot.begin() + offset);
          offset += range.length;
        }
      };
      if (snapshot && !reuse) {
        copy_ranges(0);
      }
      // The export writes some even bytes of its ranges, often back to an earlier value.
      for (const DeferredRange& range : ranges) {
        for (u32 i = range.address; i < range.address + range.length; i += 2) {
          if (random() % 3 == 0) {
            gpu[i] = static_cast<u8>(random() % 3);
          }
          if (!snapshot) {
            whole_staged[i] = whole_staged[i + 1] = true;
          }
        }
      }
      copy_ranges(snapshot ? total : 0);
      queue.Stage({key, submission, total, snapshot, random() % 2 == 0, ranges});
      // With changed bytes the CPU writes odd bytes, which exports never write.
      if (changed_bytes) {
        const u32 cpu_byte = (random() % 32) * 2 + 1;
        guest[cpu_byte] = static_cast<u8>(0xC0 | cpu_byte);
        cpu_written[cpu_byte] = true;
      }
      if (random() % 3 == 0) {
        ++submission;
      }
      switch (random() % 4) {
        case 0:
          if (queue.ShouldFlush(GuestSync::kFence)) {
            flush();
          } else {
            for (const DeferredReadback& entry : queue.GetEntries()) {
              REQUIRE_FALSE(entry.awaited);
            }
          }
          break;
        case 1:
          if (queue.ShouldFlush(GuestSync::kFrameEnd)) {
            flush();
          }
          REQUIRE(queue.empty());
          break;
        default:
          break;
      }
    }
    flush();
  }
}
