/**
 * @file        tests/unit/gpu/hlsl_execution_sampler_test.cpp
 * @brief       The float views and the samplers of the HLSL harness, read by shaders of the test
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
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/console_view.h"
#include "gpu/hlsl_device.h"
#include "gpu/xenos/texture_border_color.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
using rex::u8;
using rex::test::ConsoleLevel;
using rex::test::ConsoleTexture;
using rex::test::Float4;
using rex::test::HLSLCompiler;
using rex::test::HLSLDevice;
using rex::test::HLSLRun;
using rex::test::HLSLSampler;
using rex::test::HLSLTexture;
using rex::test::HLSLViewDimension;
using rex::xenos::BorderColor;
using rex::xenos::ClampMode;
using rex::xenos::Endian;
using rex::xenos::ShaderContainerType;
using rex::xenos::TextureFetch;
using rex::xenos::TextureFilter;
using rex::xenos::TextureFormat;
using rex::xenos::TextureSign;

/** The largest difference of a result that no filter weight rounds, as in the run-time tests. */
constexpr f32 kExactMargin = 1.0f / (1 << 22);

/** The mips of the textures of the heap case. */
constexpr u32 kMipCount = 3;
/** The size of level 0 of the textures of the heap case. */
constexpr u32 kSize = 8;

/** The inputs of the pixel block of one case, as the shaders below read them. */
struct SampleCase {
  /** The coordinate and the LOD of SampleLevel. */
  Float4 coordinate = {};
  /** The gradient along x, and the index of the result or of the texture. */
  Float4 horizontal = {};
  /** The gradient along y, and the index of the sampler. */
  Float4 vertical = {};
};

constexpr const char* kFullscreenVertexShader = R"(
float4 main(uint index : SV_VertexID) : SV_Position
{
    float2 corner = float2((index << 1u) & 2u, index & 2u);
    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)";

/** The declarations and the inputs that every pixel shader of this file starts with. */
constexpr const char* kSampleShaderHead = R"(
#include "stage_constants.hlsli"

#ifndef __METAL_VERSION__

#ifdef __spirv__
#define TEST_BINDING(number, group) [[vk::binding(number, group)]]
#else
#define TEST_BINDING(number, group)
#endif

TEST_BINDING(0, 0) Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
TEST_BINDING(0, 1) Texture3D<float4> g_Texture3DDescriptorHeap[] : register(t0, space1);
TEST_BINDING(0, 2) TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space2);
TEST_BINDING(1, 1) Texture2DArray<float4> g_Texture2DArrayDescriptorHeap[] : register(t0, space4);
TEST_BINDING(0, 3) SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);
TEST_BINDING(1, 0) Texture2D<uint4> g_ExactTexture2DDescriptorHeap[] : register(t0, space5);

#endif
)";

/**
 * Every sample of every heap, and a load of an integer view. The pixel block of a case reads the
 * coordinate at its first pixel and steps by the gradients, so the derivatives are the gradients.
 */
constexpr const char* kHeapShader = R"(
float4 main(float4 position : SV_Position) : SV_Target0
{
    uint2 pixel = uint2(position.xy);
    uint index = pixel.x / 2u;
    float4 a = asfloat(readPixelConstant(index * 3u));
    float4 b = asfloat(readPixelConstant(index * 3u + 1u));
    float4 c = asfloat(readPixelConstant(index * 3u + 2u));
    float3 p = a.xyz + float(pixel.x & 1u) * b.xyz + float(pixel.y) * c.xyz;
    SamplerState s = g_SamplerDescriptorHeap[0];
    float4 results[13] = {
        g_Texture2DDescriptorHeap[0].Sample(s, p.xy),
        g_Texture2DDescriptorHeap[0].SampleLevel(s, p.xy, a.w),
        g_Texture2DDescriptorHeap[0].SampleGrad(s, p.xy, b.xy, c.xy),
        g_Texture3DDescriptorHeap[1].Sample(s, p),
        g_Texture3DDescriptorHeap[1].SampleLevel(s, p, a.w),
        g_Texture3DDescriptorHeap[1].SampleGrad(s, p, b.xyz, c.xyz),
        g_TextureCubeDescriptorHeap[2].Sample(s, p),
        g_TextureCubeDescriptorHeap[2].SampleLevel(s, p, a.w),
        g_TextureCubeDescriptorHeap[2].SampleGrad(s, p, b.xyz, c.xyz),
        g_Texture2DArrayDescriptorHeap[3].Sample(s, p),
        g_Texture2DArrayDescriptorHeap[3].SampleLevel(s, p, a.w),
        g_Texture2DArrayDescriptorHeap[3].SampleGrad(s, p, b.xy, c.xy),
        float4(g_ExactTexture2DDescriptorHeap[0].Load(int3(0, 0, 0)))};
    return results[uint(b.w)];
}
)";

