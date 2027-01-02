/**
 * @file        tests/unit/gpu/hlsl_device_run_test.cpp
 * @brief       The paths of the shadergen HLSL harness keep the bits of their inputs.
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
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>

#include "gpu/test_layout.h"
#include "gpu/hlsl_device.h"
#include "gpu/hlsl_view_read.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDevice;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLSharedConstants;
using rex::test::HLSLTexture;
using rex::test::MakeBitPatternRecords;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;

/** The reference layout with two interpolators, for shaders a test writes as HLSL. */
ShaderBindingLayout MakeShortLayout() {
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}, {ShaderUsage::kTexCoord, 1, false}};
  return layout;
}

/** The reference layout with the arithmetic in which a mov is a select. */
ShaderBindingLayout MakeExactLayout() {
  ShaderBindingLayout layout = shader_test::MakeTestLayout();
  layout.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
  return layout;
}

template <typename T>
std::vector<u8> ToBytes(const std::vector<T>& values) {
  std::vector<u8> bytes(sizeof(T) * values.size());
  std::memcpy(bytes.data(), values.data(), bytes.size());
  return bytes;
}

/** The clip space position of the center of pixel x in a target of one row. */
Float4 GetPixelCenter(u32 x, u32 width) {
  return {(2.0f * (static_cast<f32>(x) + 0.5f)) / static_cast<f32>(width) - 1.0f, 0.0f, 0.0f, 1.0f};
}

/** The width of the render target of a pixel run, one pixel for each record. */
constexpr u32 kTargetWidth = 32;

/** One position for each pixel of the first row, as the elements of a float4 vertex input. */
std::vector<u8> MakePixelPositions(size_t count) {
  REQUIRE(count <= kTargetWidth);
  std::vector<Float4> positions(count);
  for (size_t i = 0; i < count; ++i) {
    positions[i] = GetPixelCenter(static_cast<u32>(i), kTargetWidth);
  }
  return ToBytes(positions);
}

/**
 * A vertex shader that passes its position and its first texture coordinate on. The inputs have the
 * locations of the reference layout.
 */
constexpr const char* kPassVertexShader = R"(
void main(
    [[vk::location(0)]] in float4 iPosition0 : POSITION0,
    [[vk::location(7)]] in float4 iTexCoord0 : TEXCOORD0,
    out float4 oPos : SV_Position,
    out float4 oTexCoord0 : TEXCOORD0,
    out float4 oTexCoord1 : TEXCOORD1)
{
    oPos = iPosition0;
    oTexCoord0 = iTexCoord0;
    oTexCoord1 = iPosition0;
}
)";

void CheckBits(const Bits4& expected, const Float4& actual, size_t record) {
  const Bits4 bits = GetBits(actual);
  for (u32 component = 0; component < 4; ++component) {
    INFO(std::format("record {} component {} expected {:08X} actual {:08X}", record, component,
                     expected[component], bits[component]));
    CHECK(expected[component] == bits[component]);
  }
}

/**
 * True for a signaling NaN and a denormal. A host float operation may change these, so a path that
 * runs one checks no bits for them.
 */
bool IsHostOperationDependent(u32 bits) {
  const u32 exponent = bits & 0x7F800000;
  const u32 mantissa = bits & 0x007FFFFF;
  const bool is_signaling = exponent == 0x7F800000 && mantissa != 0 && !(mantissa & 0x00400000);
  return is_signaling || (exponent == 0 && mantissa != 0);
}

/**
 * True for a signaling NaN, a denormal and -0. A host rasterizer may change these between the
 * vertex stage and the pixel stage.
 */
bool IsRasterizerDependent(u32 bits) {
  return IsHostOperationDependent(bits) || bits == 0x80000000;
}

/**
 * True for the values above and for an infinity and a NaN on Metal. An Apple GPU gives an
 * interpolator that is not flat the largest number with the sign of such a value.
 */
bool IsInterpolatorDependent(u32 bits) {
  const bool is_finite = (bits & 0x7F800000) != 0x7F800000;
  return IsRasterizerDependent(bits) ||
         (rex::test::kHLSLRunTarget == rexglue::cli::ShaderTarget::kMetal && !is_finite);
}

/**
 * Checks the bits of every component for which `is_dependent` is false.
 *
 * @return The number of components checked.
 */
