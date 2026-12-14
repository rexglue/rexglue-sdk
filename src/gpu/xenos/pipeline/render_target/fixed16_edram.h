/**
 * @file        gpu/xenos/pipeline/render_target/fixed16_edram.h
 * @brief       16-bit fixed EDRAM components with 10 fraction bits, and their host remap.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cmath>

#include <rex/types.h>

namespace rex::gpu::fixed16 {

/**
 * k_16_16 and k_16_16_16_16 EDRAM components. With 10 fraction bits (s5.10), a value scaled by 1024
 * is rounded half up and saturated, so the range is -32 (0x8000) to 32767/1024 (0x7FFF). Otherwise
 * -32 to 32 is scaled to -32767 to 32767.
 */
inline constexpr f32 kMin = -32.0f;
inline constexpr f32 kS5Point10Scale = 1024.0f;
inline constexpr f32 kS5Point10Max = 32767.0f / 1024.0f;
inline constexpr f32 kUnitMax = 32.0f;
inline constexpr f32 kUnitScale = 32767.0f / 32.0f;

/** Largest value of the encoding. */
constexpr f32 GetMax(bool s5_10) {
  return s5_10 ? kS5Point10Max : kUnitMax;
}

/**
 * Host render targets storing -1 to 1 take the values multiplied by this. With s5.10 the 16-bit
 * SNORM value is the EDRAM one, and only -32 is outside, folded into -32767/1024.
 */
constexpr f32 GetHostRemap(bool s5_10) {
  return s5_10 ? 1024.0f / 32767.0f : 1.0f / 32.0f;
}
/** Undoes GetHostRemap, for the blend inputs that need the guest values. */
constexpr f32 GetHostRemapUndo(bool s5_10) {
  return s5_10 ? 32767.0f / 1024.0f : 32.0f;
}

/** The s5.10 bits of a value as the interlock pack emits them, with NaN as 0. */
inline u16 PackS5Point10(f32 value) {
  if (std::isnan(value)) {
    value = 0.0f;
  }
  return static_cast<u16>(static_cast<i32>(
      std::floor(std::clamp(value, kMin, kS5Point10Max) * kS5Point10Scale + 0.5f)));
}

/** The value of s5.10 bits as the interlock unpack and the resolves read them. */
constexpr f32 UnpackS5Point10(u16 bits) {
  return static_cast<f32>(static_cast<i16>(bits)) * (1.0f / kS5Point10Scale);
}

}  // namespace rex::gpu::fixed16
