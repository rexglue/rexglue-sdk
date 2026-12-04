/**
 * @file        tests/unit/gpu/d3d12_blend_factor_test.cpp
 * @brief       D3D12 host-RT OMSetBlendFactor selection for constant-alpha blend factors
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cstring>

#include "gpu/xenos/d3d12/blend_factor_select.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::d3d12::HostBlendColorRtMask;
using rex::gpu::d3d12::HostBlendFactorChoice;
using rex::gpu::d3d12::SelectHostBlendFactor;
using rex::xenos::BlendFactor;
using rex::xenos::reg::RB_BLENDCONTROL;

RB_BLENDCONTROL MakeBlend(BlendFactor color_src, BlendFactor color_dst,
                          BlendFactor alpha_src = BlendFactor::kOne,
                          BlendFactor alpha_dst = BlendFactor::kZero) {
  RB_BLENDCONTROL bc{};
  bc.color_srcblend = color_src;
  bc.color_destblend = color_dst;
  bc.alpha_srcblend = alpha_src;
  bc.alpha_destblend = alpha_dst;
  return bc;
}

}  // namespace

REX_TEST_CASE("HostBlendColorRtMask requires both bound bit and nonzero write mask",
              "[gpu][d3d12][blend]") {
  // Bit 0 is depth, bits 1..4 are color RTs 0..3.
  CHECK(HostBlendColorRtMask(0xFFFFu, 0b00001u) == 0u);
  CHECK(HostBlendColorRtMask(0x0000u, 0b11111u) == 0u);
  CHECK(HostBlendColorRtMask(0x000Fu, 0b00010u) == 0b0001u);
  CHECK(HostBlendColorRtMask(0x1020u, 0b10110u) == 0b1010u);
  CHECK(HostBlendColorRtMask(0xFFFFu, 0b11110u) == 0b1111u);
}

REX_TEST_CASE("SelectHostBlendFactor replicates alpha for constant-alpha color blend factors",
              "[gpu][d3d12][blend]") {
  const f32 rgba[4] = {1.0f, 0.75f, 0.5f, 0.25f};
  f32 out[4] = {};

  {
    RB_BLENDCONTROL bc[4] = {};
    bc[0] = MakeBlend(BlendFactor::kConstantAlpha, BlendFactor::kOneMinusConstantAlpha);
    CHECK(SelectHostBlendFactor(bc, 0b0001u, rgba, out) == HostBlendFactorChoice::kAlphaReplicated);
    CHECK(out[0] == 0.25f);
    CHECK(out[1] == 0.25f);
    CHECK(out[2] == 0.25f);
    CHECK(out[3] == 0.25f);
  }

  {
    RB_BLENDCONTROL bc[4] = {};
    bc[2] = MakeBlend(BlendFactor::kOne, BlendFactor::kOneMinusConstantAlpha);
    CHECK(SelectHostBlendFactor(bc, 0b0100u, rgba, out) == HostBlendFactorChoice::kAlphaReplicated);
    CHECK(out[0] == 0.25f);
    CHECK(out[3] == 0.25f);
  }
}

REX_TEST_CASE("SelectHostBlendFactor keeps RGBA for ordinary, alpha-only, or mixed draws",
              "[gpu][d3d12][blend]") {
  const f32 rgba[4] = {0.9f, 0.8f, 0.7f, 0.2f};
  f32 out[4] = {};

  // Ordinary constant-color blend.
  {
    RB_BLENDCONTROL bc[4] = {};
    bc[0] = MakeBlend(BlendFactor::kConstantColor, BlendFactor::kOneMinusConstantColor);
    CHECK(SelectHostBlendFactor(bc, 0b0001u, rgba, out) == HostBlendFactorChoice::kRgba);
    CHECK(std::memcmp(out, rgba, sizeof(rgba)) == 0);
  }

  // Constant-alpha only in alpha channel: RGBA already has A in channel 3.
  {
    RB_BLENDCONTROL bc[4] = {};
    bc[0] = MakeBlend(BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha,
                      BlendFactor::kConstantAlpha, BlendFactor::kZero);
    CHECK(SelectHostBlendFactor(bc, 0b0001u, rgba, out) == HostBlendFactorChoice::kRgba);
    CHECK(std::memcmp(out, rgba, sizeof(rgba)) == 0);
  }

  // Unbound / masked-out RT with constant alpha is ignored.
  {
    RB_BLENDCONTROL bc[4] = {};
    bc[1] = MakeBlend(BlendFactor::kConstantAlpha, BlendFactor::kZero);
    CHECK(SelectHostBlendFactor(bc, 0b0001u, rgba, out) == HostBlendFactorChoice::kRgba);
    CHECK(std::memcmp(out, rgba, sizeof(rgba)) == 0);
  }

  // Mixed constant-color and constant-alpha across active RTs.
  {
    RB_BLENDCONTROL bc[4] = {};
    bc[0] = MakeBlend(BlendFactor::kConstantColor, BlendFactor::kZero);
    bc[1] = MakeBlend(BlendFactor::kConstantAlpha, BlendFactor::kZero);
    CHECK(SelectHostBlendFactor(bc, 0b0011u, rgba, out) == HostBlendFactorChoice::kMixed);
    CHECK(std::memcmp(out, rgba, sizeof(rgba)) == 0);
  }
}

REX_TEST_CASE("SelectHostBlendFactor preserves NaN bit patterns", "[gpu][d3d12][blend]") {
  const u32 nan_bits = 0x7FC01234u;
  const f32 nan_val = std::bit_cast<f32>(nan_bits);
  const f32 rgba[4] = {1.0f, 0.5f, 0.25f, nan_val};
  f32 out[4] = {};

  RB_BLENDCONTROL bc[4] = {};
  bc[0] = MakeBlend(BlendFactor::kConstantAlpha, BlendFactor::kZero);
  CHECK(SelectHostBlendFactor(bc, 0b0001u, rgba, out) == HostBlendFactorChoice::kAlphaReplicated);
  for (int c = 0; c < 4; ++c) {
    CHECK(std::bit_cast<u32>(out[c]) == nan_bits);
  }
}
