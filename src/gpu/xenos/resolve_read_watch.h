/**
 * @file        gpu/xenos/resolve_read_watch.h
 * @brief       Resolve output copied into guest memory when the CPU first accesses it.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/guest.h>
#include <rex/types.h>

namespace rex::gpu {

/**
 * Resolve output left in the shared memory buffer until the CPU accesses its destination. Each
 * resolve owns the 4 KiB pages it writes until a later resolve or a discard takes them. The first
 * access of a read watched page copies the output of the resolve owning it into guest memory, only
 * the pages that resolve still owns. The GPU thread notes resolves, submissions and frames, and the
 * read watch callback calls OnAccess from any thread.
 */
class ResolveReadWatch {
 public:
  /**
   * Copies ranges of the shared memory buffer into guest memory and waits for it. Called from the
   * accessing thread, one copy at a time, with the tables unlocked. It must not need the GPU
   * thread.
   *
   * @return False when the output did not reach guest memory.
   */
  using CopyFunction = std::function<bool(std::span<const PhysicalRange> ranges)>;

  static constexpr u32 kPageSizeLog2 = 12;
  static constexpr u32 kPageSize = u32{1} << kPageSizeLog2;
  /** Resolves tracked at once before the oldest are forgotten. */
  static constexpr size_t kMaxOwners = 4096;
  static constexpr size_t kMaxReadFrames = 4096;
  /** Frames a destination counts as read recently, about a second. */
  static constexpr u32 kReadRecentFrames = 60;

  /**
   * @param buffer_size The size of the shared memory buffer in bytes.
   * @param copy Copies output into guest memory.
   */
  ResolveReadWatch(u32 buffer_size, CopyFunction copy)
      : page_count_(buffer_size >> kPageSizeLog2),
        page_owners_(std::make_unique<std::atomic<u64>[]>(page_count_)),
        copy_(std::move(copy)) {}

  /**
   * Records a resolve recorded into a submission. The caller arms the read watch over the range
   * after this returns, so an access still on the previous watch never takes the new output as
   * copied. GPU thread.
   *
   * @param copyable False when the shared memory buffer does not hold the output.
   */
  void NoteResolve(u32 address, u32 length, u64 submission, bool copyable) {
    if (!length || (address >> kPageSizeLog2) >= page_count_) {
      return;
    }
    const u64 key = MakeKey(address, length);
    bool read_before;
    {
      std::lock_guard lock(mutex_);
      read_before = read_keys_.erase(key) != 0;
    }
    // A later access is of this output, not of what it replaces.
    SetPageOwner(address, length, key);
    {
      std::lock_guard lock(mutex_);
      if (owners_.size() >= kMaxOwners) {
        PruneOwners();
      }
      owners_[key] = Owner{.address = address,
                           .length = length,
                           .submission = submission,
                           .frame = frame_,
                           .copyable = copyable};
    }
    if (!copyable) {
      return;
    }
    unsubmitted_output_ = true;
    // A destination read recently is likely read again, maybe before a sync point submits it.
    if (ReadRecently(key, read_before)) {
      submit_requested_ = true;
    }
  }

  /** Returns true once after a resolve whose destination the CPU read recently. GPU thread. */
  bool TakeSubmitRequest() { return std::exchange(submit_requested_, false); }

  /** True when copyable output was recorded after the last submission. GPU thread. */
  bool HasUnsubmittedOutput() const { return unsubmitted_output_; }

  /** The last submission the GPU got, from any thread. */
  u64 GetSubmittedThrough() const { return submitted_through_.load(std::memory_order_acquire); }

  /**
   * Records that every submission through this one went to the GPU. GPU thread.
   *
   * @return The ranges whose watch an access used up before their output could be copied, for the
   * caller to arm again.
   */
  std::vector<PhysicalRange> OnSubmitted(u64 submission) {
    submitted_through_.store(submission, std::memory_order_release);
    unsubmitted_output_ = false;
    std::lock_guard lock(mutex_);
    if (rearm_ranges_.empty()) {
      return {};
    }
    for (auto& [key, owner] : owners_) {
      owner.rearm_pending = false;
    }
    return std::exchange(rearm_ranges_, {});
  }

  /** Ends a frame. GPU thread. */
  void NoteFrame() { ++frame_; }

  /**
   * The read watch callback, from any thread. A read or a write gets the output of the resolves
   * owning the range into guest memory first, and a discard forgets it.
   */
  void OnAccess(PhysicalRange range, PhysicalReadAccess access) {
    if (!range.length || (range.address >> kPageSizeLog2) >= page_count_) {
      return;
    }
    switch (access) {
      case PhysicalReadAccess::kRead:
        MarkRead(range);
        Provide(range, false);
        break;
      case PhysicalReadAccess::kWrite:
        Provide(range, true);
        break;
      case PhysicalReadAccess::kDiscard: {
        // Waits for a copy in flight, which would land over what the pages hold next.
        std::lock_guard copy_lock(copy_mutex_);
        std::lock_guard lock(mutex_);
        SetPageOwner(range.address, range.length, 0);
        break;
      }
    }
  }

