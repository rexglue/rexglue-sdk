/**
 * @file        gpu/xenos/vulkan/constant_buffer_binding.h
 * @brief       Buffers, ranges and dynamic offsets of the guest constant buffer descriptors.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>

#include <rex/types.h>

namespace rex::gpu::vulkan {

/**
 * Tracks the constant buffers of a set of dynamic uniform buffer descriptors. The set holds the
 * buffer and range of each binding, and the offsets are given when the set is bound. Buffer is
 * VkBuffer in the driver.
 */
template <typename Buffer, u32 Count>
class DynamicConstantBindings {
 public:
  struct UpdateResult {
    /** The set must be written again, the buffer or range differs from the written one. */
    bool rewrite;
    /** The set must be bound again with the new offsets. */
    bool offset_changed;
  };

  UpdateResult Update(u32 index, Buffer buffer, u64 range, u32 offset) {
    UpdateResult result;
    result.rewrite = !written_ || buffers_[index] != buffer || ranges_[index] != range;
    result.offset_changed = offsets_[index] != offset;
    buffers_[index] = buffer;
    ranges_[index] = range;
    offsets_[index] = offset;
    return result;
  }

  /** Count offsets in binding order. */
  const u32* GetOffsets() const { return offsets_.data(); }

  /** The set is gone, so the next update of each binding rewrites. */
  void Invalidate() { written_ = false; }

  /** A set was written with the buffers and ranges of the last updates. */
  void MarkWritten() { written_ = true; }

 private:
  std::array<Buffer, Count> buffers_{};
  std::array<u64, Count> ranges_{};
  std::array<u32, Count> offsets_{};
  bool written_ = false;
};

}  // namespace rex::gpu::vulkan
