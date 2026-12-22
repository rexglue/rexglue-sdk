/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Split out of vulkan/pipeline_cache
 */

#pragma once

#include <rex/types.h>
#include <rex/xenos/state.h>
#include "gpu/xenos/draw_state.h"

// The same core header configuration as gpu/xenos/host/vulkan/api.h, without the platform headers.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <vulkan/vulkan_core.h>

namespace rex::gpu::vulkan {

/** Host blend factor in a pipeline key. The order indexes the VkBlendFactor table. */
// NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
enum class PipelineBlendFactor : u32 {
  kZero,
  kOne,
  kSrcColor,
  kOneMinusSrcColor,
  kDstColor,
  kOneMinusDstColor,
  kSrcAlpha,
  kOneMinusSrcAlpha,
  kDstAlpha,
  kOneMinusDstAlpha,
  kConstantColor,
  kOneMinusConstantColor,
  kConstantAlpha,
  kOneMinusConstantAlpha,
  kSrcAlphaSaturate,
};

/** Host factor of a guest color slot factor. Unknown values map to zero. */
inline PipelineBlendFactor GetColorBlendFactor(xenos::BlendFactor factor) {
  // 32 entries cover the 0x1F mask.
  static constexpr PipelineBlendFactor kMap[32] = {
      /*  0 */ PipelineBlendFactor::kZero,
      /*  1 */ PipelineBlendFactor::kOne,
      /*  2 */ PipelineBlendFactor::kZero,
      /*  3 */ PipelineBlendFactor::kZero,
      /*  4 */ PipelineBlendFactor::kSrcColor,
      /*  5 */ PipelineBlendFactor::kOneMinusSrcColor,
      /*  6 */ PipelineBlendFactor::kSrcAlpha,
      /*  7 */ PipelineBlendFactor::kOneMinusSrcAlpha,
      /*  8 */ PipelineBlendFactor::kDstColor,
      /*  9 */ PipelineBlendFactor::kOneMinusDstColor,
      /* 10 */ PipelineBlendFactor::kDstAlpha,
      /* 11 */ PipelineBlendFactor::kOneMinusDstAlpha,
      /* 12 */ PipelineBlendFactor::kConstantColor,
      /* 13 */ PipelineBlendFactor::kOneMinusConstantColor,
      /* 14 */ PipelineBlendFactor::kConstantAlpha,
      /* 15 */ PipelineBlendFactor::kOneMinusConstantAlpha,
      /* 16 */ PipelineBlendFactor::kSrcAlphaSaturate,
  };
  return kMap[static_cast<u32>(factor) & 0x1F];
}

/**
 * Host factor of a guest color slot factor. Without constant alpha color factors (portability
 * subset), constant alpha reads the constant color, which draw_state::GetHostBlendConstant fills
 * with the alpha where no target needs the color.
 */
inline PipelineBlendFactor GetColorBlendFactor(xenos::BlendFactor factor,
                                               bool constant_alpha_color_factors) {
  PipelineBlendFactor host_factor = GetColorBlendFactor(factor);
  if (!constant_alpha_color_factors) {
    if (host_factor == PipelineBlendFactor::kConstantAlpha) {
      return PipelineBlendFactor::kConstantColor;
    }
    if (host_factor == PipelineBlendFactor::kOneMinusConstantAlpha) {
      return PipelineBlendFactor::kOneMinusConstantColor;
    }
  }
  return host_factor;
}

/**
 * Host factor of a guest alpha slot factor. Factors that read the same alpha map to one host
 * factor, so they share a pipeline. Unknown values map to zero.
 */
inline PipelineBlendFactor GetAlphaBlendFactor(xenos::BlendFactor factor) {
  static constexpr PipelineBlendFactor kMap[32] = {
      /*  0 */ PipelineBlendFactor::kZero,
      /*  1 */ PipelineBlendFactor::kOne,
      /*  2 */ PipelineBlendFactor::kZero,
      /*  3 */ PipelineBlendFactor::kZero,
      /*  4 */ PipelineBlendFactor::kSrcAlpha,
      /*  5 */ PipelineBlendFactor::kOneMinusSrcAlpha,
      /*  6 */ PipelineBlendFactor::kSrcAlpha,
      /*  7 */ PipelineBlendFactor::kOneMinusSrcAlpha,
      /*  8 */ PipelineBlendFactor::kDstAlpha,
      /*  9 */ PipelineBlendFactor::kOneMinusDstAlpha,
      /* 10 */ PipelineBlendFactor::kDstAlpha,
      /* 11 */ PipelineBlendFactor::kOneMinusDstAlpha,
      /* 12 */ PipelineBlendFactor::kConstantAlpha,
      /* 13 */ PipelineBlendFactor::kOneMinusConstantAlpha,
      /* 14 */ PipelineBlendFactor::kConstantAlpha,
      /* 15 */ PipelineBlendFactor::kOneMinusConstantAlpha,
      // The alpha factor of SRC_ALPHA_SATURATE is 1.
      /* 16 */ PipelineBlendFactor::kOne,
  };
  return kMap[static_cast<u32>(factor) & 0x1F];
}

/**
 * Host factor reading the second fragment shader output (dual-source blending) in place of a
 * factor reading the source color or alpha. Other factors are unchanged.
 */
constexpr VkBlendFactor GetDualSourceBlendFactor(VkBlendFactor factor) {
  switch (factor) {
    case VK_BLEND_FACTOR_SRC_COLOR:
      return VK_BLEND_FACTOR_SRC1_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case VK_BLEND_FACTOR_SRC_ALPHA:
      return VK_BLEND_FACTOR_SRC1_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default:
      return factor;
  }
}

/**
 * Changes the guest factors of a render target to the ones for the outputs of the fragment shader.
 *
 * @param attachment The blend with the guest factors.
 * @param rt0_dual_source draw_state::RT0DualSource::kNone for the other render targets.
 * @param is_alpha_2bit Whether the target is in draw_state::Alpha2BitOutputs::targets.
 */
constexpr void SetFragmentShaderOutputFactors(VkPipelineColorBlendAttachmentState& attachment,
                                              draw_state::RT0DualSource rt0_dual_source,
                                              bool is_alpha_2bit,
                                              xenos::ColorRenderTargetFormat format) {
  const auto get_factor = [](xenos::BlendFactor factor) {
    return factor == xenos::BlendFactor::kOne ? VK_BLEND_FACTOR_ONE
                                              : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  };
  const draw_state::Alpha2BitBlendFactors alpha_factors = draw_state::GetAlpha2BitBlendFactors(
      rt0_dual_source, is_alpha_2bit, format,
      attachment.dstAlphaBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
  if (rt0_dual_source != draw_state::RT0DualSource::kNone) {
    for (VkBlendFactor* factor :
         {&attachment.srcColorBlendFactor, &attachment.dstColorBlendFactor,
          &attachment.srcAlphaBlendFactor, &attachment.dstAlphaBlendFactor}) {
      *factor = GetDualSourceBlendFactor(*factor);
    }
  }
  if (alpha_factors.source) {
    attachment.srcAlphaBlendFactor = get_factor(*alpha_factors.source);
  }
  if (alpha_factors.dest) {
    attachment.dstAlphaBlendFactor = get_factor(*alpha_factors.dest);
  }
}

}  // namespace rex::gpu::vulkan