  /** Forgets every resolve. */
  void Reset() {
    std::lock_guard copy_lock(copy_mutex_);
    std::lock_guard lock(mutex_);
    for (u32 page = 0; page < page_count_; ++page) {
      page_owners_[page].store(0, std::memory_order_relaxed);
    }
    owners_.clear();
    read_keys_.clear();
    rearm_ranges_.clear();
    read_frames_.clear();
    unsubmitted_output_ = false;
    submit_requested_ = false;
  }

 private:
  struct Owner {
    u32 address = 0;
    u32 length = 0;
    /** The submission the resolve was recorded into. */
    u64 submission = 0;
    u32 frame = 0;
    bool copyable = false;
    bool in_guest_memory = false;
    /** In rearm_ranges_ already. */
    bool rearm_pending = false;
    /** A CPU write landed in the first or the last page, which the resolve covers in part. */
    bool clip_first_page = false;
    bool clip_last_page = false;
  };

  static constexpr u64 MakeKey(u32 address, u32 length) {
    return (static_cast<u64>(address) << 32) | length;
  }

  u32 GetLastPage(u32 address, u32 length) const {
    return std::min((address + (length - 1)) >> kPageSizeLog2, page_count_ - 1);
  }

  void SetPageOwner(u32 address, u32 length, u64 key) {
    for (u32 page = address >> kPageSizeLog2; page <= GetLastPage(address, length); ++page) {
      page_owners_[page].store(key, std::memory_order_relaxed);
    }
  }

  u64 GetPageOwner(u32 page) const { return page_owners_[page].load(std::memory_order_relaxed); }

  /** Records the resolves whose output the CPU read, for the next resolve of the destination. */
  void MarkRead(PhysicalRange range) {
    u64 last_key = 0;
    for (u32 page = range.address >> kPageSizeLog2;
         page <= GetLastPage(range.address, range.length); ++page) {
      const u64 key = GetPageOwner(page);
      if (key && key != last_key) {
        std::lock_guard lock(mutex_);
        read_keys_.insert(key);
        last_key = key;
      }
    }
  }

  /**
   * Copies the output of the resolves owning a range that nothing copied yet. A resolve not
   * submitted yet cannot be copied, as the access cannot make the GPU thread submit, so the access
   * gets the previous contents and the watch is armed again once it is submitted. A write that goes
   * ahead of the copy lands in guest memory, so the later copy of an edge page it hit takes only
   * the resolve's own bytes.
   */
  void Provide(PhysicalRange range, bool write) {
    const u32 first_page = range.address >> kPageSizeLog2;
    const u32 last_page = GetLastPage(range.address, range.length);
    // Every access waits for a copy another one is making, as the copy may cover its pages.
    std::lock_guard copy_lock(copy_mutex_);
    std::unique_lock lock(mutex_);
    u64 last_key = 0;
    for (u32 page = first_page; page <= last_page; ++page) {
      const u64 key = GetPageOwner(page);
      if (!key || key == last_key) {
        continue;
      }
      last_key = key;
      auto owner_it = owners_.find(key);
      if (owner_it == owners_.end()) {
        continue;
      }
      Owner& owner = owner_it->second;
      if (owner.in_guest_memory || !owner.copyable) {
        continue;
      }
      const u32 owner_end = owner.address + owner.length;
      const u32 owner_first_page = owner.address >> kPageSizeLog2;
      const u32 owner_last_page = GetLastPage(owner.address, owner.length);
      if (owner.submission > GetSubmittedThrough()) {
        if (write) {
          ClipEdgePagesWritten(owner, owner_first_page, owner_last_page, first_page, last_page);
        }
        RearmAfterSubmission(owner);
        continue;
      }
      copy_ranges_.clear();
      for (u32 owner_page = owner_first_page; owner_page <= owner_last_page; ++owner_page) {
        if (GetPageOwner(owner_page) != key) {
          continue;
        }
        const u32 page_address = owner_page << kPageSizeLog2;
        if (!copy_ranges_.empty() &&
            copy_ranges_.back().address + copy_ranges_.back().length == page_address) {
          copy_ranges_.back().length += kPageSize;
        } else {
          copy_ranges_.push_back({page_address, kPageSize});
        }
      }
      // The edge pages may be partly another's, but the shared memory buffer holds the latest GPU
      // data for all of them, unless the CPU wrote them before the copy.
      if (!copy_ranges_.empty()) {
        const u32 first_page_base = owner_first_page << kPageSizeLog2;
        const u32 last_page_end = (owner_last_page + 1) << kPageSizeLog2;
        PhysicalRange& first_range = copy_ranges_.front();
        if (owner.clip_first_page && first_range.address == first_page_base) {
          first_range.length -= owner.address - first_page_base;
          first_range.address = owner.address;
        }
        PhysicalRange& last_range = copy_ranges_.back();
        if (owner.clip_last_page && last_range.address + last_range.length == last_page_end) {
          last_range.length -= last_page_end - owner_end;
        }
      }
      // The GPU thread uses the tables during the copy. An owner it resolves again meanwhile holds
      // output that was not copied.
      const u64 owner_submission = owner.submission;
      lock.unlock();
      const bool copied = copy_(copy_ranges_);
      lock.lock();
      owner_it = owners_.find(key);
      if (owner_it == owners_.end() || owner_it->second.submission != owner_submission) {
        continue;
      }
      Owner& copied_owner = owner_it->second;
      if (copied) {
        copied_owner.in_guest_memory = true;
      } else {
        if (write) {
          ClipEdgePagesWritten(copied_owner, owner_first_page, owner_last_page, first_page,
                               last_page);
        }
        RearmAfterSubmission(copied_owner);
      }
    }
  }