template <typename Predicate>
u32 CheckOtherBits(const Bits4& expected, const Float4& actual, size_t record,
                   Predicate is_dependent) {
  const Bits4 bits = GetBits(actual);
  u32 checked = 0;
  for (u32 component = 0; component < 4; ++component) {
    if (is_dependent(expected[component])) {
      continue;
    }
    INFO(std::format("record {} component {} expected {:08X} actual {:08X}", record, component,
                     expected[component], bits[component]));
    CHECK(expected[component] == bits[component]);
    ++checked;
  }
  return checked;
}

/** A shared block that passes every pixel, limits no vertex index and draws points of a pixel. */
std::vector<u8> MakeSharedConstants(const ShaderBindingLayout& layout) {
  HLSLSharedConstants shared(layout);
  shared.Set("g_AlphaTestFunction", u32{7});
  shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
  shared.Set("g_PointSize", rex::test::kOnePixelPointSize);
  return shared.GetBytes();
}

}  // namespace

REX_TEST_CASE("HLSL stage constants reach the vertex capture and the render target with their bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ShaderBindingLayout layout = MakeShortLayout();
  HLSLDevice device(layout);
  WARN(device.GetDescription());
  HLSLCompiler compiler(layout);
  const std::vector<Bits4> records = MakeBitPatternRecords();

  const std::vector<u8> constant_vertex_shader = compiler.Compile(
      R"(
#include "stage_constants.hlsli"
void main(
    out float4 oPos : SV_Position,
    out float4 oTexCoord0 : TEXCOORD0,
    out float4 oTexCoord1 : TEXCOORD1)
{
    oPos = asfloat(readVertexConstant(0u));
    oTexCoord0 = asfloat(readVertexConstant(1u));
    oTexCoord1 = asfloat(readVertexConstant(2u));
}
)",
      ShaderContainerType::kVertex);
  HLSLRun vertex_run;
  vertex_run.vertex_shader = constant_vertex_shader;
  for (size_t i = 0; i < records.size(); ++i) {
    HLSLDraw& draw = vertex_run.draws.emplace_back();
    for (size_t j = 0; j < 3; ++j) {
      draw.vertex_constants.push_back(FromBits(records[(i + j) % records.size()]));
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(vertex_run);
  REQUIRE(vertices.size() == records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    for (size_t j = 0; j < 3; ++j) {
      CheckBits(records[(i + j) % records.size()], vertices[i][j], i);
    }
  }

  const std::vector<u8> pass_vertex_shader =
      compiler.Compile(kPassVertexShader, ShaderContainerType::kVertex);
  const std::vector<u8> constant_pixel_shader = compiler.Compile(
      R"(
#include "stage_constants.hlsli"
void main(
    in float4 iPos : SV_Position,
    in float4 iTexCoord0 : TEXCOORD0,
    in float4 iTexCoord1 : TEXCOORD1,
    out float4 oC0 : SV_Target0)
{
    oC0 = asfloat(readPixelConstant(0u));
}
)",
      ShaderContainerType::kPixel);
  HLSLRun pixel_run;
  pixel_run.vertex_shader = pass_vertex_shader;
  pixel_run.pixel_shader = constant_pixel_shader;
  pixel_run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, MakePixelPositions(records.size())},
                             {ShaderUsage::kTexCoord, 0, 16, MakePixelPositions(records.size())}};
  for (size_t i = 0; i < records.size(); ++i) {
    HLSLDraw& draw = pixel_run.draws.emplace_back();
    draw.pixel_constants = {FromBits(records[i])};
    draw.first_vertex = static_cast<u32>(i);
  }
  const std::vector<Float4> pixels = device.RunPixels(pixel_run, kTargetWidth, 1);
  for (size_t i = 0; i < records.size(); ++i) {
    CheckBits(records[i], pixels[i], i);
  }
  CHECK(pixels[records.size()][0] == rex::test::kHLSLClearValue);
}

