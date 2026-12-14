/**
 * @file        tests/unit/gpu/interlock_fixed_blend_test.cpp
 * @brief       10-bit integer blending of the fixed point color formats against the float path.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/interlock_fixed_blend.h"

namespace {

using rex::f32;
using rex::u32;
using rex::xenos::BlendFactor;
using rex::xenos::BlendOp;
using rex::xenos::ColorRenderTargetFormat;
namespace fixed_blend = rex::gpu::interlock_fixed_blend;

/** The float path: operands as floats, the sum clamped, then x * max + 0.5 truncated. */
u32 FloatPathBlend(f32 source, f32 source_factor, f32 dest, f32 dest_factor, f32 max_value) {
  const f32 result = std::clamp(source * source_factor + dest * dest_factor, 0.0f, 1.0f);
  // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
  return static_cast<u32>(result * max_value + 0.5f);
}

u32 Pack8888(u32 rgb, u32 alpha) {
  return rgb | (rgb << 8) | (rgb << 16) | (alpha << 24);
}

u32 Pack2101010(u32 rgb, u32 alpha) {
  return rgb | (rgb << 10) | (rgb << 20) | (alpha << 30);
}

}  // namespace

REX_TEST_CASE("The interlock fixed point blend takes the 8-bit and 10:10:10:2 unorm formats",
              "[gpu]") {
  CHECK(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_8_8_8_8));
  CHECK(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_8_8_8_8_GAMMA));
  CHECK(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_2_10_10_10));
  CHECK(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10));
  CHECK_FALSE(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_2_10_10_10_FLOAT));
  CHECK_FALSE(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_16_16));
  CHECK_FALSE(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_16_16_16_16_FLOAT));
  CHECK_FALSE(fixed_blend::IsFixed10Format(ColorRenderTargetFormat::k_32_FLOAT));
  CHECK(fixed_blend::Is8bpc(ColorRenderTargetFormat::k_8_8_8_8_GAMMA));
  CHECK_FALSE(fixed_blend::Is8bpc(ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10));
}

REX_TEST_CASE("Floats convert to unorm truncated to 23 fraction bits and rounded half up",
              "[gpu]") {
  CHECK(fixed_blend::FloatToUnorm(0.5f, 8) == 128);
  CHECK(fixed_blend::FloatToUnorm(0.5f, 10) == 512);
  CHECK(fixed_blend::FloatToUnorm(0.5f, 2) == 2);
  CHECK(fixed_blend::FloatToUnorm(0.75f, 10) == 767);
  CHECK(fixed_blend::FloatToUnorm(1.0f, 10) == 1023);
  CHECK(fixed_blend::FloatToUnorm(2.0f, 8) == 255);
  CHECK(fixed_blend::FloatToUnorm(-0.25f, 8) == 0);
  CHECK(fixed_blend::FloatToUnorm(std::numeric_limits<f32>::infinity(), 8) == 255);
  CHECK(fixed_blend::FloatToUnorm(-std::numeric_limits<f32>::infinity(), 8) == 0);
  // NaN by its sign.
  CHECK(fixed_blend::FloatToUnorm(std::bit_cast<f32>(UINT32_C(0x7FC00000)), 10) == 1023);
  CHECK(fixed_blend::FloatToUnorm(std::bit_cast<f32>(UINT32_C(0xFFC00000)), 10) == 0);
  // Just below a half, where x * 255 + 0.5 in floats rounds up.
  const f32 below_half = std::bit_cast<f32>(UINT32_C(0x3B008080));
  CHECK(fixed_blend::FloatToUnorm(below_half, 8) == 0);
  // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
  CHECK(static_cast<u32>(below_half * 255.0f + 0.5f) == 1);
}

REX_TEST_CASE("8-bit operands widen to 10 bits by bit replication", "[gpu]") {
  CHECK(fixed_blend::Widen8To10(0) == 0);
  CHECK(fixed_blend::Widen8To10(1) == 4);
  CHECK(fixed_blend::Widen8To10(128) == 514);
  CHECK(fixed_blend::Widen8To10(255) == 1023);
}