/** A SampleLevel of a 2D texture with the texture and the sampler of the case. */
constexpr const char* kLevelShader = R"(
float4 main(float4 position : SV_Position) : SV_Target0
{
    uint index = uint(position.x) / 2u;
    float4 a = asfloat(readPixelConstant(index * 3u));
    uint texture = uint(asfloat(readPixelConstant(index * 3u + 1u)).w);
    uint sampler = uint(asfloat(readPixelConstant(index * 3u + 2u)).w);
    return g_Texture2DDescriptorHeap[NonUniformResourceIndex(texture)].SampleLevel(
        g_SamplerDescriptorHeap[NonUniformResourceIndex(sampler)], a.xy, a.w);
}
)";

/** Draws the cases in one target, a block of 2 by 2 pixels for each, and returns their results. */
class SampleRunner {
 public:
  SampleRunner()
      : layout_(rex::xenos::MakeReferenceLayout()), device_(layout_), compiler_(layout_) {
    vertex_shader_ = compiler_.Compile(kFullscreenVertexShader, ShaderContainerType::kVertex);
  }

  HLSLDevice& GetDevice() { return device_; }

  std::vector<Float4> Run(const char* body, std::vector<HLSLTexture> textures,
                          std::vector<HLSLSampler> samplers, std::span<const SampleCase> cases) {
    const std::vector<u8> pixel_shader =
        compiler_.Compile(std::string(kSampleShaderHead) + body, ShaderContainerType::kPixel);
    HLSLRun run;
    run.vertex_shader = vertex_shader_;
    run.pixel_shader = pixel_shader;
    run.topology = rex::test::HLSLTopology::kTriangleList;
    run.textures = std::move(textures);
    run.samplers = std::move(samplers);
    rex::test::HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = 3;
    draw.shared_constants = rex::test::HLSLSharedConstants(layout_).GetBytes();
    for (const SampleCase& sample : cases) {
      draw.pixel_constants.insert(draw.pixel_constants.end(),
                                  {sample.coordinate, sample.horizontal, sample.vertical});
    }
    const u32 width = static_cast<u32>(2 * cases.size());
    const std::vector<Float4> pixels = device_.RunPixels(run, width, 2);
    std::vector<Float4> results(cases.size());
    for (size_t i = 0; i < cases.size(); ++i) {
      results[i] = pixels[2 * i];
    }
    return results;
  }

 private:
  rex::xenos::ShaderBindingLayout layout_;
  HLSLDevice device_;
  HLSLCompiler compiler_;
  std::vector<u8> vertex_shader_;
};

void CheckResult(const Float4& expected, const Float4& actual, f32 margin) {
  for (u32 component = 0; component < 4; ++component) {
    INFO(std::format("component {} expected {} actual {}", component, expected[component],
                     actual[component]));
    CHECK(std::abs(expected[component] - actual[component]) <= margin);
  }
}

/** The color of one level of one layer or face of a texture of the heap case. */
std::array<u8, 4> GetHeapColor(u32 heap, u32 layer, u32 level) {
  return {static_cast<u8>(10 + 60 * heap), static_cast<u8>(30 * layer),
          static_cast<u8>(20 + 80 * level), 255};
}

/** A float 8_8_8_8 texture of one heap with a solid color in every level of every layer. */
HLSLTexture MakeHeapTexture(u32 heap, HLSLViewDimension dimension, u32 depth_or_array_size) {
  HLSLTexture texture;
  texture.descriptor_index = heap;
  texture.is_float = true;
  texture.format = rex::test::kHLSLR8G8B8A8Unorm;
  texture.view_dimension = dimension;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = depth_or_array_size;
  texture.mip_count = kMipCount;
  const bool is_3d = dimension == HLSLViewDimension::k3D;
  for (u32 layer = 0; layer < (is_3d ? 1 : depth_or_array_size); ++layer) {
    for (u32 level = 0; level < kMipCount; ++level) {
      const u32 size = kSize >> level;
      const u32 depth = is_3d ? std::max(depth_or_array_size >> level, u32{1}) : 1;
      const std::array<u8, 4> color = GetHeapColor(heap, layer, level);
      std::vector<u8>& bytes = texture.subresources.emplace_back();
      for (u32 texel = 0; texel < size * size * depth; ++texel) {
        bytes.insert(bytes.end(), color.begin(), color.end());
      }
    }
  }
  return texture;
}

