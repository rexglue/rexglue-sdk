/**
 * @file        tests/unit/gpu/d3d12/hlsl_execution_bilinear_test.cpp
 * @brief       The bilinear fetch of the reference header against console records and against the
 * point fetch.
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
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/blend_records.h"
#include "gpu/console_records.h"
#include "gpu/filter_records.h"
#include "gpu/hlsl_warp_run.h"
#include "gpu/texel_fetch_records.h"
#include "xenos/shader/texture_format_row.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::FilterTexture;
using rex::test::Float4;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLTexture;
using rex::test::HLSLWARPDevice;
using rex::test::ReadConsoleRecords;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;

constexpr u32 kConstantsPerRecord = 3;
constexpr u32 kRecordsPerDraw = 256 / kConstantsPerRecord;

/**
 * One vertex for each fetch. The constants of a fetch hold the fetch constant, the coordinates,
 * the texture, the point mark and the unnormalized mark.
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
    if (third.y != 0u)
    {
        o0 = rexFetchPoint2D(g_TexelDescriptorHeap[third.x], fetch, asfloat(second.zw),
                             third.z != 0u);
    }
    else
    {
        o0 = rexFetchBilinear2D(g_TexelDescriptorHeap[third.x], fetch, asfloat(second.zw),
                                third.z != 0u);
    }
}
)";

/** One fetch of a run. */
struct Fetch {
  std::array<u32, 6> constant = {};
  /** The float32 bits of the coordinates. */
  u32 x = 0;
  u32 y = 0;
  /** The descriptor index of the texture. */
  u32 texture = 0;
  bool is_point = false;
  bool is_unnormalized = true;
  /** The float32 bits of the result components that the fetch must return. */
  std::array<u32, 4> expected = {};
  /** Bit k is set when the fetch checks result component k. */
  u32 mask = 0xF;
};

/** The fetch constant of a 2D texture with one sign mode in every component. */
std::array<u32, 6> MakeFetchConstant(u32 format, u32 width, u32 height, u32 clamp_mode, u32 sign,
                                     u32 number_mode,
                                     u32 swizzle_word = rex::test::kIdentitySwizzleWord,
                                     u32 border_color = 0, u32 force_alpha = 0) {
  u32 signs = 0;
  for (u32 component = 0; component < 4; ++component) {
    signs |= sign << (2 + component * 2);
  }
  // Dword 5 marks the 2D dimension in bits 9 and 10.
  return {signs | clamp_mode << 10 | clamp_mode << 13,
          format,
          (width - 1) | (height - 1) << 13,
          number_mode | swizzle_word,
          0,
          border_color | force_alpha << 2 | 1 << 9};
}

/** A texture of 32, 64 or 128 bit view elements, row by row. */
HLSLTexture MakeTexture(u32 descriptor, u32 width, u32 height, u32 element_words,
                        std::span<const u32> words) {
  HLSLTexture texture;
  texture.descriptor_index = descriptor;
  texture.format = element_words == 4   ? DXGI_FORMAT_R32G32B32A32_UINT
                   : element_words == 2 ? DXGI_FORMAT_R32G32_UINT
                                        : DXGI_FORMAT_R32_UINT;
  texture.width = width;
  texture.height = height;
  REQUIRE(words.size() == size_t{width} * height * element_words);
  std::vector<u8>& bytes = texture.subresources.emplace_back(words.size() * 4);
  std::memcpy(bytes.data(), words.data(), bytes.size());
  return texture;
}

