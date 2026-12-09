/**
 * @file        gpu/xenos/pipeline/shader/float16_extended_range.h
 * @brief       Xenos float16 with the extended range, built from host IEEE float16 conversions.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>

#include <rex/types.h>

namespace rex::gpu::float16 {

/**
 * The Xenos float16 has no infinity or NaN. Exponent 31 holds finite values, so the largest
 * magnitude is 131008 (0x7FFF) instead of 65504 (0x7BFF).
 */
inline constexpr f32 kIeeeMax = 65504.0f;
inline constexpr f32 kExtendedMax = 131008.0f;
inline constexpr u32 kExponentMask = 0x7C00;
inline constexpr u32 kExponentOne = 0x0400;

/**
 * The steps the shader translators emit to convert a float32 to the extended range with a host
 * IEEE conversion. NaN becomes 0. Magnitudes above 65504 are clamped to 131008, halved, converted
 * and moved up one exponent, so the host conversion never overflows and its overflow behavior does
 * not matter.
 *
 * @param host_to_f16 The host conversion, f32 to the 16 bit IEEE encoding.
 */
template <typename HostToF16>
constexpr u16 Float32ToExtendedRangeSteps(f32 value, HostToF16 host_to_f16) {
  if (value != value) {
    value = 0.0f;
  }
  if (value > kIeeeMax || value < -kIeeeMax) {
    const f32 halved = std::clamp(value, -kExtendedMax, kExtendedMax) * 0.5f;
    return static_cast<u16>(host_to_f16(halved) + kExponentOne);
  }
  return static_cast<u16>(host_to_f16(value));
}

/**
 * The steps the shader translators emit to convert an extended range float16 to float32 with a host
 * IEEE conversion. Exponent 31 is moved down one exponent, converted and doubled.
 *
 * @param host_to_f32 The host conversion, the 16 bit IEEE encoding to f32.
 */
template <typename HostToF32>
constexpr f32 ExtendedRangeToFloat32Steps(u16 value, HostToF32 host_to_f32) {
  if ((value & kExponentMask) == kExponentMask) {
    return host_to_f32(static_cast<u16>(value - kExponentOne)) * 2.0f;
  }
  return host_to_f32(value);
}

}  // namespace rex::gpu::float16
