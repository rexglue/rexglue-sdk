/**
 * @file        tests/unit/gpu/vulkan_blend_factor_test.cpp
 * @brief       Guest to host blend factor maps of the Vulkan pipeline key.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/xenos/state.h>

#include "gpu/xenos/vulkan/blend_factor_map.h"

using rex::u32;
using rex::gpu::vulkan::GetColorBlendFactor;
using rex::gpu::vulkan::PipelineBlendFactor;
using rex::xenos::BlendFactor;

REX_TEST_CASE("The Vulkan color blend factor map matches the guest factors", "[gpu][vulkan]") {
  CHECK(GetColorBlendFactor(BlendFactor::kZero) == PipelineBlendFactor::kZero);
  CHECK(GetColorBlendFactor(BlendFactor::kOne) == PipelineBlendFactor::kOne);
  CHECK(GetColorBlendFactor(BlendFactor::kSrcColor) == PipelineBlendFactor::kSrcColor);
  CHECK(GetColorBlendFactor(BlendFactor::kOneMinusSrcColor) ==
        PipelineBlendFactor::kOneMinusSrcColor);
  CHECK(GetColorBlendFactor(BlendFactor::kSrcAlpha) == PipelineBlendFactor::kSrcAlpha);
  CHECK(GetColorBlendFactor(BlendFactor::kOneMinusSrcAlpha) ==
        PipelineBlendFactor::kOneMinusSrcAlpha);
  CHECK(GetColorBlendFactor(BlendFactor::kDstColor) == PipelineBlendFactor::kDstColor);
  CHECK(GetColorBlendFactor(BlendFactor::kOneMinusDstColor) ==
        PipelineBlendFactor::kOneMinusDstColor);
  CHECK(GetColorBlendFactor(BlendFactor::kDstAlpha) == PipelineBlendFactor::kDstAlpha);
  CHECK(GetColorBlendFactor(BlendFactor::kOneMinusDstAlpha) ==
        PipelineBlendFactor::kOneMinusDstAlpha);
  CHECK(GetColorBlendFactor(BlendFactor::kConstantColor) == PipelineBlendFactor::kConstantColor);
  CHECK(GetColorBlendFactor(BlendFactor::kOneMinusConstantColor) ==
        PipelineBlendFactor::kOneMinusConstantColor);
  CHECK(GetColorBlendFactor(BlendFactor::kConstantAlpha) == PipelineBlendFactor::kConstantAlpha);
  CHECK(GetColorBlendFactor(BlendFactor::kOneMinusConstantAlpha) ==
        PipelineBlendFactor::kOneMinusConstantAlpha);
  CHECK(GetColorBlendFactor(BlendFactor::kSrcAlphaSaturate) ==
        PipelineBlendFactor::kSrcAlphaSaturate);
  for (u32 factor : {2u, 3u}) {
    CHECK(GetColorBlendFactor(static_cast<BlendFactor>(factor)) == PipelineBlendFactor::kZero);
  }
  for (u32 factor = 17; factor < 32; ++factor) {
    INFO("guest factor " << factor);
    CHECK(GetColorBlendFactor(static_cast<BlendFactor>(factor)) == PipelineBlendFactor::kZero);
  }
}
