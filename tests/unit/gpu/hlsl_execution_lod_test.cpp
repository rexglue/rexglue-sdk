#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/blend_records.h"
#include "gpu/border_size_records.h"
#include "gpu/console_records.h"
#include "gpu/filter_records.h"
#include "gpu/hlsl_execution.h"
#include "gpu/lod_records.h"
#include "gpu/texture_class_call.h"
#include "shadergen/hlsl_texture_class.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::f32;
using rex::i32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::CountDrawRecords;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDevice;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::HLSLTexture;
using rex::test::LODFetch;
using rex::test::LODTexture;
using rex::test::ReadConsoleRecords;
using rex::xenos::DataDimension;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
using rex::xenos::ucode::ALUScalarOpcode;
using rex::xenos::ucode::ALUVectorOpcode;
using shader_test::ALU;
using shader_test::Exec;
using shader_test::Program;
using shader_test::Sequence;
using shader_test::TexFetchFields;

/** The constants of the vertex stage. */
constexpr u32 kConstantCount = 256;
/** The constants of one vertex of kFetchShader. */
constexpr u32 kConstantsPerFetch = 6;

/**
 * One vertex for each fetch. Its six constants hold the fetch constant and the coordinates, the
 * texture, the marks, the register LOD and the LOD bias, the filters, the gradients, and the third
 * coordinate with its gradients and its filters.
 */
constexpr const char* kFetchShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0)
{
    uint4 first = readVertexConstant(id * 6u);
    uint4 second = readVertexConstant(id * 6u + 1u);
    uint4 third = readVertexConstant(id * 6u + 2u);
    uint4 filters = readVertexConstant(id * 6u + 3u);
    uint4 gradients = readVertexConstant(id * 6u + 4u);
    uint4 last = readVertexConstant(id * 6u + 5u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    uint marks = third.y;
    uint3 offset3 = uint3((int3(marks << 11u, marks << 6u, marks << 1u)) >> 27);
    uint2 offset = offset3.xy;
    uint bias = third.w;
    bool isUnnormalized = (marks & 1u) != 0u;
    bool hasComputedLOD = (marks & 2u) != 0u;
    bool hasRegisterLOD = (marks & 4u) != 0u;
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    if ((marks & 16u) != 0u)
    {
        float3 texCoord = float3(asfloat(second.zw), asfloat(last.x));
        uint2 volumeFilters = uint2(last.w & 3u, last.w >> 2u);
        rexGradients all = rexMakeGradients(uint3(gradients.xy, last.y),
                                            uint3(gradients.zw, last.z));
        bool isCube = rexGetTextureDimension(fetch) == 3u;
        if ((marks & 8u) == 0u && isCube)
        {
            o0 = tfetchCubeExact(third.x, 0u, fetch, texCoord, isUnnormalized, offset3, filters,
                            hasComputedLOD, all, hasRegisterLOD, third.z, bias);
        }
        else if ((marks & 8u) == 0u)
        {
            o0 = tfetch3DExact(third.x, 0u, fetch, texCoord, isUnnormalized, offset3, filters,
                          volumeFilters, hasComputedLOD, all, hasRegisterLOD, third.z, bias);
        }
        else if (isCube)
        {
            o0 = getWeightsCube(fetch, texCoord, isUnnormalized, offset3, filters, hasComputedLOD,
                                all, hasRegisterLOD, third.z, bias);
        }
        else
        {
            o0 = getWeights3D(fetch, texCoord, isUnnormalized, offset3, filters, volumeFilters,
                              hasComputedLOD, all, hasRegisterLOD, third.z, bias);
        }
    }
    else if ((marks & 8u) != 0u)
    {
        o0 = rexGetWeights2D(fetch, asfloat(second.zw), isUnnormalized, isUnnormalized, offset,
                             filters, hasComputedLOD, gradients.xy, gradients.zw, hasRegisterLOD, third.z,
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
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0)
{
    uint4 first = readVertexConstant(id * 3u);
    uint4 second = readVertexConstant(id * 3u + 1u);
    uint4 third = readVertexConstant(id * 3u + 2u);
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
#include "stage_constants.hlsli"
REX_TABLE uint patterns[8] = { 0x7F800001u, 0xFFC12345u, 0x7F800000u, 0xFF800000u, 0x00000001u,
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
    uint4 start = readPixelConstant(0u);
    uint2 pixel = uint2(iPos.xy);
    uint2 position = pixel + start.xy;
    uint2 first = (pixel & 0xFFFFFFFEu) + start.xy;
    uint3 own = getCoordinate(position);
    uint3 expectedTopLeft = getCoordinate(first);
    uint3 expectedTopRight = getCoordinate(first + uint2(1u, 0u));
    uint3 expectedBottomLeft = getCoordinate(first + uint2(0u, 1u));
    float2 center = iPos.xy + float2(start.xy);

    uint3 topLeft;
    uint3 topRight;
    uint3 bottomLeft;
    rexReadQuad(own, center, topLeft, topRight, bottomLeft);
    uint cornerCount = countDifferences(topLeft, expectedTopLeft) +
                       countDifferences(topRight, expectedTopRight) +
                       countDifferences(bottomLeft, expectedBottomLeft);

    bool isCube = start.z != 0u;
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
  ShaderBindingLayout layout = shader_test::MakeTestLayout();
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

/** The bits of the first interpolator of every vertex. */
std::vector<Bits4> GetFirstInterpolators(std::span<const std::vector<Float4>> vertices) {
  std::vector<Bits4> results;
  results.reserve(vertices.size());
  for (const std::vector<Float4>& vertex : vertices) {
    results.push_back(GetBits(vertex[1]));
  }
  return results;
}

/** Checks the result of every record. */
void CheckResults(std::string_view name, std::span<const Bits4> results,
                  std::span<const Bits4> expected) {
  REQUIRE(results.size() == expected.size());
  size_t matched = 0;
  size_t reported = 0;
  std::string report;
  for (size_t i = 0; i < expected.size(); ++i) {
    const Bits4& actual = results[i];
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
  texture.format = element_words == 4   ? rex::test::kHLSLR32G32B32A32Uint
                   : element_words == 2 ? rex::test::kHLSLR32G32Uint
                                        : rex::test::kHLSLR32Uint;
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
      static_cast<u32>(item.is_3d) << 4 | (item.offset[0] & 31) << 16 |
      (item.offset[1] & 31) << 21 | (item.offset[2] & 31) << 26;
  const std::array<u32, 6>& words = item.constant;
  constants.push_back({words[0], words[1], words[2], words[3]});
  constants.push_back({words[4], words[5], item.coordinate[0], item.coordinate[1]});
  constants.push_back({item.texture, marks, item.register_lod, item.lod_bias});
  constants.push_back(item.filters);
  constants.push_back({item.horizontal[0], item.horizontal[1], item.vertical[0], item.vertical[1]});
  constants.push_back({item.coordinate[2], item.horizontal[2], item.vertical[2],
                       item.volume_filters[0] | item.volume_filters[1] << 2});
}

/** The fetches of the fixtures, which one run of kFetchShader takes. */
struct FetchBatch {
  /** The end of the fetches of a fixture in `fetches`. */
  struct Fixture {
    std::string_view name;
    size_t end = 0;
  };

  std::vector<HLSLTexture> textures;
  std::vector<Fixture> fixtures;
  std::vector<LODFetch> fetches;

  /** Adds the fetches of a fixture, whose textures start at a descriptor. */
  void Add(std::string_view name, std::span<const LODFetch> items, u32 first_descriptor) {
    for (LODFetch item : items) {
      item.texture += first_descriptor;
      fetches.push_back(item);
    }
    fixtures.push_back({name, fetches.size()});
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

/** Adds the textures and the fetches of T-LOD and of T-LODCHAIN. */
void AddLODFetches(FetchBatch& batch) {
  for (const LODTexture& texture : rex::test::ReadLODTextures("T-LOD")) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words, texture.levels));
  }
  for (const char* name : {"T-LOD.level.txt", "T-LOD.sample.txt", "T-LOD.blend.txt",
                           "T-LOD.taps.txt", "T-LOD.tapcut.txt", "T-LOD.weights.txt"}) {
    batch.Add(name, rex::test::ReadLODFetches(name), 0);
  }
  const u32 first_descriptor = static_cast<u32>(batch.textures.size());
  for (const LODTexture& texture : rex::test::ReadLODTextures("T-LODCHAIN")) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words, texture.levels));
  }
  batch.Add("T-LODCHAIN", rex::test::ReadLODFetches("T-LODCHAIN.txt"), first_descriptor);
}

/** Checks the result of every fetch of a batch, by fixture. */
void CheckFixtures(const FetchBatch& batch, std::span<const Bits4> results) {
  REQUIRE(results.size() == batch.fetches.size());
  std::vector<Bits4> expected;
  expected.reserve(batch.fetches.size());
  for (const LODFetch& item : batch.fetches) {
    expected.push_back(item.result);
  }
  size_t first = 0;
  for (const FetchBatch::Fixture& fixture : batch.fixtures) {
    const size_t count = fixture.end - first;
    CheckResults(fixture.name, results.subspan(first, count),
                 std::span<const Bits4>(expected).subspan(first, count));
    first = fixture.end;
  }
}

/** Runs a batch in one run and returns the result of each fetch. */
std::vector<Bits4> RunBatch(FetchBatch& batch) {
  const ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  run.textures = std::move(batch.textures);
  const std::vector<LODFetch>& fetches = batch.fetches;
  size_t count = 0;
  for (size_t first = 0; first < fetches.size(); first += count) {
    count = CountDrawRecords(first, fetches.size(), kConstantCount / kConstantsPerFetch,
                             [&fetches](size_t i) { return fetches[i].texture; });
    std::vector<Bits4> constants;
    for (size_t i = first; i < first + count; ++i) {
      AddFetch(fetches[i], constants);
    }
    AddDraws(run, constants, kConstantsPerFetch);
  }
  return GetFirstInterpolators(device.RunVertices(run));
}

/** Runs a batch in one run and checks every fixture of it. */
void CheckBatch(FetchBatch& batch) {
  CheckFixtures(batch, RunBatch(batch));
}

/** Adds the 2D fetches of a T-FILTER fixture, whose textures start at a descriptor. */
void AddFilterFetches(FetchBatch& batch, std::string_view name, rex::xenos::TextureFormat format,
                      rex::xenos::TextureFormat wide_format,
                      std::span<const rex::test::FilterTexture> textures, u32 first_descriptor) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  const size_t result_count = records.column_count - 4;
  REQUIRE((result_count == 1 || result_count == 4));
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[1] < textures.size());
    const rex::test::FilterTexture& texture = textures[record[1]];
    LODFetch item =
        Make1DFetch(record[1], texture.texel_words == 2 ? wide_format : format, texture.width, 2,
                    record[2], rex::test::IsFilterFetchUnnormalized(record[0]), true);
    item.constant[0] = 2 << 10 | 2 << 13;
    item.constant[2] = (texture.width - 1) | (texture.height - 1) << 13;
    item.constant[5] = 1 << 9;
    item.coordinate[1] = record[3];
    for (size_t component = 0; component < 4; ++component) {
      item.result[component] = record[4 + component % result_count];
    }
    fetches.push_back(item);
  }
  batch.Add(name, fetches, first_descriptor);
}

