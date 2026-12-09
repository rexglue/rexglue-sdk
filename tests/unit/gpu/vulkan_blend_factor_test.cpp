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

#include <array>
#include <bit>
#include <memory>
#include <utility>

#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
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

REX_TEST_CASE("Without constant alpha color factors the Vulkan map reads the constant color",
              "[gpu][vulkan]") {
  for (u32 factor = 0; factor < 32; ++factor) {
    INFO("guest factor " << factor);
    const auto guest = static_cast<BlendFactor>(factor);
    CHECK(GetColorBlendFactor(guest, true) == GetColorBlendFactor(guest));
    const PipelineBlendFactor fallback = GetColorBlendFactor(guest, false);
    CHECK(fallback != PipelineBlendFactor::kConstantAlpha);
    CHECK(fallback != PipelineBlendFactor::kOneMinusConstantAlpha);
    if (guest == BlendFactor::kConstantAlpha) {
      CHECK(fallback == PipelineBlendFactor::kConstantColor);
    } else if (guest == BlendFactor::kOneMinusConstantAlpha) {
      CHECK(fallback == PipelineBlendFactor::kOneMinusConstantColor);
    } else {
      CHECK(fallback == GetColorBlendFactor(guest));
    }
  }
}

namespace {

/** Color channel value of a constant or fixed factor, or a negative value for other factors. */
float ConstantFactorValue(PipelineBlendFactor factor, const std::array<float, 4>& constant,
                          u32 channel) {
  switch (factor) {
    case PipelineBlendFactor::kZero:
      return 0.0f;
    case PipelineBlendFactor::kOne:
      return 1.0f;
    case PipelineBlendFactor::kConstantColor:
      return constant[channel];
    case PipelineBlendFactor::kOneMinusConstantColor:
      return 1.0f - constant[channel];
    case PipelineBlendFactor::kConstantAlpha:
      return constant[3];
    case PipelineBlendFactor::kOneMinusConstantAlpha:
      return 1.0f - constant[3];
    default:
      return -1.0f;
  }
}

}  // namespace

REX_TEST_CASE("Vulkan constant alpha color factors read the guest alpha without the feature",
              "[gpu][vulkan]") {
  namespace reg = rex::xenos::reg;
  using rex::xenos::Register;
  constexpr u32 kRT0Bound = 0b10;
  const std::array<float, 4> guest_constant = {0.25f, 0.5f, 0.75f, 0.125f};
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  (*regs)[Register::RB_BLEND_RED] = std::bit_cast<u32>(guest_constant[0]);
  (*regs)[Register::RB_BLEND_GREEN] = std::bit_cast<u32>(guest_constant[1]);
  (*regs)[Register::RB_BLEND_BLUE] = std::bit_cast<u32>(guest_constant[2]);
  (*regs)[Register::RB_BLEND_ALPHA] = std::bit_cast<u32>(guest_constant[3]);
  constexpr BlendFactor kFactors[] = {
      BlendFactor::kZero,          BlendFactor::kOne,
      BlendFactor::kConstantColor, BlendFactor::kOneMinusConstantColor,
      BlendFactor::kConstantAlpha, BlendFactor::kOneMinusConstantAlpha,
  };
  auto reads_constant_color = [](BlendFactor factor) {
    return factor == BlendFactor::kConstantColor || factor == BlendFactor::kOneMinusConstantColor;
  };
  for (BlendFactor src : kFactors) {
    for (BlendFactor dst : kFactors) {
      INFO("guest factors " << static_cast<u32>(src) << " and " << static_cast<u32>(dst));
      reg::RB_BLENDCONTROL blend{};
      blend.color_srcblend = src;
      blend.color_destblend = dst;
      blend.color_comb_fcn = rex::xenos::BlendOp::kAdd;
      blend.alpha_srcblend = BlendFactor::kOne;
      blend.alpha_destblend = BlendFactor::kZero;
      (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = blend.value;
      // Mixing constant color and constant alpha has no exact fallback.
      if (reads_constant_color(src) || reads_constant_color(dst)) {
        if (src == BlendFactor::kConstantAlpha || src == BlendFactor::kOneMinusConstantAlpha ||
            dst == BlendFactor::kConstantAlpha || dst == BlendFactor::kOneMinusConstantAlpha) {
          continue;
        }
      }
      for (bool feature : {true, false}) {
        INFO("constant alpha color factors " << feature);
        std::array<float, 4> host_constant{};
        rex::gpu::draw_state::GetHostBlendConstant(*regs, 0xF, kRT0Bound, feature,
                                                   host_constant.data());
        // The alpha slot always reads the guest alpha.
        CHECK(host_constant[3] == guest_constant[3]);
        for (BlendFactor factor : {src, dst}) {
          for (u32 channel = 0; channel < 3; ++channel) {
            INFO("factor " << static_cast<u32>(factor) << " channel " << channel);
            CHECK(
                ConstantFactorValue(GetColorBlendFactor(factor, feature), host_constant, channel) ==
                ConstantFactorValue(GetColorBlendFactor(factor), guest_constant, channel));
          }
        }
      }
    }
  }
}
