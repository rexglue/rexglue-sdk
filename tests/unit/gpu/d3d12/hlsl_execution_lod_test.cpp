#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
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
#include <rex/xenos/format.h>

#include "gpu/blend_records.h"
#include "gpu/console_records.h"
#include "gpu/hlsl_warp_run.h"
#include "gpu/lod_records.h"
#include "xenos/shader/texture_format_row.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::f32;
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
        o0 = rexFetch2D(third.x, fetch, asfloat(second.zw), isUnnormalized,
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
    rexTextureFetch fetch = rexMakeTextureFetch(0u, 0u, first.y, 0u, 0u, (first.x - 1u) << 9);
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

/** One triangle that covers the render target. */
constexpr const char* kTriangleShader = R"(
void main(uint id : SV_VertexID, out float4 oPos : SV_Position)
{
    oPos = float4(id == 1u ? 3.0 : -1.0, id == 2u ? 3.0 : -1.0, 0.0, 1.0);
}
)";

/**
 * Reads the quad of every pixel. The coordinates are the hash of the pixel position plus the start
 * in constant 0, so an odd start gives a quad whose first position is odd. The result holds the
 * count of components that differ from the hash at the position of each corner, the count of
 * gradients that differ from the ones of these corners, and the bits of coordinate x in two
 * halves.
 */
constexpr const char* kQuadShader = R"(
#include "rexglue_shader.hlsli"
cbuffer PixelShaderConstants : register(b1, space4)
{
    uint4 g_Start;
};
static const uint patterns[8] = { 0x7F800001u, 0xFFC12345u, 0x7F800000u, 0xFF800000u, 0x00000001u,
                                  0x807FFFFFu, 0x00000000u, 0x80000000u };
uint getBits(uint2 position, uint component)
{
    uint hash = (position.x * 0x9E3779B1u) ^ (position.y * 0x85EBCA77u) ^ (component * 0xC2B2AE3Du);
    hash = (hash ^ (hash >> 15u)) * 0x2C1B3C6Du;
    hash = (hash ^ (hash >> 12u)) * 0x297A2D39u;
    hash = hash ^ (hash >> 15u);
    return (hash & 3u) == 0u ? patterns[(hash >> 2u) & 7u] : hash;
}
uint3 getCoordinate(uint2 position)
{
    return uint3(getBits(position, 0u), getBits(position, 1u), getBits(position, 2u));
}
uint countDifferences(uint3 a, uint3 b)
{
    return (a.x != b.x ? 1u : 0u) + (a.y != b.y ? 1u : 0u) + (a.z != b.z ? 1u : 0u);
}
void main(float4 iPos : SV_Position, out float4 oC0 : SV_Target0)
{
    uint2 pixel = uint2(iPos.xy);
    uint2 position = pixel + g_Start.xy;
    uint2 first = (pixel & 0xFFFFFFFEu) + g_Start.xy;
    uint3 own = getCoordinate(position);
    uint3 expectedTopLeft = getCoordinate(first);
    uint3 expectedTopRight = getCoordinate(first + uint2(1u, 0u));
    uint3 expectedBottomLeft = getCoordinate(first + uint2(0u, 1u));
    float2 center = iPos.xy + float2(g_Start.xy);

    uint3 topLeft;
    uint3 topRight;
    uint3 bottomLeft;
    rexReadQuad(own, center, topLeft, topRight, bottomLeft);
    uint cornerCount = countDifferences(topLeft, expectedTopLeft) +
                       countDifferences(topRight, expectedTopRight) +
                       countDifferences(bottomLeft, expectedBottomLeft);

    bool isCube = g_Start.z != 0u;
    rexGradients gradients = rexGetQuadGradients(own, center, isCube);
    uint4 face = rexGetGradients(expectedTopLeft.xy, expectedTopRight.xy, expectedBottomLeft.xy,
                                 isCube);
    uint4 depth = rexGetGradients(expectedTopLeft.zz, expectedTopRight.zz, expectedBottomLeft.zz,
                                  false);
    uint gradientCount = countDifferences(gradients.horizontal, uint3(face.xz, depth.x)) +
                         countDifferences(gradients.vertical, uint3(face.yw, depth.y));
    oC0 = float4(float(cornerCount), float(gradientCount), float(own.x & 0xFFFFu),
                 float(own.x >> 16u));
}
)";

