#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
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
#include "gpu/filter_records.h"
#include "gpu/hlsl_execution.h"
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
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::HLSLTexture;
using rex::test::HLSLWARPDevice;
using rex::test::LODFetch;
using rex::test::LODTexture;
using rex::test::ReadConsoleRecords;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
using rex::xenos::ucode::AluScalarOpcode;
using rex::xenos::ucode::AluVectorOpcode;
using shader_test::Alu;
using shader_test::Exec;
using shader_test::Program;
using shader_test::Sequence;
using shader_test::TexFetchFields;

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

/** Adds the textures and the fetches of the T-LOD fixtures. */
void AddLODFetches(FetchBatch& batch) {
  for (const LODTexture& texture : rex::test::ReadLODTextures()) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words, texture.levels));
  }
  for (const char* name : {"T-LOD.level.txt", "T-LOD.sample.txt", "T-LOD.blend.txt",
                           "T-LOD.taps.txt", "T-LOD.weights.txt"}) {
    batch.Add(name, rex::test::ReadLODFetches(name), 0);
  }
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

/** Runs a batch in one run and checks every fixture of it. */
void CheckBatch(FetchBatch& batch) {
  const ShaderBindingLayout layout = MakeLayout();
  HLSLWARPDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  run.textures = std::move(batch.textures);
  std::vector<Bits4> constants;
  for (const LODFetch& item : batch.fetches) {
    AddFetch(item, constants);
  }
  AddDraws(run, constants, 5);
  CheckFixtures(batch, GetFirstInterpolators(device.RunVertices(run)));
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

/** Adds the getCompTexLOD of the 2D textures of T-LOD. */
void AddComputedLevels(FetchBatch& batch) {
  const ConsoleRecords records = ReadConsoleRecords("T-LOD.computed.txt");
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
  batch.Add("T-LOD.computed", fetches, 0);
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
  fields.dimension = (item.constant[5] >> 9) & 3;
  fields.unnormalized = item.is_unnormalized;
  fields.computed_lod = item.has_computed_lod;
  fields.register_lod = item.has_register_lod;
  fields.register_gradients = true;
  fields.offset_x = static_cast<rex::i32>(item.offset[0]);
  fields.offset_y = static_cast<rex::i32>(item.offset[1]);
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
        rex::test::MakeConstantScalar(AluScalarOpcode::kSetpEq, 4 + i / 4, i % 4, i % 4), 5));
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
        draw.constants = {FromBits({item.coordinate[0], item.coordinate[1], 0, 0}),
                          FromBits({item.horizontal[0], item.horizontal[1], 0, 0}),
                          FromBits({item.vertical[0], item.vertical[1], 0, 0}),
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

}  // namespace

REX_TEST_CASE(
    "T-LOD a 2D fetch of the reference header equals the console at the mip levels, for "
    "anisotropic taps and for the formats, the sign modes and the borders of T-BLEND",
    "[gpu]") {
  // One run takes every fixture. The device compiles the shader again for each run.
  FetchBatch batch;
  AddLODFetches(batch);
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

  AddWeightFetches(batch, true);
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
  CheckResults("T-LOD", GetFirstInterpolators(device.RunVertices(run)), expected);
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

REX_TEST_CASE(
    "T-LOD the 2D fetches, getWeights and getCompTexLOD of a translated shader equal the console",
    "[gpu]") {
  FetchBatch batch;
  AddLODFetches(batch);
  AddComputedLevels(batch);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "T-FILTER, T-UNNORM, T-DXT1D and T-GETWEIGHTS the 1D and 2D fetches of a translated shader "
    "equal the console",
    "[gpu]") {
  using rex::xenos::TextureFormat;
  FetchBatch batch;
  AddUnnormalizedFetches(batch, "T-UNNORM.point.txt", false);
  AddUnnormalizedFetches(batch, "T-UNNORM.linear.txt", true);
  AddBlockFetches(batch, false);
  AddWeightFetches(batch, true);
  AddWeightFetches(batch, false);
  const std::vector<rex::test::FilterTexture> textures = rex::test::ReadFilterTextures();
  const u32 first_descriptor = static_cast<u32>(batch.textures.size());
  for (const rex::test::FilterTexture& texture : textures) {
    batch.textures.push_back(MakeTexture(static_cast<u32>(batch.textures.size()), texture.width,
                                         texture.height, texture.texel_words,
                                         {&texture.texels, 1}));
  }
  AddFilterFetches(batch, "T-FILTER.8888.txt", TextureFormat::k_8_8_8_8, TextureFormat::k_8_8_8_8,
                   textures, first_descriptor);
  AddFilterFetches(batch, "T-FILTER.16.txt", TextureFormat::k_16_16, TextureFormat::k_16_16_16_16,
                   textures, first_descriptor);
  AddFilterFetches(batch, "T-FILTER.half.txt", TextureFormat::k_16_16_FLOAT,
                   TextureFormat::k_16_16_16_16_FLOAT, textures, first_descriptor);
  AddFilterFetches(batch, "T-FILTER.32_FLOAT.txt", TextureFormat::k_32_FLOAT,
                   TextureFormat::k_32_FLOAT, textures, first_descriptor);
  CheckTranslatedBatch(batch);
}

REX_TEST_CASE(
    "A translated fetch without register gradients uses the gradients of its quad on both sides of "
    "a predicate",
    "[gpu]") {
  using rex::xenos::ucode::FetchOpcode;
  constexpr u32 kSize = 32;
  constexpr u32 kTextureSize = 64;
  constexpr u32 kLevelCount = 7;
  constexpr u32 kLevelStep = 32;
  const ShaderBindingLayout layout = MakeLayout();
  HLSLWARPDevice device(layout);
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
  Alu set_predicate;
  set_predicate.scalar_opcode = AluScalarOpcode::kSetpGt;
  set_predicate.src3_register = 0;
  set_predicate.src3_swizzle =
      shader_test::AluSwizzle(shader_test::kZ, shader_test::kY, shader_test::kZ, shader_test::kZ);
  TexFetchFields fetch;
  fetch.destination = 3;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  TexFetchFields other_fetch = fetch;
  other_fetch.predicate_condition = false;
  TexFetchFields level;
  level.opcode = static_cast<u32>(FetchOpcode::kGetTextureComputedLOD);
  level.destination = 4;
  Alu compare = rex::test::MakeMove(0, true, 2, true, 0b0011);
  compare.vector_opcode = AluVectorOpcode::kSeq;
  compare.src2_register = 3;
  Alu move = rex::test::MakeMove(0, true, 3, true, 0b0100);
  Alu move_level = rex::test::MakeMove(0, true, 4, true, 0b1000);
  move_level.src1_swizzle =
      shader_test::AluSwizzle(shader_test::kX, shader_test::kX, shader_test::kX, shader_test::kX);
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
  run.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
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