REX_TEST_CASE("The fixed point gamma curve converts between 8-bit gamma and 10-bit linear",
              "[gpu]") {
  CHECK(fixed_blend::LinearToGamma8(63) == 63);
  CHECK(fixed_blend::LinearToGamma8(64) == 64);
  CHECK(fixed_blend::LinearToGamma8(127) == 95);
  CHECK(fixed_blend::LinearToGamma8(128) == 96);
  CHECK(fixed_blend::LinearToGamma8(511) == 191);
  CHECK(fixed_blend::LinearToGamma8(512) == 192);
  CHECK(fixed_blend::LinearToGamma8(1023) == 255);
  CHECK(fixed_blend::Gamma8ToLinear10(63) == 63);
  CHECK(fixed_blend::Gamma8ToLinear10(100) == 144);
  CHECK(fixed_blend::Gamma8ToLinear10(128) == 257);
  CHECK(fixed_blend::Gamma8ToLinear10(192) == 516);
  CHECK(fixed_blend::Gamma8ToLinear10(255) == 1023);
  for (u32 gamma = 0; gamma < 256; ++gamma) {
    CAPTURE(gamma);
    CHECK(fixed_blend::LinearToGamma8(fixed_blend::Gamma8ToLinear10(gamma)) == gamma);
  }
}

REX_TEST_CASE("The source is quantized to the format before the 10-bit blend", "[gpu]") {
  const fixed_blend::Fixed10 color_8888 =
      fixed_blend::SourceToFixed10({0.5f, 1.0f, 0.0f, 0.75f}, ColorRenderTargetFormat::k_8_8_8_8);
  CHECK(color_8888 == fixed_blend::Fixed10{514, 1023, 0, 766});
  // Through the stored gamma and back.
  CHECK(fixed_blend::SourceToFixed10({0.25f, 0.0f, 0.0f, 0.0f},
                                     ColorRenderTargetFormat::k_8_8_8_8_GAMMA)[0] == 257);
  // 2-bit alpha, unless AS_10_10_10_10.
  CHECK(fixed_blend::SourceToFixed10({0.0f, 0.0f, 0.0f, 0.4f},
                                     ColorRenderTargetFormat::k_2_10_10_10)[3] == 341);
  CHECK(fixed_blend::SourceToFixed10({0.0f, 0.0f, 0.0f, 0.4f},
                                     ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10)[3] ==
        409);
  CHECK(fixed_blend::UnpackToFixed10(Pack2101010(34, 2), ColorRenderTargetFormat::k_2_10_10_10) ==
        fixed_blend::Fixed10{34, 34, 34, 682});
  CHECK(
      fixed_blend::UnpackToFixed10(Pack8888(100, 128), ColorRenderTargetFormat::k_8_8_8_8_GAMMA) ==
      fixed_blend::Fixed10{144, 144, 144, 514});
}

REX_TEST_CASE("Alpha blending a fixed point format truncates where the float path rounds",
              "[gpu]") {
  // 8_8_8_8, source alpha 1/255 over a destination of 5.
  const u32 blended_8888 = fixed_blend::Blend(
      {0.0f, 0.0f, 0.0f, 1.0f / 255.0f}, Pack8888(5, 255), {}, ColorRenderTargetFormat::k_8_8_8_8,
      BlendOp::kAdd, BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha, BlendOp::kAdd,
      BlendFactor::kOne, BlendFactor::kZero);
  CHECK(blended_8888 == 0x01040404);
  CHECK(FloatPathBlend(0.0f, 1.0f / 255.0f, 5.0f / 255.0f, 1.0f - 1.0f / 255.0f, 255.0f) == 5);

  // 2_10_10_10_AS_10_10_10_10, source alpha 0.5 over a destination of 34.
  const u32 blended_as_10 = fixed_blend::Blend(
      {0.0f, 0.0f, 0.0f, 0.5f}, Pack2101010(34, 3), {},
      ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10, BlendOp::kAdd, BlendFactor::kSrcAlpha,
      BlendFactor::kOneMinusSrcAlpha, BlendOp::kAdd, BlendFactor::kOne, BlendFactor::kZero);
  CHECK(blended_as_10 == Pack2101010(16, 2));
  CHECK(FloatPathBlend(0.0f, 0.5f, 34.0f / 1023.0f, 0.5f, 1023.0f) == 17);
}

REX_TEST_CASE("Modulating a fixed point format truncates where the float path rounds", "[gpu]") {
  const u32 blended = fixed_blend::Blend({1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f},
                                         Pack8888(129, 255), {}, ColorRenderTargetFormat::k_8_8_8_8,
                                         BlendOp::kAdd, BlendFactor::kDstColor, BlendFactor::kZero,
                                         BlendOp::kAdd, BlendFactor::kOne, BlendFactor::kZero);
  CHECK(blended == Pack8888(0, 255));
  CHECK(FloatPathBlend(1.0f / 255.0f, 129.0f / 255.0f, 0.0f, 0.0f, 255.0f) == 1);
}

