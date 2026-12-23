/**
 * @file        tests/unit/gpu/d3d12/hlsl_execution_point_test.cpp
 * @brief       The point fetch of the reference header against console records.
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
#include <bit>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/texture.h>

#include "gpu/hlsl_warp_run.h"
#include "gpu/texel_fetch_records.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::CountDrawRecords;
using rex::test::Float4;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLTexture;
using rex::test::HLSLWARPDevice;
using rex::test::TexelFetchRecord;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
namespace fetch = rex::gpu::fetch;

/** The constants of one record. */
constexpr u32 kConstantsPerRecord = 3;
constexpr u32 kRecordsPerDraw = 256 / kConstantsPerRecord;
/** The view elements of one row of a texture. */
constexpr u32 kUnitsPerRow = 64;

/**
 * One vertex for each record fetches its texel with the point filter and the fetch constant of the
 * record.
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
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0)
{
    uint4 first = g_Records[id * 3u];
    uint4 second = g_Records[id * 3u + 1u];
    uint4 third = g_Records[id * 3u + 2u];
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    uint2 zero = uint2(0u, 0u);
    o0 = rexFetch2D(third.x, fetch, asfloat(second.zw), true, zero, uint4(0u, 0u, 2u, 0u), false,
                    zero, zero, false, 0u, 0u);
}
)";

/** The view formats of the stored bits, by the 32 bit words of a view element. */
struct ViewFormat {
  rex::test::HLSLHostFormat format;
  u32 bytes;
};

constexpr std::array<ViewFormat, 5> kViewFormats = {{
    {rex::test::kHLSLR8Uint, 1},
    {rex::test::kHLSLR16Uint, 2},
    {rex::test::kHLSLR32Uint, 4},
    {rex::test::kHLSLR32G32Uint, 8},
    {rex::test::kHLSLR32G32B32A32Uint, 16},
}};

/** The view format that holds a unit of a texture format. */
u32 GetViewFormat(u32 format) {
  const rex::xenos::FormatInfo& info = *rex::xenos::FormatInfo::Get(format);
  const u32 unit_bits = info.bits_per_pixel * info.block_width * info.block_height;
  for (u32 view = 0; view < kViewFormats.size(); ++view) {
    if (unit_bits <= kViewFormats[view].bytes * 8) {
      return view;
    }
  }
  FAIL("no view format for format " << format);
  return 0;
}

/** Matched and total result components of a fixture. */
struct Score {
  size_t matched = 0;
  size_t components = 0;
  size_t records = 0;
  std::string report;
};

/**
 * Runs every record of a fixture through rexFetch2D. The texel or block of each record is one
 * element of the texture of its view format.
 */
