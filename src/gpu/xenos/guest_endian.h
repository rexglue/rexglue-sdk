/**
 * @file        gpu/xenos/guest_endian.h
 * @brief       Guest memory stores and loads with the GPUENDIAN swap of a PM4 address operand.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <span>

#include <rex/guest.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/xenos/format.h>

#include "xenos/physical_memory.h"

namespace rex::gpu {

/** A PM4 memory operand: a dword address with the GPUENDIAN swap in its low 2 bits. */
struct GuestEndianAddress {
  u32 address = 0;
  xenos::Endian endian = xenos::Endian::kNone;
};

constexpr GuestEndianAddress SplitGuestEndianAddress(u32 operand) {
  return {operand & ~u32(3), static_cast<xenos::Endian>(operand & 3)};
}

/**
 * The big endian word StoreRelease32 takes so a GPU dword lands in memory with a swap. The GPU is
 * little endian: kNone leaves the dword byte reversed to the guest CPU, k8in32 makes it native.
 */
inline u32 GuestStoreWord(u32 value, xenos::Endian endian) {
  return rex::byte_swap(xenos::SwapEndian(value, endian));
}

/** The GPU dword a swap reads from the big endian word LoadAcquire32 returned. */
inline u32 GuestLoadWord(u32 big_endian, xenos::Endian endian) {
  return xenos::SwapEndian(rex::byte_swap(big_endian), endian);
}

/** Stores a GPU dword at the operand's address with its swap, with release ordering. */
[[nodiscard]] inline Result<void> StoreReleaseWithEndian(IPhysicalMemory& memory, u32 operand,
                                                         u32 value) {
  const GuestEndianAddress target = SplitGuestEndianAddress(operand);
  return memory.StoreRelease32(target.address & kPhysicalAddressMask,
                               GuestStoreWord(value, target.endian));
}

/** Loads a GPU dword from the operand's address with its swap, with acquire ordering. */
[[nodiscard]] inline Result<u32> LoadAcquireWithEndian(IPhysicalMemory& memory, u32 operand) {
  const GuestEndianAddress target = SplitGuestEndianAddress(operand);
  auto value = memory.LoadAcquire32(target.address & kPhysicalAddressMask);
  if (!value) {
    return std::unexpected(value.error());
  }
  return GuestLoadWord(*value, target.endian);
}

/**
 * Stores 16 bit GPU words two per dword, the first in the low half, with the operand's swap.
 * Writes nothing when the range runs past the end of physical memory, and stops at the first dword
 * that fails.
 *
 * @param words An even number of words.
 */
[[nodiscard]] inline Result<void> StoreReleaseWordsWithEndian(IPhysicalMemory& memory, u32 operand,
                                                              std::span<const u16> words) {
  const GuestEndianAddress target = SplitGuestEndianAddress(operand);
  const u32 base = target.address & kPhysicalAddressMask;
  const size_t dwords = words.size() / 2;
  // Masking each dword would wrap the tail of the range to physical 0.
  if (u64(base) + dwords * sizeof(u32) > u64(kPhysicalAddressMask) + 1) {
    return Err(ErrorCategory::kMemory, "the range runs past the end of physical memory");
  }
  for (size_t i = 0; i < dwords; ++i) {
    const u32 value = u32(words[i * 2]) | (u32(words[i * 2 + 1]) << 16);
    if (auto stored = memory.StoreRelease32(base + u32(i * sizeof(u32)),
                                            GuestStoreWord(value, target.endian));
        !stored) {
      return stored;
    }
  }
  return {};
}

}  // namespace rex::gpu