/** The fetch constant of a texture with layers or of a cube map. */
std::array<u32, 6> MakeLayerConstant(rex::xenos::TextureFormat format, DataDimension dimension,
                                     std::array<u32, 3> sizes, std::array<u32, 3> clamp_modes) {
  constexpr u32 kIdentitySwizzle = 0xD10;
  const bool is_volume = dimension == DataDimension::k3D;
  const u32 stacked = dimension == DataDimension::k2DOrStacked ? 1 : 0;
  return {clamp_modes[0] << 10 | clamp_modes[1] << 13 | clamp_modes[2] << 16,
          static_cast<u32>(format) | stacked << 10 | 1 << 12,
          is_volume ? (sizes[0] - 1) | (sizes[1] - 1) << 11 | (sizes[2] - 1) << 22
                    : (sizes[0] - 1) | (sizes[1] - 1) << 13 | (sizes[2] - 1) << 26,
          kIdentitySwizzle,
          0,
          static_cast<u32>(dimension) << 9};
}

/**
 * A view of the stored words of a texture with layers or of a cube map.
 *
 * @param levels The words of each mip level, layer by layer.
 */
HLSLTexture MakeLayerTexture(u32 descriptor, DataDimension dimension, std::array<u32, 3> sizes,
                             u32 element_words, std::span<const std::vector<u32>> levels) {
  HLSLTexture texture = MakeTexture(descriptor, sizes[0], sizes[1], element_words, levels);
  texture.depth_or_array_size = sizes[2];
  if (dimension == DataDimension::k3D) {
    texture.view_dimension = rex::test::HLSLViewDimension::k3D;
    return texture;
  }
  texture.view_dimension = rex::test::HLSLViewDimension::k2DArray;
  const std::vector<std::vector<u8>> level_bytes = std::move(texture.subresources);
  texture.subresources.clear();
  for (u32 layer = 0; layer < sizes[2]; ++layer) {
    for (const std::vector<u8>& bytes : level_bytes) {
      const size_t size = bytes.size() / sizes[2];
      const auto first = bytes.begin() + static_cast<std::ptrdiff_t>(layer * size);
      texture.subresources.emplace_back(first, first + static_cast<std::ptrdiff_t>(size));
    }
  }
  return texture;
}

/** The descriptor of the next texture of a batch. */
u32 GetNextDescriptor(const FetchBatch& batch) {
  return batch.textures.empty() ? 0 : batch.textures.back().descriptor_index + 1;
}

/** Adds the views of T-LAYERS.textures and returns the descriptor of the first one. */
u32 AddLayerTextures(FetchBatch& batch) {
  constexpr u32 kTexelsPerLayer = 64;
  const ConsoleRecords textures = ReadConsoleRecords("T-LAYERS.textures.txt");
  REQUIRE(textures.columns == "texture,stacked,depth");
  const ConsoleRecords texels = ReadConsoleRecords("T-LAYERS.texels.txt");
  const u32 first_descriptor = GetNextDescriptor(batch);
  size_t first = 0;
  for (size_t i = 0; i < textures.count; ++i) {
    const std::span<const u32> record = textures.GetRecord(i);
    const size_t count = size_t{record[2]} * kTexelsPerLayer;
    REQUIRE(first + count <= texels.words.size());
    const auto start = texels.words.begin() + static_cast<std::ptrdiff_t>(first);
    const std::vector<u32> words(start, start + static_cast<std::ptrdiff_t>(count));
    first += count;
    batch.textures.push_back(
        MakeLayerTexture(first_descriptor + record[0],
                         record[1] != 0 ? DataDimension::k2DOrStacked : DataDimension::k3D,
                         {8, 8, record[2]}, 1, {&words, 1}));
  }
  return first_descriptor;
}

/** Adds the fetches of a T-LAYERS fixture. */
void AddLayerFetches(FetchBatch& batch, std::string_view name, u32 first_descriptor) {
  const ConsoleRecords textures = ReadConsoleRecords("T-LAYERS.textures.txt");
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns ==
          "texture,unnormalized,zmode,xymode,xyfilter,zfilter,color,x,y,z,rx,ry,rz,rw");
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const std::span<const u32> texture = textures.GetRecord(record[0]);
    LODFetch& item = fetches.emplace_back();
    item.texture = record[0];
    item.constant =
        MakeLayerConstant(rex::xenos::TextureFormat::k_8_8_8_8,
                          texture[1] != 0 ? DataDimension::k2DOrStacked : DataDimension::k3D,
                          {8, 8, texture[2]}, {record[3], record[3], record[2]});
    item.constant[5] |= record[6];
    item.is_3d = true;
    item.is_unnormalized = record[1] != 0;
    item.filters = {record[4], record[4], 2, 0};
    item.volume_filters = {record[5], record[5]};
    std::copy_n(record.begin() + 7, 3, item.coordinate.begin());
    std::copy_n(record.begin() + 10, 4, item.result.begin());
  }
  batch.Add(name, fetches, first_descriptor);
}

/** Adds the fetches of T-UNNORM along the depth of a 3D texture or the layers of a stacked one. */
void AddUnnormalizedLayerFetches(FetchBatch& batch, std::string_view name, DataDimension dimension,
                                 bool is_linear) {
  // The step of the texels along z in the 3D textures of the capture.
  constexpr u32 kLayerStep = 1024;
  constexpr u32 kHalf = std::bit_cast<u32>(0.5f);
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns == "unnorm,mode,x,size,first,step,value");
  std::map<u32, u32> textures;
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[5] != kLayerStep) {
      continue;
    }
    const u32 size = record[3];
    const auto [entry, is_new] = textures.try_emplace(size, GetNextDescriptor(batch));
    if (is_new) {
      std::vector<u32> words(size);
      for (u32 layer = 0; layer < size; ++layer) {
        words[layer] = std::bit_cast<u32>(static_cast<f32>(record[4] + layer * kLayerStep));
      }
      batch.textures.push_back(
          MakeLayerTexture(entry->second, dimension, {1, 1, size}, 1, {&words, 1}));
    }
    LODFetch& item = fetches.emplace_back();
    item.texture = entry->second;
    item.constant = MakeLayerConstant(rex::xenos::TextureFormat::k_32_FLOAT, dimension,
                                      {1, 1, size}, {2, 2, record[1]});
    item.is_3d = true;
    item.is_unnormalized = record[0] != 0;
    item.filters = {0, 0, 2, 0};
    item.volume_filters.fill(is_linear ? 1 : 0);
    item.coordinate = {kHalf, kHalf, record[2]};
    item.result.fill(record[6]);
  }
  batch.Add(name, fetches, 0);
}

/**
 * Adds the textures and the fetches of T-BORDERSIZE. The view of a texture holds the border, and
 * its level 0 is large enough for the border of the smallest level.
 */
void AddBorderSizeFetches(FetchBatch& batch) {
  std::map<std::array<u32, 5>, u32> textures;
  std::vector<LODFetch> fetches;
  for (const rex::test::BorderSizeFetch& record : rex::test::ReadBorderSizeFetches()) {
    const bool is_1d = record.dimension == 1;
    const bool is_volume = record.dimension == 3;
    const DataDimension dimension = is_1d       ? DataDimension::k1D
                                    : is_volume ? DataDimension::k3D
                                                : DataDimension::k2DOrStacked;
    const u32 layout = record.dimension | static_cast<u32>(record.is_stacked) << 2 |
                       static_cast<u32>(record.has_layer_rows) << 3;
    const auto [entry, is_new] = textures.try_emplace(
        {record.sizes[0], record.sizes[1], record.sizes[2], layout, record.level_count},
        GetNextDescriptor(batch));
    if (is_new) {
      const size_t axis_count = is_1d ? 1 : 2;
      std::array<u32, 3> sizes = {1, 1, is_volume ? record.sizes[2] + 2 : record.sizes[2]};
      for (u32 level = 0; level < record.level_count; ++level) {
        for (size_t axis = 0; axis < axis_count; ++axis) {
          const u32 level_size = std::max(record.sizes[axis] >> level, u32{1}) + 2;
          sizes[axis] = std::max(sizes[axis], level_size << level);
        }
      }
      std::vector<std::vector<u32>> levels;
      for (u32 level = 0; level < record.level_count; ++level) {
        std::vector<u32>& words = levels.emplace_back();
        for (u32 z = 0; z < sizes[2]; ++z) {
          for (u32 y = 0; y < std::max(sizes[1] >> level, u32{1}); ++y) {
            for (u32 x = 0; x < std::max(sizes[0] >> level, u32{1}); ++x) {
              words.push_back(record.GetTexel(x, y, z, level));
            }
          }
        }
      }
      batch.textures.push_back(is_volume || record.is_stacked
                                   ? MakeLayerTexture(entry->second, dimension, sizes, 1, levels)
                                   : MakeTexture(entry->second, sizes[0], sizes[1], 1, levels));
    }
    LODFetch& item = fetches.emplace_back();
    item.texture = entry->second;
    item.constant = MakeLayerConstant(rex::xenos::TextureFormat::k_8_8_8_8, dimension, record.sizes,
                                      record.clamp_modes);
    if (!record.is_stacked && !is_volume) {
      item.constant[1] &= ~(u32{1} << 10);
    }
    item.constant[3] |= record.border_size << 31;
    item.constant[4] = (record.level_count - 1) << 6;
    item.constant[5] |= rex::test::kBorderSizeColor;
    item.is_3d = record.is_stacked || is_volume;
    item.has_register_lod = record.level_count > 1;
    item.register_lod = std::bit_cast<u32>(static_cast<f32>(record.level));
    item.filters = {record.is_linear, record.is_linear, record.level_count > 1 ? u32{0} : u32{2},
                    0};
    item.volume_filters.fill(record.is_layer_linear);
    item.coordinate = record.coordinate;
    item.result = record.result;
  }
  batch.Add("T-BORDERSIZE", fetches, 0);
}

