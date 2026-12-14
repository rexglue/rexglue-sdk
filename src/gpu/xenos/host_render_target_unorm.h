/**
 * @file        gpu/xenos/host_render_target_unorm.h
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

/**
 * With SPIRVShaderTranslator::SetHostRenderTargetExactUnorm, the pixel shader converts a color
 * written to a fixed point host render target to its unorm value: clamped, NaN by its sign,
 * truncated to 23 fraction bits and rounded half up, then times the reciprocal of the maximum,
 * which the host converts back to the same unorm value.
 */
namespace rex::gpu::host_render_target_unorm {

/**
 * The maximum of the RGB in bits 0:15 and of the alpha in bits 16:31 of a format the shader
 * converts, 0 for the others. 2_10_10_10_AS_10_10_10_10 keeps a 10-bit alpha, which the host
 * render target rounds to its 2 bits.
 */
constexpr u32 GetColorUnormMax(xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      return 255 | (255 << 16);
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      return 1023 | (3 << 16);
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return 1023 | (1023 << 16);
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

}  // namespace rex::gpu::host_render_target_unorm
