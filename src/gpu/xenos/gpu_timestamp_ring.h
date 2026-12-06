/**
 * @file        gpu/xenos/gpu_timestamp_ring.h
 * @brief       Timestamp query slots per submission and the GPU busy time they measure.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Query slots holding a begin and an end timestamp for each submission, and the GPU busy time of
 * the submissions whose results came back. Overlapping submissions count their union once. Needs
 * no device and is not thread safe.
 */
class GPUTimestampRing {
 public:
  static constexpr u32 kSlotCount = 16;
  static constexpr u32 kNoSlot = UINT32_MAX;
  /** A submission longer than this is implausible and counts as untimed. */
  static constexpr f64 kMaxPlausibleNs = 10.0e9;

  struct Totals {
    f64 busy_ns = 0.0;
    u64 timed = 0;
    u64 untimed = 0;
    /** The untimed submissions that found every slot busy, which have no results. */
    u64 no_slot = 0;
  };

  /**
   * Frees every slot and zeroes the totals.
   *
   * @param valid_bits The timestamp bits the queue writes, 1 to 64.
   * @param ns_per_tick Nanoseconds per timestamp tick.
   */
  void Configure(u32 valid_bits, f64 ns_per_tick) {
    *this = GPUTimestampRing();
    mask_ = valid_bits >= 64 ? ~u64{0} : (u64{1} << valid_bits) - 1;
    ns_per_tick_ = ns_per_tick;
  }

  /**
   * Takes a slot for a submission. A submission that already holds one, after a failed submit,
   * gets the same slot again.
   *
   * @return The slot, or kNoSlot when every slot waits for its results; the submission then counts
   * as untimed and no_slot.
   */
  u32 BeginSubmission(u64 submission) {
    if (const u32 held = SlotOf(submission); held != kNoSlot) {
      return held;
    }
    for (u32 i = 0; i < kSlotCount; ++i) {
      const u32 slot = (next_slot_ + i) % kSlotCount;
      if (!slots_[slot].in_use) {
        slots_[slot] = {submission, true};
        next_slot_ = (slot + 1) % kSlotCount;
        return slot;
      }
    }
    ++totals_.untimed;
    ++totals_.no_slot;
    return kNoSlot;
  }

  /** @return The slot a submission holds, or kNoSlot. */
  u32 SlotOf(u64 submission) const {
    for (u32 slot = 0; slot < kSlotCount; ++slot) {
      if (slots_[slot].in_use && slots_[slot].submission == submission) {
        return slot;
      }
    }
    return kNoSlot;
  }

  /**
   * Adds the results of a submission and frees its slot. Called in submission order. Assumes less
   * than one timestamp wrap between the begins of consecutive submissions.
   */
  void Complete(u64 submission, u64 begin_ticks, u64 end_ticks) {
    if (!Free(submission)) {
      return;
    }
    const u64 begin = begin_ticks & mask_;
    const u64 duration = (end_ticks - begin_ticks) & mask_;
    if (duration == 0 || static_cast<f64>(duration) * ns_per_tick_ > kMaxPlausibleNs) {
      ++totals_.untimed;
      return;
    }
    // Ticks from this begin that the previous submissions already counted.
    u64 covered = 0;
    if (has_previous_) {
      const u64 step = (begin - previous_begin_) & mask_;
      covered = covered_after_previous_begin_ > step ? covered_after_previous_begin_ - step : 0;
    }
    if (duration > covered) {
      totals_.busy_ns += static_cast<f64>(duration - covered) * ns_per_tick_;
    }
    ++totals_.timed;
    previous_begin_ = begin;
    covered_after_previous_begin_ = std::max(covered, duration);
    has_previous_ = true;
  }

  /** Frees the slot of a submission whose results are unavailable; it counts as untimed. */
  void Drop(u64 submission) {
    if (Free(submission)) {
      ++totals_.untimed;
    }
  }

  /** @return The totals since the last call, which are then zeroed. */
  Totals TakeTotals() {
    const Totals totals = totals_;
    totals_ = {};
    return totals;
  }

 private:
  struct Slot {
    u64 submission = 0;
    bool in_use = false;
  };

  bool Free(u64 submission) {
    const u32 slot = SlotOf(submission);
    if (slot == kNoSlot) {
      return false;
    }
    slots_[slot].in_use = false;
    return true;
  }

  std::array<Slot, kSlotCount> slots_{};
  u32 next_slot_ = 0;
  u64 mask_ = ~u64{0};
  f64 ns_per_tick_ = 1.0;
  bool has_previous_ = false;
  u64 previous_begin_ = 0;
  u64 covered_after_previous_begin_ = 0;
  Totals totals_;
};

}  // namespace rex::gpu