/** Adds the cube map of T-CUBEEDGE with a face size and an offset, and returns its descriptor. */
u32 AddCubeTexture(FetchBatch& batch, u32 size, u32 offset) {
  constexpr u32 kFaceCount = 6;
  std::vector<u32> words;
  for (u32 face = 0; face < kFaceCount; ++face) {
    for (u32 row = 0; row < size; ++row) {
      for (u32 column = 0; column < size; ++column) {
        words.push_back(rex::test::GetCubeEdgeTexel(face, column, row, size, offset));
      }
    }
  }
  const u32 descriptor = GetNextDescriptor(batch);
  batch.textures.push_back(
      MakeLayerTexture(descriptor, DataDimension::kCube, {size, size, kFaceCount}, 1, {&words, 1}));
  return descriptor;
}

/** A fetch of a cube map of 8_8_8_8. */
LODFetch MakeCubeFetch(u32 texture, u32 size, std::array<u32, 2> clamp_modes, bool is_linear,
                       std::array<u32, 3> coordinate) {
  LODFetch item;
  item.texture = texture;
  item.constant = MakeLayerConstant(rex::xenos::TextureFormat::k_8_8_8_8, DataDimension::kCube,
                                    {size, size, 6}, {clamp_modes[0], clamp_modes[1], 0});
  item.is_3d = true;
  const u32 filter = is_linear ? 1 : 0;
  item.filters = {filter, filter, 2, 0};
  item.coordinate = coordinate;
  return item;
}

/** Adds the fetches of T-CUBEEDGE and of T-CUBEFACE. */
void AddCubeFetches(FetchBatch& batch) {
  const ConsoleRecords edges = ReadConsoleRecords("T-CUBEEDGE.txt");
  REQUIRE(edges.columns == "linear,face,s,t,size,offset,mode_x,mode_y,x,y,z,w");
  std::map<std::array<u32, 2>, u32> textures;
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < edges.count; ++i) {
    const std::span<const u32> record = edges.GetRecord(i);
    const auto [entry, is_new] = textures.try_emplace({record[4], record[5]});
    if (is_new) {
      entry->second = AddCubeTexture(batch, record[4], record[5]);
    }
    const u32 face = std::bit_cast<u32>(static_cast<f32>(record[1]));
    LODFetch& item =
        fetches.emplace_back(MakeCubeFetch(entry->second, record[4], {record[6], record[7]},
                                           record[0] != 0, {record[2], record[3], face}));
    std::copy_n(record.begin() + 8, 4, item.result.begin());
  }
  batch.Add("T-CUBEEDGE", fetches, 0);

  // The fixture holds component x alone. The swizzle gives it in every component.
  constexpr u32 kSwizzleX = 0;
  const ConsoleRecords faces = ReadConsoleRecords("T-CUBEFACE.txt");
  REQUIRE(faces.columns == "linear,s,t,z,x");
  const u32 texture = AddCubeTexture(batch, 8, 0);
  fetches.clear();
  for (size_t i = 0; i < faces.count; ++i) {
    const std::span<const u32> record = faces.GetRecord(i);
    LODFetch& item = fetches.emplace_back(
        MakeCubeFetch(texture, 8, {2, 2}, record[0] != 0, {record[1], record[2], record[3]}));
    item.constant[3] = kSwizzleX;
    item.result.fill(record[4]);
  }
  batch.Add("T-CUBEFACE", fetches, 0);
}

/**
 * Adds the fetches of T-CUBEOFFSET, offsets past the edges of the faces of a cube map, whose x
 * offset is in a range of half texels.
 */
void AddCubeOffsetFetches(FetchBatch& batch, i32 first_offset_x = -16, i32 last_offset_x = 15) {
  constexpr u32 kSize = 4;
  constexpr u32 kFaceCount = 6;
  const ConsoleRecords texels = ReadConsoleRecords("T-CUBEOFFSET.texels.txt");
  REQUIRE(texels.columns == "word");
  REQUIRE(texels.words.size() == size_t{kSize * kSize + kSize * kSize / 4} * kFaceCount);
  const auto level_1 = texels.words.begin() + std::ptrdiff_t{kSize} * kSize * kFaceCount;
  const std::array<std::vector<u32>, 2> levels = {std::vector<u32>(texels.words.begin(), level_1),
                                                  std::vector<u32>(level_1, texels.words.end())};
  const u32 texture = GetNextDescriptor(batch);
  batch.textures.push_back(
      MakeLayerTexture(texture, DataDimension::kCube, {kSize, kSize, kFaceCount}, 1, levels));

  const ConsoleRecords records = ReadConsoleRecords("T-CUBEOFFSET.txt");
  REQUIRE(records.columns == "linear,mode_x,mode_y,offset_x,offset_y,lod,s,t,face,x,y,z,w");
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const i32 offset_x = static_cast<i32>(record[3]);
    if (offset_x < first_offset_x || offset_x > last_offset_x) {
      continue;
    }
    const u32 filter = record[0];
    LODFetch& item = fetches.emplace_back(MakeCubeFetch(
        texture, kSize, {record[1], record[2]}, filter != 0, {record[6], record[7], record[8]}));
    // Mip levels 0 and 1, the second one at a mip address.
    item.constant[4] = 1 << 6;
    item.constant[5] |= 1 << 12;
    item.filters = {filter, filter, filter, 0};
    item.offset = {record[3], record[4]};
    item.has_register_lod = true;
    item.register_lod = record[5];
    std::copy_n(record.begin() + 9, 4, item.result.begin());
  }
  REQUIRE_FALSE(fetches.empty());
  batch.Add("T-CUBEOFFSET", fetches, 0);
}

/** Adds the point fetches of T-CUBEOFFSETZ, whose instructions hold a z offset. */
void AddCubeZOffsetFetches(FetchBatch& batch) {
  constexpr u32 kSize = rex::test::kCubeZOffsetSize;
  const u32 texture = AddCubeTexture(batch, kSize, rex::test::kCubeZOffsetValue);
  std::vector<LODFetch> fetches;
  for (const rex::test::CubeZOffsetRecord& record : rex::test::ReadCubeZOffsetRecords()) {
    LODFetch& item =
        fetches.emplace_back(MakeCubeFetch(texture, kSize, {2, 2}, false, record.coordinate));
    item.offset[2] = record.offset_z;
    item.result = record.result;
  }
  batch.Add("T-CUBEOFFSETZ", fetches, 0);
}

/**
 * Adds the fetches and the getCompTexLOD of T-CUBEREGGRAD. getCompTexLOD gives the level in
 * component x.
 */
void AddCubeGradientFetches(FetchBatch& batch) {
  constexpr u32 kSize = rex::test::kCubeGradientSize;
  const std::vector<std::vector<u32>> levels = rex::test::ReadCubeGradientLevels();
  const u32 texture = GetNextDescriptor(batch);
  batch.textures.push_back(MakeLayerTexture(texture, DataDimension::kCube,
                                            {kSize, kSize, rex::test::kCubeFaceCount}, 1, levels));
  std::vector<LODFetch> fetches;
  for (const rex::test::CubeGradientRecord& record : rex::test::ReadCubeGradientRecords()) {
    LODFetch& item =
        fetches.emplace_back(MakeCubeFetch(texture, kSize, {record.clamp_mode, record.clamp_mode},
                                           record.is_linear, record.coordinate));
    item.constant[4] = (rex::test::kCubeGradientLevelCount - 1) << 6;
    item.constant[5] |= 1 << 12;
    item.filters[2] = record.is_mip_linear ? 1 : 0;
    item.has_computed_lod = true;
    item.horizontal = record.horizontal;
    item.vertical = record.vertical;
    item.is_computed_level = record.is_computed_level;
    item.result = record.result;
    if (record.is_computed_level) {
      item.result = {record.result[0], 0, 0, 0};
    }
  }
  batch.Add("T-CUBEREGGRAD", fetches, 0);
}

/** Adds the getWeights of cube maps of T-WEIGHTCUBE. */
void AddCubeWeights(FetchBatch& batch) {
  const ConsoleRecords records = ReadConsoleRecords("T-WEIGHTCUBE.txt");
  REQUIRE(records.columns == "size,linear,mode,s,t,wx,wy,wz");
  std::vector<LODFetch> weights;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    LODFetch& item = weights.emplace_back(MakeCubeFetch(0, record[0], {record[2], record[2]},
                                                        record[1] != 0, {record[3], record[4], 0}));
    item.is_weights = true;
    item.result = {record[5], record[6], record[7], 0};
  }
  batch.Add("T-WEIGHTCUBE", weights, 0);
}

/** Adds the getWeights of T-WEIGHTOFFSET on the 2D texture and on the stacked texture. */
void AddOffsetWeights(FetchBatch& batch) {
  const ConsoleRecords records = ReadConsoleRecords("T-WEIGHTOFFSET.txt");
  REQUIRE(records.columns ==
          "width,height,depth,mode,layer_mode,offset_x,offset_y,offset_z,x,y,z,wx,wy,wz");
  std::vector<LODFetch> weights;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const bool has_layers = record[2] != 0;
    LODFetch& item = weights.emplace_back();
    item.constant = MakeLayerConstant(
        rex::xenos::TextureFormat::k_8_8_8_8, DataDimension::k2DOrStacked,
        {record[0], record[1], has_layers ? record[2] : 1}, {record[3], record[3], record[4]});
    item.is_3d = has_layers;
    item.is_weights = true;
    item.filters = {1, 1, 2, 0};
    item.volume_filters = {1, 1};
    std::copy_n(record.begin() + 5, 3, item.offset.begin());
    std::copy_n(record.begin() + 8, 3, item.coordinate.begin());
    item.result = {record[11], record[12], record[13], 0};
  }
  batch.Add("T-WEIGHTOFFSET", weights, 0);
}

/** Adds the getWeights of T-GETWEIGHTS on the stacked texture. */
void AddLayerWeights(FetchBatch& batch) {
  const ConsoleRecords records = ReadConsoleRecords("T-GETWEIGHTS.txt");
  std::vector<LODFetch> weights;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[2] == 0) {
      continue;
    }
    LODFetch& item = weights.emplace_back();
    item.constant =
        MakeLayerConstant(rex::xenos::TextureFormat::k_8_8_8_8, DataDimension::k2DOrStacked,
                          {record[0], record[1], record[2]}, {0, 0, record[5]});
    item.is_3d = true;
    item.is_weights = true;
    item.filters = {record[3], record[3], 2, 0};
    item.volume_filters = {record[4], record[4]};
    std::copy_n(record.begin() + 6, 3, item.coordinate.begin());
    item.result = {record[9], record[10], record[11], 0};
  }
  batch.Add("T-GETWEIGHTS stack", weights, 0);
}