REX_TEST_CASE("The HLSL shared block reaches a shader at the offsets of the generated struct",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators.resize(5);
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);

  HLSLSharedConstants shared(layout);
  const auto header = rexglue::cli::RenderSharedConstantsHeader(layout);
  REQUIRE(header);
  for (const rex::xenos::SharedConstant& constant : layout.shared_constants) {
    INFO(constant.name);
    CHECK(header->find(std::format("static_assert(offsetof(SharedConstants, {}) == {});",
                                   constant.name, constant.offset)) != std::string::npos);
  }
  CHECK(header->find(std::format("static_assert(sizeof(SharedConstants) == {});",
                                 shared.GetBytes().size())) != std::string::npos);

  using Table = rex::test::HLSLDescriptorTable;
  const Bits4 booleans[2] = {{0x7F800001, 0x00000001, 0x80000000, 0xFFC00000},
                             {0x00400000, 0x7FC12345, 0xFFFFFFFF, 0x12345678}};
  const u32 half_pixel[2] = {0x7FA00000, 0x807FFFFF};
  shared.Set("g_BooleansArray", booleans[0], 0);
  shared.Set("g_BooleansArray", booleans[1], 1);
  shared.Set("g_HalfPixelOffset", half_pixel);
  shared.Set("g_AlphaTestReference", u32{0x00000002});
  shared.Set("g_AlphaTestFunction", u32{0x80000003});
  const Bits4 fetch_row = {0x7F800001, 0x00000001, 0x80000000, 0x0000FFEE};
  shared.Set("g_TextureFetchConstants", fetch_row, 23);
  shared.Set("g_VertexIndexOffset", u32{0xFFFFFFF0});
  shared.Set("g_VertexIndexMin", u32{0x7F800002});
  shared.Set("g_VertexIndexMax", u32{0x00FFFFFF});
  shared.SetDescriptorIndex(Table::kTexture2D, 1, 0x11111111);
  shared.SetDescriptorIndex(Table::kTexture3D, 0, 0x22222222);
  shared.SetDescriptorIndex(Table::kTextureCube, 2, 0x33333333);
  shared.SetDescriptorIndex(Table::kSampler, 3, 0x44444444);

  const std::vector<u8> vertex_shader = compiler.Compile(
      R"(
#include "rexglue_shader_arithmetic.hlsli"
#ifdef __spirv__
#define ROW(name, row) name(row)
#define texture2DIndex vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 4)
#define texture3DIndex vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 64)
#define textureCubeIndex vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 136)
#define samplerIndex vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 204)
#else
#define ROW(name, row) name[row]
cbuffer SharedConstants : register(b2, space4)
{
    uint texture2DIndex : packoffset(c0.y);
    uint texture3DIndex : packoffset(c4.x);
    uint textureCubeIndex : packoffset(c8.z);
    uint samplerIndex : packoffset(c12.w);
    REX_SHARED_CONSTANT_MEMBERS
};
#endif
void main(
    out float4 oPos : SV_Position,
    out float4 oTexCoord0 : TEXCOORD0,
    out float4 oTexCoord1 : TEXCOORD1,
    out float4 oTexCoord2 : TEXCOORD2,
    out float4 oTexCoord3 : TEXCOORD3,
    out float4 oTexCoord4 : TEXCOORD4)
{
    oPos = asfloat(ROW(g_BooleansArray, 0));
    oTexCoord0 = asfloat(ROW(g_BooleansArray, 1));
    oTexCoord1 = float4(g_HalfPixelOffset, g_AlphaTestReference, asfloat(g_AlphaTestFunction));
    oTexCoord2 = asfloat(uint4(g_AlphaTestFunction, asuint(g_VertexIndexOffset),
                               g_VertexIndexMin, g_VertexIndexMax));
    oTexCoord3 = asfloat(uint4(texture2DIndex, texture3DIndex, textureCubeIndex, samplerIndex));
    oTexCoord4 = asfloat(ROW(g_TextureFetchConstants, 23));
}
)",
      ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.draws.emplace_back().shared_constants = shared.GetBytes();
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == 1);
  CheckBits(booleans[0], vertices[0][0], 0);
  CheckBits(booleans[1], vertices[0][1], 1);
  CheckBits({half_pixel[0], half_pixel[1], 0x00000002, 0x80000003}, vertices[0][2], 2);
  CheckBits({0x80000003, 0xFFFFFFF0, 0x7F800002, 0x00FFFFFF}, vertices[0][3], 3);
  CheckBits({0x11111111, 0x22222222, 0x33333333, 0x44444444}, vertices[0][4], 4);
  CheckBits(fetch_row, vertices[0][5], 5);
}

