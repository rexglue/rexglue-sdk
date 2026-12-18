/**
 * @file        gpu/xenos/readback_policy.h
 * @brief       Lifetime, eviction and read choices for double buffered GPU readback slots.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include <rex/types.h>

namespace rex::gpu {

enum class ReadbackResolveMode : u8 {
  kDisabled,
  kFast,
  kSome,
  kFull,
  /**
   * Output stays in GPU memory until the CPU accesses its destination. A backend without read
   * watches reads it back as kFast.
   */
  kOnAccess,
};

namespace readback {

inline ReadbackResolveMode ParseResolveMode(std::string_view value) {
  if (value == "fast") {
    return ReadbackResolveMode::kFast;
  }
  if (value == "some") {
    return ReadbackResolveMode::kSome;
  }
  if (value == "full") {
    return ReadbackResolveMode::kFull;
  }
  if (value == "on_access") {
    return ReadbackResolveMode::kOnAccess;
  }
  return ReadbackResolveMode::kDisabled;
}

/**
 * Picks the resolve readback mode. The shared setting wins when it is not none or any source set
 * it; otherwise the legacy driver bool selects fast.
 */
constexpr ReadbackResolveMode SelectResolveMode(ReadbackResolveMode shared_mode, bool shared_set,
                                                bool legacy_enabled) {
  if (shared_mode != ReadbackResolveMode::kDisabled || shared_set) {
    return shared_mode;
  }
  return legacy_enabled ? ReadbackResolveMode::kFast : ReadbackResolveMode::kDisabled;
}

/** True when the last GPU write to a slot has completed. 0 means never written. */
constexpr bool IsSlotWriteComplete(u64 submission_written, u64 submission_completed) {
  return submission_written <= submission_completed;
}

/**
 * Submission a retired slot's resources must outlive, or 0 when they can be destroyed now.
 */
constexpr u64 GetSlotRetireSubmission(u64 submission_written, u64 submission_completed) {
  return IsSlotWriteComplete(submission_written, submission_completed) ? 0 : submission_written;
}

/** Host-visible state of one readback slot. */
struct SlotView {
  bool mapped = false;
  u32 size = 0;
  u32 written_size = 0;
  u64 submission_written = 0;
};

/** True when a slot holds at least length bytes from some GPU write, finished or not. */
constexpr bool SlotHoldsWrite(const SlotView& slot, u32 length) {
  return slot.mapped && slot.submission_written != 0 && length <= slot.size &&
         length <= slot.written_size;
}

/** True when a slot holds at least length bytes from a completed GPU write. */
constexpr bool IsSlotReadable(const SlotView& slot, u32 length, u64 submission_completed) {
  return SlotHoldsWrite(slot, length) &&
         IsSlotWriteComplete(slot.submission_written, submission_completed);
}

enum class ResolveReadSource : u8 {
  /** Guest memory is left as it is. */
  kNone,
  /** Await all queue operations, then read the slot written by this resolve. */
  kWrittenSlot,
  /** Read the other slot, after awaiting await_submission when it is not 0. */
  kPreviousSlot,
};

struct ResolveReadPlan {
  ResolveReadSource source = ResolveReadSource::kNone;
  u64 await_submission = 0;
  /** await_submission is a submission of the readback transfer queue. */
  bool await_transfer = false;
};

/**
 * Chooses where a resolve readback reads from. Fast and some read the previous result of the
 * same resolve; a slot whose write is still pending is never read without awaiting it. A pending
 * write in the open submission cannot be awaited alone, so that falls back to a full await. A
 * backend reading back on_access resolves plans them as fast.
 */
constexpr ResolveReadPlan PlanResolveRead(ReadbackResolveMode mode, const SlotView& previous,
                                          u32 length, u64 submission_completed,
                                          u64 current_submission) {
  switch (mode) {
    case ReadbackResolveMode::kDisabled:
      return {};
    case ReadbackResolveMode::kFull:
      return {ResolveReadSource::kWrittenSlot, 0};
    case ReadbackResolveMode::kFast:
    case ReadbackResolveMode::kSome:
    case ReadbackResolveMode::kOnAccess:
      break;
  }
  if (!SlotHoldsWrite(previous, length)) {
    return {ResolveReadSource::kWrittenSlot, 0};
  }
  if (mode == ReadbackResolveMode::kSome) {
    return {};
  }
  if (IsSlotWriteComplete(previous.submission_written, submission_completed)) {
    return {ResolveReadSource::kPreviousSlot, 0};
  }
  if (previous.submission_written < current_submission) {
    return {ResolveReadSource::kPreviousSlot, previous.submission_written};
  }
  return {ResolveReadSource::kWrittenSlot, 0};
}

/**
 * Chooses where a fast memexport readback reads from, as fast resolve readback does: the previous
 * output of the same ranges, after awaiting only its submission when that one was submitted, or
 * the slot just written after awaiting the open submission.
 */
constexpr ResolveReadPlan PlanMemexportFastRead(const SlotView& previous, u32 length,
                                                u64 submission_completed, u64 current_submission) {
  return PlanResolveRead(ReadbackResolveMode::kFast, previous, length, submission_completed,
                         current_submission);
}

/** Transfer submission of a slot copy whose graphics submission is still open. */
inline constexpr u64 kTransferCopyPending = ~u64{0};

/**
 * Chooses where a resolve readback reads from when a transfer queue may fill the slots, with
 * copies submitted after the graphics submission that wrote their source. previous_transfer is the
 * transfer submission that fills the previous slot, kTransferCopyPending before it is submitted,
 * or 0 when the graphics queue wrote the slot. A transfer copy still running is awaited on the
 * transfer queue; one not yet submitted falls back to a full await of the slot just written.
 */
constexpr ResolveReadPlan PlanTransferResolveRead(ReadbackResolveMode mode,
                                                  const SlotView& previous, u32 length,
                                                  u64 submission_completed, u64 current_submission,
                                                  u64 previous_transfer, u64 transfer_completed) {
  if (!previous_transfer) {
    return PlanResolveRead(mode, previous, length, submission_completed, current_submission);
  }
  switch (mode) {
    case ReadbackResolveMode::kDisabled:
      return {};
    case ReadbackResolveMode::kFull:
      return {ResolveReadSource::kWrittenSlot, 0};
    case ReadbackResolveMode::kFast:
    case ReadbackResolveMode::kSome:
    case ReadbackResolveMode::kOnAccess:
      break;
  }
  if (!SlotHoldsWrite(previous, length)) {
    return {ResolveReadSource::kWrittenSlot, 0};
  }
  if (mode == ReadbackResolveMode::kSome) {
    return {};
  }
  if (previous_transfer == kTransferCopyPending) {
    return {ResolveReadSource::kWrittenSlot, 0};
  }
  if (previous_transfer <= transfer_completed) {
    return {ResolveReadSource::kPreviousSlot, 0};
  }
  return {ResolveReadSource::kPreviousSlot, previous_transfer, true};
}

/** How a resolve's output reaches its readback slot when a transfer queue does readback copies. */
enum class ResolveSlotWrite : u8 {
  /** Nothing is copied. */
  kNone,
  /** The graphics queue copies the output into the slot. */
  kGraphics,
  /**
   * The graphics queue copies the output into the slot's device local snapshot, and the transfer
   * queue copies the snapshot into the slot once the graphics submission is submitted.
   */
  kTransfer,
};

/**
 * Picks the slot write for a read plan. Only a read of the previous slot leaves the new output to
 * the transfer queue, as a read of the slot just written awaits it at once. Some copies nothing
 * after its first read.
 */
constexpr ResolveSlotWrite PlanTransferResolveWrite(const ResolveReadPlan& plan) {
  switch (plan.source) {
    case ResolveReadSource::kNone:
      return ResolveSlotWrite::kNone;
    case ResolveReadSource::kWrittenSlot:
      return ResolveSlotWrite::kGraphics;
    case ResolveReadSource::kPreviousSlot:
      return ResolveSlotWrite::kTransfer;
  }
  return ResolveSlotWrite::kNone;
}

/**
 * Transfer submission to await before a slot is written again or destroyed, or 0. A copy not yet
 * submitted is dropped instead, as the new write replaces it.
 */
constexpr u64 GetSlotTransferAwait(u64 slot_transfer, u64 transfer_completed) {
  return slot_transfer != kTransferCopyPending && slot_transfer > transfer_completed ? slot_transfer
                                                                                     : 0;
}

/** True when a transfer copy into a slot is not submitted yet or still running. */
constexpr bool IsSlotTransferBusy(u64 slot_transfer, u64 transfer_completed) {
  return slot_transfer == kTransferCopyPending || slot_transfer > transfer_completed;
}

/** A slot copy left to the transfer queue, from the slot's snapshot into the slot. */
struct TransferCopy {
  u64 key = 0;
  u32 index = 0;
  u32 size = 0;

