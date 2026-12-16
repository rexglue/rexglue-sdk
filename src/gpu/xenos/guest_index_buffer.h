/**
 * @file        gpu/xenos/guest_index_buffer.h
 * @brief       Reads guest index buffers on the CPU in the order the GPU does.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cstring>

#include <rex/types.h>
#include <rex/xenos/format.h>

namespace rex::gpu {

/**
 * Returns whether the two 16 bit indices of a dword are in the opposite order. The GPU swaps the
 * bytes of whole dwords and reads the low half first.
 */
constexpr bool AreIndexHalvesSwapped(xenos::IndexFormat format, xenos::Endian swap_mode) {
  return format == xenos::IndexFormat::kInt16 &&
         (swap_mode == xenos::Endian::k8in32 || swap_mode == xenos::Endian::k16in32);
}

/** Returns the byte order within one index, apart from AreIndexHalvesSwapped. */
constexpr xenos::Endian GetSingleIndexEndian(xenos::IndexFormat format, xenos::Endian swap_mode) {
  if (!AreIndexHalvesSwapped(format, swap_mode)) {
    return swap_mode;
  }
  return swap_mode == xenos::Endian::k8in32 ? xenos::Endian::k8in16 : xenos::Endian::kNone;
}

class GuestIndexBuffer {
 public:
  /**
   * @param base VGT_DMA_BASE.
   * @param size VGT_DMA_SIZE::num_words, in 16 bit units with both formats.
   */
  GuestIndexBuffer(xenos::IndexFormat format, xenos::Endian swap_mode, u32 base, u32 size)
      : size_log2_(format == xenos::IndexFormat::kInt16 ? 1 : 2),
        swap_mode_(swap_mode),
        base_(base & ~((u32{1} << size_log2_) - 1)),
        count_(size >> (size_log2_ - 1)) {}

  u32 GetCount() const { return count_; }
  /** The address of the memory to pass to Read, a multiple of 4. */
  u32 GetReadAddress() const { return base_ & ~u32{3}; }
  /** The size of the memory that Read needs for the first count indices. */
  u32 GetReadSize(u32 count) const {
    return ((base_ & 3) + (std::min(count, count_) << size_log2_) + 3) & ~u32{3};
  }
  /** Returns all 16 or 32 bits of an index, or 0 past the end. */
  u32 Read(const void* memory, u32 index) const {
    if (index >= count_) {
      return 0;
    }
    const u32 offset = (base_ & 3) + (index << size_log2_);
    u32 dword;
    std::memcpy(&dword, static_cast<const u8*>(memory) + (offset & ~u32{3}), sizeof(dword));
    dword = xenos::GPUSwap(dword, swap_mode_);
    return size_log2_ == 1 ? (dword >> ((offset & 2) * 8)) & UINT16_MAX : dword;
  }

 private:
  u32 size_log2_;
  xenos::Endian swap_mode_;
  u32 base_;
  u32 count_;
};

}  // namespace rex::gpu