REX_TEST_CASE("8_8_8_8_GAMMA blends in 10-bit linear and stores gamma", "[gpu]") {
  // 257 + 144 linear is 401, which is gamma 164.
  const u32 blended =
      fixed_blend::Blend({0.25f, 0.25f, 0.25f, 1.0f}, Pack8888(100, 255), {},
                         ColorRenderTargetFormat::k_8_8_8_8_GAMMA, BlendOp::kAdd, BlendFactor::kOne,
                         BlendFactor::kOne, BlendOp::kAdd, BlendFactor::kOne, BlendFactor::kZero);
  CHECK(blended == Pack8888(164, 255));
}

REX_TEST_CASE("Fixed point blend factors apply to every equation", "[gpu]") {
  // SRC_ALPHA_SATURATE is min(source alpha, 1 - destination alpha) for the alpha too.
  CHECK(fixed_blend::Blend({1.0f, 1.0f, 1.0f, 0.75f}, Pack8888(0, 128), {},
                           ColorRenderTargetFormat::k_8_8_8_8, BlendOp::kAdd,
                           BlendFactor::kSrcAlphaSaturate, BlendFactor::kZero, BlendOp::kAdd,
                           BlendFactor::kSrcAlphaSaturate, BlendFactor::kZero) == 0x5F7F7F7F);
  // The 2-bit source alpha of 2_10_10_10 as a factor.
  CHECK(fixed_blend::Blend({1.0f, 1.0f, 1.0f, 0.4f}, 0, {}, ColorRenderTargetFormat::k_2_10_10_10,
                           BlendOp::kAdd, BlendFactor::kSrcAlpha, BlendFactor::kZero, BlendOp::kAdd,
                           BlendFactor::kOne, BlendFactor::kZero) == Pack2101010(340, 1));
  // MAX and MIN take the products.
  CHECK(fixed_blend::Blend({1.0f, 1.0f, 1.0f, 1.0f}, 10 | (10 << 8) | (10 << 16) | (20u << 24), {},
                           ColorRenderTargetFormat::k_8_8_8_8, BlendOp::kMax, BlendFactor::kZero,
                           BlendFactor::kOne, BlendOp::kMin, BlendFactor::kOne,
                           BlendFactor::kZero) == 0x000A0A0A);
  // Differences below zero clamp.
  CHECK(fixed_blend::Blend({0.25f, 0.25f, 0.25f, 1.0f}, Pack8888(200, 255), {},
                           ColorRenderTargetFormat::k_8_8_8_8, BlendOp::kSubtract,
                           BlendFactor::kOne, BlendFactor::kOne, BlendOp::kRevSubtract,
                           BlendFactor::kOne, BlendFactor::kOne) == 0);
  // The constant converts to 10 bits.
  CHECK(fixed_blend::Blend({1.0f, 1.0f, 1.0f, 1.0f}, 0, {0.5f, 0.25f, 0.0f, 0.75f},
                           ColorRenderTargetFormat::k_8_8_8_8, BlendOp::kAdd,
                           BlendFactor::kConstantColor, BlendFactor::kZero, BlendOp::kAdd,
                           BlendFactor::kConstantAlpha, BlendFactor::kZero) == 0xBF003F80);
}

REX_TEST_CASE("Unblended fixed point writes use the exact unorm conversion", "[gpu]") {
  const f32 below_half = std::bit_cast<f32>(UINT32_C(0x3B008080));
  CHECK(fixed_blend::PackColor({below_half, 0.0f, 0.0f, 0.0f},
                               ColorRenderTargetFormat::k_8_8_8_8) == 0);
  // AS_10_10_10_10 rounds the alpha to 10 bits and stores the top 2.
  CHECK(fixed_blend::PackColor({0.0f, 0.0f, 0.0f, 0.8f},
                               ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) ==
        Pack2101010(0, 3));
  CHECK(fixed_blend::PackColor({0.0f, 0.0f, 0.0f, 0.8f}, ColorRenderTargetFormat::k_2_10_10_10) ==
        Pack2101010(0, 2));
  // NaN by its sign.
  const f32 positive_nan = std::bit_cast<f32>(UINT32_C(0x7FC00000));
  const f32 negative_nan = std::bit_cast<f32>(UINT32_C(0xFFC00000));
  CHECK(fixed_blend::PackColor({positive_nan, negative_nan, 0.0f, positive_nan},
                               ColorRenderTargetFormat::k_8_8_8_8) == 0xFF0000FF);
  CHECK(fixed_blend::PackColor({negative_nan, positive_nan, 0.0f, negative_nan},
                               ColorRenderTargetFormat::k_2_10_10_10) == 0x000FFC00);
  // Gamma rounds to 10-bit linear first.
  CHECK(fixed_blend::PackColor({0.5f, 0.25f, 1.0f, 1.0f},
                               ColorRenderTargetFormat::k_8_8_8_8_GAMMA) == 0xFFFF80C0);
}
