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
