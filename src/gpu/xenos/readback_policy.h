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
#include <utility>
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

/** Points where the guest may next read memory the GPU wrote. */
enum class GuestSync : u8 {
  /** EVENT_WRITE_SHD stores a value the guest polls. */
  kFence,
  /** An INTERRUPT packet calls a guest handler. */
  kInterrupt,
  /** The guest asks for a range to be made coherent through COHER_STATUS_HOST. */
  kCoherency,
  /** The frame closes, so nothing stays staged longer. */
  kFrameEnd,
};

/**
 * True when output staged from these shader stages is written at fences, interrupts and coherency
 * requests. Otherwise it waits for the frame end.
 */
constexpr bool IsDeferredExportAwaited(bool used_vertex, bool used_pixel, bool await_vertex) {
  return used_pixel || (used_vertex && await_vertex);
}

/** A guest range whose bytes follow the previous range's in a staged slot. */
struct DeferredRange {
  u32 address = 0;
  u32 length = 0;

  constexpr bool operator==(const DeferredRange&) const = default;
};

/**
 * Key of a slot whose copy out waits for a guest sync point. It covers every range, so two draws
 * with the same first range and total but other ranges get separate slots.
 */
inline u64 BuildDeferredReadbackKey(std::span<const DeferredRange> ranges, bool changed_bytes) {
  u64 hash = 0xCBF29CE484222325ull;
  auto mix = [&hash](u32 value) {
    for (u32 i = 0; i < 4; ++i) {
      hash ^= (value >> (i * 8)) & 0xFF;
      hash *= 0x100000001B3ull;
    }
  };
  for (const DeferredRange& range : ranges) {
    mix(range.address);
    mix(range.length);
  }
  const u64 key = (hash & ((u64{1} << 62) - 1)) | (u64{1} << 62);
  return changed_bytes ? GetChangedBytesReadbackKey(key) : key;
}

/** A slot copy recorded at a draw and written to guest memory at a guest sync point. */
struct DeferredReadback {
  u64 key = 0;
  /** Submission of the newest copy into the slot. */
  u64 submission = 0;
  u32 total_size = 0;
  /** The slot holds a snapshot from before the first draw, then the output at total_size. */
  bool changed_bytes = false;
  /** Written at fences, interrupts and coherency requests, not only at the frame end. */
  bool awaited = true;
  std::vector<DeferredRange> ranges;
};

/** Staged memexport readback, written to guest memory in the order of the newest copies. */
class DeferredReadbackQueue {
 public:
  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }
  const std::vector<DeferredReadback>& GetEntries() const { return entries_; }

  const DeferredReadback* Find(u64 key) const {
    for (const DeferredReadback& entry : entries_) {
      if (entry.key == key) {
        return &entry;
      }
    }
    return nullptr;
  }

  /**
   * True when a draw with these ranges keeps the snapshot already staged under key, so the changes
   * of every draw since the first staged one are written.
   */
  bool CanReuseSnapshot(u64 key, std::span<const DeferredRange> ranges) const {
    const DeferredReadback* entry = Find(key);
    return entry && entry->changed_bytes &&
           std::equal(entry->ranges.begin(), entry->ranges.end(), ranges.begin(), ranges.end());
  }

  /**
   * Stages a slot copy. A key staged again moves to the back, as its slot now holds the newest
   * output, which must win where ranges overlap. It stays awaited if it was.
   */
  void Stage(DeferredReadback entry) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->key == entry.key) {
        entry.awaited = entry.awaited || it->awaited;
        entries_.erase(it);
        break;
      }
    }
    entries_.push_back(std::move(entry));
  }

  /** Whether a guest sync point waits for the GPU and writes the staged output. */
  bool ShouldFlush(GuestSync sync) const {
    if (sync == GuestSync::kFrameEnd) {
      return !entries_.empty();
    }
    return std::any_of(entries_.begin(), entries_.end(),
                       [](const DeferredReadback& entry) { return entry.awaited; });
  }

  /** The submission a flush awaits: the newest staged copy. */
  u64 GetFlushSubmission() const {
    u64 submission = 0;
    for (const DeferredReadback& entry : entries_) {
      submission = std::max(submission, entry.submission);
    }
    return submission;
  }

  /** Removes every entry, oldest copy first. */
  std::vector<DeferredReadback> Take() { return std::exchange(entries_, {}); }

  void Clear() { entries_.clear(); }

 private:
  std::vector<DeferredReadback> entries_;
};

/**
 * Writes a staged slot to guest memory. get_destination(address, length) returns the guest bytes
 * or nullptr to skip a range. Returns the bytes written.
 */
template <typename GetDestination>
u32 WriteDeferredReadback(const DeferredReadback& entry, const u8* slot_data,
                          GetDestination&& get_destination) {
  u32 written = 0;
  u32 offset = 0;
  for (const DeferredRange& range : entry.ranges) {
    if (u8* dest = get_destination(range.address, range.length)) {
      if (entry.changed_bytes) {
        written += CopyChangedBytes(dest, slot_data + offset, slot_data + entry.total_size + offset,
                                    range.length);
      } else {
        std::memcpy(dest, slot_data + offset, range.length);
        written += range.length;
      }
    }
    offset += range.length;
  }
  return written;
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
