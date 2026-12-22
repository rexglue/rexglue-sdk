#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>

#include "gpu/blend_records.h"
#include "gpu/console_records.h"
#include "gpu/hlsl_warp_run.h"
#include "gpu/lod_records.h"
#include "xenos/shader/texture_format_row.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLTexture;
using rex::test::HLSLWARPDevice;
using rex::test::LODFetch;
using rex::test::LODTexture;
using rex::test::ReadConsoleRecords;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;

/** The constants of the vertex stage. */
constexpr u32 kConstantCount = 256;

/**
 * One vertex for each fetch. Its five constants hold the fetch constant and the coordinates, the
 * texture, the marks, the register LOD and the LOD bias, the filters, and the gradients.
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
    uint4 first = g_Records[id * 5u];
    uint4 second = g_Records[id * 5u + 1u];
    uint4 third = g_Records[id * 5u + 2u];
    uint4 filters = g_Records[id * 5u + 3u];
    uint4 gradients = g_Records[id * 5u + 4u];
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    uint marks = third.y;
    uint2 offset = uint2((int2(marks << 11u, marks << 6u)) >> 27);
    uint bias = third.w;
    bool isUnnormalized = (marks & 1u) != 0u;
    bool hasComputedLOD = (marks & 2u) != 0u;
    bool hasRegisterLOD = (marks & 4u) != 0u;
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    if ((marks & 8u) != 0u)
    {
        o0 = rexGetWeights2D(fetch, asfloat(second.zw), isUnnormalized, offset, filters,
                             hasComputedLOD, gradients.xy, gradients.zw, hasRegisterLOD, third.z,
                             bias);
    }
    else
    {
        o0 = rexFetch2D(g_TexelDescriptorHeap[third.x], fetch, asfloat(second.zw), isUnnormalized,
                        offset, filters, hasComputedLOD, gradients.xy, gradients.zw,
                        hasRegisterLOD, third.z, bias);
    }
}
)";

/**
 * One vertex for each record of three constants. The first word selects the function, 0 for
 * rexGetGradients, 2 and 3 for the dimension of rexGetComputedLOD.
 */
constexpr const char* kLevelShader = R"(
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
    rexTextureFetch fetch = rexMakeTextureFetch(0u, 0u, first.y, 0u, 0u, 0u);
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    if (first.x == 0u)
    {
        o0 = asfloat(rexGetGradients(second.xy, second.zw, third.xy, first.y != 0u));
    }
    else if (first.x == 2u)
    {
        o0 = float4(rexGetComputedLOD2D(fetch, second.xy, third.xy), 0.0, 0.0, 0.0);
    }
    else
    {
        o0 = float4(rexGetComputedLOD3D(fetch, second.xyz, third.xyz), 0.0, 0.0, 0.0);
    }
}
)";

/** The reference layout with one interpolator. */
ShaderBindingLayout MakeLayout() {
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
  return layout;
}

/** Adds one draw for each group of records that fits the constants of the vertex stage. */
void AddDraws(HLSLRun& run, std::span<const Bits4> constants, u32 constants_per_record) {
  const size_t constants_per_draw =
      size_t{kConstantCount / constants_per_record} * constants_per_record;
  for (size_t first = 0; first < constants.size(); first += constants_per_draw) {
    const size_t count = std::min(constants_per_draw, constants.size() - first);
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = static_cast<u32>(count / constants_per_record);
    for (const Bits4& constant : constants.subspan(first, count)) {
      draw.vertex_constants.push_back(FromBits(constant));
    }
  }
}

/** Checks the first interpolator of every vertex. */
void CheckResults(std::string_view name, std::span<const std::vector<Float4>> vertices,
                  std::span<const Bits4> expected) {
  REQUIRE(vertices.size() == expected.size());
  size_t matched = 0;
  size_t reported = 0;
  std::string report;
  for (size_t i = 0; i < expected.size(); ++i) {
    const Bits4 actual = GetBits(vertices[i][1]);
    matched += actual == expected[i];
    if (actual != expected[i] && reported < 16) {
      ++reported;
      report += std::format(
          "{} record {} expected {:08X} {:08X} {:08X} {:08X} shader {:08X} {:08X} {:08X} {:08X}\n",
          name, i, expected[i][0], expected[i][1], expected[i][2], expected[i][3], actual[0],
          actual[1], actual[2], actual[3]);
    }
  }
  INFO(report);
  INFO(std::format("{} matched {} of {} records", name, matched, expected.size()));
  CHECK(!expected.empty());
  CHECK(matched == expected.size());
}