  /** Under mutex_. */
  void RearmAfterSubmission(Owner& owner) {
    if (!owner.rearm_pending) {
      owner.rearm_pending = true;
      rearm_ranges_.push_back({owner.address, owner.length});
    }
  }

  /** Under mutex_, when a write to [first_page, last_page] goes ahead of the copy. */
  static void ClipEdgePagesWritten(Owner& owner, u32 owner_first_page, u32 owner_last_page,
                                   u32 first_page, u32 last_page) {
    if ((owner.address & (kPageSize - 1)) && first_page <= owner_first_page &&
        last_page >= owner_first_page) {
      owner.clip_first_page = true;
    }
    if (((owner.address + owner.length) & (kPageSize - 1)) && first_page <= owner_last_page &&
        last_page >= owner_last_page) {
      owner.clip_last_page = true;
    }
  }

  /**
   * Under mutex_, with the table full. Output already copied, or taken over at both ends, goes
   * first, then the oldest quarter, whose later accesses get what guest memory has.
   */
  void PruneOwners() {
    std::erase_if(owners_, [this](const auto& entry) {
      const Owner& owner = entry.second;
      const bool owns_first = GetPageOwner(owner.address >> kPageSizeLog2) == entry.first;
      const bool owns_last = GetPageOwner(GetLastPage(owner.address, owner.length)) == entry.first;
      return owner.in_guest_memory || (!owns_first && !owns_last);
    });
    if (owners_.size() < kMaxOwners) {
      return;
    }
    std::vector<u32> ages;
    ages.reserve(owners_.size());
    for (const auto& [key, owner] : owners_) {
      ages.push_back(frame_ - owner.frame);
    }
    const auto oldest = ages.begin() + static_cast<std::ptrdiff_t>(ages.size() * 3 / 4);
    std::nth_element(ages.begin(), oldest, ages.end());
    const u32 min_age = *oldest;
    std::erase_if(owners_, [this, min_age](const auto& entry) {
      return frame_ - entry.second.frame >= min_age;
    });
  }

  /**
   * Whether the CPU read the destination's output within kReadRecentFrames, not only since its last
   * resolve, as one resolved twice between two reads has its second output unread. GPU thread.
   */
  bool ReadRecently(u64 key, bool read_before) {
    if (read_before) {
      if (read_frames_.size() >= kMaxReadFrames) {
        std::erase_if(read_frames_, [this](const auto& entry) {
          return frame_ - entry.second > kReadRecentFrames;
        });
        if (read_frames_.size() >= kMaxReadFrames) {
          read_frames_.clear();
        }
      }
      read_frames_[key] = frame_;
      return true;
    }
    const auto it = read_frames_.find(key);
    return it != read_frames_.end() && frame_ - it->second <= kReadRecentFrames;
  }

  const u32 page_count_;
  /** The key of the resolve that last wrote each page, or 0. */
  const std::unique_ptr<std::atomic<u64>[]> page_owners_;
  const CopyFunction copy_;
  std::atomic<u64> submitted_through_{0};

  /** Held across a copy by the access that started it, and taken before mutex_. */
  std::mutex copy_mutex_;
  /** Under copy_mutex_. */
  std::vector<PhysicalRange> copy_ranges_;

  /** Guards the tables below. Released during a copy. */
  std::mutex mutex_;
  std::unordered_map<u64, Owner> owners_;
  /** Destinations whose last output the CPU read, until resolved again. */
  std::unordered_set<u64> read_keys_;
  std::vector<PhysicalRange> rearm_ranges_;

  /** GPU thread only. */
  std::unordered_map<u64, u32> read_frames_;
  bool unsubmitted_output_ = false;
  bool submit_requested_ = false;
  u32 frame_ = 0;
};

}  // namespace rex::gpu