REX_TEST_CASE("The XD3D alpha test gives coverage on both sides of the reference",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  if (rex::test::kHLSLRunTarget == rexglue::cli::ShaderTarget::kMetal) {
    SKIP("the header of the XD3D layout has no Metal form");
  }
  ShaderBindingLayout layout = MakeShortLayout();
  u32 end = 0;
  for (const rex::xenos::SharedConstant& constant : layout.shared_constants) {
    end = std::max(end, constant.offset + rex::xenos::GetSharedConstantSize(constant));
  }
  end = (end + 15) / 16 * 16;
  layout.shared_constants.push_back(
      {"g_VertexInputTypes", rex::xenos::SharedConstantType::kUint4, end, 4});
  layout.shared_constants.push_back(
      {"g_AlphaToCoverage", rex::xenos::SharedConstantType::kUint, end + 64, 0});
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);

  constexpr u32 kLess = 1;
  constexpr u32 kEqual = 2;
  constexpr u32 kLessEqual = 3;
  constexpr u32 kGreater = 4;
  constexpr u32 kGreaterEqual = 6;
  constexpr u32 kAlways = 7;
  constexpr f32 kDiscarded = rex::test::kHLSLClearValue;
  struct Case {
    u32 function;
    f32 reference;
    f32 alpha;
    f32 width;
    u32 alpha_to_coverage;
    f32 expected;
  };
  constexpr Case kCases[] = {
      {kGreater, 0.5f, 0.375f, 0.25f, 1, kDiscarded},
      {kGreater, 0.5f, 0.4375f, 0.25f, 1, 0.25f},
      {kGreaterEqual, 0.5f, 0.5f, 0.25f, 1, 0.5f},
      {kGreaterEqual, 0.5f, 0.5625f, 0.25f, 1, 0.75f},
      {kGreater, 0.5f, 0.625f, 0.25f, 1, 1.0f},
      {kLess, 0.5f, 0.375f, 0.25f, 1, 1.0f},
      {kLess, 0.5f, 0.4375f, 0.25f, 1, 0.75f},
      {kLessEqual, 0.5f, 0.5625f, 0.25f, 1, 0.25f},
      {kLessEqual, 0.5f, 0.625f, 0.25f, 1, kDiscarded},
      {kGreater, 0.0f, 0.0f, 0.0f, 1, kDiscarded},
      {kGreaterEqual, 1.0f, 1.0f, 0.0f, 1, 1.0f},
      {kLess, 1.0f, 1.0f, 0.0f, 1, kDiscarded},
      {kEqual, 0.5f, 0.5f, 0.25f, 1, 1.0f},
      {kAlways, 0.5f, 0.25f, 0.25f, 1, 0.25f},
      {kGreater, 0.5f, 0.4375f, 0.25f, 0, kDiscarded},
      {kGreater, 0.5f, 0.5625f, 0.25f, 0, 0.5625f},
  };

  const std::vector<u8> vertex_shader =
      compiler.Compile(kPassVertexShader, ShaderContainerType::kVertex);
  const std::vector<u8> pixel_shader = compiler.Compile(
      R"(
#include "stage_constants.hlsli"
#include "rexglue_shader_xd3d.hlsli"
void main(
    in float4 iPos : SV_Position,
    in float4 iTexCoord0 : TEXCOORD0,
    in float4 iTexCoord1 : TEXCOORD1,
    out float4 oC0 : SV_Target0)
{
    // Alpha, its change for each pixel and the center of the pixel.
    float4 values = asfloat(readPixelConstant(0u));
    oC0 = float4(1.0, 1.0, 1.0, values.x + (iPos.x - values.z) * values.y);
    rexAlphaTest(oC0.w);
}
)",
      ShaderContainerType::kPixel);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.pixel_shader = pixel_shader;
  run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, MakePixelPositions(std::size(kCases))},
                       {ShaderUsage::kTexCoord, 0, 16, MakePixelPositions(std::size(kCases))}};
  for (size_t i = 0; i < std::size(kCases); ++i) {
    HLSLDraw& draw = run.draws.emplace_back();
    draw.pixel_constants = {
        Float4{kCases[i].alpha, kCases[i].width, static_cast<f32>(i) + 0.5f, 0.0f}};
    draw.first_vertex = static_cast<u32>(i);
    HLSLSharedConstants shared(layout);
    shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
    shared.Set("g_PointSize", rex::test::kOnePixelPointSize);
    shared.Set("g_AlphaTestFunction", kCases[i].function);
    shared.Set("g_AlphaTestReference", kCases[i].reference);
    shared.Set("g_AlphaToCoverage", kCases[i].alpha_to_coverage);
    draw.shared_constants = shared.GetBytes();
  }
  const std::vector<Float4> pixels = device.RunPixels(run, kTargetWidth, 1);
  for (size_t i = 0; i < std::size(kCases); ++i) {
    INFO("case " << i);
    CHECK(pixels[i][3] == kCases[i].expected);
  }
}

