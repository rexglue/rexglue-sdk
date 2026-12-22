/**
 * @file        xenos/shader/texture_border_code.h
 * @brief       The Xenos border colors of a texture fetch, as 8 bit values and as float32 bits.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/types.h>

namespace rex::gpu::fetch {

/**
 * The four border colors of a texture with 8 bit channels, components x to w of the fetch result
 * in 255ths. A border tap takes these values in place of the decoded channels of a texel.
 */
inline constexpr std::array<std::array<u32, 4>, 4> kBorderColors8 = {{
    {0, 0, 0, 0},
    {255, 255, 255, 255},
    {128, 16, 128, 0},
    {16, 128, 128, 0},
}};

namespace detail {

/** The float32 bits of an 8 bit unsigned fraction channel, value / 255 on the 2^-16 grid. */
constexpr u32 GetFraction8Bits(u32 value) {
  const u32 number = value * 257 + (value >> 7);
  if (number == 0) {
    return 0;
  }
  u32 highest_bit = 16;
  while (!(number >> highest_bit)) {
    --highest_bit;
  }
  return ((127 - 16 + highest_bit) << 23) | ((number << (23 - highest_bit)) & 0x7FFFFF);
}

constexpr std::array<std::array<u32, 4>, 4> MakeBorderColorBits() {
  std::array<std::array<u32, 4>, 4> bits = {};
  for (u32 color = 0; color < 4; ++color) {
    for (u32 component = 0; component < 4; ++component) {
      bits[color][component] = GetFraction8Bits(kBorderColors8[color][component]);
    }
  }
  return bits;
}

}  // namespace detail

/**
 * The four border colors as the float32 bits of components x to w of the fetch result, each the
 * unsigned fraction of its 8 bit value. A border tap of a point fetch takes these bits in place of
 * the decoded components of a texel, in every sign mode and number mode.
 */
inline constexpr std::array<std::array<u32, 4>, 4> kBorderColorBits = detail::MakeBorderColorBits();

}  // namespace rex::gpu::fetch