/** The fetch constant of a 2D texture of console memory with clamp to edge and point filters. */
TextureFetch MakeFetch(const ConsoleTexture& texture) {
  TextureFetch fetch = {};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.clamp_x = ClampMode::kClampToEdge;
  fetch.clamp_y = ClampMode::kClampToEdge;
  fetch.pitch = texture.pitch / 32;
  fetch.tiled = texture.is_tiled;
  fetch.format = texture.format;
  fetch.endianness = texture.endian;
  // The addresses stand for memory that the test passes on its own.
  fetch.base_address = 1;
  fetch.size_2d.width = texture.width - 1;
  fetch.size_2d.height = texture.height - 1;
  fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  fetch.mip_max_level = texture.highest_level;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.mip_address = 2;
  return fetch;
}

/** The memory of a 2D texture, written one unit at a time. */
struct ConsoleBytes {
  std::vector<u8> base;
  std::vector<u8> mips;

  explicit ConsoleBytes(const ConsoleTexture& texture) : texture_(texture) {
    const rex::xenos::GuestTextureLayout layout = texture.GetLayout();
    base.resize(layout.base.array_layer_stride_bytes);
    mips.resize(layout.mips_total_extent_bytes);
  }

  void Write(u32 level, u32 x, u32 y, std::span<const u8> unit) {
    const ConsoleLevel place = rex::test::FindConsoleLevel(texture_, texture_.GetLayout(), level);
    std::vector<u8>& memory = place.is_in_base ? base : mips;
    const size_t offset = place.offset + size_t{place.y + y} * place.row_pitch_bytes +
                          size_t{place.x + x} * unit.size();
    REQUIRE(offset + unit.size() <= memory.size());
    std::memcpy(memory.data() + offset, unit.data(), unit.size());
  }

 private:
  ConsoleTexture texture_;
};

/** A case that reads level `level` of a 2D texture at a normalized coordinate. */
SampleCase MakeLevelCase(u32 texture, u32 sampler, f32 u, f32 v, f32 level = 0.0f) {
  return {{u, v, 0.0f, level},
          {0.0f, 0.0f, 0.0f, static_cast<f32>(texture)},
          {0.0f, 0.0f, 0.0f, static_cast<f32>(sampler)}};
}

/**
 * Checks samplers of fetch constants with every clamp mode, with border colors and with a linear
 * filter on a row of four texels.
 *
 * @param color_count The border colors from 0. The first two are black and white, which every host
 *     has, and the next two are the blacks of the video formats.
 */
