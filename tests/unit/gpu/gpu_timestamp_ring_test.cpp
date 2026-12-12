/**
 * @file        tests/unit/gpu/gpu_timestamp_ring_test.cpp
 * @brief       GPU busy time from the timestamp ring.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <set>

#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "gpu/xenos/gpu_timestamp_ring.h"

using rex::u32;
using rex::u64;
using rex::gpu::GPUTimestampRing;

namespace {

/** Times one submission from begin to end. */
void TimeSubmission(GPUTimestampRing& ring, u64 submission, u64 begin, u64 end) {
  REQUIRE(ring.BeginSubmission(submission) != GPUTimestampRing::kNoSlot);
  ring.Complete(submission, begin, end);
}

}  // namespace

REX_TEST_CASE("Timestamps wrap at 32, 36 and 64 valid bits", "[gpu][perf]") {
  for (const u32 valid_bits : {32u, 36u, 64u}) {
    INFO("valid bits " << valid_bits);
    const u64 mask = valid_bits == 64 ? ~u64{0} : (u64{1} << valid_bits) - 1;
    // Bits above the valid ones are ignored.
    const u64 high_bits = ~mask;
    GPUTimestampRing ring;
    ring.Configure(valid_bits, 1.0);
    // The first submission wraps between its begin and end.
    TimeSubmission(ring, 1, (mask - 9) | high_bits, 10);
    // The second begins after the wrap.
    TimeSubmission(ring, 2, 100 | high_bits, 150);
    const GPUTimestampRing::Totals totals = ring.TakeTotals();
    CHECK(totals.busy_ns == 70.0);
    CHECK(totals.timed == 2);
    CHECK(totals.untimed == 0);
  }
}

REX_TEST_CASE("Overlapping submissions count their union once", "[gpu][perf]") {
  GPUTimestampRing ring;
  ring.Configure(64, 1.0);
  TimeSubmission(ring, 1, 100, 200);
  TimeSubmission(ring, 2, 150, 260);
  TimeSubmission(ring, 3, 300, 320);
  TimeSubmission(ring, 4, 305, 310);
  TimeSubmission(ring, 5, 320, 330);
  const GPUTimestampRing::Totals totals = ring.TakeTotals();
  CHECK(totals.busy_ns == 160.0 + 20.0 + 10.0);
  CHECK(totals.timed == 5);
  CHECK(totals.untimed == 0);
  // Taking the totals zeroes them.
  const GPUTimestampRing::Totals next = ring.TakeTotals();
  CHECK(next.busy_ns == 0.0);
  CHECK(next.timed == 0);
}

REX_TEST_CASE("Overlap with the previous submission counts once across a wrap", "[gpu][perf]") {
  for (const u32 valid_bits : {32u, 36u}) {
    INFO("valid bits " << valid_bits);
    const u64 mask = (u64{1} << valid_bits) - 1;
    GPUTimestampRing ring;
    ring.Configure(valid_bits, 1.0);
    // 20 ticks across the wrap, then 25 ticks of which the first 5 overlap.
    TimeSubmission(ring, 1, mask - 9, 10);
    TimeSubmission(ring, 2, 5, 30);
    const GPUTimestampRing::Totals totals = ring.TakeTotals();
    CHECK(totals.busy_ns == 20.0 + 20.0);
    CHECK(totals.timed == 2);
  }
}

REX_TEST_CASE("A nested submission keeps the end of the one around it", "[gpu][perf]") {
  GPUTimestampRing ring;
  ring.Configure(64, 1.0);
  TimeSubmission(ring, 1, 300, 320);
  TimeSubmission(ring, 2, 305, 310);
  // Overlaps the outer submission up to 320, after the nested one ends.
  TimeSubmission(ring, 3, 312, 325);
  const GPUTimestampRing::Totals totals = ring.TakeTotals();
  CHECK(totals.busy_ns == 20.0 + 0.0 + 5.0);
  CHECK(totals.timed == 3);
}