/** Coordinate x of a pixel of kQuadShader. */
u32 GetQuadBits(u32 x, u32 y) {
  constexpr std::array<u32, 8> kPatterns = {0x7F800001, 0xFFC12345, 0x7F800000, 0xFF800000,
                                            0x00000001, 0x807FFFFF, 0x00000000, 0x80000000};
  u32 hash = (x * UINT32_C(0x9E3779B1)) ^ (y * UINT32_C(0x85EBCA77));
  hash = (hash ^ (hash >> 15)) * UINT32_C(0x2C1B3C6D);
  hash = (hash ^ (hash >> 12)) * UINT32_C(0x297A2D39);
  hash ^= hash >> 15;
  return (hash & 3) == 0 ? kPatterns[(hash >> 2) & 7] : hash;
}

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

/**
 * A fetch of a 1D texture. Clamp mode 6 along y shows that the height has no part in the result.
 *
 * @param x The float32 bits of the coordinate.
 */
LODFetch Make1DFetch(u32 texture, rex::xenos::TextureFormat format, u32 width, u32 clamp_mode,
                     u32 x, bool is_unnormalized, bool is_linear) {
  constexpr u32 kIdentitySwizzle = 0xD10;
  LODFetch item;
  item.texture = texture;
  item.constant = {
      clamp_mode << 10 | 6 << 13, static_cast<u32>(format), width - 1, kIdentitySwizzle, 0, 0};
  item.is_unnormalized = is_unnormalized;
  const u32 filter = is_linear ? 1 : 0;
  item.filters = {filter, filter, 2, 0};
  item.coordinate = {x, std::bit_cast<u32>(0.5f)};
  return item;
}

/** Adds the fetches of a T-UNNORM fixture, each along the one axis of a 32_FLOAT texture. */
void AddUnnormalizedFetches(FetchBatch& batch, std::string_view name, bool is_linear) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns == "unnorm,mode,x,size,first,step,value");
  std::map<std::array<u32, 3>, u32> textures;
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 size = record[3];
    const u32 next_texture = static_cast<u32>(batch.textures.size());
    const auto [entry, is_new] = textures.try_emplace({size, record[4], record[5]}, next_texture);
    if (is_new) {
      std::vector<u32> words(size);
      for (u32 texel = 0; texel < size; ++texel) {
        words[texel] = std::bit_cast<u32>(static_cast<f32>(record[4] + texel * record[5]));
      }
      batch.textures.push_back(MakeTexture(next_texture, size, 1, 1, {&words, 1}));
    }
    LODFetch item = Make1DFetch(entry->second, rex::xenos::TextureFormat::k_32_FLOAT, size,
                                record[1], record[2], record[0] != 0, is_linear);
    item.result.fill(record[6]);
    fetches.push_back(item);
  }
  batch.Add(name, fetches, 0);
}

/**
 * Adds the fetches of T-DXT1D. A linear fetch at the center of a texel has the result of the point
 * fetch.
 */
void AddBlockFetches(FetchBatch& batch, bool is_linear) {
  const ConsoleRecords records = ReadConsoleRecords("T-DXT1D.txt");
  REQUIRE(records.columns == "format,width,texel_x,x,y,z,w");
  std::map<std::array<u32, 2>, u32> textures;
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const auto format = static_cast<rex::xenos::TextureFormat>(record[0]);
    const bool is_wide = format == rex::xenos::TextureFormat::k_DXT4_5;
    const u32 width = record[1];
    const u32 next_texture = static_cast<u32>(batch.textures.size());
    const auto [entry, is_new] = textures.try_emplace({record[0], width}, next_texture);
    if (is_new) {
      std::vector<u32> words;
      for (u32 block = 0; block < width / 4; ++block) {
        if (is_wide) {
          words.insert(words.end(), {1000 + block, 0});
        }
        words.insert(words.end(), {1000 + block, 0});
      }
      batch.textures.push_back(
          MakeTexture(next_texture, width / 4, 1, is_wide ? 4 : 2, {&words, 1}));
    }
    const u32 x = std::bit_cast<u32>(static_cast<f32>(record[2]) + 0.5f);
    LODFetch item = Make1DFetch(entry->second, format, width, 2, x, true, is_linear);
    std::copy_n(record.begin() + 3, 4, item.result.begin());
    fetches.push_back(item);
  }
  batch.Add(is_linear ? "T-DXT1D linear" : "T-DXT1D", fetches, 0);
}

/** Runs a batch in one run and checks every fixture of it. */
void CheckBatch(FetchBatch& batch) {
  const ShaderBindingLayout layout = MakeLayout();
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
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

}  // namespace

REX_TEST_CASE(
    "T-LOD a 2D fetch of the reference header equals the console at the mip levels, for "
    "anisotropic taps and for the formats, the sign modes and the borders of T-BLEND",
    "[gpu]") {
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

  CheckBatch(batch);
}

