/**
 * @file        gpu/xenos/texture_value_rows.h
 * @brief       The rows that give the values of a fixed-point texture from a host sample.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cmath>
#include <limits>

#include <rex/types.h>

namespace rex::gpu {

/**
 * The rows that turn one component of a host sample into the value of the title. The value is the
 * sample times the scale plus the offset, and the limit where that is below the limit.
 */
struct TextureValueRow {
  f32 scale = 1.0f;
  f32 offset = -0.0f;
  f32 limit = -std::numeric_limits<f32>::infinity();

  bool operator==(const TextureValueRow&) const = default;
};

/** How the stored bits of a component are read. */
enum class TextureValueKind : u8 {
  /** The stored number as a part of the largest. */
  kFraction,
  /** The stored number. */
  kInteger,
  /** The stored number less 2^(bits - 1), as a part of 2^(bits - 1) - 1 and not below -1. */
  kBiasedFraction,
  /** The stored number less 2^(bits - 1). */
  kBiasedInteger,
};

/**
 * Gives the rows of one component.
 *
 * @param kind How the stored bits are read.
 * @param bits The bits of the stored component, 8 or 16.
 * @param largest The number the host sample is a part of: 2^bits - 1, or 1 for a texture that
 *                holds the numbers themselves.
 * @param exponent The power of two the value is multiplied by.
 * @return The rows. Those of kFraction with an exponent of 0 return the sample.
 */
inline TextureValueRow GetTextureValueRow(TextureValueKind kind, u32 bits, f32 largest,
                                          i32 exponent) {
  const double power = std::ldexp(1.0, exponent);
  const double half = std::ldexp(1.0, static_cast<int>(bits) - 1);
  const double highest = half - 1.0;
  TextureValueRow row;
  switch (kind) {
    case TextureValueKind::kFraction:
      row.scale = static_cast<f32>(power);
      break;
    case TextureValueKind::kInteger:
      row.scale = static_cast<f32>(largest * power);
      break;
    case TextureValueKind::kBiasedFraction:
      row.scale = static_cast<f32>(largest / highest * power);
      row.offset = static_cast<f32>(-(half / highest) * power);
      row.limit = static_cast<f32>(-power);
      break;
    case TextureValueKind::kBiasedInteger:
      row.scale = static_cast<f32>(largest * power);
      row.offset = static_cast<f32>(-half * power);
      break;
  }
  return row;
}

}  // namespace rex::gpu