REX_TEST_CASE("An HLSL float vertex attribute reaches the vertex capture with its bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ShaderBindingLayout layout = MakeShortLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<Bits4> records = MakeBitPatternRecords();
  std::vector<Bits4> shifted(records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    shifted[i] = records[(i + 7) % records.size()];
  }

  const std::vector<u8> vertex_shader =
      compiler.Compile(kPassVertexShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, ToBytes(records)},
                       {ShaderUsage::kTexCoord, 0, 16, ToBytes(shifted)}};
  constexpr u32 kFirstCount = 5;
  run.draws.resize(2);
  run.draws[0].vertex_count = kFirstCount;
  run.draws[1].first_vertex = kFirstCount;
  run.draws[1].vertex_count = static_cast<u32>(records.size()) - kFirstCount;
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    CheckBits(records[i], vertices[i][0], i);
    CheckBits(shifted[i], vertices[i][1], i);
    CheckBits(records[i], vertices[i][2], i);
  }
}

REX_TEST_CASE(
    "An HLSL interpolator reaches the render target with the bits of a normal number, "
    "an infinity and a quiet NaN",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ShaderBindingLayout layout = MakeShortLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<Bits4> records = MakeBitPatternRecords();

  const std::vector<u8> vertex_shader =
      compiler.Compile(kPassVertexShader, ShaderContainerType::kVertex);
  const std::vector<u8> pixel_shader = compiler.Compile(
      R"(
void main(
    in float4 iPos : SV_Position,
    in float4 iTexCoord0 : TEXCOORD0,
    in float4 iTexCoord1 : TEXCOORD1,
    out float4 oC0 : SV_Target0)
{
    oC0 = iTexCoord0;
}
)",
      ShaderContainerType::kPixel);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.pixel_shader = pixel_shader;
  run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, MakePixelPositions(records.size())},
                       {ShaderUsage::kTexCoord, 0, 16, ToBytes(records)}};
  run.draws.emplace_back().vertex_count = static_cast<u32>(records.size());
  const std::vector<Float4> pixels = device.RunPixels(run, kTargetWidth, 1);
  u32 checked = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    checked += CheckOtherBits(records[i], pixels[i], i, IsInterpolatorDependent);
  }
  // The patterns hold 5 normal numbers and zeros, 2 infinities and 4 quiet NaNs.
  CHECK(checked ==
        (rex::test::kHLSLRunTarget == rexglue::cli::ShaderTarget::kMetal ? 4 * 5 : 4 * 11));
}

REX_TEST_CASE("An HLSL flat interpolator reaches the render target with its bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ShaderBindingLayout layout = MakeShortLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<Bits4> records = MakeBitPatternRecords();

  const std::vector<u8> vertex_shader = compiler.Compile(
      R"(
void main(
    [[vk::location(0)]] in float4 iPosition0 : POSITION0,
    [[vk::location(7)]] in float4 iTexCoord0 : TEXCOORD0,
    out float4 oPos : SV_Position,
    out nointerpolation float4 oTexCoord0 : TEXCOORD0,
    out float4 oTexCoord1 : TEXCOORD1)
{
    oPos = iPosition0;
    oTexCoord0 = iTexCoord0;
    oTexCoord1 = iPosition0;
}
)",
      ShaderContainerType::kVertex);
  const std::vector<u8> pixel_shader = compiler.Compile(
      R"(
void main(
    in float4 iPos : SV_Position,
    in nointerpolation float4 iTexCoord0 : TEXCOORD0,
    in float4 iTexCoord1 : TEXCOORD1,
    out float4 oC0 : SV_Target0)
{
    oC0 = iTexCoord0;
}
)",
      ShaderContainerType::kPixel);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.pixel_shader = pixel_shader;
  run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, MakePixelPositions(records.size())},
                       {ShaderUsage::kTexCoord, 0, 16, ToBytes(records)}};
  run.draws.emplace_back().vertex_count = static_cast<u32>(records.size());
  const std::vector<Float4> pixels = device.RunPixels(run, kTargetWidth, 1);
  for (size_t i = 0; i < records.size(); ++i) {
    CheckBits(records[i], pixels[i], i);
  }
}