/** Adds the getWeights of T-GETWEIGHTS on the 1D or on the 2D texture. */
void AddWeightFetches(FetchBatch& batch, bool is_1d) {
  const ConsoleRecords records = ReadConsoleRecords("T-GETWEIGHTS.txt");
  std::vector<LODFetch> weights;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    // The 1D texture has no height, and the stack has layers.
    if ((record[1] == 0) != is_1d || record[2] != 0) {
      continue;
    }
    LODFetch item = Make1DFetch(0, rex::xenos::TextureFormat::k_8_8_8_8, record[0], 0, record[6],
                                false, record[3] != 0);
    if (!is_1d) {
      item.constant[0] = 0;
      item.constant[2] |= (record[1] - 1) << 13;
      item.constant[5] = 1 << 9;
      item.coordinate[1] = record[7];
    }
    item.is_weights = true;
    item.result = {record[9], record[10], record[11], 0};
    weights.push_back(item);
  }
  batch.Add(is_1d ? "T-GETWEIGHTS 1D" : "T-GETWEIGHTS 2D", weights, 0);
}

/** Adds the getCompTexLOD of the 2D textures of T-LOD.computed, T-LODSMALL or T-LOD-PIXEL. */
void AddComputedLevels(FetchBatch& batch, std::string_view name) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns == "width,height,depth,h_x,h_y,h_z,v_x,v_y,v_z,level");
  std::vector<LODFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[2] != 0) {
      continue;
    }
    LODFetch& item = fetches.emplace_back();
    item.constant = {0, 1 << 12, (record[0] - 1) | (record[1] - 1) << 13, 0, 0, 1 << 9};
    item.is_computed_level = true;
    item.has_computed_lod = true;
    item.horizontal = {record[3], record[4]};
    item.vertical = {record[6], record[7]};
    item.result = {record[9], 0, 0, 0};
  }
  batch.Add(name, fetches, 0);
}

/**
 * The texture instruction of a fetch, without its registers. A tfetch1D holds its filters in the
 * instruction and the other fetches hold them in the fetch constant.
 */
TexFetchFields GetInstruction(const LODFetch& item) {
  using rex::xenos::ucode::FetchOpcode;
  TexFetchFields fields;
  fields.opcode = static_cast<u32>(item.is_weights          ? FetchOpcode::kGetTextureWeights
                                   : item.is_computed_level ? FetchOpcode::kGetTextureComputedLOD
                                                            : FetchOpcode::kTextureFetch);
  const u32 dimension = (item.constant[5] >> 9) & 3;
  // The instruction of a stacked texture is the one of a 3D texture.
  fields.dimension = item.is_3d && dimension == 1 ? 2 : dimension;
  fields.unnormalized = item.is_unnormalized;
  fields.computed_lod = item.has_computed_lod;
  fields.register_lod = item.has_register_lod;
  fields.register_gradients = true;
  fields.offset_x = static_cast<rex::i32>(item.offset[0]);
  fields.offset_y = static_cast<rex::i32>(item.offset[1]);
  fields.offset_z = static_cast<rex::i32>(item.offset[2]);
  fields.lod_bias = static_cast<rex::i32>(item.lod_bias);
  if (fields.dimension == 0 && !item.is_weights) {
    fields.mag_filter = item.filters[0];
    fields.min_filter = item.filters[1];
    fields.mip_filter = item.filters[2];
    fields.aniso_filter = item.filters[3];
  }
  return fields;
}

/** The fetch constant of a fetch, with other filters than the ones the instruction holds. */
std::array<u32, 6> GetFetchConstant(const LODFetch& item, const TexFetchFields& instruction) {
  std::array<u32, 6> constant = item.constant;
  std::array<u32, 4> filters = item.filters;
  if (instruction.mag_filter != 3) {
    filters = {filters[0] ^ 1, filters[1] ^ 1, filters[2] ^ 1, filters[3] ^ 1};
  }
  constant[3] &= ~(u32{0x1FF} << 19);
  constant[3] |= filters[0] << 19 | filters[1] << 21 | filters[2] << 23 | filters[3] << 25;
  constant[4] &= ~u32{3};
  constant[4] |= item.volume_filters[0] | item.volume_filters[1] << 1;
  return constant;
}

/** The fetches of one shader. */
constexpr u32 kFetchesPerShader = 8;

/**
 * A pixel shader with eight texture fetches, each under the predicate. Constants 0 to 3 hold the
 * coordinate, the two gradients and the LOD, and the constants 4 and 5 hold 0 in the component of
 * the fetch that a pixel runs.
 */
Program MakeFetchProgram(std::span<const std::array<u32, 3>> instructions) {
  using rex::xenos::ucode::FetchOpcode;
  Program program;
  u32 first = 0;
  for (u32 i = 0; i < 4; ++i) {
    const u32 index = program.AddBody(rex::test::MakeMove(i, false, i, false));
    first = i ? first : index;
  }
  program.Add(Exec(first, 4, 0));
  TexFetchFields set;
  set.opcode = static_cast<u32>(FetchOpcode::kSetTextureLOD);
  set.source = 3;
  first = program.AddBody(set);
  set.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsHorz);
  set.source = 1;
  program.AddBody(set);
  set.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsVert);
  set.source = 2;
  program.AddBody(set);
  program.Add(Exec(first, 3, Sequence({true, true, true})));
  for (u32 i = 0; i < instructions.size(); ++i) {
    first = program.AddBody(rex::test::ToRegister(
        rex::test::MakeConstantScalar(ALUScalarOpcode::kSetpEq, 4 + i / 4, i % 4, i % 4), 5));
    program.AddBody(instructions[i]);
    program.Add(Exec(first, 2, Sequence({false, true})));
  }
  first = program.AddBody(rex::test::MakeMove(0, true, 4, true));
  program.Add(Exec(first, 1, 0, true));
  return program;
}

/**
 * Checks the fetches of a batch in translated pixel shaders. Each instruction of the batch is one
 * fetch of a shader.
 */
void CheckTranslatedBatch(FetchBatch& batch) {
  std::map<std::array<u32, 3>, std::vector<size_t>> by_instruction;
  for (size_t i = 0; i < batch.fetches.size(); ++i) {
    TexFetchFields fields = GetInstruction(batch.fetches[i]);
    fields.destination = 4;
    fields.predicated = true;
    fields.predicate_condition = true;
    by_instruction[shader_test::Encode(fields)].push_back(i);
  }
  HLSLStageRunner runner(true);
  runner.SetTextures(std::move(batch.textures));
  std::vector<Bits4> results(batch.fetches.size());
  auto next = by_instruction.begin();
  while (next != by_instruction.end()) {
    std::vector<std::array<u32, 3>> instructions;
    std::vector<size_t> indexes;
    std::vector<HLSLStageDraw> draws;
    for (; next != by_instruction.end() && instructions.size() < kFetchesPerShader; ++next) {
      const u32 position = static_cast<u32>(instructions.size());
      instructions.push_back(next->first);
      for (const size_t index : next->second) {
        const LODFetch& item = batch.fetches[index];
        std::array<Bits4, 2> selectors;
        constexpr u32 kOne = std::bit_cast<u32>(1.0f);
        selectors.fill({kOne, kOne, kOne, kOne});
        selectors[position / 4][position % 4] = 0;
        HLSLStageDraw& draw = draws.emplace_back();
        draw.constants = {FromBits({item.coordinate[0], item.coordinate[1], item.coordinate[2], 0}),
                          FromBits({item.horizontal[0], item.horizontal[1], item.horizontal[2], 0}),
                          FromBits({item.vertical[0], item.vertical[1], item.vertical[2], 0}),
                          FromBits({item.register_lod, 0, 0, 0}),
                          FromBits(selectors[0]),
                          FromBits(selectors[1])};
        draw.fetch_constant = GetFetchConstant(item, GetInstruction(item));
        draw.texture = item.texture;
        indexes.push_back(index);
      }
    }
    const std::vector<Bits4> pixels = runner.RunPixel(MakeFetchProgram(instructions), draws);
    REQUIRE(pixels.size() == indexes.size());
    for (size_t i = 0; i < pixels.size(); ++i) {
      results[indexes[i]] = pixels[i];
    }
  }
  CheckFixtures(batch, results);
}

/** The part of the T-LOD fetches one translated shader takes, by instruction. */
enum class LODGroup : u8 {
  /** Fetches with no LOD bias and no offset. */
  kPlain,
  /** getWeights and getCompTexLOD. */
  kWeightsAndLevels,
  /** Fetches with a LOD bias of 2 levels or more in either direction. */
  kLargeBias,
  kSmallPositiveBias,
  kSmallNegativeBias,
  /** Fetches with an offset below 0 in x or y. */
  kNegativeOffset,
  kPositiveOffset,
};

/** @return The one group of a fetch of the fixtures with mip levels. */
LODGroup GetLODGroup(const LODFetch& item) {
  constexpr i32 kLargeBias = 32;
  const i32 bias = static_cast<i32>(item.lod_bias);
  if (item.is_weights || item.is_computed_level) {
    return LODGroup::kWeightsAndLevels;
  }
  if (std::abs(bias) >= kLargeBias) {
    return LODGroup::kLargeBias;
  }
  if (bias != 0) {
    return bias > 0 ? LODGroup::kSmallPositiveBias : LODGroup::kSmallNegativeBias;
  }
  if (static_cast<i32>(item.offset[0]) < 0 || static_cast<i32>(item.offset[1]) < 0) {
    return LODGroup::kNegativeOffset;
  }
  return item.offset[0] != 0 || item.offset[1] != 0 ? LODGroup::kPositiveOffset : LODGroup::kPlain;
}

/**
 * Checks the 2D fetches, getWeights and getCompTexLOD of one group in a translated shader.
 *
 * @param fetch_count The fetches of the group in the fixtures.
 */
void CheckTranslatedLODGroup(LODGroup group, size_t fetch_count) {
  FetchBatch all;
  AddLODFetches(all);
  AddComputedLevels(all, "T-LOD.computed.txt");
  AddComputedLevels(all, "T-LODSMALL.txt");
  AddComputedLevels(all, "T-LOD-PIXEL.txt");
  FetchBatch batch;
  batch.textures = std::move(all.textures);
  size_t first = 0;
  for (const FetchBatch::Fixture& fixture : all.fixtures) {
    std::vector<LODFetch> fetches;
    std::copy_if(all.fetches.begin() + static_cast<std::ptrdiff_t>(first),
                 all.fetches.begin() + static_cast<std::ptrdiff_t>(fixture.end),
                 std::back_inserter(fetches),
                 [group](const LODFetch& item) { return GetLODGroup(item) == group; });
    if (!fetches.empty()) {
      batch.Add(fixture.name, fetches, 0);
    }
    first = fixture.end;
  }
  CHECK(batch.fetches.size() == fetch_count);
  CheckTranslatedBatch(batch);
}

