/**
 * @file        gpu/xenos/zpd_interlock_counter.h
 * @brief       Layout of the occlusion sample counters the interlock pixel shaders add to.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <span>

#include <rex/types.h>

/**
 * The interlock pixel shaders add the samples that pass their depth and stencil test to a counter
 * slot, one per host occlusion query index. Each slot holds kCopies counters, each in its own
 * kCopyStrideBytes line, and a pixel adds to the copy of its position in a 4x4 tile. A readback
 * takes the counter of every copy.
 */
namespace rex::gpu::zpd_interlock_counter {

constexpr u32 kCopies = 16;
constexpr u32 kCopyStrideBytes = 128;
constexpr u32 kCopyStrideWords = kCopyStrideBytes / sizeof(u32);
constexpr u32 kSlotBytes = kCopies * kCopyStrideBytes;
constexpr u32 kSlotWords = kSlotBytes / sizeof(u32);
/** Bytes of a slot's counters in the readback buffer, the copies packed. */
constexpr u32 kReadbackSlotBytes = kCopies * sizeof(u32);
/** The counter index of draws outside a measured interval, which add to no slot. */
constexpr u32 kNoSlot = std::numeric_limits<u32>::max();

/** The copy that a host pixel adds to. */
constexpr u32 GetCopyIndex(u32 x, u32 y) {
  return (x & 3) | ((y & 3) << 2);
}

/** The word of the counter buffer that a host pixel adds to for a slot. */
constexpr u32 GetCounterWord(u32 slot, u32 x, u32 y) {
  return slot * kSlotWords + GetCopyIndex(x, y) * kCopyStrideWords;
}

/** A copy of a slot's counter from the counter buffer to the readback buffer. */
struct ReadbackCopy {
  u64 source_offset;
  u64 dest_offset;
};

/** The copies that read a slot's counters back, one 4-byte region per counter. */
constexpr std::array<ReadbackCopy, kCopies> GetReadbackCopies(u32 slot) {
  std::array<ReadbackCopy, kCopies> copies = {};
  for (u32 i = 0; i < kCopies; ++i) {
    copies[i].source_offset = u64{slot} * kSlotBytes + u64{i} * kCopyStrideBytes;
    copies[i].dest_offset = u64{slot} * kReadbackSlotBytes + u64{i} * sizeof(u32);
  }
  return copies;
}

/** The samples of a slot from its read back counters. */
inline u64 SumReadbackSlot(std::span<const u32, kCopies> counters) {
  u64 sum = 0;
  for (u32 counter : counters) {
    sum += counter;
  }
  return sum;
}

}  // namespace rex::gpu::zpd_interlock_counter