/** A view of the stored words of each mip level. */
HLSLTexture MakeTexture(u32 descriptor, u32 width, u32 height, u32 element_words,
                        std::span<const std::vector<u32>> levels) {
  HLSLTexture texture;
  texture.descriptor_index = descriptor;
  texture.format = element_words == 4   ? DXGI_FORMAT_R32G32B32A32_UINT
                   : element_words == 2 ? DXGI_FORMAT_R32G32_UINT
                                        : DXGI_FORMAT_R32_UINT;
  texture.width = width;
  texture.height = height;
  texture.mip_count = static_cast<u32>(levels.size());
  for (const std::vector<u32>& words : levels) {
    std::vector<u8>& bytes = texture.subresources.emplace_back(words.size() * 4);
    std::memcpy(bytes.data(), words.data(), bytes.size());
  }
  return texture;
}

/** The constants of one fetch of kFetchShader. */
void AddFetch(const LODFetch& item, std::vector<Bits4>& constants) {
  const u32 marks =
      static_cast<u32>(item.is_unnormalized) | static_cast<u32>(item.has_computed_lod) << 1 |
      static_cast<u32>(item.has_register_lod) << 2 | static_cast<u32>(item.is_weights) << 3 |
      (item.offset[0] & 31) << 16 | (item.offset[1] & 31) << 21;
  const std::array<u32, 6>& words = item.constant;
  constants.push_back({words[0], words[1], words[2], words[3]});
  constants.push_back({words[4], words[5], item.coordinate[0], item.coordinate[1]});
  constants.push_back({item.texture, marks, item.register_lod, item.lod_bias});
  constants.push_back(item.filters);
  constants.push_back({item.horizontal[0], item.horizontal[1], item.vertical[0], item.vertical[1]});
}

/** The fetches of the fixtures, which one run of kFetchShader takes. */
struct FetchBatch {
  /** The end of the fetches of a fixture in `expected`. */
  struct Fixture {
    std::string_view name;
    size_t end = 0;
  };

  std::vector<HLSLTexture> textures;
  std::vector<Fixture> fixtures;
  std::vector<Bits4> constants;
  std::vector<Bits4> expected;

  /** Adds the fetches of a fixture, whose textures start at a descriptor. */
  void Add(std::string_view name, std::span<const LODFetch> fetches, u32 first_descriptor) {
    for (LODFetch item : fetches) {
      item.texture += first_descriptor;
      AddFetch(item, constants);
      expected.push_back(item.result);
    }
    fixtures.push_back({name, expected.size()});
  }
};

/** The fetches of a T-BLEND fixture as fetches of textures with one mip level. */
std::vector<LODFetch> GetBlendFetches(const ConsoleRecords& records) {
  constexpr u32 kLast = rex::test::kBlendTextureSize - 1;
  constexpr u32 kIdentitySwizzle = 0xD10;
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const rex::test::BlendFetch record = rex::test::GetBlendFetch(records.GetRecord(i));
    LODFetch& item = fetches.emplace_back();
    item.texture = record.texture;
    item.constant = {record.clamp_mode << 10 | record.clamp_mode << 13,
                     record.format,
                     kLast | kLast << 13,
                     record.number_mode | kIdentitySwizzle,
                     0,
                     record.border_color | record.force_alpha << 2 | 1 << 9};
    for (u32 component = 0; component < 4; ++component) {
      item.constant[0] |= record.signs[component] << (2 + component * 2);
    }
    item.is_unnormalized = true;
    const u32 filter = record.is_linear ? 1 : 0;
    item.filters = {filter, filter, 2, 0};
    item.coordinate = {record.x, record.y};
    item.result = record.result;
  }
  return fetches;
}

/**
 * Adds the views of the textures of a T-BLEND fixture.
 *
 * @return The descriptor of texture 0 of the fixture.
 */