REX_TEST_CASE("HLSL textures reach a shader through integer views with their bits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ShaderBindingLayout layout = MakeShortLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);

  HLSLTexture bytes_texture;
  bytes_texture.descriptor_index = 0;
  bytes_texture.format = rex::test::kHLSLR8G8B8A8Typeless;
  bytes_texture.view_format = rex::test::kHLSLR8G8B8A8Uint;
  bytes_texture.width = 4;
  bytes_texture.height = 2;
  bytes_texture.mip_count = 2;
  bytes_texture.subresources.resize(2);
  for (u32 i = 0; i < 4 * 2 * 4; ++i) {
    bytes_texture.subresources[0].push_back(static_cast<u8>(i * 37 + 11));
  }
  for (u32 i = 0; i < 2 * 1 * 4; ++i) {
    bytes_texture.subresources[1].push_back(static_cast<u8>(i * 59 + 200));
  }
  HLSLTexture array_texture;
  array_texture.descriptor_index = 1;
  array_texture.format = rex::test::kHLSLR32Uint;
  array_texture.view_dimension = rex::test::HLSLViewDimension::k2DArray;
  array_texture.width = 2;
  array_texture.height = 2;
  array_texture.depth_or_array_size = 3;
  std::vector<std::vector<u32>> layers(3);
  for (u32 layer = 0; layer < 3; ++layer) {
    for (u32 i = 0; i < 4; ++i) {
      layers[layer].push_back(rex::test::kHLSLBitPatterns[layer * 4 + i] ^ (0x9E3779B9u * i));
    }
    array_texture.subresources.push_back(ToBytes(layers[layer]));
  }

  const std::vector<u8> vertex_shader =
      compiler.Compile(kPassVertexShader, ShaderContainerType::kVertex);
  const std::vector<u8> pixel_shader = compiler.Compile(
      R"(
#include "stage_constants.hlsli"
#ifdef __METAL_VERSION__
#define g_Textures g_ExactTexture2DDescriptorHeap
#define g_Arrays g_ExactTexture2DArrayDescriptorHeap
#else
#ifdef __spirv__
[[vk::binding(1, 0)]]
#endif
Texture2D<uint4> g_Textures[] : register(t0, space5);
#ifdef __spirv__
[[vk::binding(3, 1)]]
#endif
Texture2DArray<uint4> g_Arrays[] : register(t0, space8);
#endif
void main(
    in float4 iPos : SV_Position,
    in float4 iTexCoord0 : TEXCOORD0,
    in float4 iTexCoord1 : TEXCOORD1,
    out float4 oC0 : SV_Target0)
{
    uint4 texel = readPixelConstant(0u);
    if (readPixelConstant(1u).x == 0u)
    {
        oC0 = float4(g_Textures[0].Load(int3(int2(texel.xy), int(texel.w))));
    }
    else
    {
        uint value = g_Arrays[1].Load(int4(int3(texel.xyz), 0)).x;
        oC0 = float4(value >> 16, value & 0xFFFFu, 0.0, 0.0);
    }
}
)",
      ShaderContainerType::kPixel);

  struct Texel {
    Bits4 address;
    u32 is_array;
    Float4 expected;
  };
  std::vector<Texel> texels;
  for (u32 mip = 0; mip < 2; ++mip) {
    const u32 width = 4 >> mip;
    const u32 height = 2 >> mip;
    for (u32 y = 0; y < height; ++y) {
      for (u32 x = 0; x < width; ++x) {
        const u8* const stored = &bytes_texture.subresources[mip][(size_t{width} * y + x) * 4];
        texels.push_back({{x, y, 0, mip},
                          0,
                          {static_cast<f32>(stored[0]), static_cast<f32>(stored[1]),
                           static_cast<f32>(stored[2]), static_cast<f32>(stored[3])}});
      }
    }
  }
  for (u32 layer = 0; layer < 3; ++layer) {
    for (u32 i = 0; i < 4; ++i) {
      const u32 value = layers[layer][i];
      texels.push_back(
          {{i % 2, i / 2, layer, 0},
           1,
           {static_cast<f32>(value >> 16), static_cast<f32>(value & 0xFFFF), 0.0f, 0.0f}});
    }
  }

  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.pixel_shader = pixel_shader;
  run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, MakePixelPositions(texels.size())},
                       {ShaderUsage::kTexCoord, 0, 16, MakePixelPositions(texels.size())}};
  run.textures = {bytes_texture, array_texture};
  for (size_t i = 0; i < texels.size(); ++i) {
    HLSLDraw& draw = run.draws.emplace_back();
    draw.pixel_constants = {FromBits(texels[i].address), FromBits({texels[i].is_array, 0, 0, 0})};
    draw.first_vertex = static_cast<u32>(i);
  }
  const std::vector<Float4> pixels = device.RunPixels(run, kTargetWidth, 1);
  for (size_t i = 0; i < texels.size(); ++i) {
    CheckBits(GetBits(texels[i].expected), pixels[i], i);
  }
}

