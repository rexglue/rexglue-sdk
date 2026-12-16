/**
 * @file        tests/unit/gpu/host_render_target_color_test.cpp
 * @brief       Unorm conversion of host render target colors in the shader.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cmath>
#include <limits>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/xenos/host_render_target_color.h"
#include "gpu/xenos/interlock_fixed_blend.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"

namespace {

using rex::f32;
using rex::u32;
using rex::xenos::ColorRenderTargetFormat;
namespace color = rex::gpu::host_render_target_color;

constexpr u32 kMaxima[] = {3, 255, 1023};

u32 BitsOf(u32 max_value) {
  return max_value == 3 ? 2 : (max_value == 255 ? 8 : 10);
}

}  // namespace

REX_TEST_CASE("Host render targets of the fixed point formats convert in the shader", "[gpu]") {
  for (const bool fixed16_as_edram : {false, true}) {
    const auto get = [fixed16_as_edram](ColorRenderTargetFormat format) {
      return color::GetColorConversion(format, fixed16_as_edram);
    };
    CHECK(get(ColorRenderTargetFormat::k_8_8_8_8) == 0x00FF00FF);
    CHECK(get(ColorRenderTargetFormat::k_2_10_10_10) == 0x000303FF);
    CHECK(get(ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) == 0x03FF03FF);
    CHECK(get(ColorRenderTargetFormat::k_8_8_8_8_GAMMA) == 0);
    CHECK(get(ColorRenderTargetFormat::k_2_10_10_10_FLOAT) == 0);
    CHECK(get(ColorRenderTargetFormat::k_16_16) == (fixed16_as_edram ? color::kFixed16 : 0));
    CHECK(get(ColorRenderTargetFormat::k_16_16_16_16) == (fixed16_as_edram ? color::kFixed16 : 0));
    CHECK(get(ColorRenderTargetFormat::k_16_16_FLOAT) == color::kFloat16);
    CHECK(get(ColorRenderTargetFormat::k_16_16_16_16_FLOAT) == color::kFloat16);
    CHECK(get(ColorRenderTargetFormat::k_32_FLOAT) == 0);
  }
}

REX_TEST_CASE("The host render target unorm matches the interlock unorm conversion", "[gpu]") {
  for (u32 max_value : kMaxima) {
    CAPTURE(max_value);
    for (u32 bits = 0; bits <= 0x3F800000; bits += 997) {
      const f32 value = std::bit_cast<f32>(bits);
      CAPTURE(value);
      CHECK(color::GetUnorm(value, max_value) ==
            rex::gpu::interlock_fixed_blend::FloatToUnorm(value, BitsOf(max_value)));
    }
    CHECK(color::GetUnorm(1.0f, max_value) == max_value);
    CHECK(color::GetUnorm(2.0f, max_value) == max_value);
    CHECK(color::GetUnorm(-1.0f, max_value) == 0);
    CHECK(color::GetUnorm(std::bit_cast<f32>(UINT32_C(0x7FC00000)), max_value) == max_value);
    CHECK(color::GetUnorm(std::bit_cast<f32>(UINT32_C(0xFFC00000)), max_value) == 0);
  }
}

REX_TEST_CASE("The host converts every shader unorm value back to itself", "[gpu]") {
  for (u32 max_value : kMaxima) {
    for (u32 q = 0; q <= max_value; ++q) {
      CAPTURE(max_value, q);
      const f32 written =
          color::ConvertComponent(static_cast<f32>(q) / static_cast<f32>(max_value), max_value);
      // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
      CHECK(static_cast<u32>(written * static_cast<f32>(max_value) + 0.5f) == q);
      CHECK(std::lrint(written * static_cast<f32>(max_value)) == static_cast<long>(q));
    }
  }
}

REX_TEST_CASE("The host stores the shader's 16-bit fixed values as the EDRAM bits", "[gpu]") {
  for (u32 bits = 0x8001; bits <= 0xFFFF + 0x7FFF; ++bits) {
    const auto edram = static_cast<rex::i16>(bits);
    const f32 value = rex::gpu::fixed16::UnpackS5Point10(static_cast<rex::u16>(edram));
    for (const f32 offset : {-0.5f, 0.0f, 0.49f}) {
      const f32 unrounded = value + offset / 1024.0f;
      CAPTURE(edram, unrounded);
      const f32 stored = std::clamp(color::ConvertToFixed16(unrounded), -1.0f, 1.0f) * 32767.0f;
      CHECK(std::lrint(stored) == edram);
    }
  }
}

REX_TEST_CASE("The shader unorm conversion rounds values just below a half down", "[gpu]") {
  const f32 below_half = std::bit_cast<f32>(UINT32_C(0x3B008080));
  // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
  CHECK(static_cast<u32>(below_half * 255.0f + 0.5f) == 1);
  CHECK(color::ConvertComponent(below_half, 255) == 0.0f);
  CHECK(color::ConvertComponent(0.5f, 255) == 128.0f / 255.0f);
}