void CheckClampAndBorderSamplers(u32 color_count) {
  constexpr std::array<u8, 4> kReds = {40, 80, 120, 160};
  ConsoleTexture texture;
  texture.width = static_cast<u32>(kReds.size());
  ConsoleBytes memory(texture);
  for (u32 x = 0; x < kReds.size(); ++x) {
    const std::array<u8, 4> texel = {kReds[x], 0, 0, 255};
    memory.Write(0, x, 0, texel);
  }
  const std::vector<HLSLTexture> textures = {
      rex::test::MakeConsoleHostView(0, texture, memory.base, memory.mips, MakeFetch(texture))};

  std::vector<HLSLSampler> samplers;
  std::vector<SampleCase> cases;
  std::vector<Float4> expected;
  std::vector<f32> margins;
  const auto add = [&](const TextureFetch& fetch, f32 u, const Float4& value, f32 margin) {
    const u32 sampler = static_cast<u32>(samplers.size());
    samplers.push_back(rex::test::MakeConsoleSampler(sampler, fetch));
    cases.push_back(MakeLevelCase(0, sampler, u, 0.5f));
    expected.push_back(value);
    margins.push_back(margin);
  };
  const auto red = [](u8 value) {
    return Float4{static_cast<f32>(value) / 255.0f, 0.0f, 0.0f, 1.0f};
  };

  // The centers of texels 4 and -2.
  constexpr f32 kAbove = 4.5f / 4;
  constexpr f32 kBelow = -1.5f / 4;
  struct Clamp {
    ClampMode mode;
    Float4 above;
    Float4 below;
  };
  const Float4 border = {0.0f, 0.0f, 0.0f, 0.0f};
  const std::array<Clamp, 8> clamps = {{
      {ClampMode::kRepeat, red(40), red(120)},
      {ClampMode::kMirroredRepeat, red(160), red(80)},
      {ClampMode::kClampToEdge, red(160), red(40)},
      {ClampMode::kMirrorClampToEdge, red(160), red(80)},
      {ClampMode::kClampToHalfway, border, border},
      {ClampMode::kMirrorClampToHalfway, border, border},
      {ClampMode::kClampToBorder, border, border},
      {ClampMode::kMirrorClampToBorder, border, border},
  }};
  for (const Clamp& clamp : clamps) {
    TextureFetch fetch = MakeFetch(texture);
    fetch.clamp_x = clamp.mode;
    add(fetch, kAbove, clamp.above, kExactMargin);
    add(fetch, kBelow, clamp.below, kExactMargin);
  }

  // A device may hold a border color in the precision of the texture format.
  constexpr f32 kBorderMargin = 1.0f / 255;
  for (u32 color = 0; color < color_count; ++color) {
    TextureFetch fetch = MakeFetch(texture);
    fetch.clamp_x = ClampMode::kClampToBorder;
    fetch.border_color = static_cast<BorderColor>(color);
    add(fetch, kAbove, rex::gpu::GetTextureBorderColor(fetch.border_color, false), kBorderMargin);
  }
  TextureFetch white_w = MakeFetch(texture);
  white_w.clamp_x = ClampMode::kClampToBorder;
  white_w.force_bc_w_to_max = 1;
  add(white_w, kAbove, {0.0f, 0.0f, 0.0f, 1.0f}, kBorderMargin);

  SampleRunner runner;
  // Halfway between texels 1 and 2, with a weight in the subtexel precision of the device.
  TextureFetch linear = MakeFetch(texture);
  linear.mag_filter = TextureFilter::kLinear;
  linear.min_filter = TextureFilter::kLinear;
  const f32 weight_step =
      1.0f / static_cast<f32>(u32{1} << runner.GetDevice().GetSubtexelPrecisionBits());
  add(linear, 0.5f, red(100), (40 / 255.0f) * weight_step + kExactMargin);

  const std::vector<Float4> results =
      runner.Run(kLevelShader, textures, std::move(samplers), cases);
  for (size_t i = 0; i < results.size(); ++i) {
    CAPTURE(i);
    CheckResult(expected[i], results[i], margins[i]);
  }
}

}  // namespace