REX_TEST_CASE("One uint4 texture table reads integer views of one, two and four components",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  struct View {
    rex::test::HLSLHostFormat format;
    u32 component_count;
    u32 component_bits;
  };
  constexpr View kViews[] = {
      {rex::test::kHLSLR8Uint, 1, 8},
      {rex::test::kHLSLR16Uint, 1, 16},
      {rex::test::kHLSLR32Uint, 1, 32},
      {rex::test::kHLSLR32G32Uint, 2, 32},
      {rex::test::kHLSLR32G32B32A32Uint, 4, 32},
  };
  constexpr Bits4 kMissingComponents = {0, 0, 0, 1};
  constexpr u32 kTexelCount = rex::test::kViewReadWidth * rex::test::kViewReadHeight;

  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader =
      compiler.Compile(rex::test::kViewReadVertexShader, ShaderContainerType::kVertex);

  HLSLRun run;
  run.vertex_shader = vertex_shader;
  std::vector<Bits4> expected;
  for (u32 view = 0; view < std::size(kViews); ++view) {
    const u32 component_size = kViews[view].component_bits / 8;
    HLSLTexture& texture = run.textures.emplace_back();
    texture.descriptor_index = view;
    texture.format = kViews[view].format;
    texture.width = rex::test::kViewReadWidth;
    texture.height = rex::test::kViewReadHeight;
    std::vector<u8>& bytes = texture.subresources.emplace_back();
    for (u32 texel = 0; texel < kTexelCount; ++texel) {
      Bits4 components = kMissingComponents;
      for (u32 component = 0; component < kViews[view].component_count; ++component) {
        const u32 stored = (0x9E3779B9u * (view * 64 + texel * 4 + component + 1)) >>
                           (32 - kViews[view].component_bits);
        components[component] = stored;
        const size_t at = bytes.size();
        bytes.resize(at + component_size);
        std::memcpy(bytes.data() + at, &stored, component_size);
      }
      expected.push_back(components);
    }
  }
  HLSLDraw& draw = run.draws.emplace_back();
  draw.vertex_count = static_cast<u32>(expected.size());

  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == expected.size());
  std::array<u32, std::size(kViews)> high_bit_count = {};
  for (size_t i = 0; i < expected.size(); ++i) {
    const u32 view = static_cast<u32>(i / kTexelCount);
    INFO(std::format("view {} of {} components of {} bits", view, kViews[view].component_count,
                     kViews[view].component_bits));
    CheckBits(expected[i], vertices[i][1], i);
    high_bit_count[view] += (expected[i][0] >> (kViews[view].component_bits - 1)) & 1;
  }
  for (const u32 count : high_bit_count) {
    CHECK(count != 0);
  }
}

namespace {

using shader_test::ALU;
using shader_test::Exec;
using shader_test::Fixture;
using shader_test::Program;
using shader_test::Sequence;
using shader_test::VtxFetchFields;

constexpr u32 kExportPosition = 62;

/** mov of a float constant or a register into an export. */
ALU MakeExportMov(u32 destination, u32 source, bool is_register) {
  ALU alu;
  alu.vector_opcode = shader_test::ALUVectorOpcode::kMax;
  alu.vector_dest = destination;
  alu.vector_mask = 0b1111;
  alu.export_data = true;
  alu.src1_register = source;
  alu.src2_register = source;
  alu.src1_temp = is_register;
  alu.src2_temp = is_register;
  return alu;
}

}  // namespace