/** The first part of the shader of CheckClassFunctions, after the class functions. */
constexpr const char* kClassShaderStart = R"(
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 6u);
    uint4 second = readVertexConstant(id * 6u + 1u);
    uint4 third = readVertexConstant(id * 6u + 2u);
    uint4 filters = readVertexConstant(id * 6u + 3u);
    uint4 gradients = readVertexConstant(id * 6u + 4u);
    uint marks = third.y;
    uint2 offset = uint2((int2(marks << 11u, marks << 6u)) >> 27);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    uint4 result = uint4(0u, 0u, 0u, 0u);
)";

/** The last part of the shader of CheckClassFunctions, after the switch over the functions. */
constexpr const char* kClassShaderEnd = R"(
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = asfloat(result);
    o1 = rexFetch2D(third.x, fetch, asfloat(second.zw), (marks & 1u) != 0u, offset, filters,
                    (marks & 2u) != 0u, gradients.xy, gradients.zw, (marks & 4u) != 0u, third.z,
                    third.w);
}
)";

/** The bit of the index of the class function in the marks of a fetch. */
constexpr u32 kClassIndexShift = 8;

/** The arguments of a class function in the shader of CheckClassFunctions. */
constexpr rex::test::TextureClassArguments kVertexClassArguments = {
    "third.x",
    {"first.x", "first.y", "first.z", "first.w", "second.x", "second.y"},
    {"second.z", "second.w"},
    {"offset.x", "offset.y"},
    {"0.0", "0.0"},
    {"gradients.x", "gradients.y", "gradients.z", "gradients.w"},
    "third.z",
    "result"};

/** The instruction of a fetch with the gradients of registers. */
rex::gpu::TextureFetchForm GetFetchForm(const LODFetch& item) {
  return {item.is_unnormalized,
          item.offset[0] != 0 || item.offset[1] != 0,
          item.filters,
          item.has_computed_lod,
          true,
          item.has_register_lod,
          item.lod_bias};
}

/** The numbers that are equal for two fetches of one class function. */
std::array<u32, 15> GetClassKey(const LODFetch& item) {
  std::array<u32, 15> key = {};
  for (size_t word = 0; word < item.constant.size(); ++word) {
    key[word] = item.constant[word] & fetch::kTextureClassMasks[word];
  }
  std::copy_n(item.filters.begin(), 4, key.begin() + 6);
  key[10] = static_cast<u32>(item.offset[0] != 0 || item.offset[1] != 0);
  key[11] = item.lod_bias;
  key[12] = static_cast<u32>(item.is_unnormalized);
  key[13] = static_cast<u32>(item.has_computed_lod);
  key[14] = static_cast<u32>(item.has_register_lod);
  return key;
}

/** Runs the class functions of one shader and the general function for the fetches of each. */
void CheckClassShader(HLSLDevice& device, HLSLCompiler& compiler,
                      std::span<const HLSLTexture> textures,
                      std::span<const rex::gpu::TextureClassFunction> classes,
                      std::span<const std::pair<u32, LODFetch>> items) {
  const std::string text =
      "#include \"rexglue_shader.hlsli\"\n#include \"stage_constants.hlsli\"\n" +
      rex::test::RenderTextureClassFunctions(classes) + kClassShaderStart +
      rex::test::RenderTextureClassFetch(std::format("(marks >> {}u) & 0xFFu", kClassIndexShift),
                                         kVertexClassArguments) +
      kClassShaderEnd;
  const std::vector<u8> shader = compiler.Compile(text, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  std::set<u32> used;
  for (const auto& [index, item] : items) {
    used.insert(item.texture);
  }
  std::copy_if(
      textures.begin(), textures.end(), std::back_inserter(run.textures),
      [&used](const HLSLTexture& texture) { return used.contains(texture.descriptor_index); });
  size_t count = 0;
  for (size_t first = 0; first < items.size(); first += count) {
    count = CountDrawRecords(first, items.size(), kConstantCount / kConstantsPerFetch,
                             [&items](size_t i) { return items[i].second.texture; });
    std::vector<Bits4> constants;
    for (size_t i = first; i < first + count; ++i) {
      const size_t start = constants.size();
      AddFetch(items[i].second, constants);
      constants[start + 2][1] |= items[i].first << kClassIndexShift;
    }
    AddDraws(run, constants, kConstantsPerFetch);
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == items.size());
  std::vector<Bits4> results;
  std::vector<Bits4> expected;
  for (const std::vector<Float4>& vertex : vertices) {
    results.push_back(GetBits(vertex[1]));
    expected.push_back(GetBits(vertex[2]));
  }
  CheckResults("class function", results, expected);
  CHECK(std::set<Bits4>(expected.begin(), expected.end()).size() > 1);
}

/**
 * Checks that the class functions of the fetches of a batch give the bits of the general function.
 * Fetches without a class function are left out.
 *
 * @param fetch_count The fetches of the batch with a class function.
 * @param part The part of the classes to check, below `part_count`.
 * @param part_count The parts that the test cases of the batch split its classes into.
 */
void CheckClassFunctions(const FetchBatch& batch, size_t fetch_count, size_t part = 0,
                         size_t part_count = 1) {
  constexpr size_t kFunctionsPerShader = 16;
  std::map<std::array<u32, 15>, std::vector<LODFetch>> by_class;
  size_t count = 0;
  for (const LODFetch& item : batch.fetches) {
    if (!item.is_weights && !item.is_3d &&
        rex::gpu::HasTextureClassFunction(item.constant, GetFetchForm(item))) {
      by_class[GetClassKey(item)].push_back(item);
      ++count;
    }
  }
  CHECK(count == fetch_count);
  size_t index = 0;
  std::erase_if(by_class, [&](const auto&) { return index++ % part_count != part; });
  ShaderBindingLayout layout = MakeLayout();
  layout.interpolators.push_back({ShaderUsage::kTexCoord, 1, false});
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  auto next = by_class.begin();
  while (next != by_class.end()) {
    std::vector<rex::gpu::TextureClassFunction> classes;
    std::vector<std::pair<u32, LODFetch>> items;
    for (; next != by_class.end() && classes.size() < kFunctionsPerShader; ++next) {
      for (const LODFetch& item : next->second) {
        items.emplace_back(static_cast<u32>(classes.size()), item);
      }
      classes.push_back({next->second.front().constant, GetFetchForm(next->second.front())});
    }
    CheckClassShader(device, compiler, batch.textures, classes, items);
  }
}

/** Adds the texture of a T-FILTERSWZ or a T-BORDERW fixture and returns a fetch of it. */
LODFetch AddTexture8x8(FetchBatch& batch, const ConsoleRecords& records, u32 clamp_mode) {
  const std::vector<u32> texels = rex::test::ReadFilterTexture8x8(records);
  LODFetch item;
  item.texture = GetNextDescriptor(batch);
  item.constant = {clamp_mode << 10 | clamp_mode << 13,
                   static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8),
                   7 | 7 << 13,
                   0xD10,
                   0,
                   1 << 9};
  item.is_unnormalized = true;
  item.filters = {1, 1, 2, 0};
  batch.textures.push_back(MakeTexture(item.texture, 8, 8, 1, {&texels, 1}));
  return item;
}

/** Adds the fetches of T-FILTERSWZ and the bilinear ones of T-BORDERW. */
void AddSwizzleAndBorderFetches(FetchBatch& batch) {
  std::vector<LODFetch> fetches;
  const ConsoleRecords swizzles = ReadConsoleRecords("T-FILTERSWZ.txt");
  REQUIRE(swizzles.columns == "fetch3,x,y,result_x,result_y,result_z,result_w");
  LODFetch item = AddTexture8x8(batch, swizzles, 2);
  for (size_t i = 0; i < swizzles.count; ++i) {
    const std::span<const u32> record = swizzles.GetRecord(i);
    item.constant[3] = record[0];
    item.coordinate = {record[1], record[2]};
    fetches.push_back(item);
  }
  batch.Add("T-FILTERSWZ", fetches, 0);
  fetches.clear();
  const ConsoleRecords borders = ReadConsoleRecords("T-BORDERW.txt");
  REQUIRE(borders.columns == "color,bcw,linear,x,y,result_x,result_y,result_z,result_w");
  item = AddTexture8x8(batch, borders, 6);
  for (size_t i = 0; i < borders.count; ++i) {
    const std::span<const u32> record = borders.GetRecord(i);
    if (record[2] == 0) {
      continue;
    }
    item.constant[5] = record[0] | record[1] << 2 | 1 << 9;
    item.coordinate = {record[3], record[4]};
    fetches.push_back(item);
  }
  batch.Add("T-BORDERW", fetches, 0);
}

/** Adds the 8_8_8_8 fetches of T-GAMMAFILT, each at four texels of its own. */
void AddGammaFetches(FetchBatch& batch) {
  constexpr u32 kFormat = static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8);
  const ConsoleRecords records = ReadConsoleRecords("T-GAMMAFILT.txt");
  REQUIRE(records.column_count == 9);
  std::vector<LODFetch> fetches;
  std::array<std::vector<u32>, 2> rows;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if ((record[0] & 0xFF) != kFormat) {
      continue;
    }
    const auto get_coordinate = [](size_t texel, u32 fraction) {
      return std::bit_cast<u32>(static_cast<f32>(texel) +
                                (32.0f + static_cast<f32>(fraction)) / 64.0f);
    };
    LODFetch& item = fetches.emplace_back();
    item.coordinate = {get_coordinate(rows[0].size(), (record[0] >> 8) & 0xFF),
                       get_coordinate(0, (record[0] >> 16) & 0xFF)};
    rows[0].insert(rows[0].end(), {record[1], record[2]});
    rows[1].insert(rows[1].end(), {record[3], record[4]});
  }
  REQUIRE(!fetches.empty());
  const u32 descriptor = GetNextDescriptor(batch);
  const u32 width = static_cast<u32>(rows[0].size());
  for (LODFetch& item : fetches) {
    item.texture = descriptor;
    item.constant = {3 << 2 | 3 << 4 | 3 << 6 | 3 << 8 | 2 << 10 | 2 << 13,
                     kFormat,
                     (width - 1) | 1 << 13,
                     0xD10,
                     0,
                     1 << 9};
    item.is_unnormalized = true;
    item.filters = {1, 1, 2, 0};
  }
  std::vector<u32> texels = rows[0];
  texels.insert(texels.end(), rows[1].begin(), rows[1].end());
  batch.textures.push_back(MakeTexture(descriptor, width, 2, 1, {&texels, 1}));
  batch.Add("T-GAMMAFILT", fetches, 0);
}

}  // namespace

