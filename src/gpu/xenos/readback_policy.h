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
#include <cstring>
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
};

/**
 * Chooses where a resolve readback reads from. Fast and some read the previous result of the
 * same resolve; a slot whose write is still pending is never read without awaiting it. A pending
 * write in the open submission cannot be awaited alone, so that falls back to a full await.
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

/** True when a copy into a slot must wait for the slot's previous GPU write. */
constexpr bool SlotWriteNeedsOrdering(u64 submission_written) {
  return submission_written != 0;
}

/** Largest memexport readback total whose slot also holds a snapshot from before the draw. */
inline constexpr u32 kMaxChangedBytesReadbackSize = 256u * 1024u * 1024u;

/** True when a memexport readback of total_size bytes can keep a snapshot next to the output. */
constexpr bool CanReadBackChangedBytes(u32 total_size) {
  return total_size != 0 && total_size <= kMaxChangedBytesReadbackSize;
}

/** Bytes a changed bytes slot holds: the snapshot, then the output at offset total_size. */
constexpr u32 GetChangedBytesSlotSize(u32 total_size) {
  return total_size * 2;
}

/** Keeps changed bytes slots apart from whole copy slots of the same ranges. */
constexpr u64 GetChangedBytesReadbackKey(u64 key) {
  return key | (u64{1} << 63);
}

/**
 * Copies the bytes of output that differ from snapshot into dest and leaves the others, which the
 * CPU may have written since the snapshot. Returns the number of bytes written.
 */
inline u32 CopyChangedBytes(u8* dest, const u8* snapshot, const u8* output, u32 length) {
  u32 written = 0;
  u32 i = 0;
  for (; i + 8 <= length; i += 8) {
    u64 snapshot_bytes, output_bytes;
    std::memcpy(&snapshot_bytes, snapshot + i, sizeof(u64));
    std::memcpy(&output_bytes, output + i, sizeof(u64));
    if (snapshot_bytes == output_bytes) {
      continue;
    }
    for (u32 j = i; j < i + 8; ++j) {
      if (output[j] != snapshot[j]) {
        dest[j] = output[j];
        ++written;
      }
    }
  }
  for (; i < length; ++i) {
    if (output[i] != snapshot[i]) {
      dest[i] = output[i];
      ++written;
    }
  }
  return written;
}

/** What a changed bytes memexport readback does after the draw's output copy is recorded. */
struct ChangedBytesReadPlan {
  /** Write the changes in the other slot, from an earlier draw, first. */
  bool apply_previous = false;
  /** Await all queue operations, then write the changes of this draw. */
  bool await_and_apply_written = false;
};

/**
 * Plans a changed bytes readback. Fast writes the previous draw's changes once its copy completed
 * and leaves this draw's for the next one. Full, or fast without a completed previous slot, awaits
 * and writes this draw's changes, after any previous ones not yet written, so none are lost.
 */
constexpr ChangedBytesReadPlan PlanChangedBytesRead(bool fast, const SlotView& previous,
                                                    bool previous_applied, u32 slot_length,
                                                    u64 submission_completed) {
  const bool previous_unapplied = SlotHoldsWrite(previous, slot_length) && !previous_applied;
  if (fast && IsSlotReadable(previous, slot_length, submission_completed)) {
    return {previous_unapplied, false};
  }
  return {previous_unapplied, true};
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
