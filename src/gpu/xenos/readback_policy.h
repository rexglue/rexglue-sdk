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
#include <iterator>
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

/** True when two byte ranges share a byte. */
constexpr bool RangesOverlap(u32 address_a, u32 length_a, u32 address_b, u32 length_b) {
  return length_a != 0 && length_b != 0 && u64{address_a} < u64{address_b} + length_b &&
         u64{address_b} < u64{address_a} + length_a;
}

/** True when a range of one set shares a byte with a range of the other. */
inline bool RangesOverlap(std::span<const DeferredRange> a, std::span<const DeferredRange> b) {
  return std::any_of(a.begin(), a.end(), [b](const DeferredRange& range_a) {
    return std::any_of(b.begin(), b.end(), [&range_a](const DeferredRange& range_b) {
      return RangesOverlap(range_a.address, range_a.length, range_b.address, range_b.length);
    });
  });
}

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
   * of every draw since the first staged one are written. Not when an entry staged after the key
   * overlaps the ranges: the key would move behind it, and a byte set back to its snapshot value
   * would keep that entry's output.
   */
  bool CanReuseSnapshot(u64 key, std::span<const DeferredRange> ranges) const {
    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [key](const DeferredReadback& entry) { return entry.key == key; });
    if (it == entries_.end() || !it->changed_bytes ||
        !std::equal(it->ranges.begin(), it->ranges.end(), ranges.begin(), ranges.end())) {
      return false;
    }
    return std::none_of(std::next(it), entries_.end(), [ranges](const DeferredReadback& later) {
      return RangesOverlap(later.ranges, ranges);
    });
  }

  /** True when a staged range shares a byte with the range. */
  bool Overlaps(u32 address, u32 length) const {
    return std::any_of(entries_.begin(), entries_.end(), [=](const DeferredReadback& entry) {
      return std::any_of(entry.ranges.begin(), entry.ranges.end(), [=](const DeferredRange& range) {
        return RangesOverlap(range.address, range.length, address, length);
      });
    });
  }

  /**
   * True when staged output must reach guest memory before a draw or copy: its indices, which the
   * CPU may read, overlap a staged range, or is_range_valid(address, length) says a CPU write
   * invalidated a staged range in GPU memory, so the next request would upload it from guest
   * memory without the output.
   */
  template <typename IsRangeValid>
  bool MustFlushBeforeGuestRead(u32 index_address, u32 index_length,
                                IsRangeValid&& is_range_valid) const {
    if (entries_.empty()) {
      return false;
    }
    if (Overlaps(index_address, index_length)) {
      return true;
    }
    return std::any_of(entries_.begin(), entries_.end(), [&](const DeferredReadback& entry) {
      return std::any_of(entry.ranges.begin(), entry.ranges.end(), [&](const DeferredRange& range) {
        return !is_range_valid(range.address, range.length);
      });
    });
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
 * Writes a slot holding ranges back to back to guest memory: whole, or with changed_bytes only
 * the bytes where the output at total_size differs from the snapshot before it.
 * get_destination(address, length) returns the guest bytes or nullptr to skip a range. Returns
 * the bytes written.
 */
template <typename GetDestination>
u32 WriteReadbackRanges(std::span<const DeferredRange> ranges, u32 total_size, bool changed_bytes,
                        const u8* slot_data, GetDestination&& get_destination) {
  u32 written = 0;
  u32 offset = 0;
  for (const DeferredRange& range : ranges) {
    if (u8* dest = get_destination(range.address, range.length)) {
      if (changed_bytes) {
        written += CopyChangedBytes(dest, slot_data + offset, slot_data + total_size + offset,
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

/** Writes a staged slot to guest memory. See WriteReadbackRanges. */
template <typename GetDestination>
u32 WriteDeferredReadback(const DeferredReadback& entry, const u8* slot_data,
                          GetDestination&& get_destination) {
  return WriteReadbackRanges(entry.ranges, entry.total_size, entry.changed_bytes, slot_data,
                             std::forward<GetDestination>(get_destination));
}

/** A changed bytes slot of a draw whose changes are not yet written to guest memory. */
struct PendingChangedBytes {
  u64 key = 0;
  u32 index = 0;
  /** Submission of the slot's output copy. */
  u64 submission = 0;
  u32 total_size = 0;
  /** The draw's ranges, which the slot holds back to back. */
  std::vector<DeferredRange> ranges;
};

/**
 * Changed bytes slots not yet written, in draw order. They are written in that order and before
 * any other memexport readback writes guest memory, so an older draw's changes never land after
 * newer data.
 */
class ChangedBytesQueue {
 public:
  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }

  void Push(PendingChangedBytes entry) { entries_.push_back(std::move(entry)); }

  bool Contains(u64 key) const {
    return std::any_of(entries_.begin(), entries_.end(),
                       [key](const PendingChangedBytes& entry) { return entry.key == key; });
  }

  bool Contains(u64 key, u32 index) const { return CountThrough(key, index) != 0; }

  /** Submission of the newest copy, which a wait for every entry awaits, or 0 when empty. */
  u64 GetNewestSubmission() const {
    u64 submission = 0;
    for (const PendingChangedBytes& entry : entries_) {
      submission = std::max(submission, entry.submission);
    }
    return submission;
  }

  /** Submission to await before the first count entries are written, or 0 when they are ready. */
  u64 GetAwaitSubmission(size_t count, u64 submission_completed) const {
    u64 submission = 0;
    for (size_t i = 0; i < std::min(count, entries_.size()); ++i) {
      submission = std::max(submission, entries_[i].submission);
    }
    return submission > submission_completed ? submission : 0;
  }

  /** Leading entries whose copies completed. */
  size_t CountReady(u64 submission_completed) const {
    size_t count = 0;
    while (count < entries_.size() && entries_[count].submission <= submission_completed) {
      ++count;
    }
    return count;
  }

  /** Entries up to and including the slot's, or 0 when the slot is not pending. */
  size_t CountThrough(u64 key, u32 index) const {
    for (size_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].key == key && entries_[i].index == index) {
        return i + 1;
      }
    }
    return 0;
  }

  /** Removes the count oldest entries, oldest first. */
  std::vector<PendingChangedBytes> TakeFront(size_t count) {
    count = std::min(count, entries_.size());
    const auto end = entries_.begin() + static_cast<std::ptrdiff_t>(count);
    std::vector<PendingChangedBytes> taken(std::make_move_iterator(entries_.begin()),
                                           std::make_move_iterator(end));
    entries_.erase(entries_.begin(), end);
    return taken;
  }

  void Clear() { entries_.clear(); }

 private:
  std::vector<PendingChangedBytes> entries_;
};

/** What a changed bytes memexport readback writes after its slot was pushed as pending. */
struct ChangedBytesApplyPlan {
  /** Await all queue operations, then write every pending slot. */
  bool await_all = false;
  /**
   * Otherwise, when not 0, await only this submission, which was submitted, then write the
   * pending slots whose copies completed by then.
   */
  u64 await_submission = 0;
  /** Otherwise, write this many of the oldest pending slots. */
  size_t apply_count = 0;
};

/**
 * Plans a changed bytes readback. Full, or fast before the key's other slot held a write of this
 * size, awaits and writes every pending slot. Fast writes the pending slots whose copies completed
 * and leaves the rest, but when the key's other slot, which its next draw overwrites, is still
 * pending behind a copy in flight, it awaits that copy's submission, or all when that one is the
 * open submission.
 */
inline ChangedBytesApplyPlan PlanChangedBytesApply(bool fast, const SlotView& previous,
                                                   u32 slot_length,
                                                   const ChangedBytesQueue& pending, u64 key,
                                                   u32 previous_index, u64 submission_completed,
                                                   u64 current_submission) {
  if (!fast || !SlotHoldsWrite(previous, slot_length)) {
    return {true, 0, 0};
  }
  const size_t ready = pending.CountReady(submission_completed);
  const size_t through = pending.CountThrough(key, previous_index);
  if (through > ready) {
    const u64 await_submission = pending.GetAwaitSubmission(through, submission_completed);
    if (await_submission >= current_submission) {
      return {true, 0, 0};
    }
    return {false, await_submission, 0};
  }
  return {false, 0, ready};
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
