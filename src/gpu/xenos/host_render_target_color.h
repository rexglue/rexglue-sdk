/**
 * @file        gpu/xenos/host_render_target_color.h
 * @brief       Unorm conversion of host render target colors in the shader, on the CPU.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/xenos/memexport_format.h"
#include "gpu/xenos/pipeline/shader/float16_extended_range.h"

/**
 * With XenosSettings::host_render_target_exact_color, the pixel shader rounds the color written to
 * a host render target to a value of its format, which the host converts exactly:
 * - unorm: clamped, NaN by its sign, truncated to 23 fraction bits and rounded half up, then times
 *   the reciprocal of the maximum;
 * - 16-bit fixed with 10 fraction bits: rounded half up;
 * - float16: rounded to nearest even and clamped, NaN as 0.
 */
namespace rex::gpu::host_render_target_color {

/** Values of GetColorConversion for the formats that have no maximum. */
inline constexpr u32 kFixed16 = u32{1} << 30;
inline constexpr u32 kFloat16 = u32{1} << 31;

/** Between a 16-bit fixed EDRAM component and the host's SNORM. */
inline constexpr f32 kFixed16Scale = 32767.0f;

/**
 * What the shader converts a color to, 0 if nothing. For unorm formats, the maximum of the RGB in
 * bits 0:15 and of the alpha in bits 16:29. 2_10_10_10_AS_10_10_10_10 keeps a 10-bit alpha, which
 * the host render target rounds to its 2 bits.
 *
 * @param fixed16_as_edram Whether the SNORM bits of 16-bit fixed render targets are the EDRAM ones.
 */
constexpr u32 GetColorConversion(xenos::ColorRenderTargetFormat format, bool fixed16_as_edram) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      return 255 | (255 << 16);
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      return 1023 | (3 << 16);
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return 1023 | (1023 << 16);
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      return fixed16_as_edram ? kFixed16 : 0;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return kFloat16;
    default:
      return 0;
  }
}

/** The unorm value of a color component for a maximum of 3, 255 or 1023. */
inline u32 GetUnorm(f32 value, u32 max_value) {
  if (std::isnan(value)) {
    value = (std::bit_cast<u32>(value) >> 31) ? 0.0f : 1.0f;
  }
  const u32 fixed = static_cast<u32>(std::clamp(value, 0.0f, 1.0f) * 8388608.0f);
  // floor(fixed * max_value / 2^23 + 1/2) in 32 bits, fixed split at bit 11.
  return ((fixed >> 11) * max_value +
          (((fixed & 0x7FF) * max_value + (UINT32_C(1) << 22)) >> 11)) >>
         12;
}

/** The color component the shader writes for a maximum of 3, 255 or 1023. */
inline f32 ConvertComponent(f32 value, u32 max_value) {
  const f32 reciprocal =
      max_value == 255 ? 1.0f / 255.0f : (max_value == 1023 ? 1.0f / 1023.0f : 1.0f / 3.0f);
  return static_cast<f32>(GetUnorm(value, max_value)) * reciprocal;
}

/** The component written to a 16-bit fixed render target, before the host clamps it to -1 to 1. */
inline f32 ConvertToFixed16(f32 value) {
  return std::floor(value * 1024.0f + 0.5f) * (1.0f / kFixed16Scale);
}

/** The float16 bits of the component written to a 16-bit float render target. */
inline u32 GetFloat16(f32 value) {
  if (std::isnan(value)) {
    return 0;
  }
  return memexport::FloatToIEEEHalf(std::clamp(value, -float16::kIeeeMax, float16::kIeeeMax));
}

}  // namespace rex::gpu::host_render_target_color