REX_TEST_CASE("An emitted HLSL mov keeps the bits of a constant in both stages",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const ShaderBindingLayout layout = MakeExactLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<Bits4> records = MakeBitPatternRecords();
  const std::vector<u8> shared = MakeSharedConstants(layout);

  Fixture constant_vertex;
  constant_vertex.interpolators = {{ShaderUsage::kTexCoord, 0, 0}, {ShaderUsage::kTexCoord, 1, 1}};
  Program constant_vertex_program;
  constant_vertex_program.Add(Exec(0, 2, Sequence({false, false}), true));
  constant_vertex_program.AddBody(MakeExportMov(0, 0, false));
  constant_vertex_program.AddBody(MakeExportMov(1, 1, false));
  const std::vector<u8> constant_vertex_shader =
      compiler.Compile(rex::test::TranslateHLSL(constant_vertex_program, constant_vertex, layout),
                       ShaderContainerType::kVertex);
  HLSLRun vertex_run;
  vertex_run.vertex_shader = constant_vertex_shader;
  for (size_t i = 0; i < records.size(); ++i) {
    HLSLDraw& draw = vertex_run.draws.emplace_back();
    draw.vertex_constants = {FromBits(records[i]), FromBits(records[(i + 9) % records.size()])};
    draw.shared_constants = shared;
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(vertex_run);
  REQUIRE(vertices.size() == records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    CheckBits(records[i], vertices[i][1], i);
    CheckBits(records[(i + 9) % records.size()], vertices[i][2], i);
  }

  Fixture position_vertex;
  position_vertex.elements = {{ShaderUsage::kPosition, 0, 1}};
  VtxFetchFields fetch;
  fetch.destination = 1;
  Program position_vertex_program;
  position_vertex_program.Add(Exec(0, 2, Sequence({true, false}), true));
  position_vertex_program.AddBody(fetch);
  position_vertex_program.AddBody(MakeExportMov(kExportPosition, 1, true));
  const std::vector<u8> position_vertex_shader =
      compiler.Compile(rex::test::TranslateHLSL(position_vertex_program, position_vertex, layout),
                       ShaderContainerType::kVertex);
  Fixture constant_pixel;
  constant_pixel.vertex = false;
  constant_pixel.pixel_outputs = rex::xenos::kPixelOutputColor0;
  Program constant_pixel_program;
  constant_pixel_program.Add(Exec(0, 1, Sequence({false}), true));
  constant_pixel_program.AddBody(MakeExportMov(0, 0, false));
  const std::vector<u8> constant_pixel_shader =
      compiler.Compile(rex::test::TranslateHLSL(constant_pixel_program, constant_pixel, layout),
                       ShaderContainerType::kPixel);
  HLSLRun pixel_run;
  pixel_run.vertex_shader = position_vertex_shader;
  pixel_run.pixel_shader = constant_pixel_shader;
  pixel_run.vertex_inputs = {{ShaderUsage::kPosition, 0, 16, MakePixelPositions(records.size())}};
  for (size_t i = 0; i < records.size(); ++i) {
    HLSLDraw& draw = pixel_run.draws.emplace_back();
    draw.pixel_constants = {FromBits(records[i])};
    draw.shared_constants = shared;
    draw.first_vertex = static_cast<u32>(i);
  }
  const std::vector<Float4> pixels = device.RunPixels(pixel_run, kTargetWidth, 1);
  for (size_t i = 0; i < records.size(); ++i) {
    CheckBits(records[i], pixels[i], i);
  }

#if REX_PLATFORM_WIN32
  std::vector<rex::test::WARPDraw> dxbc_draws(records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    dxbc_draws[i].constants[0] = FromBits(records[i]);
  }
  const std::vector<Float4> dxbc_pixels =
      rex::test::RunDXBCPixels(device, constant_pixel_program.Words(), dxbc_draws);
  REQUIRE(dxbc_pixels.size() == records.size());
  u32 checked = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    checked += CheckOtherBits(records[i], dxbc_pixels[i], i, IsHostOperationDependent);
  }
  CHECK(checked == 4 * 12);
#endif
}