REX_TEST_CASE("The HLSL harness samples every float heap beside an integer view",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  SampleRunner runner;
  WARN(runner.GetDevice().GetDescription());

  HLSLTexture integer;
  integer.subresources = {{7, 8, 9, 10}};
  std::vector<HLSLTexture> textures = {integer, MakeHeapTexture(0, HLSLViewDimension::k2D, 1),
                                       MakeHeapTexture(1, HLSLViewDimension::k3D, kSize),
                                       MakeHeapTexture(2, HLSLViewDimension::kCube, 6),
                                       MakeHeapTexture(3, HLSLViewDimension::k2DArray, 2)};

  // Level 1 of each heap, by an explicit level and by gradients of 2 texels of level 0.
  constexpr f32 kStep = 2.0f / kSize;
  constexpr std::array<Float4, 4> kCoordinates = {{{0.3125f, 0.3125f, 0.0f, 1.0f},
                                                   {0.3125f, 0.3125f, 0.3125f, 1.0f},
                                                   {1.0f, 0.1f, 0.1f, 1.0f},
                                                   {0.3125f, 0.3125f, 1.0f, 1.0f}}};
  // A face coordinate of a cube is half of the direction over its major axis.
  constexpr std::array<Float4, 4> kHorizontal = {{{kStep, 0.0f, 0.0f, 0.0f},
                                                  {kStep, 0.0f, 0.0f, 0.0f},
                                                  {0.0f, 0.0f, 2.0f * kStep, 0.0f},
                                                  {kStep, 0.0f, 0.0f, 0.0f}}};
  constexpr std::array<Float4, 4> kVertical = {{{0.0f, kStep, 0.0f, 0.0f},
                                                {0.0f, kStep, 0.0f, 0.0f},
                                                {0.0f, 2.0f * kStep, 0.0f, 0.0f},
                                                {0.0f, kStep, 0.0f, 0.0f}}};
  std::vector<SampleCase> cases;
  for (u32 heap = 0; heap < 4; ++heap) {
    for (u32 method = 0; method < 3; ++method) {
      SampleCase& sample = cases.emplace_back();
      sample.coordinate = kCoordinates[heap];
      sample.horizontal = kHorizontal[heap];
      sample.horizontal[3] = static_cast<f32>(heap * 3 + method);
      sample.vertical = kVertical[heap];
    }
  }
  SampleCase& load = cases.emplace_back();
  load.horizontal[3] = 12.0f;

  const std::vector<Float4> results =
      runner.Run(kHeapShader, std::move(textures), {HLSLSampler{}}, cases);
  // The cube reads face +X and the array reads layer 1.
  constexpr std::array<u32, 4> kLayers = {0, 0, 0, 1};
  for (u32 i = 0; i < 12; ++i) {
    CAPTURE(i);
    const std::array<u8, 4> color = GetHeapColor(i / 3, kLayers[i / 3], 1);
    Float4 expected = {};
    std::ranges::transform(color, expected.begin(),
                           [](u8 value) { return static_cast<f32>(value) / 255.0f; });
    CheckResult(expected, results[i], kExactMargin);
  }
  CheckResult({7.0f, 8.0f, 9.0f, 10.0f}, results[12], 0.0f);
}

REX_TEST_CASE("The HLSL harness builds float views of console memory in the host formats",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kWidth = 8;
  constexpr u32 kHeight = 4;
  struct View {
    TextureFormat format;
    TextureSign sign;
    Endian endian;
    std::vector<u8> unit;
    u32 texel_x;
    u32 texel_y;
    Float4 expected;
  };
  // Red and blue 5_6_5 endpoints, and index 1 for texel 1.
  const std::vector<u8> dxt1 = {0x00, 0xF8, 0x1F, 0x00, 0x04, 0x00, 0x00, 0x00};
  // x 8, y 21 and z 31 of a 5_6_5 texel, x in the low bits.
  constexpr u16 kPacked = 8 | 21 << 5 | 31 << 11;
  const std::vector<View> views = {
      {TextureFormat::k_8_8_8_8,
       TextureSign::kUnsigned,
       Endian::kNone,
       {10, 20, 30, 40},
       1,
       2,
       {10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 40 / 255.0f}},
      {TextureFormat::k_8_8_8_8,
       TextureSign::kSigned,
       Endian::kNone,
       {0x7F, 0x81, 0x40, 0x80},
       1,
       2,
       {1.0f, -1.0f, 64 / 127.0f, -1.0f}},
      {TextureFormat::k_8_8_8_8,
       TextureSign::kGamma,
       Endian::kNone,
       {10, 20, 30, 40},
       1,
       2,
       {10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 40 / 255.0f}},
      {TextureFormat::k_5_6_5,
       TextureSign::kUnsigned,
       Endian::kNone,
       {static_cast<u8>(kPacked & 0xFF), static_cast<u8>(kPacked >> 8)},
       1,
       2,
       {8 / 31.0f, 21 / 63.0f, 1.0f, 8 / 31.0f}},
      // 1, -2, 0.5 and exponent 31, big endian.
      {TextureFormat::k_16_16_16_16_FLOAT,
       TextureSign::kUnsigned,
       Endian::k8in16,
       {0x3C, 0x00, 0xC0, 0x00, 0x38, 0x00, 0x7C, 0x00},
       1,
       2,
       {1.0f, -2.0f, 0.5f, 65504.0f}},
      {TextureFormat::k_32_FLOAT,
       TextureSign::kUnsigned,
       Endian::kNone,
       {0x00, 0x00, 0xC0, 0x3F},
       1,
       2,
       {1.5f, 1.5f, 1.5f, 1.5f}},
      {TextureFormat::k_DXT1,
       TextureSign::kUnsigned,
       Endian::kNone,
       dxt1,
       0,
       0,
       {1.0f, 0.0f, 0.0f, 1.0f}},
      {TextureFormat::k_DXT1,
       TextureSign::kUnsigned,
       Endian::kNone,
       dxt1,
       1,
       0,
       {0.0f, 0.0f, 1.0f, 1.0f}},
  };

  std::vector<HLSLTexture> textures;
  std::vector<HLSLSampler> samplers;
  std::vector<SampleCase> cases;
  for (u32 i = 0; i < views.size(); ++i) {
    const View& view = views[i];
    ConsoleTexture texture;
    texture.format = view.format;
    texture.endian = view.endian;
    texture.width = kWidth;
    texture.height = kHeight;
    ConsoleBytes memory(texture);
    const bool is_block = view.format == TextureFormat::k_DXT1;
    memory.Write(0, is_block ? 0 : view.texel_x, is_block ? 0 : view.texel_y, view.unit);
    TextureFetch fetch = MakeFetch(texture);
    fetch.sign_x = view.sign;
    fetch.sign_y = view.sign;
    fetch.sign_z = view.sign;
    fetch.sign_w = view.sign;
    textures.push_back(rex::test::MakeConsoleHostView(i, texture, memory.base, memory.mips, fetch));
    samplers.push_back(rex::test::MakeConsoleSampler(i, fetch));
    cases.push_back(MakeLevelCase(i, i, (static_cast<f32>(view.texel_x) + 0.5f) / kWidth,
                                  (static_cast<f32>(view.texel_y) + 0.5f) / kHeight));
  }

  SampleRunner runner;
  const std::vector<Float4> results =
      runner.Run(kLevelShader, std::move(textures), std::move(samplers), cases);
  const bool is_llvmpipe =
      runner.GetDevice().GetDescription().find("llvmpipe") != std::string::npos;
  for (u32 i = 0; i < views.size(); ++i) {
    CAPTURE(i);
    Float4 expected = views[i].expected;
    if (is_llvmpipe && views[i].format == TextureFormat::k_5_6_5) {
      constexpr std::array<u32, 4> kBits = {5, 6, 5, 5};
      for (u32 c = 0; c < 4; ++c) {
        expected[c] = rex::test::ReplicateTo8Bits(expected[c], kBits[c]);
      }
    }
    CheckResult(expected, results[i], kExactMargin);
  }
}