REX_TEST_CASE(
    "T-UNNORM, T-DXT1D and T-GETWEIGHTS a 1D fetch of the reference header equals the console",
    "[gpu]") {
  FetchBatch batch;
  AddUnnormalizedFetches(batch, "T-UNNORM.point.txt", false);
  AddUnnormalizedFetches(batch, "T-UNNORM.linear.txt", true);
  AddBlockFetches(batch, false);
  AddBlockFetches(batch, true);

  const ConsoleRecords records = ReadConsoleRecords("T-GETWEIGHTS.txt");
  std::vector<LODFetch> weights;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    // The 1D texture has no height.
    if (record[1] != 0) {
      continue;
    }
    LODFetch item = Make1DFetch(0, rex::xenos::TextureFormat::k_8_8_8_8, record[0], 0, record[6],
                                false, record[3] != 0);
    item.is_weights = true;
    item.result = {record[9], record[10], record[11], 0};
    weights.push_back(item);
  }
  batch.Add("T-GETWEIGHTS", weights, 0);
  CheckBatch(batch);
}

REX_TEST_CASE(
    "The gradients of a coordinate that counts texels give the level of the normalized gradients",
    "[gpu]") {
  // Weight w of getWeights is the weight of the second mip level.
  constexpr u32 kSize = 32;
  std::vector<Bits4> constants;
  for (const f32 gradient : {0.03125f, 0.04f, 0.05f, 0.07f, 0.1f, 0.15f, 0.22f, 0.4f}) {
    for (const bool is_unnormalized : {false, true}) {
      LODFetch item;
      item.constant = {
          2 << 10 | 2 << 13, 1 << 12, (kSize - 1) | (kSize - 1) << 13, 0, 5 << 6, 1 << 9};
      item.is_weights = true;
      item.has_computed_lod = true;
      item.is_unnormalized = is_unnormalized;
      item.filters = {0, 0, 1, 0};
      const f32 scale = is_unnormalized ? static_cast<f32>(kSize) : 1.0f;
      item.horizontal[0] = std::bit_cast<u32>(gradient * scale);
      item.vertical[1] = std::bit_cast<u32>(gradient * scale * 0.5f);
      AddFetch(item, constants);
    }
  }
  const ShaderBindingLayout layout = MakeLayout();
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  HLSLRun run;
  const std::vector<u8> shader = compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
  run.vertex_shader = shader;
  AddDraws(run, constants, 5);
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == 16);
  size_t weighted = 0;
  for (size_t i = 0; i < vertices.size(); i += 2) {
    CAPTURE(i);
    CHECK(GetBits(vertices[i][1]) == GetBits(vertices[i + 1][1]));
    weighted += vertices[i][1][3] != 0.0f;
  }
  CHECK(weighted > 4);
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

REX_TEST_CASE(
    "A pixel shader reads the coordinate bits of its quad from fine derivatives with no difference",
    "[gpu]") {
  constexpr u32 kSize = 32;
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators.clear();
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader =
      compiler.Compile(kTriangleShader, ShaderContainerType::kVertex);
  const std::vector<u8> pixel_shader = compiler.Compile(kQuadShader, ShaderContainerType::kPixel);
  // Even and odd first positions along each axis.
  for (u32 start = 0; start < 8; ++start) {
    const std::array<u32, 2> first = {start & 1, (start >> 1) & 1};
    const u32 is_cube = start >> 2;
    HLSLRun run;
    run.vertex_shader = vertex_shader;
    run.pixel_shader = pixel_shader;
    run.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = 3;
    draw.pixel_constants = {FromBits({first[0], first[1], is_cube, 0})};
    const std::vector<Float4> pixels = device.RunPixels(run, kSize, kSize);
    size_t corner_differences = 0;
    size_t gradient_differences = 0;
    size_t matched = 0;
    for (u32 y = 0; y < kSize; ++y) {
      for (u32 x = 0; x < kSize; ++x) {
        const Float4& pixel = pixels[size_t{y} * kSize + x];
        corner_differences += static_cast<size_t>(pixel[0] != 0.0f);
        gradient_differences += static_cast<size_t>(pixel[1] != 0.0f);
        const u32 bits = GetQuadBits(x + first[0], y + first[1]);
        matched += static_cast<size_t>(pixel[2] == static_cast<rex::f32>(bits & 0xFFFF) &&
                                       pixel[3] == static_cast<rex::f32>(bits >> 16));
      }
    }
    CAPTURE(first[0], first[1], is_cube);
    CHECK(corner_differences == 0);
    CHECK(gradient_differences == 0);
    CHECK(matched == pixels.size());
  }
}