/** Runs the fetches through the reference header. */
std::vector<Bits4> RunFetches(std::vector<HLSLTexture> textures,
                              const std::vector<Fetch>& fetches) {
  REQUIRE(!fetches.empty());
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader =
      compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.textures = std::move(textures);
  for (size_t first = 0; first < fetches.size(); first += kRecordsPerDraw) {
    const size_t count = std::min<size_t>(kRecordsPerDraw, fetches.size() - first);
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = static_cast<u32>(count);
    draw.vertex_constants.resize(count * kConstantsPerRecord);
    for (size_t i = 0; i < count; ++i) {
      const Fetch& item = fetches[first + i];
      const std::array<u32, 6>& words = item.constant;
      draw.vertex_constants[i * kConstantsPerRecord] =
          rex::test::FromBits({words[0], words[1], words[2], words[3]});
      draw.vertex_constants[i * kConstantsPerRecord + 1] =
          rex::test::FromBits({words[4], words[5], item.x, item.y});
      draw.vertex_constants[i * kConstantsPerRecord + 2] = rex::test::FromBits(
          {item.texture, item.is_point ? 1u : 0u, item.is_unnormalized ? 1u : 0u, 0});
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == fetches.size());
  std::vector<Bits4> results;
  results.reserve(vertices.size());
  for (const std::vector<Float4>& vertex : vertices) {
    results.push_back(GetBits(vertex[1]));
  }
  return results;
}

/** Checks every component of the masks of the fetches. */
void CheckResults(std::string_view name, std::span<const Fetch> fetches,
                  std::span<const Bits4> results) {
  size_t matched = 0;
  size_t components = 0;
  size_t reported = 0;
  std::string report;
  for (size_t i = 0; i < fetches.size(); ++i) {
    const Fetch& item = fetches[i];
    const Bits4& actual = results[i];
    for (u32 component = 0; component < 4; ++component) {
      if (!(item.mask & (u32{1} << component))) {
        continue;
      }
      const bool is_equal = actual[component] == item.expected[component];
      ++components;
      matched += is_equal;
      if (!is_equal && reported < 16) {
        ++reported;
        report += std::format(
            "{} fetch {} format {} sign word {:08X} component {} x {:08X} y {:08X} expected "
            "{:08X} shader {:08X}\n",
            name, i, item.constant[1], item.constant[0], component, item.x, item.y,
            item.expected[component], actual[component]);
      }
    }
  }
  INFO(report);
  INFO(std::format("{} matched {} of {} components in {} fetches", name, matched, components,
                   fetches.size()));
  CHECK(components != 0);
  CHECK(matched == components);
}

/** Runs the fetches through the reference header and checks every component of the masks. */
void CheckFetches(std::string_view name, std::vector<HLSLTexture> textures,
                  const std::vector<Fetch>& fetches) {
  const std::vector<Bits4> results = RunFetches(std::move(textures), fetches);
  CheckResults(name, fetches, results);
}

/** The fetches of a T-FILTER record file over the textures of the texel file. */
void AddFilterFetches(std::string_view name, std::span<const FilterTexture> textures, u32 format,
                      u32 wide_format, std::vector<Fetch>& fetches) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.issue == "T-FILTER");
  const size_t result_count = records.column_count - 4;
  REQUIRE((result_count == 1 || result_count == 4));
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[1] < textures.size());
    const FilterTexture& texture = textures[record[1]];
    Fetch& item = fetches.emplace_back();
    item.constant = MakeFetchConstant(texture.texel_words == 2 ? wide_format : format,
                                      texture.width, texture.height, 2, 0, 0);
    item.x = record[2];
    item.y = record[3];
    item.texture = record[1];
    item.is_unnormalized = rex::test::IsFilterFetchUnnormalized(record[0]);
    for (size_t component = 0; component < 4; ++component) {
      item.expected[component] = record[4 + component % result_count];
    }
  }
}

/** The view formats of the stored bits, by the 32 bit words of a view element. */
struct ViewFormat {
  DXGI_FORMAT format;
  u32 bytes;
};

constexpr std::array<ViewFormat, 5> kViewFormats = {{
    {DXGI_FORMAT_R8_UINT, 1},
    {DXGI_FORMAT_R16_UINT, 2},
    {DXGI_FORMAT_R32_UINT, 4},
    {DXGI_FORMAT_R32G32_UINT, 8},
    {DXGI_FORMAT_R32G32B32A32_UINT, 16},
}};

/** The float32 bits of an unnormalized coordinate, a whole number plus a fraction in 64ths. */
u32 GetCoordinate(u32 whole, u32 sixty_fourths) {
  return std::bit_cast<u32>(static_cast<f32>(whole) + static_cast<f32>(sixty_fourths) / 64.0f);
}