  constexpr bool operator==(const TransferCopy&) const = default;
};

/** Slot copies recorded for the transfer queue in the open graphics submission. */
class TransferCopyQueue {
 public:
  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }
  const std::vector<TransferCopy>& GetEntries() const { return entries_; }

  bool Contains(u64 key) const {
    return std::any_of(entries_.begin(), entries_.end(),
                       [key](const TransferCopy& entry) { return entry.key == key; });
  }

  /** Adds a copy. A copy into the same slot is replaced, as the snapshot holds only the newest. */
  void Push(TransferCopy copy) {
    Remove(copy.key, copy.index);
    entries_.push_back(copy);
  }

  /** Drops the copy into a slot. Returns whether there was one. */
  bool Remove(u64 key, u32 index) {
    auto it = std::find_if(entries_.begin(), entries_.end(), [=](const TransferCopy& entry) {
      return entry.key == key && entry.index == index;
    });
    if (it == entries_.end()) {
      return false;
    }
    entries_.erase(it);
    return true;
  }

  /** Removes every copy, in the order they were pushed. */
  std::vector<TransferCopy> Take() { return std::exchange(entries_, {}); }

  void Clear() { entries_.clear(); }

 private:
  std::vector<TransferCopy> entries_;
};

/** True when a copy into a slot must wait for the slot's previous GPU write. */
constexpr bool SlotWriteNeedsOrdering(u64 submission_written) {
  return submission_written != 0;
}

