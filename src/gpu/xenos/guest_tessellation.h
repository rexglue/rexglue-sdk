/**
 * @file        gpu/xenos/guest_tessellation.h
 * @brief       Segments of a tessellated edge and where the guest tessellator puts them.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <bit>

#include <rex/types.h>

namespace rex::gpu::guest_tessellation {

/**
 * The level as the tessellator reads it, in 1/256. It only has the two low bits of the exponent, so
 * from 1 to 16 it is the level, 0.5 is 8, 16 is 1 and 0 is 2.
 */
constexpr u32 GetLevel(f32 level) {
  const u32 bits = std::bit_cast<u32>(level);
  return (((bits & 0x7FFFFF) | 0x800000) << (((bits >> 23) + 1) & 3)) >> 15;
}

/** Equal segments of each edge of a triangle in discrete mode, from the truncated level. */
constexpr u32 GetDiscreteSegments(f32 level) {
  return (GetLevel(level) >> 8) + 1;
}

/** Length of a segment in discrete mode, the last one of an edge may be longer. */
constexpr f32 GetDiscreteStep(f32 level) {
  // NOLINTNEXTLINE(bugprone-integer-division): the console divides integers
  return static_cast<f32>(1024 / GetDiscreteSegments(level)) * 0x1p-10f;
}

/**
 * Segments of each edge in continuous mode. Both halves of an edge have as many, the one at the
 * middle may be shorter.
 */
constexpr u32 GetContinuousSegments(f32 level) {
  return ((GetLevel(level) + 0x100 + 0x1FF) >> 9) * 2;
}

/** Length of a segment in continuous mode, between the reciprocals of two segment counts. */
constexpr f32 GetContinuousStep(f32 level) {
  const u32 fixed = GetLevel(level);
  const u32 segments = (fixed >> 8) + 1;
  const u32 length = 1024 / segments;
  // NOLINTNEXTLINE(bugprone-integer-division): the console divides integers
  return static_cast<f32>(length * 256 - (length - 1024 / (segments + 1)) * (fixed & 0xFF)) *
         0x1p-18f;
}

}  // namespace rex::gpu::guest_tessellation
