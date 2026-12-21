/**
 * @file        tests/unit/gpu/d3d12/hlsl_execution_tap_test.cpp
 * @brief       The bilinear fetch of 8_8_8_8 textures by the reference header against console
 * records.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/console_records.h"
#include "gpu/filter_records.h"
#include "gpu/hlsl_warp_run.h"

namespace {

using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::FilterFetchType;
using rex::test::FilterTexture;
using rex::test::Float4;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLSharedConstants;
using rex::test::HLSLTexture;
using rex::test::HLSLWARPDevice;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
using rex::xenos::TextureFetch;

/** The columns of a record of T-FILTER.8888.txt. */
enum Column : u8 {
  kKind,
  kTexture,
  kX,
  kY,
  kResult,
  kColumnCount = kResult + 4,
};

constexpr u32 kKindCount = static_cast<u32>(FilterFetchType::kCount);
/** The constants of a draw hold one record each, and the last holds the descriptor index. */
constexpr u32 kConstantCount = 256;
constexpr u32 kRecordsPerDraw = kConstantCount - 1;

/**
 * One vertex for each record fetches from the texture of the draw. The texture table is declared
 * here because the 2D table of the reference header holds float views.
 */
constexpr const char* kFetchShader = R"(
#include "rexglue_shader.hlsli"
cbuffer VertexShaderConstants : register(b0, space4)
{
    uint4 g_Records[256];
};
cbuffer SharedConstants : register(b2, space4)
{
    REX_SHARED_CONSTANT_MEMBERS
};
Texture2D<uint4> g_TexelDescriptorHeap[] : register(t0, space5);
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0)
{
    uint4 record = g_Records[id];
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = rexFetchBilinear2D(g_TexelDescriptorHeap[g_Records[255].x], REX_TEXTURE_FETCH(0u),
                            asfloat(record.xy), record.z != 0u);
}
)";

/** The fetch constant of a 2D 8_8_8_8 texture with clamp mode 2 on both axes. */
std::array<u32, 6> MakeFetchConstant(const FilterTexture& texture) {
  TextureFetch fetch;
  std::memset(&fetch, 0, sizeof(fetch));
  fetch.clamp_x = rex::xenos::ClampMode::kClampToEdge;
  fetch.clamp_y = rex::xenos::ClampMode::kClampToEdge;
  fetch.size_2d.width = texture.width - 1;
  fetch.size_2d.height = texture.height - 1;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.swizzle = 0 | 1 << 3 | 2 << 6 | 3 << 9;
  std::array<u32, 6> words;
  static_assert(sizeof(words) == sizeof(fetch));
  std::memcpy(words.data(), &fetch, sizeof(words));
  return words;
}

}  // namespace

REX_TEST_CASE("T-FILTER a bilinear 8_8_8_8 fetch of the reference header equals the console",
              "[gpu]") {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("T-FILTER.8888.txt");
  REQUIRE(records.columns == "kind,texture,x,y,result_x,result_y,result_z,result_w");
  const std::vector<FilterTexture> textures = rex::test::ReadFilterTextures();

  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader =
      compiler.Compile(kFetchShader, ShaderContainerType::kVertex);

  HLSLRun run;
  run.vertex_shader = vertex_shader;
  for (size_t i = 0; i < textures.size(); ++i) {
    HLSLTexture& texture = run.textures.emplace_back();
    texture.descriptor_index = static_cast<u32>(i);
    texture.format = textures[i].texel_words == 2 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_UINT;
    texture.width = textures[i].width;
    texture.height = textures[i].height;
    std::vector<u8>& bytes = texture.subresources.emplace_back(textures[i].texels.size() * 4);
    std::memcpy(bytes.data(), textures[i].texels.data(), bytes.size());
  }

  std::vector<std::vector<size_t>> by_texture(textures.size());
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[kTexture] < textures.size());
    REQUIRE(record[kKind] < kKindCount);
    by_texture[record[kTexture]].push_back(i);
  }
  std::vector<size_t> order;
  order.reserve(records.count);
  for (size_t texture = 0; texture < textures.size(); ++texture) {
    const std::vector<size_t>& indices = by_texture[texture];
    const std::array<u32, 6> fetch = MakeFetchConstant(textures[texture]);
    HLSLSharedConstants shared(layout);
    shared.Set("g_TextureFetchConstants", Bits4{fetch[0], fetch[1], fetch[2], fetch[3]}, 0);
    shared.Set("g_TextureFetchConstants", Bits4{fetch[4], fetch[5], 0, 0}, 1);
    for (size_t first = 0; first < indices.size(); first += kRecordsPerDraw) {
      const size_t count = std::min<size_t>(kRecordsPerDraw, indices.size() - first);
      HLSLDraw& draw = run.draws.emplace_back();
      draw.shared_constants = shared.GetBytes();
      draw.vertex_count = static_cast<u32>(count);
      draw.vertex_constants.resize(kConstantCount);
      for (size_t i = 0; i < count; ++i) {
        const std::span<const u32> record = records.GetRecord(indices[first + i]);
        draw.vertex_constants[i] = rex::test::FromBits(
            {record[kX], record[kY], rex::test::IsFilterFetchUnnormalized(record[kKind]), 0});
        order.push_back(indices[first + i]);
      }
      draw.vertex_constants[kRecordsPerDraw] =
          rex::test::FromBits({static_cast<u32>(texture), 0, 0, 0});
    }
  }
  REQUIRE(order.size() == records.count);

  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == records.count);
  std::array<size_t, kKindCount> matched = {};
  std::array<size_t, kKindCount> scored = {};
  size_t reported = 0;
  std::string report;
  for (size_t i = 0; i < order.size(); ++i) {
    const std::span<const u32> record = records.GetRecord(order[i]);
    const Bits4 actual = GetBits(vertices[i][1]);
    const bool is_equal = std::equal(actual.begin(), actual.end(), record.begin() + kResult);
    ++scored[record[kKind]];
    matched[record[kKind]] += is_equal;
    if (!is_equal && reported < 16) {
      ++reported;
      report += std::format(
          "record {} kind {} texture {} x {:08X} y {:08X} console {:08X} {:08X} {:08X} {:08X} "
          "shader {:08X} {:08X} {:08X} {:08X}\n",
          order[i], record[kKind], record[kTexture], record[kX], record[kY], record[kResult],
          record[kResult + 1], record[kResult + 2], record[kResult + 3], actual[0], actual[1],
          actual[2], actual[3]);
    }
  }
  INFO(report);
  // The fixture holds no 8_8_8_8 fetch at normalized 2D coordinates.
  for (u32 kind = 0; kind < static_cast<u32>(FilterFetchType::kRandomNormalized); ++kind) {
    INFO(std::format("kind {} matched {} of {}", kind, matched[kind], scored[kind]));
    CHECK(scored[kind] != 0);
    CHECK(matched[kind] == scored[kind]);
  }
  CHECK(scored[static_cast<u32>(FilterFetchType::kRandomNormalized)] == 0);
}
