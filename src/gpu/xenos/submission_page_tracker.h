/**
 * @file        gpu/xenos/submission_page_tracker.h
 * @brief       Pages of shared memory the open submission has used.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>

namespace rex::gpu {

/** A bitmap of pages, all clear as constructed. Ranges are first pages and page counts. */
class SubmissionPageTracker {
 public:
  explicit SubmissionPageTracker(u32 page_count) : blocks_((size_t{page_count} + 63) / 64) {}

  void Mark(u32 page_first, u32 page_count) {
    ForEachBlock(page_first, page_count, [this](size_t block, u64 bits) {
      blocks_[block] |= bits;
      return true;
    });
    if (page_count) {
      block_first_ = std::min(block_first_, size_t{page_first} / 64);
      block_end_ = std::max(block_end_, (size_t{page_first} + page_count - 1) / 64 + 1);
    }
  }

  /** Whether any page of the ranges is marked. */
  bool IsAnyMarked(std::span<const std::pair<u32, u32>> ranges) const {
    for (const auto& [page_first, page_count] : ranges) {
      if (!ForEachBlock(page_first, page_count,
                        [this](size_t block, u64 bits) { return !(blocks_[block] & bits); })) {
        return true;
      }
    }
    return false;
  }

  void Clear() {
    if (block_first_ < block_end_) {
      std::fill(blocks_.begin() + static_cast<std::ptrdiff_t>(block_first_),
                blocks_.begin() + static_cast<std::ptrdiff_t>(block_end_), u64{0});
    }
    block_first_ = SIZE_MAX;
    block_end_ = 0;
  }

 private:
  /** Calls the function with each block and its bits in the range, until it returns false. */
  template <typename Function>
  static bool ForEachBlock(u32 page_first, u32 page_count, const Function& function) {
    size_t page = page_first;
    const size_t page_end = page + page_count;
    while (page < page_end) {
      const size_t bit = page & 63;
      const size_t count = std::min(size_t{64} - bit, page_end - page);
      const u64 bits = count == 64 ? UINT64_MAX : ((u64{1} << count) - 1) << bit;
      if (!function(page >> 6, bits)) {
        return false;
      }
      page += count;
    }
    return true;
  }

  std::vector<u64> blocks_;
  /** The blocks that may have marks. */
  size_t block_first_ = SIZE_MAX;
  size_t block_end_ = 0;
};

}  // namespace rex::gpu