u32 AddBlendTextures(const ConsoleRecords& records, std::vector<HLSLTexture>& views) {
  constexpr u32 kSize = rex::test::kBlendTextureSize;
  const std::vector<std::vector<u32>> textures = rex::test::ReadBlendTextures(records);
  const u32 first_descriptor = views.empty() ? 0 : views.back().descriptor_index + 1;
  std::map<u32, u32> formats;
  for (size_t i = 0; i < records.count; ++i) {
    const rex::test::BlendFetch record = rex::test::GetBlendFetch(records.GetRecord(i));
    REQUIRE(record.texture < textures.size());
    formats.emplace(record.texture, record.format);
  }
  for (const auto& [texture, format] : formats) {
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    const u32 width = kSize >> row.unit_shift_x;
    const u32 height = kSize >> row.unit_shift_y;
    const std::vector<u32>& words = textures[texture];
    views.push_back(MakeTexture(first_descriptor + texture, width, height,
                                static_cast<u32>(words.size()) / (width * height), {&words, 1}));
  }
  return first_descriptor;
}

}  // namespace

REX_TEST_CASE(
    "T-LOD a 2D fetch of the reference header equals the console at the mip levels, for "
    "anisotropic taps and for the formats, the sign modes and the borders of T-BLEND",
    "[gpu]") {
  const ShaderBindingLayout layout = MakeLayout();
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kFetchShader, ShaderContainerType::kVertex);

  // One run takes every fixture. The device compiles the shader again for each run.
  FetchBatch batch;
  for (const LODTexture& texture : rex::test::ReadLODTextures()) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words, texture.levels));
  }
  for (const char* name : {"T-LOD.level.txt", "T-LOD.sample.txt", "T-LOD.blend.txt",
                           "T-LOD.taps.txt", "T-LOD.weights.txt"}) {
    batch.Add(name, rex::test::ReadLODFetches(name), 0);
  }
  for (const char* issue : {"T-BLEND8", "T-BLEND16", "T-BLEND32", "T-BLENDPACK", "T-BLENDFLOAT"}) {
    const ConsoleRecords records = rex::test::ReadBlendRecords(issue);
    const u32 first_descriptor = AddBlendTextures(records, batch.textures);
    batch.Add(issue, GetBlendFetches(records), first_descriptor);
  }

  HLSLRun run;
  run.vertex_shader = shader;
  run.textures = std::move(batch.textures);
  AddDraws(run, batch.constants, 5);
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == batch.expected.size());
  size_t first = 0;
  for (const FetchBatch::Fixture& fixture : batch.fixtures) {
    const size_t count = fixture.end - first;
    CheckResults(fixture.name, std::span(vertices).subspan(first, count),
                 std::span<const Bits4>(batch.expected).subspan(first, count));
    first = fixture.end;
  }
}

REX_TEST_CASE(
    "T-LOD the gradients and the computed LOD of the reference header equal the console's "
    "getGradients and getCompTexLOD results",
    "[gpu]") {
  std::vector<Bits4> constants;
  std::vector<Bits4> expected;
  const ConsoleRecords gradients = ReadConsoleRecords("T-LOD.gradients.txt");
  for (size_t i = 0; i < gradients.count; ++i) {
    const std::span<const u32> record = gradients.GetRecord(i);
    constants.push_back({0, record[0], 0, 0});
    constants.push_back({record[1], record[2], record[3], record[4]});
    constants.push_back({record[5], record[6], 0, 0});
    expected.push_back({record[7], record[8], record[9], record[10]});
  }
  const ConsoleRecords levels = ReadConsoleRecords("T-LOD.computed.txt");
  for (size_t i = 0; i < levels.count; ++i) {
    const std::span<const u32> record = levels.GetRecord(i);
    const bool is_volume = record[2] != 0;
    const u32 size = is_volume ? (record[0] - 1) | (record[1] - 1) << 11 | (record[2] - 1) << 22
                               : (record[0] - 1) | (record[1] - 1) << 13;
    constants.push_back({is_volume ? 3u : 2u, size, 0, 0});
    constants.push_back({record[3], record[4], record[5], 0});
    constants.push_back({record[6], record[7], record[8], 0});
    expected.push_back({record[9], 0, 0, 0});
  }
  const ShaderBindingLayout layout = MakeLayout();
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kLevelShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  AddDraws(run, constants, 3);
  CheckResults("T-LOD", device.RunVertices(run), expected);
}