REX_TEST_CASE("A slot is reused only after its submission completes", "[gpu][perf]") {
  GPUTimestampRing ring;
  ring.Configure(64, 1.0);
  std::set<u32> slots;
  for (u64 submission = 1; submission <= GPUTimestampRing::kSlotCount; ++submission) {
    const u32 slot = ring.BeginSubmission(submission);
    REQUIRE(slot < GPUTimestampRing::kSlotCount);
    slots.insert(slot);
  }
  CHECK(slots.size() == GPUTimestampRing::kSlotCount);
  CHECK(ring.BeginSubmission(17) == GPUTimestampRing::kNoSlot);

  const u32 freed = ring.SlotOf(5);
  ring.Complete(5, 100, 200);
  CHECK(ring.SlotOf(5) == GPUTimestampRing::kNoSlot);
  CHECK(ring.BeginSubmission(18) == freed);
  // A submission that begins again after a failed submit keeps its slot.
  CHECK(ring.BeginSubmission(18) == freed);
  CHECK(ring.BeginSubmission(19) == GPUTimestampRing::kNoSlot);
}

REX_TEST_CASE("A full ring counts the submission untimed", "[gpu][perf]") {
  GPUTimestampRing ring;
  ring.Configure(64, 1.0);
  for (u64 submission = 1; submission <= GPUTimestampRing::kSlotCount; ++submission) {
    REQUIRE(ring.BeginSubmission(submission) != GPUTimestampRing::kNoSlot);
  }
  CHECK(ring.BeginSubmission(GPUTimestampRing::kSlotCount + 1) == GPUTimestampRing::kNoSlot);
  GPUTimestampRing::Totals totals = ring.TakeTotals();
  CHECK(totals.untimed == 1);
  CHECK(totals.no_slot == 1);
  CHECK(totals.timed == 0);

  // The untimed submission holds no slot, so completing it changes nothing.
  ring.Complete(GPUTimestampRing::kSlotCount + 1, 0, 10);
  for (u64 submission = 1; submission <= GPUTimestampRing::kSlotCount; ++submission) {
    ring.Complete(submission, submission * 100, submission * 100 + 10);
  }
  totals = ring.TakeTotals();
  CHECK(totals.timed == GPUTimestampRing::kSlotCount);
  CHECK(totals.untimed == 0);
  CHECK(totals.no_slot == 0);
  CHECK(totals.busy_ns == 10.0 * GPUTimestampRing::kSlotCount);
}

REX_TEST_CASE("A non-integer tick period converts exactly in double precision", "[gpu][perf]") {
  using Catch::Matchers::WithinRel;
  GPUTimestampRing ring;
  ring.Configure(64, 83.333);
  // Whole nanoseconds per submission would give 83 for each.
  for (u64 submission = 1; submission <= 1000; ++submission) {
    TimeSubmission(ring, submission, submission * 10, submission * 10 + 1);
  }
  GPUTimestampRing::Totals totals = ring.TakeTotals();
  CHECK(totals.timed == 1000);
  CHECK_THAT(totals.busy_ns, WithinRel(83333.0, 1e-12));

  TimeSubmission(ring, 1001, 1'000'000'000'000, 1'000'012'000'000);
  totals = ring.TakeTotals();
  CHECK_THAT(totals.busy_ns, WithinRel(12'000'000.0 * 83.333, 1e-12));
}

REX_TEST_CASE("Dropped and implausible results count as untimed", "[gpu][perf]") {
  GPUTimestampRing ring;
  ring.Configure(64, 1.0);
  REQUIRE(ring.BeginSubmission(1) != GPUTimestampRing::kNoSlot);
  ring.Drop(1);
  CHECK(ring.SlotOf(1) == GPUTimestampRing::kNoSlot);
  // A submission without a slot is not counted again.
  ring.Drop(1);

  // A zero duration.
  TimeSubmission(ring, 2, 500, 500);
  // Above 10 seconds.
  TimeSubmission(ring, 3, 1000, 1000 + 10'000'000'001);
  // An end before the begin reads as almost a whole wrap.
  TimeSubmission(ring, 4, 2000, 1999);
  TimeSubmission(ring, 5, 3000, 3040);

  const GPUTimestampRing::Totals totals = ring.TakeTotals();
  CHECK(totals.untimed == 4);
  CHECK(totals.no_slot == 0);
  CHECK(totals.timed == 1);
  CHECK(totals.busy_ns == 40.0);
}
