/**
 * @file        gpu/xd3d/texture_gamma.h
 * @brief       The gamma curve of a texture of 8 bits
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

namespace rex::gpu::xd3d {

/**
 * Returns the linear value in 255ths of an 8 bit code with the gamma sign mode, as a fetch constant
 * slot reads it.
 */
constexpr u8 GetLinearByte(u32 code) {
  const u32 linear = code < 64    ? (code + 2) >> 2
                     : code < 96  ? (code - 31) >> 1
                     : code < 192 ? code - 64
                                  : 2 * code - 255;
  return static_cast<u8>(linear);
}

}  // namespace rex::gpu::xd3d
