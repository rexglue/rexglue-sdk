/**
 * @file        gpu/xenos/zpd_pass_segments.h
 * @brief       Host occlusion query slots for ZPD query segments kept inside render passes.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <deque>
#include <vector>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Calls run(first, count) for each run of consecutive slots, in ascending order. Sorts and
 * deduplicates indices.
 */
template <typename Run>
void ForEachZpdSlotRun(std::vector<u32>& indices, Run&& run) {
  std::sort(indices.begin(), indices.end());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  for (size_t i = 0; i < indices.size();) {
    size_t end = i + 1;
    while (end < indices.size() && indices[end] == indices[end - 1] + 1) {
      ++end;
    }
    run(indices[i], static_cast<u32>(end - i));
    i = end;
  }
}

/**
 * Host query slots reset ahead of use, outside render passes, so a segment can begin inside a
 * render pass, where a reset is not allowed. Taken in the order added. The refill batch doubles
 * each time a render pass runs out, up to kMaxBatch.
 */
class ZpdResetSlotPool {
 public:
  static constexpr u32 kMinBatch = 8;
  static constexpr u32 kMaxBatch = 256;

  /** Forgets every slot. */
  void Reset(u32 capacity) {
    slots_.clear();
    member_.assign(capacity, 0);
    batch_ = kMinBatch;
  }

  u32 size() const { return static_cast<u32>(slots_.size()); }
  u32 GetBatch() const { return batch_; }
  bool Contains(u32 index) const { return index < member_.size() && member_[index]; }

  /** Slots to reset before the next render pass begins: none until half the batch is used. */
  u32 RefillCount() const { return size() * 2 > batch_ ? 0 : batch_ - size(); }

  /** Adds a slot whose reset is recorded, or was done on the host. */
  void Add(u32 index) {
    if (index >= member_.size() || member_[index]) {
      return;
    }
    member_[index] = 1;
    slots_.push_back(index);
  }

  bool Take(u32& index) {
    if (slots_.empty()) {
      return false;
    }
    index = slots_.front();
    slots_.pop_front();
    member_[index] = 0;
    return true;
  }

  /** Drops a slot taken for another use, which no longer leaves it reset. */
  void Forget(u32 index) {
    if (!Contains(index)) {
      return;
    }
    member_[index] = 0;
    slots_.erase(std::find(slots_.begin(), slots_.end(), index));
  }

  /** A segment found no reset slot inside a render pass. */
  void Grow() { batch_ = std::min(batch_ * 2, kMaxBatch); }

 private:
  std::deque<u32> slots_;
  std::vector<u8> member_;
  u32 batch_ = kMinBatch;
};

/**
 * Results of segments ended inside a render pass, copied once outside it. A slot with a pending
 * copy must be copied before its next reset.
 */
class ZpdSegmentCopies {
 public:
  void Reset(u32 capacity) {
    indices_.clear();
    member_.assign(capacity, 0);
  }

  bool empty() const { return indices_.empty(); }
  u32 size() const { return static_cast<u32>(indices_.size()); }
  bool Contains(u32 index) const { return index < member_.size() && member_[index]; }

  void Add(u32 index) {
    if (index >= member_.size() || member_[index]) {
      return;
    }
    member_[index] = 1;
    indices_.push_back(index);
  }

  /** Calls copy(first, count) for each run of consecutive slots, then forgets them. */
  template <typename Copy>
  void Flush(Copy&& copy) {
    for (u32 index : indices_) {
      member_[index] = 0;
    }
    ForEachZpdSlotRun(indices_, copy);
    indices_.clear();
  }

 private:
  std::vector<u32> indices_;
  std::vector<u8> member_;
};

}  // namespace rex::gpu
