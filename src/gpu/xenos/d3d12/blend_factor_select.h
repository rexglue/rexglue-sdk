/**
 * @file        gpu/xenos/d3d12/blend_factor_select.h
 * @brief       D3D12 OMSetBlendFactor selection for Xenos constant-alpha blend factors
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstring>

#include <rex/types.h>
#include <rex/xenos/register.h>

namespace rex::gpu::d3d12 {

enum class HostBlendFactorChoice : u8 {
  // (R, G, B, A) as stored in RB_BLEND_RED..ALPHA.
  kRgba,
  // (A, A, A, A): at least one active color target blends with constant alpha and none with
  // constant color.
  kAlphaReplicated,
  // Active color targets mix constant color and constant alpha; falls back to (R, G, B, A).
  kMixed,
};

// Returns a 4-bit mask of color render targets that are both bound on the host render target path
// (bit 1 + i of bound_depth_and_color_render_target_bits; bit 0 is depth) and have a nonzero
// 4-bit write mask in normalized_color_mask.
inline u32 HostBlendColorRtMask(u32 normalized_color_mask,
                                u32 bound_depth_and_color_render_target_bits) {
  u32 color_rt_mask = 0;
  for (u32 i = 0; i < 4; ++i) {
    bool bound = (bound_depth_and_color_render_target_bits & (u32{1} << (1 + i))) != 0;
    bool written = ((normalized_color_mask >> (i * 4)) & 0xF) != 0;
    if (bound && written) {
      color_rt_mask |= u32{1} << i;
    }
  }
  return color_rt_mask;
}

inline bool IsHostBlendConstantColorFactor(xenos::BlendFactor factor) {
  return factor == xenos::BlendFactor::kConstantColor ||
         factor == xenos::BlendFactor::kOneMinusConstantColor;
}

inline bool IsHostBlendConstantAlphaFactor(xenos::BlendFactor factor) {
  return factor == xenos::BlendFactor::kConstantAlpha ||
         factor == xenos::BlendFactor::kOneMinusConstantAlpha;
}

// Xenos blend factors kConstantAlpha and kOneMinusConstantAlpha map to D3D12_BLEND_BLEND_FACTOR
// and D3D12_BLEND_INV_BLEND_FACTOR on the host render target path. D3D12 reads OMSetBlendFactor
// per channel, so RGB channels would receive RB_BLEND_RED/GREEN/BLUE instead of RB_BLEND_ALPHA.
// When any active color target uses constant-alpha color blend factors and none uses constant-color
// factors, replicate A into all four channels. Uses memcpy so NaN bit patterns are preserved.
inline HostBlendFactorChoice SelectHostBlendFactor(const xenos::reg::RB_BLENDCONTROL blendcontrol[4],
                                                   u32 color_rt_mask, const f32 constant_rgba[4],
                                                   f32 factor_out[4]) {
  bool constant_color = false;
  bool constant_alpha = false;
  for (u32 i = 0; i < 4; ++i) {
    if (!(color_rt_mask & (u32{1} << i))) {
      continue;
    }
    const xenos::reg::RB_BLENDCONTROL bc = blendcontrol[i];
    constant_color = constant_color || IsHostBlendConstantColorFactor(bc.color_srcblend) ||
                     IsHostBlendConstantColorFactor(bc.color_destblend);
    constant_alpha = constant_alpha || IsHostBlendConstantAlphaFactor(bc.color_srcblend) ||
                     IsHostBlendConstantAlphaFactor(bc.color_destblend);
  }
  if (constant_color && constant_alpha) {
    std::memcpy(factor_out, constant_rgba, sizeof(f32) * 4);
    return HostBlendFactorChoice::kMixed;
  }
  if (constant_alpha) {
    for (u32 c = 0; c < 4; ++c) {
      std::memcpy(&factor_out[c], &constant_rgba[3], sizeof(f32));
    }
    return HostBlendFactorChoice::kAlphaReplicated;
  }
  std::memcpy(factor_out, constant_rgba, sizeof(f32) * 4);
  return HostBlendFactorChoice::kRgba;
}

}  // namespace rex::gpu::d3d12