/** Adds the fetches of a T-BLEND fixture and the views of its textures. */
void AddBlendRecords(std::string_view issue, std::vector<HLSLTexture>& views,
                     std::vector<Fetch>& fetches) {
  constexpr u32 kSize = rex::test::kBlendTextureSize;
  const ConsoleRecords records = rex::test::ReadBlendRecords(issue);
  const std::vector<std::vector<u32>> textures = rex::test::ReadBlendTextures(records);
  std::vector<u32> descriptors(textures.size());
  for (size_t i = 0; i < records.count; ++i) {
    const rex::test::BlendFetch record = rex::test::GetBlendFetch(records.GetRecord(i));
    REQUIRE(record.texture < textures.size());
    // The descriptor of a texture plus 1, or 0 for a texture without a view.
    u32& descriptor = descriptors[record.texture];
    if (descriptor == 0) {
      const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[record.format];
      const u32 width = kSize >> row.unit_shift_x;
      const u32 height = kSize >> row.unit_shift_y;
      const std::vector<u32>& words = textures[record.texture];
      views.push_back(MakeTexture(static_cast<u32>(views.size()), width, height,
                                  static_cast<u32>(words.size()) / (width * height), words));
      descriptor = static_cast<u32>(views.size());
    }
    Fetch& item = fetches.emplace_back();
    item.constant =
        MakeFetchConstant(record.format, kSize, kSize, record.clamp_mode, 0, record.number_mode,
                          rex::test::kIdentitySwizzleWord, record.border_color, record.force_alpha);
    for (u32 component = 0; component < 4; ++component) {
      item.constant[0] |= record.signs[component] << (2 + component * 2);
    }
    item.x = record.x;
    item.y = record.y;
    item.texture = descriptor - 1;
    item.is_point = !record.is_linear;
    item.expected = record.result;
  }
}

}  // namespace

REX_TEST_CASE(
    "T-FILTER a bilinear fetch of the reference header equals the console for 16_16, "
    "16_16_16_16, 16_16_FLOAT, 16_16_16_16_FLOAT and 32_FLOAT textures",
    "[gpu]") {
  using rex::xenos::TextureFormat;
  const std::vector<FilterTexture> textures = rex::test::ReadFilterTextures();
  std::vector<HLSLTexture> views;
  views.reserve(textures.size());
  for (size_t i = 0; i < textures.size(); ++i) {
    views.push_back(MakeTexture(static_cast<u32>(i), textures[i].width, textures[i].height,
                                textures[i].texel_words, textures[i].texels));
  }
  std::vector<Fetch> fetches;
  AddFilterFetches("T-FILTER.16.txt", textures, static_cast<u32>(TextureFormat::k_16_16),
                   static_cast<u32>(TextureFormat::k_16_16_16_16), fetches);
  AddFilterFetches("T-FILTER.half.txt", textures, static_cast<u32>(TextureFormat::k_16_16_FLOAT),
                   static_cast<u32>(TextureFormat::k_16_16_16_16_FLOAT), fetches);
  AddFilterFetches("T-FILTER.32_FLOAT.txt", textures, static_cast<u32>(TextureFormat::k_32_FLOAT),
                   static_cast<u32>(TextureFormat::k_32_FLOAT), fetches);
  CheckFetches("T-FILTER", std::move(views), fetches);
}

REX_TEST_CASE(
    "T-GAMMAFILT a bilinear fetch of the reference header equals the console for gamma textures",
    "[gpu]") {
  // Each format has one texture two texels high, with the four texels of fetch i at columns 2 i
  // and 2 i + 1.
  std::array<std::vector<std::array<u32, 8>>, 64> texels;
  std::vector<Fetch> fetches;
  for (const bool is_wide : {false, true}) {
    const std::string_view name = is_wide ? "T-GAMMAFILT.64.txt" : "T-GAMMAFILT.txt";
    const ConsoleRecords records = ReadConsoleRecords(name);
    REQUIRE(records.issue == "T-GAMMAFILT");
    const size_t texel_words = is_wide ? 2 : 1;
    REQUIRE(records.column_count == 5 + 4 * texel_words);
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      const u32 format = record[0] & 0xFF;
      REQUIRE(format < 64);
      std::array<u32, 8> words = {};
      for (size_t word = 0; word < 4 * texel_words; ++word) {
        words[word] = record[1 + word];
      }
      Fetch& item = fetches.emplace_back();
      const u32 index = static_cast<u32>(texels[format].size());
      texels[format].push_back(words);
      item.x = GetCoordinate(2 * index, 32 + ((record[0] >> 8) & 0xFF));
      item.y = GetCoordinate(0, 32 + ((record[0] >> 16) & 0xFF));
      item.texture = format;
      item.mask = record[0] >> 24;
      for (size_t component = 0; component < 4; ++component) {
        item.expected[component] = record[1 + 4 * texel_words + component];
      }
    }
  }
  std::vector<HLSLTexture> views;
  for (u32 format = 0; format < 64; ++format) {
    if (texels[format].empty()) {
      continue;
    }
    const u32 element_words =
        format == static_cast<u32>(rex::xenos::TextureFormat::k_16_16_16_16) ? 2 : 1;
    const u32 width = static_cast<u32>(texels[format].size()) * 2;
    std::vector<u32> words(size_t{width} * 2 * element_words);
    for (size_t index = 0; index < texels[format].size(); ++index) {
      const std::array<u32, 8>& texel = texels[format][index];
      for (size_t tap = 0; tap < 4; ++tap) {
        const size_t element = (tap >> 1) * width + index * 2 + (tap & 1);
        for (size_t word = 0; word < element_words; ++word) {
          words[element * element_words + word] = texel[tap * element_words + word];
        }
      }
    }
    views.push_back(MakeTexture(format, width, 2, element_words, words));
    for (Fetch& item : fetches) {
      if (item.texture == format) {
        item.constant = MakeFetchConstant(format, width, 2, 2, 3, 0);
      }
    }
  }
  CheckFetches("T-GAMMAFILT", std::move(views), fetches);
}