struct EvictionCandidate {
  u64 key = 0;
  u64 last_used_frame = 0;
};

/**
 * Keys to evict: every entry unused for more than age_frames, then the least recently used until
 * at most max_count remain. Ties keep the input order.
 */
inline std::vector<u64> SelectEvictions(std::span<const EvictionCandidate> candidates,
                                        u64 frame_current, size_t max_count, u64 age_frames) {
  const u64 frame_floor = frame_current > age_frames ? frame_current - age_frames : 0;
  std::vector<u64> evicted;
  std::vector<EvictionCandidate> kept;
  kept.reserve(candidates.size());
  for (const EvictionCandidate& candidate : candidates) {
    if (candidate.last_used_frame < frame_floor) {
      evicted.push_back(candidate.key);
    } else {
      kept.push_back(candidate);
    }
  }
  if (kept.size() > max_count) {
    std::stable_sort(kept.begin(), kept.end(),
                     [](const EvictionCandidate& a, const EvictionCandidate& b) {
                       return a.last_used_frame < b.last_used_frame;
                     });
    const size_t excess = kept.size() - max_count;
    for (size_t i = 0; i < excess; ++i) {
      evicted.push_back(kept[i].key);
    }
  }
  return evicted;
}

}  // namespace readback

}  // namespace rex::gpu
