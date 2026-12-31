/**
 * @file        gpu/xenos/host/gpu_zone_ring.h
 * @brief       Timestamp query ranges of the submissions that a profiler measures.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <deque>
#include <optional>

#include <rex/assert.h>
#include <rex/types.h>

namespace rex::gpu {

/**
 * Divides the queries of a heap into one contiguous range per submission and reuses a range after
 * its submission completes. Needs no device and is not thread safe.
 */
class GPUZoneRing {
 public:
  struct Range {
    u64 submission = 0;
    u64 connection = 0; /**< The profiler connection that has the zones of the submission. */
    u32 first = 0;
    u32 capacity = 0;
    u32 used = 0;
  };

  /** @param query_count The queries of the heap. */
  explicit GPUZoneRing(u32 query_count = 0) : query_count_(query_count) {}

  /**
   * Opens the range of a submission. The submissions come in ascending order.
   *
   * @param capacity The queries the submission needs, at least 1.
   * @return False when the free queries do not suffice. The submission then has no range.
   */
  bool Open(u64 submission, u64 connection, u32 capacity) {
    REX_ASSERT(!open_ && capacity != 0);
    u32 first = 0;
    if (ranges_.empty()) {
      first = next_ + capacity <= query_count_ ? next_ : 0;
      if (capacity > query_count_) {
        return false;
      }
    } else {
      const u32 oldest = ranges_.front().first;
      if (next_ > oldest) {
        if (next_ + capacity <= query_count_) {
          first = next_;
        } else if (capacity > oldest) {
          return false;
        }
      } else if (next_ + capacity <= oldest) {
        first = next_;
      } else {
        return false;
      }
    }
    ranges_.push_back({submission, connection, first, capacity, 0});
    open_ = true;
    return true;
  }

  bool IsOpen() const { return open_; }

  /** Returns the open range. */
  const Range& GetOpen() const {
    REX_ASSERT(open_);
    return ranges_.back();
  }

  /** Returns the queries of the open range that Take has not returned. */
  u32 GetFree() const { return GetOpen().capacity - GetOpen().used; }

  /** Takes the next query of the open range. */
  u32 Take() {
    REX_ASSERT(open_ && ranges_.back().used < ranges_.back().capacity);
    Range& range = ranges_.back();
    return range.first + range.used++;
  }

  /** Closes the open range and frees the queries it did not take. */
  void Close() {
    REX_ASSERT(open_);
    open_ = false;
    next_ = ranges_.back().first + ranges_.back().used;
    if (ranges_.back().used == 0) {
      ranges_.pop_back();
    }
  }

  /**
   * Removes the oldest closed range of the completed submissions and frees its queries.
   *
   * @param completed The last completed submission.
   * @return The range, or empty when no range has completed.
   */
  std::optional<Range> PopCompleted(u64 completed) {
    if (ranges_.empty() || ranges_.front().submission > completed ||
        (open_ && ranges_.size() == 1)) {
      return std::nullopt;
    }
    const Range range = ranges_.front();
    ranges_.pop_front();
    return range;
  }

 private:
  u32 query_count_;
  u32 next_ = 0;
  bool open_ = false;
  std::deque<Range> ranges_;
};

}  // namespace rex::gpu