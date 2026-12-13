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

#include <utility>

#include <rex/xenos/state.h>

#include "gpu/xenos/vulkan/blend_factor_map.h"

using rex::u32;
using rex::gpu::vulkan::GetAlphaBlendFactor;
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

namespace {

/** What a blend factor reads in an alpha slot. */
enum class AlphaRead : rex::u8 {
  kZero,
  kOne,
  kSrc,
  kOneMinusSrc,
  kDst,
  kOneMinusDst,
  kConstant,
  kOneMinusConstant,
};

AlphaRead GuestAlphaRead(u32 factor) {
  switch (factor) {
    case 1:
    case 16:
      return AlphaRead::kOne;
    case 4:
    case 6:
      return AlphaRead::kSrc;
    case 5:
    case 7:
      return AlphaRead::kOneMinusSrc;
    case 8:
    case 10:
      return AlphaRead::kDst;
    case 9:
    case 11:
      return AlphaRead::kOneMinusDst;
    case 12:
    case 14:
      return AlphaRead::kConstant;
    case 13:
    case 15:
      return AlphaRead::kOneMinusConstant;
    default:
      return AlphaRead::kZero;
  }
}

AlphaRead HostAlphaRead(PipelineBlendFactor factor) {
  switch (factor) {
    case PipelineBlendFactor::kOne:
    case PipelineBlendFactor::kSrcAlphaSaturate:
      return AlphaRead::kOne;
    case PipelineBlendFactor::kSrcColor:
    case PipelineBlendFactor::kSrcAlpha:
      return AlphaRead::kSrc;
    case PipelineBlendFactor::kOneMinusSrcColor:
    case PipelineBlendFactor::kOneMinusSrcAlpha:
      return AlphaRead::kOneMinusSrc;
    case PipelineBlendFactor::kDstColor:
    case PipelineBlendFactor::kDstAlpha:
      return AlphaRead::kDst;
    case PipelineBlendFactor::kOneMinusDstColor:
    case PipelineBlendFactor::kOneMinusDstAlpha:
      return AlphaRead::kOneMinusDst;
    case PipelineBlendFactor::kConstantColor:
    case PipelineBlendFactor::kConstantAlpha:
      return AlphaRead::kConstant;
    case PipelineBlendFactor::kOneMinusConstantColor:
    case PipelineBlendFactor::kOneMinusConstantAlpha:
      return AlphaRead::kOneMinusConstant;
    case PipelineBlendFactor::kZero:
      return AlphaRead::kZero;
  }
  return AlphaRead::kZero;
}

}  // namespace

REX_TEST_CASE("Alpha slot factors that read the same alpha map to one host factor",
              "[gpu][vulkan]") {
  constexpr std::pair<BlendFactor, BlendFactor> kSameAlpha[] = {
      {BlendFactor::kSrcColor, BlendFactor::kSrcAlpha},
      {BlendFactor::kOneMinusSrcColor, BlendFactor::kOneMinusSrcAlpha},
      {BlendFactor::kDstColor, BlendFactor::kDstAlpha},
      {BlendFactor::kOneMinusDstColor, BlendFactor::kOneMinusDstAlpha},
      {BlendFactor::kConstantColor, BlendFactor::kConstantAlpha},
      {BlendFactor::kOneMinusConstantColor, BlendFactor::kOneMinusConstantAlpha},
      {BlendFactor::kSrcAlphaSaturate, BlendFactor::kOne},
  };
  for (const auto& [a, b] : kSameAlpha) {
    INFO("guest factors " << static_cast<u32>(a) << " and " << static_cast<u32>(b));
    CHECK(GetAlphaBlendFactor(a) == GetAlphaBlendFactor(b));
  }

  for (u32 factor = 0; factor < 32; ++factor) {
    INFO("guest factor " << factor);
    const PipelineBlendFactor host = GetAlphaBlendFactor(static_cast<BlendFactor>(factor));
    CHECK(host != PipelineBlendFactor::kSrcColor);
    CHECK(host != PipelineBlendFactor::kOneMinusSrcColor);
    CHECK(host != PipelineBlendFactor::kDstColor);
    CHECK(host != PipelineBlendFactor::kOneMinusDstColor);
    CHECK(host != PipelineBlendFactor::kConstantColor);
    CHECK(host != PipelineBlendFactor::kOneMinusConstantColor);
    CHECK(host != PipelineBlendFactor::kSrcAlphaSaturate);
  }

  for (u32 factor = 0; factor < 32; ++factor) {
    INFO("guest factor " << factor);
    CHECK(HostAlphaRead(GetAlphaBlendFactor(static_cast<BlendFactor>(factor))) ==
          GuestAlphaRead(factor));
  }
}
