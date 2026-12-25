/**
 * @file        gpu/xenos/d3d12/blend_state.h
 * @brief       Blend factors for the outputs of the translated pixel shaders.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <d3d12.h>

#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"

namespace rex::gpu::d3d12 {

/** Blend reading the pixel shader's o1 in place of one reading the source color or alpha. */
constexpr D3D12_BLEND GetDualSourceBlend(D3D12_BLEND blend) {
  switch (blend) {
    case D3D12_BLEND_SRC_COLOR:
      return D3D12_BLEND_SRC1_COLOR;
    case D3D12_BLEND_INV_SRC_COLOR:
      return D3D12_BLEND_INV_SRC1_COLOR;
    case D3D12_BLEND_SRC_ALPHA:
      return D3D12_BLEND_SRC1_ALPHA;
    case D3D12_BLEND_INV_SRC_ALPHA:
      return D3D12_BLEND_INV_SRC1_ALPHA;
    default:
      return blend;
  }
}

/**
 * Changes the guest factors of a render target to the ones for the outputs of the pixel shader.
 *
 * @param blend_desc The blend with the guest factors.
 * @param rt0_dual_source draw_state::RT0DualSource::kNone for the other render targets.
 * @param is_alpha_2bit Whether the target is in draw_state::Alpha2BitOutputs::targets.
 */
constexpr void SetPixelShaderOutputFactors(D3D12_RENDER_TARGET_BLEND_DESC& blend_desc,
                                           draw_state::RT0DualSource rt0_dual_source,
                                           bool is_alpha_2bit,
                                           xenos::ColorRenderTargetFormat format) {
  const auto get_blend = [](xenos::BlendFactor factor) {
    return factor == xenos::BlendFactor::kOne ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
  };
  const draw_state::Alpha2BitBlendFactors alpha_factors =
      draw_state::GetAlpha2BitBlendFactors(rt0_dual_source, is_alpha_2bit, format,
                                           blend_desc.DestBlendAlpha == D3D12_BLEND_INV_SRC_ALPHA);
  if (rt0_dual_source != draw_state::RT0DualSource::kNone) {
    for (D3D12_BLEND* blend : {&blend_desc.SrcBlend, &blend_desc.DestBlend,
                               &blend_desc.SrcBlendAlpha, &blend_desc.DestBlendAlpha}) {
      *blend = GetDualSourceBlend(*blend);
    }
  }
  if (alpha_factors.source) {
    blend_desc.SrcBlendAlpha = get_blend(*alpha_factors.source);
  }
  if (alpha_factors.dest) {
    blend_desc.DestBlendAlpha = get_blend(*alpha_factors.dest);
  }
}

}  // namespace rex::gpu::d3d12