REX_TEST_CASE(
    "The HLSL harness samplers follow the clamp modes and border colors of a fetch constant",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckClampAndBorderSamplers(4);
}

REX_TEST_CASE(
    "The HLSL harness samplers follow the clamp modes and the black and white border colors",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckClampAndBorderSamplers(2);
}

REX_TEST_CASE("The HLSL harness sampler of a fetch constant reads no level below its mip limit",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr std::array<u8, kMipCount> kReds = {50, 100, 150};
  ConsoleTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.highest_level = kMipCount - 1;
  ConsoleBytes memory(texture);
  for (u32 level = 0; level < kMipCount; ++level) {
    const std::array<u8, 4> texel = {kReds[level], 0, 0, 255};
    for (u32 y = 0; y < kSize >> level; ++y) {
      for (u32 x = 0; x < kSize >> level; ++x) {
        memory.Write(level, x, y, texel);
      }
    }
  }
  TextureFetch fetch = MakeFetch(texture);
  fetch.mip_min_level = 1;
  const std::vector<HLSLTexture> textures = {
      rex::test::MakeConsoleHostView(0, texture, memory.base, memory.mips, fetch)};
  const std::vector<SampleCase> cases = {MakeLevelCase(0, 0, 0.5f, 0.5f, 0.0f),
                                         MakeLevelCase(0, 0, 0.5f, 0.5f, 1.0f),
                                         MakeLevelCase(0, 0, 0.5f, 0.5f, 2.0f)};
  SampleRunner runner;
  const std::vector<Float4> results =
      runner.Run(kLevelShader, textures, {rex::test::MakeConsoleSampler(0, fetch)}, cases);
  // The levels below, at and above the lowest mip limit.
  constexpr std::array<u32, 3> kLevels = {1, 1, 2};
  for (u32 i = 0; i < kLevels.size(); ++i) {
    CAPTURE(i);
    CheckResult({static_cast<f32>(kReds[kLevels[i]]) / 255.0f, 0.0f, 0.0f, 1.0f}, results[i],
                kExactMargin);
  }
}