REX_TEST_CASE(
    "T-VIDEOFILT a bilinear fetch of the reference header equals the console for the video "
    "formats",
    "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-VIDEOFILT.txt");
  REQUIRE(records.issue == "T-VIDEOFILT");
  REQUIRE(records.column_count == 11);
  // One row of two texel pairs for each record. The fetch reads the texels t0 and t1 at columns
  // t0 & 1 and t0 & 1 + 1, where the pair of t0 holds w0 and the next pair w1.
  const u32 height = static_cast<u32>(records.count);
  std::vector<u32> words(size_t{height} * 2);
  std::vector<Fetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 first = record[3];
    const bool is_same = first == record[5];
    words[i * 2] = record[2];
    words[i * 2 + 1] = record[4];
    Fetch& item = fetches.emplace_back();
    item.constant = MakeFetchConstant(record[0], 4, height, 2, record[1], 0);
    item.x = GetCoordinate(first & 1, 32 + (is_same ? 0 : record[6]));
    item.y = GetCoordinate(static_cast<u32>(i), 32);
    item.texture = 0;
    for (size_t component = 0; component < 4; ++component) {
      item.expected[component] = record[7 + component];
    }
  }
  std::vector<HLSLTexture> views;
  views.push_back(MakeTexture(0, 2, height, 1, words));
  CheckFetches("T-VIDEOFILT", std::move(views), fetches);
}

REX_TEST_CASE(
    "T-FILTERSWZ and T-BORDERW a fetch of the reference header equals the console under the "
    "fetch constant swizzle and with a border color",
    "[gpu]") {
  constexpr u32 kFormat = static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8);
  std::vector<HLSLTexture> views;
  std::vector<Fetch> fetches;
  {
    const ConsoleRecords records = ReadConsoleRecords("T-FILTERSWZ.txt");
    REQUIRE(records.issue == "T-FILTERSWZ");
    REQUIRE(records.columns == "fetch3,x,y,result_x,result_y,result_z,result_w");
    const std::vector<u32> texels = rex::test::ReadFilterTexture8x8(records);
    views.push_back(MakeTexture(0, 8, 8, 1, texels));
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      Fetch& item = fetches.emplace_back();
      item.constant = MakeFetchConstant(kFormat, 8, 8, 2, 0, 0, record[0]);
      item.x = record[1];
      item.y = record[2];
      item.texture = 0;
      std::copy_n(record.begin() + 3, 4, item.expected.begin());
    }
  }
  {
    const ConsoleRecords records = ReadConsoleRecords("T-BORDERW.txt");
    REQUIRE(records.issue == "T-BORDERW");
    REQUIRE(records.columns == "color,bcw,linear,x,y,result_x,result_y,result_z,result_w");
    const std::vector<u32> texels = rex::test::ReadFilterTexture8x8(records);
    views.push_back(MakeTexture(1, 8, 8, 1, texels));
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      Fetch& item = fetches.emplace_back();
      item.constant = MakeFetchConstant(kFormat, 8, 8, 6, 0, 0, rex::test::kIdentitySwizzleWord,
                                        record[0], record[1]);
      item.x = record[3];
      item.y = record[4];
      item.texture = 1;
      item.is_point = record[2] == 0;
      std::copy_n(record.begin() + 5, 4, item.expected.begin());
    }
  }
  CheckFetches("T-FILTERSWZ and T-BORDERW", std::move(views), fetches);
}