Score RunRecords(HLSLWARPDevice& device, std::span<const u8> vertex_shader, std::string_view name,
                 std::string_view issue) {
  const std::vector<TexelFetchRecord> records = rex::test::ReadTexelFetchRecords(name, issue);
  std::array<std::vector<u8>, kViewFormats.size()> texels;
  std::array<u32, kViewFormats.size()> unit_counts = {};
  struct Placed {
    u32 view;
    u32 unit;
  };
  std::vector<Placed> placed(records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    const u32 view = GetViewFormat(records[i].GetFormat());
    placed[i] = {view, unit_counts[view]++};
    const u8* const bytes = reinterpret_cast<const u8*>(records[i].words.data());
    texels[view].insert(texels[view].end(), bytes, bytes + kViewFormats[view].bytes);
  }

  HLSLRun run;
  run.vertex_shader = vertex_shader;
  std::array<u32, kViewFormats.size()> heights = {};
  for (u32 view = 0; view < kViewFormats.size(); ++view) {
    if (!unit_counts[view]) {
      continue;
    }
    heights[view] = (unit_counts[view] + kUnitsPerRow - 1) / kUnitsPerRow;
    HLSLTexture& texture = run.textures.emplace_back();
    texture.descriptor_index = view;
    texture.format = kViewFormats[view].format;
    texture.width = kUnitsPerRow;
    texture.height = heights[view];
    texels[view].resize(size_t{kUnitsPerRow} * heights[view] * kViewFormats[view].bytes);
    texture.subresources.push_back(texels[view]);
  }

  size_t count = 0;
  for (size_t first = 0; first < records.size(); first += count) {
    count = CountDrawRecords(first, records.size(), kRecordsPerDraw,
                             [&placed](size_t i) { return placed[i].view; });
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = static_cast<u32>(count);
    draw.vertex_constants.resize(count * kConstantsPerRecord);
    for (size_t i = 0; i < count; ++i) {
      const TexelFetchRecord& record = records[first + i];
      const Placed& place = placed[first + i];
      const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[record.GetFormat()];
      const u32 unit_x = place.unit % kUnitsPerRow;
      const u32 unit_y = place.unit / kUnitsPerRow;
      const u32 unit_size = u32{1} << row.unit_shift_x;
      const u32 unit_rows = u32{1} << row.unit_shift_y;
      // A column below 0 stays outside the texture, where clamp mode 6 reads the border color.
      const bool is_outside = record.texel_x > 0x7FFFFFFF;
      const f32 x =
          is_outside
              ? -0.5f
              : static_cast<f32>(unit_x * unit_size + (record.texel_x & (unit_size - 1))) + 0.5f;
      const f32 y =
          static_cast<f32>(unit_y * unit_rows + (record.texel_y & (unit_rows - 1))) + 0.5f;
      const u32 width = kUnitsPerRow * unit_size;
      const u32 height = heights[place.view] * unit_rows;
      const u32 size = (width - 1) | (height - 1) << 13;
      // Clamp mode 2 along y, where an unnormalized coordinate counts texels.
      const u32 word_0 = record.fetch[0] | 2 << 13;
      draw.vertex_constants[i * kConstantsPerRecord] =
          rex::test::FromBits({word_0, record.fetch[1], size, record.fetch[3]});
      draw.vertex_constants[i * kConstantsPerRecord + 1] =
          rex::test::FromBits({record.fetch[4], record.fetch[5] | 1 << 9, std::bit_cast<u32>(x),
                               std::bit_cast<u32>(y)});
      draw.vertex_constants[i * kConstantsPerRecord + 2] =
          rex::test::FromBits({place.view, 0, 0, 0});
    }
  }

  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == records.size());
  Score score;
  score.records = records.size();
  size_t reported = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    const TexelFetchRecord& record = records[i];
    const Bits4 actual = GetBits(vertices[i][1]);
    for (u32 component = 0; component < 4; ++component) {
      if (!(record.mask & (u32{1} << component))) {
        continue;
      }
      const bool is_equal = actual[component] == record.result[component];
      ++score.components;
      score.matched += is_equal;
      if (!is_equal && reported < 16) {
        ++reported;
        score.report += std::format(
            "{} record {} format {} component {} words {:08X} {:08X} console {:08X} shader "
            "{:08X}\n",
            name, i, record.GetFormat(), component, record.words[0], record.words[1],
            record.result[component], actual[component]);
      }
    }
  }
  return score;
}

/** Runs the records of each issue through rexFetch2D and checks every component. */
void CheckIssues(std::span<const std::string_view> issues) {
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader =
      compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
  for (const std::string_view issue : issues) {
    const Score score = RunRecords(device, vertex_shader, std::format("{}.txt", issue), issue);
    INFO(score.report);
    INFO(std::format("{} matched {} of {} components in {} records", issue, score.matched,
                     score.components, score.records));
    CHECK(score.records != 0);
    CHECK(score.matched == score.components);
  }
}

}  // namespace

REX_TEST_CASE(
    "The point fetch of the reference header equals the console for the texel decode issues",
    "[gpu]") {
  constexpr std::string_view kIssues[] = {
      "T-BIASED",    "T-INTEGER", "T-WIDEGRID", "T-REPEAT", "T-RGRG",   "T-EXPAND", "T-HALF",
      "T-SIGNFLOAT", "T-EXPADD",  "T-EXPSWZ",   "T-FRAC8",  "T-NOHOST", "T-FRAC4",  "T-POINT",
  };
  CheckIssues(kIssues);
}

REX_TEST_CASE(
    "The point fetch of the reference header equals the console for the gamma and "
    "depth issues",
    "[gpu]") {
  constexpr std::string_view kIssues[] = {
      "T-GAMMA8", "T-GAMMA1010", "T-GAMMA16", "T-GAMMA64", "T-GAMMAFLOAT", "T-DEPTHFLOAT",
  };
  CheckIssues(kIssues);
}

REX_TEST_CASE(
    "The point fetch of the reference header equals the console for the video and MPEG issues",
    "[gpu]") {
  constexpr std::string_view kIssues[] = {"T-VIDEO", "T-MPEG"};
  CheckIssues(kIssues);
}

REX_TEST_CASE("The point fetch of the reference header equals the console for the block issues",
              "[gpu]") {
  constexpr std::string_view kIssues[] = {"T-DXT1", "T-DXT3A", "T-DXT5A", "T-DXN", "T-POINTBLOCK"};
  CheckIssues(kIssues);
}