REX_TEST_CASE(
    "T-LOD a 2D fetch of the reference header equals the console at the mip levels, for "
    "anisotropic taps and for the formats, the sign modes and the borders of T-BLEND and T-MIX",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  // One run takes every fixture. The device compiles the shader again for each run.
  FetchBatch batch;
  AddLODFetches(batch);
  for (const char* issue : {"T-BLEND8", "T-BLEND16", "T-BLEND32", "T-BLENDPACK", "T-BLENDFLOAT",
                            "T-MIXPACK", "T-MIXEXPAND", "T-MIXBORDER"}) {
    const ConsoleRecords records = rex::test::ReadBlendRecords(issue);
    const u32 first_descriptor = AddBlendTextures(records, batch.textures);
    batch.Add(issue, GetBlendFetches(records), first_descriptor);
  }

  CheckBatch(batch);
}

REX_TEST_CASE(
    "T-UNNORM, T-DXT1D and T-GETWEIGHTS a 1D fetch of the reference header equals the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddUnnormalizedFetches(batch, "T-UNNORM.point.txt", false);
  AddUnnormalizedFetches(batch, "T-UNNORM.linear.txt", true);
  AddBlockFetches(batch, false);
  AddBlockFetches(batch, true);

  AddWeightFetches(batch, true);
  CheckBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEEDGE, T-CUBEFACE, T-CUBEOFFSET, T-LAYERS, T-UNNORM and T-BORDERSIZE a fetch of a cube "
    "map, a stacked or a 3D texture or of a texture with a border of the reference header equals "
    "the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeFetches(batch);
  AddCubeOffsetFetches(batch);
  AddCubeWeights(batch);
  const u32 first_descriptor = AddLayerTextures(batch);
  AddLayerFetches(batch, "T-LAYERS.txt", first_descriptor);
  AddLayerFetches(batch, "T-LAYERS-BORDER.txt", first_descriptor);
  AddUnnormalizedLayerFetches(batch, "T-UNNORM.point.txt", DataDimension::k3D, false);
  AddUnnormalizedLayerFetches(batch, "T-UNNORM.linear.txt", DataDimension::k3D, true);
  AddUnnormalizedLayerFetches(batch, "T-UNNORM.layers.txt", DataDimension::k2DOrStacked, true);
  AddLayerWeights(batch);
  AddOffsetWeights(batch);
  AddBorderSizeFetches(batch);
  CheckBatch(batch);
}

REX_TEST_CASE(
    "A fetch of the reference header reads the layers and the faces of a mip level, and two equal "
    "layers give the texel of one",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  // Layer k of level n holds the texel k + 16 n. A 3D texture has half the layers in each level.
  constexpr u32 kSize = 8;
  constexpr u32 kLevelCount = 3;
  FetchBatch batch;
  std::vector<LODFetch> fetches;
  for (const DataDimension dimension :
       {DataDimension::k2DOrStacked, DataDimension::k3D, DataDimension::kCube}) {
    const bool is_cube = dimension == DataDimension::kCube;
    const bool is_volume = dimension == DataDimension::k3D;
    const u32 depth = is_cube ? 6 : 8;
    const u32 descriptor = GetNextDescriptor(batch);
    std::vector<std::vector<u32>> levels;
    for (u32 level = 0; level < kLevelCount; ++level) {
      const u32 layer_count = is_volume ? depth >> level : depth;
      const size_t texel_count = size_t{kSize >> level} * (kSize >> level);
      std::vector<u32>& words = levels.emplace_back();
      for (u32 layer = 0; layer < layer_count; ++layer) {
        words.insert(words.end(), texel_count, (layer + 16 * level) * 0x01010101);
        LODFetch& item = fetches.emplace_back();
        item.texture = descriptor;
        item.constant = MakeLayerConstant(rex::xenos::TextureFormat::k_8_8_8_8, dimension,
                                          {kSize, kSize, depth}, {2, 2, 2});
        // The integer number mode and the highest mip level.
        item.constant[3] |= 1;
        item.constant[4] = (kLevelCount - 1) << 6;
        item.is_3d = true;
        item.has_register_lod = true;
        item.register_lod = std::bit_cast<u32>(static_cast<f32>(level));
        const f32 center = (static_cast<f32>(layer) + 0.5f) / static_cast<f32>(layer_count);
        item.coordinate = {std::bit_cast<u32>(is_cube ? 1.5f : 0.5f),
                           std::bit_cast<u32>(is_cube ? 1.5f : 0.5f),
                           std::bit_cast<u32>(is_cube ? static_cast<f32>(layer) : center)};
        item.volume_filters = {1, 1};
        item.result.fill(std::bit_cast<u32>(static_cast<f32>(layer + 16 * level)));
      }
    }
    batch.textures.push_back(
        MakeLayerTexture(descriptor, dimension, {kSize, kSize, depth}, 1, levels));
  }
  batch.Add("levels", fetches, 0);
  const size_t level_fetch_count = fetches.size();
  std::vector<Bits4> expected;
  expected.reserve(level_fetch_count);
  for (const LODFetch& item : fetches) {
    expected.push_back(item.result);
  }

  // The same block or texel in both layers of formats with other data paths.
  struct Format {
    rex::xenos::TextureFormat format;
    std::array<u32, 4> words;
    u32 element_words;
  };
  constexpr std::array<Format, 5> kFormats = {{
      {rex::xenos::TextureFormat::k_16_16, {0x7FFF1234}, 1},
      {rex::xenos::TextureFormat::k_2_10_10_10, {0x9A3C5E71}, 1},
      {rex::xenos::TextureFormat::k_32_FLOAT, {0x40490FDB}, 1},
      {rex::xenos::TextureFormat::k_16_16_16_16_FLOAT, {0x3C003555, 0xB8004200}, 2},
      {rex::xenos::TextureFormat::k_DXT1, {0x1234F81F, 0xE4E4E4E4}, 2},
  }};
  for (const Format& format : kFormats) {
    constexpr u32 kDepth = 4;
    const u32 unit =
        rex::gpu::fetch::kTextureFormatRows[static_cast<u32>(format.format)].unit_shift_x;
    const u32 width = kSize >> unit;
    std::vector<u32> words;
    for (u32 element = 0; element < width * width * kDepth; ++element) {
      words.insert(words.end(), format.words.begin(), format.words.begin() + format.element_words);
    }
    const u32 descriptor = GetNextDescriptor(batch);
    batch.textures.push_back(MakeLayerTexture(
        descriptor, DataDimension::k3D, {width, width, kDepth}, format.element_words, {&words, 1}));
    std::vector<LODFetch> pair(2);
    for (LODFetch& item : pair) {
      item.texture = descriptor;
      item.constant =
          MakeLayerConstant(format.format, DataDimension::k3D, {kSize, kSize, kDepth}, {2, 2, 2});
      item.is_3d = true;
      item.coordinate.fill(std::bit_cast<u32>(0.45f));
    }
    pair[1].volume_filters = {1, 1};
    batch.Add("equal layers", pair, 0);
  }

  // One run takes both groups of fetches. The device compiles the shader again for each run.
  const std::vector<Bits4> results = RunBatch(batch);
  REQUIRE(results.size() == level_fetch_count + 2 * kFormats.size());
  CheckResults("levels", std::span(results).first(level_fetch_count), expected);
  for (size_t i = level_fetch_count; i < results.size(); i += 2) {
    CAPTURE(i);
    CHECK(results[i] == results[i + 1]);
    CHECK(results[i] != Bits4{});
  }
}

REX_TEST_CASE(
    "The gradients of a coordinate that counts texels give the level of the normalized gradients",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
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
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  HLSLRun run;
  const std::vector<u8> shader = compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
  run.vertex_shader = shader;
  AddDraws(run, constants, kConstantsPerFetch);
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
    "getWeights of a slot that is not exact gives texel gradients the mip weight of an exact slot",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  using rex::xenos::ucode::FetchOpcode;
  constexpr u32 kSize = 32;
  ShaderBindingLayout layout = MakeLayout();
  layout.interpolators.push_back({ShaderUsage::kTexCoord, 1, false});
  layout.accuracy.textures = rex::xenos::Accuracy::kFast;
  layout.exact_texture_rules.push_back({{}, {1}, false});

  // Registers 0 to 2 hold the coordinate and the gradients, all in texels.
  TexFetchFields horizontal;
  horizontal.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsHorz);
  horizontal.source = 1;
  TexFetchFields vertical = horizontal;
  vertical.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsVert);
  vertical.source = 2;
  TexFetchFields fast;
  fast.opcode = static_cast<u32>(FetchOpcode::kGetTextureWeights);
  fast.destination = 3;
  fast.unnormalized = true;
  fast.register_gradients = true;
  TexFetchFields exact = fast;
  exact.destination = 4;
  exact.constant = 1;
  Program program;
  program.Add(Exec(0, 3, 0));
  program.Add(Exec(3, 4, Sequence({true, true, true, true})));
  program.Add(Exec(7, 2, 0, true));
  for (u32 i = 0; i < 3; ++i) {
    program.AddBody(rex::test::MakeMove(i, false, i, false));
  }
  program.AddBody(horizontal);
  program.AddBody(vertical);
  program.AddBody(fast);
  program.AddBody(exact);
  program.AddBody(rex::test::MakeMove(0, true, 3, true));
  program.AddBody(rex::test::MakeMove(1, true, 4, true));
  shader_test::Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}, {ShaderUsage::kTexCoord, 1, 1}};

  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(
      rex::test::TranslateHLSL(program, fixture, layout), ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  // A 2D texture of 32 by 32 texels with six mip levels, clamped to its edges, with a linear mip
  // filter.
  const std::array<u32, 6> words = {2 << 10 | 2 << 13, 1 << 12, (kSize - 1) | (kSize - 1) << 13,
                                    1 << 23,           5 << 6,  1 << 9};
  rex::test::HLSLSharedConstants shared(layout);
  shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
  shared.Set(rex::xenos::kTextureFetchConstantsName, Bits4{words[0], words[1], words[2], words[3]});
  shared.Set(rex::xenos::kTextureFetchConstantsName, Bits4{words[4], words[5], words[0], words[1]},
             1);
  shared.Set(rex::xenos::kTextureFetchConstantsName, Bits4{words[2], words[3], words[4], words[5]},
             2);
  for (const f32 gradient : {1.0f, 1.28f, 1.6f, 2.24f, 3.2f, 4.8f, 7.04f, 12.8f}) {
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_constants = {Float4{4.25f, 7.5f, 0.0f, 0.0f}, Float4{gradient, 0.0f, 0.0f, 0.0f},
                             Float4{0.0f, gradient * 0.5f, 0.0f, 0.0f}};
    draw.shared_constants = shared.GetBytes();
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == 8);
  size_t weighted = 0;
  for (size_t i = 0; i < vertices.size(); ++i) {
    CAPTURE(i);
    CHECK(GetBits(vertices[i][1])[3] == GetBits(vertices[i][2])[3]);
    weighted += vertices[i][2][3] != 0.0f;
  }
  CHECK(weighted > 4);
}

