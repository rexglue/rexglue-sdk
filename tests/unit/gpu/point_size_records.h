/**
 * @file        tests/unit/gpu/point_size_records.h
 * @brief       The point size cases that the CPU and the emitted HLSL are checked with.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <span>

#include <rex/types.h>

namespace rex::test {

/** One written point size and its limits. */
struct PointSizeCase {
  /** The float bits of the written size. */
  u32 bits = 0;
  /** The limits in 1/8 pixel. */
  u32 minimum = 0;
  u32 maximum = 0;
  /** The size in 1/8 pixel. */
  u32 eighths = 0;
};

/** The limits 9 and 79 in 1/8 pixel, and the ends of the range of the register fields. */
inline constexpr std::array<PointSizeCase, 24> kPointSizeCases = {{
    {0x40800000, 9, 79, 32},          // 4
    {0x40880000, 9, 79, 34},          // 4.25
    {0x40810000, 9, 79, 32},          // 4.03125, cut to 32
    {0x40830000, 9, 79, 33},          // 4.09375, a tie
    {0x40850000, 9, 79, 33},          // 4.15625, a tie
    {0x3F900000, 9, 79, 9},           // 1.125, the minimum
    {0x3F8FFFFF, 9, 79, 9},           // below 1.125, cut below the minimum
    {0x411E0000, 9, 79, 79},          // 9.875, the maximum
    {0x411FFFFF, 9, 79, 79},          // below 10, rounds past the maximum
    {0x41200000, 9, 79, 79},          // 10
    {0x00000000, 9, 79, 9},           // 0
    {0x00000001, 0, 79, 0},           // the smallest denormal
    {0x3D800000, 0, 79, 1},           // 0.0625, a tie
    {0x80000000, 9, 79, 9},           // -0
    {0xC0800000, 0, 79, 0},           // -4
    {0xFF800000, 9, 79, 9},           // negative infinity
    {0x7F800000, 9, 79, 79},          // infinity
    {0x7FC00000, 9, 79, 79},          // a positive NaN
    {0x45FFFFFF, 0, 0xFFFF, 0xFFFF},  // below 8192
    {0x46000000, 0, 0xFFFF, 0xFFFF},  // 8192
    {0x45FFFE00, 0, 0xFFFF, 0xFFFE},  // 8191.75
    {0x40000000, 40, 20, 40},         // a minimum above the maximum, below both
    {0x40200000, 40, 20, 40},         // the same at the maximum
    {0x40800000, 40, 20, 20},         // the same above the maximum
}};

/**
 * Compares a diameter with a record of R-POINTSIZE.txt, one point in a cell of 16 by 16 pixels. A
 * pixel is lit when its center lies within half the diameter of the point on each axis, the low
 * edge included.
 *
 * @param record The position in 1/16 pixel, the size, the limits and the lit columns and rows.
 * @param eighths The diameter in 1/8 pixel.
 * @return True when the lit columns and rows are those of the record.
 */
inline bool IsPointRecordLit(std::span<const u32> record, u32 eighths) {
  std::array<u32, 2> masks = {};
  for (u32 axis = 0; axis < 2; ++axis) {
    const i32 position = static_cast<i32>(record[axis]);
    const i32 first = position / 256 * 16;
    // Half the diameter in 1/16 pixel is the diameter in 1/8 pixel.
    const i32 half = static_cast<i32>(eighths);
    for (i32 pixel = 0; pixel < 16; ++pixel) {
      const i32 center = (first + pixel) * 16 + 8;
      if (center >= position - half && center < position + half) {
        masks[axis] |= u32{1} << pixel;
      }
    }
  }
  const bool is_dark = !masks[0] || !masks[1];
  return record[4] == (is_dark ? 0 : masks[0]) && record[5] == (is_dark ? 0 : masks[1]);
}

}  // namespace rex::test
