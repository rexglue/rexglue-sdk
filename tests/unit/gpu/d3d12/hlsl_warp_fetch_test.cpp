/**
 * @file        tests/unit/gpu/d3d12/hlsl_warp_fetch_test.cpp
 * @brief       The fetch constant accessors of the reference header read what xenos::TextureFetch
 *              reads.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <format>
#include <string>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/hlsl_warp_run.h"

namespace {

using rex::i32;
using rex::u32;
using rex::test::Bits4;
using rex::test::Float4;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLSharedConstants;
using rex::test::HLSLWARPDevice;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
using rex::xenos::TextureFetch;

constexpr u32 kOutputCount = 8;
constexpr size_t kSlotCount = 16;
constexpr size_t kWordsPerSlot = sizeof(TextureFetch) / sizeof(u32);
constexpr size_t kDrawCount = 12;

/** The next word of the xorshift32 sequence, which is the same on every host. */
u32 GetNextWord(u32& state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

/** One vertex for each slot reads every field of its fetch constant through the accessors. */
constexpr const char* kAccessorShader = R"(
#include "rexglue_shader.hlsli"
cbuffer SharedConstants : register(b2, space4)
{
    REX_SHARED_CONSTANT_MEMBERS
};
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1,
    out float4 o2 : TEXCOORD2,
    out float4 o3 : TEXCOORD3,
    out float4 o4 : TEXCOORD4,
    out float4 o5 : TEXCOORD5,
    out float4 o6 : TEXCOORD6,
    out float4 o7 : TEXCOORD7)
{
    rexTextureFetch fetch = REX_TEXTURE_FETCH(id);
    uint3 size = rexGetTextureSize(fetch);
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = asfloat(uint4(rexGetTextureSign(fetch, 0u), rexGetTextureSign(fetch, 1u),
                       rexGetTextureSign(fetch, 2u), rexGetTextureSign(fetch, 3u)));
    o1 = asfloat(uint4(rexGetTextureClampMode(fetch, 0u), rexGetTextureClampMode(fetch, 1u),
                       rexGetTextureClampMode(fetch, 2u), rexGetTextureFormat(fetch)));
    o2 = asfloat(uint4(size.x, size.y, size.z, rexGetTextureNumberMode(fetch)));
    o3 = asfloat(uint4(rexGetTextureSwizzle(fetch, 0u), rexGetTextureSwizzle(fetch, 1u),
                       rexGetTextureSwizzle(fetch, 2u), rexGetTextureSwizzle(fetch, 3u)));
    o4 = asfloat(uint4(rexGetTextureExponentBias(fetch), rexGetTextureFilter(fetch, 0u),
                       rexGetTextureFilter(fetch, 1u), rexGetTextureFilter(fetch, 2u)));
    o5 = asfloat(uint4(rexGetTextureFilter(fetch, 3u), rexGetTextureVolumeFilter(fetch, 0u),
                       rexGetTextureVolumeFilter(fetch, 1u), rexGetTextureMipLimit(fetch, 0u)));
    o6 = asfloat(uint4(rexGetTextureMipLimit(fetch, 1u), rexGetTextureLODBias(fetch),
                       rexGetTextureGradientBias(fetch, 0u), rexGetTextureGradientBias(fetch, 1u)));
    o7 = asfloat(uint4(rexGetTextureBorder(fetch, 0u), rexGetTextureBorder(fetch, 1u),
                       rexGetTextureDimension(fetch), 0u));
}
)";

/** The value of a signed field as the bits the shader returns. */
u32 ToBits(i32 value) {
  return static_cast<u32>(value);
}