REX_TEST_CASE(
    "T-LOD, T-LOD-PIXEL and T-CUBEGRAD the gradients and the computed LOD of the reference header "
    "equal the console's getGradients and getCompTexLOD results",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  std::vector<Bits4> constants;
  std::vector<Bits4> expected;
  for (const char* name : {"T-LOD.gradients.txt", "T-CUBEGRAD.txt"}) {
    const ConsoleRecords gradients = ReadConsoleRecords(name);
    for (size_t i = 0; i < gradients.count; ++i) {
      const std::span<const u32> record = gradients.GetRecord(i);
      constants.push_back({0, record[0], 0, 0});
      constants.push_back({record[1], record[2], record[3], record[4]});
      constants.push_back({record[5], record[6], 0, 0});
      expected.push_back({record[7], record[8], record[9], record[10]});
    }
  }
  for (const char* name : {"T-LOD.computed.txt", "T-LOD-PIXEL.txt"}) {
    const ConsoleRecords levels = ReadConsoleRecords(name);
    REQUIRE(levels.columns == "width,height,depth,h_x,h_y,h_z,v_x,v_y,v_z,level");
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
  }
  const ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kLevelShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  AddDraws(run, constants, 3);
  CheckResults("T-LOD", GetFirstInterpolators(device.RunVertices(run)), expected);
}

REX_TEST_CASE(
    "A pixel shader reads the coordinate bits of its quad from fine derivatives with no difference",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 32;
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators.clear();
  HLSLDevice device(layout);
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
    run.topology = rex::test::HLSLTopology::kTriangleList;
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

REX_TEST_CASE("T-BASEMAP the fetches of a translated shader equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  for (const LODTexture& texture : rex::test::ReadBaseMapTextures()) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words, texture.levels));
  }
  batch.Add("T-BASEMAP", rex::test::ReadBaseMapFetches(), 0);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE("T-LOD and T-LODCHAIN the 2D fetches of a translated shader equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kPlain, 2054);
}

REX_TEST_CASE(
    "T-LOD, T-LODSMALL and T-LOD-PIXEL getWeights and getCompTexLOD of a translated shader equal "
    "the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kWeightsAndLevels, 2097);
}

REX_TEST_CASE("T-LOD the fetches of a translated shader with a large LOD bias equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kLargeBias, 5);
}

REX_TEST_CASE(
    "T-LOD the fetches of a translated shader with a small positive LOD bias equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kSmallPositiveBias, 9);
}

REX_TEST_CASE(
    "T-LOD the fetches of a translated shader with a small negative LOD bias equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kSmallNegativeBias, 8);
}

REX_TEST_CASE("T-LOD the fetches of a translated shader with a negative offset equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kNegativeOffset, 41);
}

REX_TEST_CASE("T-LOD the fetches of a translated shader with a positive offset equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckTranslatedLODGroup(LODGroup::kPositiveOffset, 39);
}

REX_TEST_CASE(
    "T-UNNORM, T-DXT1D and T-GETWEIGHTS the 1D fetches of a translated shader equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddUnnormalizedFetches(batch, "T-UNNORM.point.txt", false);
  AddUnnormalizedFetches(batch, "T-UNNORM.linear.txt", true);
  AddBlockFetches(batch, false);
  AddWeightFetches(batch, true);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE("T-FILTER and T-GETWEIGHTS the 2D fetches of a translated shader equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  using rex::xenos::TextureFormat;
  FetchBatch batch;
  AddWeightFetches(batch, false);
  const std::vector<rex::test::FilterTexture> textures = rex::test::ReadFilterTextures();
  for (const rex::test::FilterTexture& texture : textures) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words,
                                         {&texture.texels, 1}));
  }
  AddFilterFetches(batch, "T-FILTER.8888.txt", TextureFormat::k_8_8_8_8, TextureFormat::k_8_8_8_8,
                   textures, 0);
  AddFilterFetches(batch, "T-FILTER.16.txt", TextureFormat::k_16_16, TextureFormat::k_16_16_16_16,
                   textures, 0);
  AddFilterFetches(batch, "T-FILTER.half.txt", TextureFormat::k_16_16_FLOAT,
                   TextureFormat::k_16_16_16_16_FLOAT, textures, 0);
  AddFilterFetches(batch, "T-FILTER.32_FLOAT.txt", TextureFormat::k_32_FLOAT,
                   TextureFormat::k_32_FLOAT, textures, 0);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEEDGE, T-CUBEFACE and T-WEIGHTCUBE the cube fetches of a translated shader equal the "
    "console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeFetches(batch);
  AddCubeWeights(batch);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of -8 to -6.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, -16, -13);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of -6 to -4.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, -12, -9);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of -4 to -2.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, -8, -5);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of -2 to -0.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, -4, -1);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of 0 to 1.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, 0, 3);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of 2 to 3.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, 4, 7);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of 4 to 5.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, 8, 11);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSET the cube fetches of a translated shader with an x offset of 6 to 7.5 texels "
    "equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeOffsetFetches(batch, 12, 15);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEOFFSETZ the cube fetches of a translated shader with a z offset equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeZOffsetFetches(batch);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-CUBEREGGRAD the cube fetches and getCompTexLOD of a translated shader with register "
    "gradients equal the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddCubeGradientFetches(batch);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-LAYERS, T-UNNORM and T-GETWEIGHTS the stacked and 3D fetches of a translated shader equal "
    "the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  const u32 first_descriptor = AddLayerTextures(batch);
  AddLayerFetches(batch, "T-LAYERS.txt", first_descriptor);
  AddLayerFetches(batch, "T-LAYERS-BORDER.txt", first_descriptor);
  AddUnnormalizedLayerFetches(batch, "T-UNNORM.layers.txt", DataDimension::k2DOrStacked, true);
  AddLayerWeights(batch);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE("T-BORDERSIZE the fetches of a border of a translated shader equal the console",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddBorderSizeFetches(batch);
  CheckTranslatedBatch(batch);
}

namespace {

/** Checks that an instruction returns 0 for a fetch constant of another dimension than its own. */
void CheckOtherDimensions(rex::xenos::ucode::FetchOpcode opcode) {
  constexpr u32 kSize = 8;
  constexpr u32 kOne = std::bit_cast<u32>(1.0f);
  HLSLStageRunner runner(true);
  const std::vector<u32> words(size_t{kSize} * kSize, 0xFFFFFFFF);
  runner.SetTextures({MakeTexture(0, kSize, kSize, 1, {&words, 1})});
  // Dimension 2 of an instruction reads a stacked and a 3D texture.
  std::vector<std::array<u32, 3>> instructions;
  std::vector<HLSLStageDraw> draws;
  std::vector<bool> has_texel;
  for (u32 dimension = 0; dimension < 4; ++dimension) {
    TexFetchFields fields;
    fields.opcode = static_cast<u32>(opcode);
    fields.dimension = dimension;
    fields.destination = 4;
    fields.register_gradients = true;
    fields.predicated = true;
    fields.predicate_condition = true;
    instructions.push_back(shader_test::Encode(fields));
    for (u32 constant_dimension = 0; constant_dimension < 4; ++constant_dimension) {
      const bool is_match = dimension == constant_dimension;
      // The texture is a 2D one.
      if ((is_match && dimension != 1) || (dimension == 2 && constant_dimension == 1)) {
        continue;
      }
      Bits4 selectors = {kOne, kOne, kOne, kOne};
      selectors[dimension] = 0;
      HLSLStageDraw& draw = draws.emplace_back();
      draw.constants = {Float4{0.3f, 0.3f, 0.3f, 0.0f},
                        Float4{0.3f, 0.3f, 0.3f, 0.0f},
                        Float4{0.3f, 0.3f, 0.3f, 0.0f},
                        Float4{},
                        FromBits(selectors),
                        Float4{1.0f, 1.0f, 1.0f, 1.0f}};
      draw.fetch_constant = MakeLayerConstant(rex::xenos::TextureFormat::k_8_8_8_8,
                                              static_cast<DataDimension>(constant_dimension),
                                              {kSize, kSize, 1}, {2, 2, 2});
      // Linear filters.
      draw.fetch_constant[3] |= 1 << 19 | 1 << 21;
      has_texel.push_back(is_match);
    }
  }
  const std::vector<Bits4> pixels = runner.RunPixel(MakeFetchProgram(instructions), draws);
  REQUIRE(pixels.size() == has_texel.size());
  for (size_t i = 0; i < pixels.size(); ++i) {
    CAPTURE(static_cast<u32>(opcode), i);
    CHECK((pixels[i] != Bits4{}) == has_texel[i]);
  }
}

}  // namespace

REX_TEST_CASE(
    "A translated fetch returns 0 for a fetch constant of another dimension than its instruction",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckOtherDimensions(rex::xenos::ucode::FetchOpcode::kTextureFetch);
}