REX_TEST_CASE(
    "T-BLEND a fetch of the reference header equals the console for fixed point, packed and float "
    "channels, the EXPAND formats and blocks",
    "[gpu]") {
  constexpr std::array<std::string_view, 5> kIssues = {"T-BLEND8", "T-BLEND16", "T-BLEND32",
                                                       "T-BLENDPACK", "T-BLENDFLOAT"};
  std::vector<HLSLTexture> views;
  std::vector<Fetch> fetches;
  std::array<size_t, kIssues.size()> ends = {};
  for (size_t i = 0; i < kIssues.size(); ++i) {
    AddBlendRecords(kIssues[i], views, fetches);
    ends[i] = fetches.size();
  }
  const std::vector<Bits4> results = RunFetches(std::move(views), fetches);
  size_t first = 0;
  for (size_t i = 0; i < kIssues.size(); ++i) {
    const size_t count = ends[i] - first;
    CheckResults(kIssues[i], std::span<const Fetch>(fetches).subspan(first, count),
                 std::span<const Bits4>(results).subspan(first, count));
    first = ends[i];
  }
}

REX_TEST_CASE(
    "A bilinear fetch of the reference header at a texel center equals the point fetch in every "
    "format, sign mode and number mode",
    "[gpu]") {
  // Each format has a texture of 8 by 8 view elements of random bits. A fetch at the center of a
  // texel gives the first tap of each axis the full weight.
  constexpr u32 kUnits = 8;
  constexpr u32 kTexelsPerMode = 5;
  u32 state = 0x9E3779B9;
  const auto next = [&state] {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  };
  std::vector<HLSLTexture> views;
  std::vector<Fetch> fetches;
  for (u32 format = 0; format < 64; ++format) {
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    const rex::xenos::FormatInfo* info = rex::xenos::FormatInfo::Get(format);
    if (row.components[0].width == 0 || !info) {
      continue;
    }
    const u32 unit_bits = info->bits_per_pixel * info->block_width * info->block_height;
    const auto view = std::ranges::find_if(kViewFormats, [unit_bits](const ViewFormat& candidate) {
      return unit_bits <= candidate.bytes * 8;
    });
    REQUIRE(view != kViewFormats.end());
    HLSLTexture& texture = views.emplace_back();
    texture.descriptor_index = format;
    texture.format = view->format;
    texture.width = kUnits;
    texture.height = kUnits;
    std::vector<u8>& bytes = texture.subresources.emplace_back(kUnits * kUnits * view->bytes);
    for (u8& byte : bytes) {
      byte = static_cast<u8>(next());
    }
    const u32 width = kUnits << row.unit_shift_x;
    const u32 height = kUnits << row.unit_shift_y;
    for (u32 sign = 0; sign < 4; ++sign) {
      for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
        for (u32 texel = 0; texel < kTexelsPerMode; ++texel) {
          const u32 x = GetCoordinate(next() % width, 32);
          const u32 y = GetCoordinate(next() % height, 32);
          for (const bool is_point : {true, false}) {
            Fetch& item = fetches.emplace_back();
            item.constant = MakeFetchConstant(format, width, height, 2, sign, number_mode);
            item.x = x;
            item.y = y;
            item.texture = format;
            item.is_point = is_point;
          }
        }
      }
    }
  }
  const std::vector<Bits4> results = RunFetches(std::move(views), fetches);
  size_t matched = 0;
  std::string report;
  for (size_t i = 0; i < fetches.size(); i += 2) {
    const bool is_equal = results[i] == results[i + 1];
    matched += is_equal;
    if (!is_equal && report.size() < 2048) {
      report += std::format(
          "format {} sign word {:08X} number mode {} x {:08X} y {:08X} point {:08X} {:08X} {:08X} "
          "{:08X} bilinear {:08X} {:08X} {:08X} {:08X}\n",
          fetches[i].constant[1], fetches[i].constant[0], fetches[i].constant[3] & 1, fetches[i].x,
          fetches[i].y, results[i][0], results[i][1], results[i][2], results[i][3],
          results[i + 1][0], results[i + 1][1], results[i + 1][2], results[i + 1][3]);
    }
  }
  INFO(report);
  CHECK(fetches.size() > size_t{2} * 50 * 8 * kTexelsPerMode);
  CHECK(matched * 2 == fetches.size());
}