/** The outputs of the shader for the fetch constant, read through the C++ struct. */
std::vector<Bits4> GetExpectedOutputs(const TextureFetch& fetch) {
  using rex::xenos::DataDimension;
  u32 size[3] = {1, 1, 1};
  switch (fetch.dimension) {
    case DataDimension::k1D:
      size[0] = fetch.size_1d.width + 1;
      break;
    case DataDimension::k3D:
      size[0] = fetch.size_3d.width + 1;
      size[1] = fetch.size_3d.height + 1;
      size[2] = fetch.size_3d.depth + 1;
      break;
    default:
      size[0] = fetch.size_2d.width + 1;
      size[1] = fetch.size_2d.height + 1;
      size[2] = fetch.size_2d.stack_depth + 1;
      break;
  }
  const auto bits = [](auto value) { return static_cast<u32>(value); };
  return {
      {bits(fetch.sign_x), bits(fetch.sign_y), bits(fetch.sign_z), bits(fetch.sign_w)},
      {bits(fetch.clamp_x), bits(fetch.clamp_y), bits(fetch.clamp_z), bits(fetch.format)},
      {size[0], size[1], size[2], bits(fetch.num_format)},
      {bits((fetch.swizzle >> 0) & 7u), bits((fetch.swizzle >> 3) & 7u),
       bits((fetch.swizzle >> 6) & 7u), bits((fetch.swizzle >> 9) & 7u)},
      {ToBits(fetch.exp_adjust), bits(fetch.mag_filter), bits(fetch.min_filter),
       bits(fetch.mip_filter)},
      {bits(fetch.aniso_filter), bits(fetch.vol_mag_filter), bits(fetch.vol_min_filter),
       bits(fetch.mip_min_level)},
      {bits(fetch.mip_max_level), ToBits(fetch.lod_bias), ToBits(fetch.grad_exp_adjust_h),
       ToBits(fetch.grad_exp_adjust_v)},
      {bits(fetch.border_color), bits(fetch.force_bc_w_to_max), bits(fetch.dimension), 0},
  };
}

}  // namespace

REX_TEST_CASE(
    "The fetch constant accessors of the reference header read the fields of TextureFetch",
    "[gpu]") {
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators.clear();
  for (u32 i = 0; i < kOutputCount; ++i) {
    layout.interpolators.push_back({ShaderUsage::kTexCoord, static_cast<rex::u8>(i), false});
  }
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<rex::u8> vertex_shader =
      compiler.Compile(kAccessorShader, ShaderContainerType::kVertex);
  REQUIRE(rex::xenos::GetTextureFetchSlotCount(layout) == kSlotCount);

  u32 state = 0x5EED1234u;
  std::vector<std::vector<u32>> words(kDrawCount);
  std::vector<HLSLSharedConstants> shared;
  shared.reserve(kDrawCount);
  HLSLRun run;
  for (size_t draw = 0; draw < kDrawCount; ++draw) {
    words[draw].resize(kSlotCount * kWordsPerSlot);
    for (u32& word : words[draw]) {
      word = GetNextWord(state);
    }
    HLSLSharedConstants& block = shared.emplace_back(layout);
    for (u32 row = 0; row < kSlotCount * kWordsPerSlot / 4; ++row) {
      Bits4 value;
      std::memcpy(value.data(), &words[draw][size_t{row} * 4], sizeof(value));
      block.Set("g_TextureFetchConstants", value, row);
    }
    HLSLDraw& entry = run.draws.emplace_back();
    entry.shared_constants = block.GetBytes();
    entry.vertex_count = static_cast<u32>(kSlotCount);
  }
  run.vertex_shader = vertex_shader;
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == kDrawCount * kSlotCount);

  u32 dimensions_seen = 0;
  for (size_t draw = 0; draw < kDrawCount; ++draw) {
    for (size_t slot = 0; slot < kSlotCount; ++slot) {
      TextureFetch fetch;
      std::memcpy(&fetch, &words[draw][slot * kWordsPerSlot], sizeof(fetch));
      dimensions_seen |= 1u << static_cast<u32>(fetch.dimension);
      const std::vector<Bits4> expected = GetExpectedOutputs(fetch);
      REQUIRE(expected.size() == kOutputCount);
      const std::vector<Float4>& captured = vertices[draw * kSlotCount + slot];
      for (u32 output = 0; output < kOutputCount; ++output) {
        const Bits4 actual = GetBits(captured[1 + output]);
        for (u32 component = 0; component < 4; ++component) {
          INFO(std::format("draw {} slot {} output {} component {} expected {:08X} actual {:08X}",
                           draw, slot, output, component, expected[output][component],
                           actual[component]));
          CHECK(expected[output][component] == actual[component]);
        }
      }
    }
  }
  CHECK(dimensions_seen == 0xF);
}