REX_TEST_CASE(
    "A translated getWeights returns 0 for a fetch constant of another dimension than its "
    "instruction",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckOtherDimensions(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
}

REX_TEST_CASE(
    "A translated getCompTexLOD returns 0 for a fetch constant of another dimension than its "
    "instruction",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckOtherDimensions(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
}

REX_TEST_CASE(
    "A translated fetch without register gradients uses the gradients of its quad on both sides of "
    "a predicate",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  using rex::xenos::ucode::FetchOpcode;
  constexpr u32 kSize = 32;
  constexpr u32 kTextureSize = 64;
  constexpr u32 kLevelCount = 7;
  constexpr u32 kLevelStep = 32;
  const ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  // The perspective gives each quad other gradients.
  const std::vector<u8> vertex_shader = compiler.Compile(R"(
void main(uint id : SV_VertexID, out float4 oPos : SV_Position, out float4 oTexCoord0 : TEXCOORD0)
{
    float2 corner = float2(id == 1u ? 2.0 : 0.0, id == 2u ? 2.0 : 0.0);
    float w = id == 0u ? 1.0 : 24.0;
    oPos = float4((corner * 2.0 - 1.0) * w, 0.0, w);
    oTexCoord0 = float4(corner * float2(8.0, 5.0), corner.x - corner.y, 0.0);
}
)",
                                                         ShaderContainerType::kVertex);

  // Registers 1 to 4 hold the gradients, the fetch with these gradients as register gradients, the
  // fetch with the gradients of the quad, and the computed LOD.
  TexFetchFields gradients;
  gradients.opcode = static_cast<u32>(FetchOpcode::kGetTextureGradients);
  gradients.destination = 1;
  TexFetchFields horizontal;
  horizontal.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsHorz);
  horizontal.source = 1;
  horizontal.source_swizzle = 0b101000;
  TexFetchFields vertical = horizontal;
  vertical.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsVert);
  vertical.source_swizzle = 0b111101;
  TexFetchFields register_fetch;
  register_fetch.destination = 2;
  register_fetch.register_gradients = true;
  ALU set_predicate;
  set_predicate.scalar_opcode = ALUScalarOpcode::kSetpGt;
  set_predicate.src3_register = 0;
  set_predicate.src3_swizzle =
      shader_test::ALUSwizzle(shader_test::kZ, shader_test::kY, shader_test::kZ, shader_test::kZ);
  TexFetchFields fetch;
  fetch.destination = 3;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  TexFetchFields other_fetch = fetch;
  other_fetch.predicate_condition = false;
  TexFetchFields level;
  level.opcode = static_cast<u32>(FetchOpcode::kGetTextureComputedLOD);
  level.destination = 4;
  ALU compare = rex::test::MakeMove(0, true, 2, true, 0b0011);
  compare.vector_opcode = ALUVectorOpcode::kSeq;
  compare.src2_register = 3;
  ALU move = rex::test::MakeMove(0, true, 3, true, 0b0100);
  ALU move_level = rex::test::MakeMove(0, true, 4, true, 0b1000);
  move_level.src1_swizzle =
      shader_test::ALUSwizzle(shader_test::kX, shader_test::kX, shader_test::kX, shader_test::kX);
  move_level.src2_swizzle = move_level.src1_swizzle;
  Program program;
  program.Add(Exec(0, 4, Sequence({true, true, true, true})));
  program.Add(Exec(4, 4, Sequence({false, true, true, true})));
  program.Add(Exec(8, 3, 0, true));
  program.AddBody(gradients);
  program.AddBody(horizontal);
  program.AddBody(vertical);
  program.AddBody(register_fetch);
  program.AddBody(set_predicate);
  program.AddBody(fetch);
  program.AddBody(other_fetch);
  program.AddBody(level);
  program.AddBody(compare);
  program.AddBody(move);
  program.AddBody(move_level);
  shader_test::Fixture fixture;
  fixture.vertex = false;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};
  fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  const std::vector<u8> pixel_shader = compiler.Compile(
      rex::test::TranslateHLSL(program, fixture, layout), ShaderContainerType::kPixel);

  // Every byte of a mip level holds kLevelStep times the number of the level.
  std::vector<std::vector<u32>> levels;
  for (u32 i = 0; i < kLevelCount; ++i) {
    const size_t size = kTextureSize >> i;
    levels.emplace_back(size * size, kLevelStep * i * 0x01010101);
  }
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.pixel_shader = pixel_shader;
  run.topology = rex::test::HLSLTopology::kTriangleList;
  run.textures.push_back(MakeTexture(5, kTextureSize, kTextureSize, 1, levels));
  LODFetch item =
      Make1DFetch(0, rex::xenos::TextureFormat::k_8_8_8_8, kTextureSize, 0, 0, false, true);
  item.constant[0] = 0;
  item.constant[1] |= 1 << 12;
  item.constant[2] |= (kTextureSize - 1) << 13;
  item.constant[4] = (kLevelCount - 1) << 6;
  item.constant[5] = 1 << 9;
  item.filters = {1, 1, 1, 0};
  const std::array<u32, 6> words = GetFetchConstant(item, TexFetchFields{});
  rex::test::HLSLSharedConstants shared(layout);
  shared.Set("g_AlphaTestFunction", u32{7});
  shared.Set(rex::xenos::kTextureFetchConstantsName, Bits4{words[0], words[1], words[2], words[3]});
  shared.Set(rex::xenos::kTextureFetchConstantsName, Bits4{words[4], words[5], 0, 0}, 1);
  shared.SetDescriptorIndex(rex::test::HLSLDescriptorTable::kTexture2D, 0, 5);
  HLSLDraw& draw = run.draws.emplace_back();
  draw.vertex_count = 3;
  draw.shared_constants = shared.GetBytes();
  const std::vector<Float4> pixels = device.RunPixels(run, kSize, kSize);

  size_t equal = 0;
  size_t computed = 0;
  std::map<u32, u32> level_counts;
  for (const Float4& pixel : pixels) {
    equal += pixel[0] == 1.0f && pixel[1] == 1.0f;
    const f32 level_number = pixel[2] * 255.0f / static_cast<f32>(kLevelStep);
    const f32 clamped = std::clamp(pixel[3], 0.0f, static_cast<f32>(kLevelCount - 1));
    computed += std::abs(level_number - clamped) <= 1.0f / 16.0f;
    ++level_counts[static_cast<u32>(level_number * 2.0f)];
  }
  CHECK(equal == pixels.size());
  CHECK(computed == pixels.size());
  CHECK(level_counts.size() > 3);
}

REX_TEST_CASE("A predicated translated cube fetch of a fast slot equals the unpredicated fetch",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 16;
  constexpr u32 kFaceSize = 64;
  constexpr u32 kFaceCount = 6;
  constexpr u32 kLevelCount = 7;
  constexpr u32 kLevelStep = 32;
  constexpr u32 kColumns = 5;
  ShaderBindingLayout layout = MakeLayout();
  layout.accuracy.textures = rex::xenos::Accuracy::kFast;
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader = compiler.Compile(std::format(R"(
void main(uint id : SV_VertexID, out float4 oPos : SV_Position, out float4 oTexCoord0 : TEXCOORD0)
{{
    float2 corner = float2(id == 1u ? 2.0 : 0.0, id == 2u ? 2.0 : 0.0);
    oPos = float4(corner * 2.0 - 1.0, 0.0, 1.0);
    oTexCoord0 = float4(1.0 + corner, 0.0, {}.0 / {}.0 - corner.x);
}}
)",
                                                                     kColumns, kSize),
                                                         ShaderContainerType::kVertex);

  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.topology = rex::test::HLSLTopology::kTriangleList;
  run.samplers = {rex::test::HLSLSampler{}};
  HLSLTexture& cube = run.textures.emplace_back();
  cube.is_float = true;
  cube.format = rex::test::kHLSLR8G8B8A8Unorm;
  cube.view_dimension = rex::test::HLSLViewDimension::kCube;
  cube.width = kFaceSize;
  cube.height = kFaceSize;
  cube.depth_or_array_size = kFaceCount;
  cube.mip_count = kLevelCount;
  for (u32 face = 0; face < kFaceCount; ++face) {
    for (u32 i = 0; i < kLevelCount; ++i) {
      const size_t size = kFaceSize >> i;
      cube.subresources.emplace_back(size * size * 4, static_cast<u8>(kLevelStep * i));
    }
  }
  rex::test::HLSLSharedConstants shared(layout);
  shared.Set("g_AlphaTestFunction", u32{7});
  shared.SetDescriptorIndex(rex::test::HLSLDescriptorTable::kTextureCube, 0, 0);
  shared.SetDescriptorIndex(rex::test::HLSLDescriptorTable::kSampler, 0, 0);
  HLSLDraw& draw = run.draws.emplace_back();
  draw.vertex_count = 3;
  draw.shared_constants = shared.GetBytes();

  const auto render = [&](const TexFetchFields* fetch) {
    ALU set_predicate;
    set_predicate.scalar_opcode = ALUScalarOpcode::kSetpGt;
    set_predicate.src3_register = 0;
    set_predicate.src3_swizzle =
        shader_test::ALUSwizzle(shader_test::kZ, shader_test::kY, shader_test::kZ, shader_test::kW);
    Program program;
    program.Add(Exec(0, fetch ? 4 : 3, Sequence({false, false, fetch != nullptr, false}), true));
    program.AddBody(set_predicate);
    program.AddBody(rex::test::MakeMove(1, false, 0, true));
    if (fetch) {
      program.AddBody(*fetch);
    }
    program.AddBody(rex::test::MakeMove(0, true, 1, true));
    shader_test::Fixture fixture;
    fixture.vertex = false;
    fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};
    fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
    const std::vector<u8> pixel_shader = compiler.Compile(
        rex::test::TranslateHLSL(program, fixture, layout), ShaderContainerType::kPixel);
    run.pixel_shader = pixel_shader;
    return device.RunPixels(run, kSize, kSize);
  };
  TexFetchFields fetch;
  fetch.dimension = 3;
  fetch.destination = 1;
  const std::vector<Float4> unpredicated = render(&fetch);
  fetch.predicated = true;
  fetch.predicate_condition = true;
  const std::vector<Float4> predicated = render(&fetch);
  const std::vector<Float4> kept = render(nullptr);

  for (u32 i = 0; i < predicated.size(); ++i) {
    CAPTURE(i);
    CHECK(unpredicated[i][0] > 0.0f);
    const std::vector<Float4>& expected = i % kSize < kColumns ? unpredicated : kept;
    CHECK(GetBits(predicated[i]) == GetBits(expected[i]));
  }
}

REX_TEST_CASE("T-LOD the class functions of the fetches equal the general function",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  FetchBatch batch;
  AddLODFetches(batch);
  CheckClassFunctions(batch, 227);
}

namespace {

/** Checks one of three parts of the classes of T-BORDERSIZE and T-GAMMAFILT. */
void CheckBorderSizeAndGammaClasses(size_t part) {
  FetchBatch batch;
  AddBorderSizeFetches(batch);
  AddGammaFetches(batch);
  CheckClassFunctions(batch, 304, part, 3);
}

}  // namespace

REX_TEST_CASE(
    "T-BORDERSIZE and T-GAMMAFILT the class functions of the fetches equal the general function in "
    "the first part of the classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckBorderSizeAndGammaClasses(0);
}

REX_TEST_CASE(
    "T-BORDERSIZE and T-GAMMAFILT the class functions of the fetches equal the general function in "
    "the second part of the classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckBorderSizeAndGammaClasses(1);
}

REX_TEST_CASE(
    "T-BORDERSIZE and T-GAMMAFILT the class functions of the fetches equal the general function in "
    "the third part of the classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckBorderSizeAndGammaClasses(2);
}

REX_TEST_CASE(
    "T-BLEND8, T-FILTER, T-FILTERSWZ and T-BORDERW the class functions of the fetches equal the "
    "general function",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  using rex::xenos::TextureFormat;
  FetchBatch batch;
  const std::vector<rex::test::FilterTexture> textures = rex::test::ReadFilterTextures();
  for (const rex::test::FilterTexture& texture : textures) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words,
                                         {&texture.texels, 1}));
  }
  AddFilterFetches(batch, "T-FILTER.8888.txt", TextureFormat::k_8_8_8_8, TextureFormat::k_8_8_8_8,
                   textures, 0);
  const ConsoleRecords blends = rex::test::ReadBlendRecords("T-BLEND8");
  const u32 first_descriptor = AddBlendTextures(blends, batch.textures);
  batch.Add("T-BLEND8", GetBlendFetches(blends), first_descriptor);
  AddSwizzleAndBorderFetches(batch);
  CheckClassFunctions(batch, 1968);
}
