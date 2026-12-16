/**
 * @file        tests/unit/gpu/dxbc_execution_test.cpp
 * @brief       Results of translated DXBC pixel shaders on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "alu_precision_scope.h"
#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "fake_title_context.h"
#include "float16_extended_range_scope.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/host_render_target_color.h"
#include "gpu/xenos/interlock_fixed_blend.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "gpu/xenos/pipeline/shader/vertex_fetch_code.h"
#include "gpu/xenos/texture_border_color_frac.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_register_gradient_aniso.h"
#include "gpu/xenos/texture_tri_clamp.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPDraw;
using rex::test::WARPTexture;
using rex::xenos::ClampMode;
using rex::xenos::DataDimension;
using rex::xenos::FetchOpDimension;
using rex::xenos::TextureFetch;
using rex::xenos::TextureFilter;
namespace corpus = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;
using Vector = ucode::AluVectorOpcode;
using Scalar = ucode::AluScalarOpcode;

constexpr u32 kColor0 = std::to_underlying(ucode::ExportRegister::kPSColor0);
constexpr f32 kInf = std::numeric_limits<f32>::infinity();
constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** The register the parameter generator writes the pixel position to. */
constexpr u32 kParamGenRegister = 2;

struct Options {
  bool param_gen = false;
  u32 scale = 1;
  u32 interpolator_mask = 0;
  rex::gpu::DXBCOptions dxbc;
  bool fetch_2d_as_3d_modification = false;
  u32 texture_fetch_variant = 0;
  u32 flat_interpolators = 0;
  /** Required with interpolators. */
  std::vector<rex::u8> vertex_shader;
};

std::vector<std::vector<Float4>> Draw(WARPDevice& device, const std::vector<u32>& words,
                                      const std::vector<WARPDraw>& draws, u32 width = 1,
                                      u32 height = 1, const WARPTexture* texture = nullptr,
                                      const Options& options = {}) {
  XenosOwner settings;
  rex::test::PreparedDXBC prepared(
      words, rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel.interpolator_mask = options.interpolator_mask;
        modification.pixel.fetch_2d_as_3d = options.fetch_2d_as_3d_modification;
        modification.pixel_rtv.texture_fetch_variant = options.texture_fetch_variant;
        if (options.param_gen) {
          modification.SetParamGenInterpolator(kParamGenRegister);
        }
        modification.SetFlatInterpolators(options.flat_interpolators);
      },
      options.scale, options.dxbc);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  return device.Run(prepared.Bytes(), prepared.Shader(), draws, width, height, texture,
                    options.vertex_shader);
}

/** mov dest, c<constant>. */
corpus::Instruction LoadConstant(u32 dest, u32 constant) {
  return corpus::Alu(Vector::kMax, dest, false, 0b1111, {constant, false}, {constant, false},
                     {0, true});
}

/** Sets the swizzle of source 1, 2 or 3, each component relative to its own lane. */
void SetSwizzle(corpus::Instruction& instruction, u32 source, u32 swizzle) {
  instruction.words[1] |= swizzle << (8 * (3 - source));
}

class ColorSink : public rex::gpu::ShaderInterpreter::ExportSink {
 public:
  void Export(ucode::ExportRegister export_register, const f32* value, u32 value_mask) override {
    if (export_register != ucode::ExportRegister::kPSColor0) {
      return;
    }
    for (u32 i = 0; i < 4; ++i) {
      if (value_mask & (1 << i)) {
        color[i] = value[i];
      }
    }
  }
  Float4 color = {};
};

Float4 Interpret(const std::vector<u32>& words, const WARPDraw& draw) {
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  for (u32 i = 0; i < draw.constants.size() * 4; ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_256_X) + i] =
        std::bit_cast<u32>(draw.constants[i / 4][i % 4]);
  }
  rex::xenos::reg::SQ_PS_CONST constants{};
  constants.base = 256;
  constants.size = 255;
  (*registers)[rex::xenos::Register::SQ_PS_CONST] = constants.value;
  for (u32 i = 0; i < sizeof(draw.fetch) / sizeof(u32); ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) + i] =
        reinterpret_cast<const u32*>(&draw.fetch)[i];
  }
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 64 * 4, 0.0f);
  ColorSink sink;
  interpreter.SetExportSink(&sink);
  interpreter.SetShader(rex::xenos::ShaderType::kPixel, words.data());
  interpreter.Execute();
  return sink.color;
}

/** Equal bits, or both NaN. */
bool SameFloat(f32 a, f32 b) {
  return std::bit_cast<u32>(a) == std::bit_cast<u32>(b) || (std::isnan(a) && std::isnan(b));
}

void CheckLikeInterpreter(WARPDevice& device, const std::vector<u32>& words,
                          const std::vector<WARPDraw>& draws) {
  const auto results = Draw(device, words, draws);
  for (size_t i = 0; i < draws.size(); ++i) {
    const Float4 expected = Interpret(words, draws[i]);
    const Float4& actual = results[i][0];
    CAPTURE(i, draws[i].constants[0], draws[i].constants[1], expected, actual);
    for (u32 j = 0; j < 4; ++j) {
      CAPTURE(j);
      CHECK(SameFloat(expected[j], actual[j]));
    }
  }
}

/** Values where the rules of the comparisons and the multiplication differ. */
constexpr f32 kSpecialValues[] = {0.0f, -0.0f, 1.0f,    -1.5f,    2.0f,           FLT_MIN,
                                  kInf, -kInf, FLT_MAX, -FLT_MAX, FLT_MAX / 2.0f, kNaN};

std::vector<WARPDraw> SpecialDraws(u32 count) {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(1);
  std::vector<WARPDraw> draws(count);
  for (WARPDraw& draw : draws) {
    for (Float4& constant : draw.constants) {
      for (f32& value : constant) {
        value = kSpecialValues[random() % std::size(kSpecialValues)];
      }
    }
  }
  return draws;
}

/** mad r0.xyz, r2.xyx, c1, c0, the coordinates from the pixel position, with steps of c1. */
corpus::Instruction CoordinatesFromPosition() {
  corpus::Instruction instruction = corpus::Alu(Vector::kMad, 0, false, 0b0111,
                                                {kParamGenRegister, true}, {1, false}, {0, false});
  SetSwizzle(instruction, 1, 0b10'00'00);
  return instruction;
}

constexpr u32 FilterBits(TextureFilter filter) {
  return std::to_underlying(filter);
}

struct FetchOptions {
  ucode::FetchOpcode opcode = ucode::FetchOpcode::kTextureFetch;
  FetchOpDimension dimension = FetchOpDimension::k2D;
  TextureFilter mag_filter = TextureFilter::kUseFetchConst;
  TextureFilter min_filter = TextureFilter::kUseFetchConst;
  TextureFilter mip_filter = TextureFilter::kUseFetchConst;
  TextureFilter vol_mag_filter = TextureFilter::kUseFetchConst;
  TextureFilter vol_min_filter = TextureFilter::kUseFetchConst;
  bool unnormalized = false;
  bool use_computed_lod = true;
  bool use_register_gradients = false;
  /** In 1/2 texel steps. */
  i32 offset = 0;
};

/** A fetch of r1 from r0 with tf0. */
corpus::Instruction Fetch(const FetchOptions& options) {
  corpus::Instruction fetch = corpus::TextureFetch2D(1, 0, 0);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) | std::to_underlying(options.opcode) |
                   (u32{options.unnormalized} << 25);
  fetch.words[1] =
      (fetch.words[1] & ~((u32{0b1111} << 24) | (u32{1} << 28) | (0b111111 << 12))) |
      (FilterBits(options.mag_filter) << 12) | (FilterBits(options.min_filter) << 14) |
      (FilterBits(options.mip_filter) << 16) | (FilterBits(options.vol_mag_filter) << 24) |
      (FilterBits(options.vol_min_filter) << 26) | (u32{options.use_computed_lod} << 28);
  const u32 offset = static_cast<u32>(options.offset) & 0b11111;
  fetch.words[2] = u32{options.use_register_gradients} |
                   (std::to_underlying(rex::xenos::SampleLocation::kCenter) << 1) |
                   (std::to_underlying(options.dimension) << 14) | (offset << 16) | (offset << 21) |
                   (offset << 26);
  return fetch;
}

/** setGradientH or setGradientV from a register. */
corpus::Instruction SetGradients(ucode::FetchOpcode opcode, u32 source) {
  corpus::Instruction instruction = corpus::TextureFetch2D(0, source, 0);
  instruction.words[0] = (instruction.words[0] & ~u32{0b11111}) | std::to_underlying(opcode);
  instruction.words[1] = (instruction.words[1] & ~u32{0xFFF}) | 0b111'111'111'111;
  return instruction;
}

TextureFetch MakeFetch(u32 width, u32 height) {
  TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
  fetch.dimension = DataDimension::k2DOrStacked;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.swizzle = 0b011'010'001'000;
  fetch.clamp_x = ClampMode::kClampToEdge;
  fetch.clamp_y = ClampMode::kClampToEdge;
  return fetch;
}

}  // namespace

REX_TEST_CASE("DXBC max4 gives the interpreter's results", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  CheckLikeInterpreter(device,
                       corpus::AssembleExecs({LoadConstant(0, 0),
                                              corpus::Alu(Vector::kMax4, 1, false, 0b1111,
                                                          {0, true}, {0, true}, {0, true}),
                                              corpus::Export(kColor0, 1)}),
                       SpecialDraws(256));
}

REX_TEST_CASE("DXBC cube doubles the major axis like the interpreter",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // cube r1, r0.zzxy, r0.yxzz, which the D3D compiler always writes.
  corpus::Instruction cube =
      corpus::Alu(Vector::kCube, 1, false, 0b1111, {0, true}, {0, true}, {0, true});
  SetSwizzle(cube, 1, 0b10'10'01'10);
  SetSwizzle(cube, 2, 0b11'00'11'01);
  const std::vector<u32> words =
      corpus::AssembleExecs({LoadConstant(0, 0), cube, corpus::Export(kColor0, 1)});
  std::vector<WARPDraw> draws;
  // Only the lane of the major axis is special, as the order of NaNs is not the point here.
  for (u32 axis = 0; axis < 3; ++axis) {
    for (f32 value : {0.0f, -0.0f, 1.5f, -1.5f, FLT_MAX, -FLT_MAX, FLT_MAX / 2.0f, kInf, -kInf}) {
      WARPDraw draw;
      draw.constants[0] = {};
      if (value != 0.0f) {
        draw.constants[0] = {0.25f, -0.5f, 0.125f, 0.0f};
      }
      draw.constants[0][axis] = value;
      draws.push_back(draw);
    }
  }
  const auto results = Draw(device, words, draws);
  for (size_t i = 0; i < draws.size(); ++i) {
    const Float4 expected = Interpret(words, draws[i]);
    CAPTURE(draws[i].constants[0], expected, results[i][0]);
    CHECK(SameFloat(expected[2], results[i][0][2]));
    CHECK(expected[3] == results[i][0][3]);
  }
}

REX_TEST_CASE("DXBC muls_prev2 multiplies when the interpreter does", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // maxs ps, r1.w, r1.x, then muls_prev2 of r0.
  CheckLikeInterpreter(
      device,
      corpus::AssembleExecs(
          {LoadConstant(0, 0), LoadConstant(1, 1),
           corpus::Alu(Vector::kMax, 3, false, 0, {0, true}, {0, true}, {1, true}, Scalar::kMaxs),
           corpus::Alu(Vector::kMax, 3, false, 0, {0, true}, {0, true}, {0, true},
                       Scalar::kMulsPrev2, 3, 0b1111),
           corpus::Export(kColor0, 3)}),
      SpecialDraws(512));
}

REX_TEST_CASE("DXBC calls run the subroutine and return", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kCall = std::to_underlying(ucode::ControlFlowOpcode::kCondCall) << 12;
  constexpr u32 kReturn = std::to_underlying(ucode::ControlFlowOpcode::kReturn) << 12;
  constexpr u32 kUnconditional = 1 << 13;
  const corpus::Instruction add_c1 =
      corpus::Alu(Vector::kAdd, 0, false, 0b1111, {0, true}, {1, false}, {0, true});
  const corpus::Instruction double_r0 =
      corpus::Alu(Vector::kAdd, 0, false, 0b1111, {0, true}, {0, true}, {0, true});
  std::vector<WARPDraw> draws(1);
  draws[0].constants[0] = {1.0f, 2.0f, 3.0f, 4.0f};
  draws[0].constants[1] = {0.5f, 0.25f, -1.0f, 8.0f};

  // A return outside a call is skipped. L5, called twice, adds c1 and calls L8, which doubles.
  constexpr u32 kPairs = 5;
  std::vector<u32> words(size_t{kPairs + 6} * 3);
  corpus::WriteExec(words, 0, false, kPairs, 1, 0);
  corpus::WriteControlFlow(words, 1, 0, kReturn);
  corpus::WriteControlFlow(words, 2, 5 | kUnconditional, kCall);
  corpus::WriteControlFlow(words, 3, 5 | kUnconditional, kCall);
  corpus::WriteExec(words, 4, true, kPairs + 1, 1, 0);
  corpus::WriteExec(words, 5, false, kPairs + 2, 1, 0);
  corpus::WriteControlFlow(words, 6, 8 | kUnconditional, kCall);
  corpus::WriteControlFlow(words, 7, 0, kReturn);
  corpus::WriteExec(words, 8, false, kPairs + 3, 1, 0);
  corpus::WriteControlFlow(words, 9, 0, kReturn);
  const corpus::Instruction instructions[] = {LoadConstant(0, 0), corpus::Export(kColor0, 0),
                                              add_c1, double_r0};
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              words.begin() + static_cast<std::ptrdiff_t>(kPairs + i) * 3);
  }
  const Float4 result = Draw(device, words, draws)[0][0];
  CHECK(result == Float4{7.0f, 9.5f, 6.0f, 64.0f});
  CHECK(result == Interpret(words, draws[0]));
}

REX_TEST_CASE("DXBC calls nest up to 4 deep", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kCall = std::to_underlying(ucode::ControlFlowOpcode::kCondCall) << 12;
  constexpr u32 kReturn = std::to_underlying(ucode::ControlFlowOpcode::kReturn) << 12;
  constexpr u32 kUnconditional = 1 << 13;
  // L3 doubles r0 and calls itself. The 5th call is skipped, so 4 calls double it.
  constexpr u32 kPairs = 3;
  std::vector<u32> words(size_t{kPairs + 3} * 3);
  corpus::WriteExec(words, 0, false, kPairs, 1, 0);
  corpus::WriteControlFlow(words, 1, 3 | kUnconditional, kCall);
  corpus::WriteExec(words, 2, true, kPairs + 1, 1, 0);
  corpus::WriteExec(words, 3, false, kPairs + 2, 1, 0);
  corpus::WriteControlFlow(words, 4, 3 | kUnconditional, kCall);
  corpus::WriteControlFlow(words, 5, 0, kReturn);
  const corpus::Instruction instructions[] = {
      LoadConstant(0, 0), corpus::Export(kColor0, 0),
      corpus::Alu(Vector::kAdd, 0, false, 0b1111, {0, true}, {0, true}, {0, true})};
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              words.begin() + static_cast<std::ptrdiff_t>(kPairs + i) * 3);
  }
  std::vector<WARPDraw> draws(1);
  draws[0].constants[0] = {1.0f, 2.0f, 3.0f, 4.0f};
  CHECK(Draw(device, words, draws)[0][0] == Float4{16.0f, 32.0f, 48.0f, 64.0f});
}

REX_TEST_CASE("A DXBC shader exporting memory gets the guest pixel at a higher resolution",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  const std::vector<WARPDraw> draws(1);
  Options options;
  options.param_gen = true;
  options.scale = 3;
  // With the constants 0, eA is invalid and nothing is written.
  std::vector<u32> exporting =
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant, true);
  // The last instruction exports r0, make it the position.
  const corpus::Instruction export_position = corpus::Export(kColor0, kParamGenRegister);
  std::copy(export_position.words.begin(), export_position.words.end(), exporting.end() - 3);
  const auto guest = Draw(device, exporting, draws, 9, 6, nullptr, options)[0];
  const auto host =
      Draw(device, corpus::AssembleExecs({export_position}), draws, 9, 6, nullptr, options)[0];
  for (u32 y = 0; y < 6; ++y) {
    for (u32 x = 0; x < 9; ++x) {
      CAPTURE(x, y);
      CHECK(guest[y * 9 + x][0] == static_cast<f32>(x / 3));
      CHECK(guest[y * 9 + x][1] == static_cast<f32>(y / 3));
      CHECK(std::abs(host[y * 9 + x][0] - static_cast<f32>(x) / 3.0f) < 1e-5f);
    }
  }
}

REX_TEST_CASE("DXBC scales the gradients of each axis by its exponent bias",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  WARPTexture texture;
  texture.width = 64;
  texture.height = 64;
  texture.mip_count = 7;
  texture.linear = true;
  texture.texel = [](u32 mip, u32, u32) {
    const f32 value = static_cast<f32>(mip);
    return Float4{value, value, value, value};
  };
  struct Case {
    i32 h;
    i32 v;
    f32 lod;
  };
  const Case cases[] = {{0, 0, 1.0f}, {2, 0, 3.0f}, {0, 3, 4.0f}, {-1, -1, 0.0f}, {-16, 1, 2.0f}};
  std::vector<WARPDraw> draws;
  for (const Case& c : cases) {
    WARPDraw draw;
    draw.fetch = MakeFetch(64, 64);
    draw.fetch.mip_max_level = 6;
    draw.fetch.grad_exp_adjust_h = c.h;
    draw.fetch.grad_exp_adjust_v = c.v;
    // 2 texels per pixel, in the register gradients too.
    draw.constants[0] = {0.25f, 0.25f, 0.0f, 0.0f};
    draw.constants[1] = {1.0f / 32.0f, 1.0f / 32.0f, 0.0f, 0.0f};
    draw.constants[2] = {1.0f / 32.0f, 0.0f, 0.0f, 0.0f};
    draw.constants[3] = {0.0f, 1.0f / 32.0f, 0.0f, 0.0f};
    draws.push_back(draw);
  }
  Options options;
  options.param_gen = true;
  for (bool use_register_gradients : {false, true}) {
    FetchOptions fetch;
    fetch.use_register_gradients = use_register_gradients;
    std::vector<corpus::Instruction> instructions = {CoordinatesFromPosition()};
    if (use_register_gradients) {
      instructions.push_back(LoadConstant(3, 2));
      instructions.push_back(LoadConstant(4, 3));
      instructions.push_back(SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3));
      instructions.push_back(SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4));
    }
    instructions.push_back(Fetch(fetch));
    instructions.push_back(corpus::Export(kColor0, 1));
    const auto results =
        Draw(device, corpus::AssembleExecs(instructions), draws, 4, 4, &texture, options);
    for (size_t i = 0; i < std::size(cases); ++i) {
      CAPTURE(use_register_gradients, cases[i].h, cases[i].v);
      for (const Float4& pixel : results[i]) {
        CHECK(std::abs(pixel[0] - cases[i].lod) < 0.02f);
      }
    }
  }
}

REX_TEST_CASE("DXBC unnormalized coordinates address the texels of a locked mip",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  WARPTexture texture;
  texture.width = 32;
  texture.height = 16;
  texture.mip_count = 5;
  texture.texel = [](u32 mip, u32 x, u32 y) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(mip), 1.0f};
  };
  FetchOptions fetch;
  fetch.unnormalized = true;
  fetch.use_computed_lod = false;
  const std::vector<u32> words =
      corpus::AssembleExecs({CoordinatesFromPosition(), Fetch(fetch), corpus::Export(kColor0, 1)});
  Options options;
  options.param_gen = true;
  for (u32 mip : {0u, 1u, 2u, 4u}) {
    CAPTURE(mip);
    std::vector<WARPDraw> draws(1);
    draws[0].fetch = MakeFetch(32, 16);
    draws[0].fetch.mip_min_level = mip;
    draws[0].fetch.mip_max_level = mip;
    draws[0].constants[0] = {0.5f, 0.5f, 0.0f, 0.0f};
    draws[0].constants[1] = {1.0f, 1.0f, 0.0f, 0.0f};
    texture.min_lod = texture.max_lod = static_cast<f32>(mip);
    const u32 width = std::min(u32{32} >> mip, u32{16});
    const u32 height = u32{16} >> mip;
    const auto pixels = Draw(device, words, draws, width, height, &texture, options)[0];
    for (u32 y = 0; y < height; ++y) {
      for (u32 x = 0; x < width; ++x) {
        CAPTURE(x, y);
        CHECK(pixels[y * width + x] ==
              Float4{static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(mip), 1.0f});
      }
    }
  }
}

REX_TEST_CASE("DXBC fetches a wide 1D texture from its rows", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  for (u32 width : {5000u, 8192u, 8193u, 20000u}) {
    const u32 rows = (width - 1) / 8192 + 1;
    WARPTexture texture;
    texture.width = std::min(width, u32{8192});
    texture.height = rows;
    texture.texel = [](u32, u32 x, u32 y) {
      const f32 value = static_cast<f32>(y * 8192 + x);
      return Float4{value, value, value, value};
    };
    for (bool unnormalized : {false, true}) {
      FetchOptions fetch;
      fetch.dimension = FetchOpDimension::k1D;
      fetch.unnormalized = unnormalized;
      std::vector<WARPDraw> draws;
      std::vector<u32> texels;
      for (u32 texel : {0u, 1u, 4999u, 8191u, 8192u, 10000u, 16383u, 16384u, 19999u}) {
        if (texel >= width) {
          continue;
        }
        WARPDraw draw;
        draw.fetch = MakeFetch(1, 1);
        draw.fetch.dimension = DataDimension::k1D;
        draw.fetch.dword_2 = width - 1;
        const f32 coordinate = static_cast<f32>(texel) + 0.5f;
        draw.constants[0][0] = unnormalized ? coordinate : coordinate / static_cast<f32>(width);
        draws.push_back(draw);
        texels.push_back(texel);
      }
      const auto results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(width, unnormalized, texels[i]);
        CHECK(results[i][0][0] == static_cast<f32>(texels[i]));
      }
    }
  }
}

REX_TEST_CASE("The gradient of a wide 1D texture in DXBC is of the whole width",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // The mip of the host texture shows the LOD the rows are fetched with.
  WARPTexture texture;
  texture.width = 8192;
  texture.height = 2;
  texture.mip_count = 5;
  texture.linear = true;
  texture.texel = [](u32 mip, u32, u32) {
    const f32 value = static_cast<f32>(mip);
    return Float4{value, value, value, value};
  };
  FetchOptions fetch;
  fetch.dimension = FetchOpDimension::k1D;
  Options options;
  options.param_gen = true;
  std::vector<WARPDraw> draws(1);
  draws[0].fetch = MakeFetch(1, 1);
  draws[0].fetch.dimension = DataDimension::k1D;
  draws[0].fetch.dword_2 = 16384 - 1;
  // 4 texels per pixel, with the 8th pixel in the second row.
  draws[0].constants[0][0] = 0.5f - 8.0f * 4.0f / 16384.0f;
  draws[0].constants[1][0] = 4.0f / 16384.0f;
  const auto pixels = Draw(
      device,
      corpus::AssembleExecs({CoordinatesFromPosition(), Fetch(fetch), corpus::Export(kColor0, 1)}),
      draws, 16, 2, &texture, options)[0];
  for (const Float4& pixel : pixels) {
    CHECK(std::abs(pixel[0] - 2.0f) < 0.02f);
  }
}

REX_TEST_CASE("DXBC getBCF gives the results of the CPU model", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kShaders = 72;
  constexpr u32 kDraws = 48;
  constexpr u32 kSize = 4;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(7);
  const auto below = [&](u32 count) { return static_cast<u32>(random() % count); };
  u32 borders = 0;
  for (u32 shader = 0; shader < kShaders; ++shader) {
    const auto filter = [&] {
      constexpr TextureFilter kFilters[] = {TextureFilter::kPoint, TextureFilter::kLinear,
                                            TextureFilter::kUseFetchConst};
      return kFilters[below(3)];
    };
    const u32 axis_count = 1 + shader % 3;
    FetchOptions options;
    options.opcode = ucode::FetchOpcode::kGetTextureBorderColorFrac;
    options.dimension = axis_count == 1   ? FetchOpDimension::k1D
                        : axis_count == 2 ? FetchOpDimension::k2D
                                          : FetchOpDimension::k3DOrStacked;
    options.mag_filter = filter();
    options.min_filter = filter();
    options.vol_mag_filter = filter();
    options.vol_min_filter = filter();
    options.mip_filter =
        std::array{TextureFilter::kPoint, TextureFilter::kLinear, TextureFilter::kBaseMap,
                   TextureFilter::kUseFetchConst}[below(4)];
    options.unnormalized = below(2);
    options.use_computed_lod = below(2);
    options.offset = static_cast<i32>(below(5)) - 2;

    std::vector<WARPDraw> draws(kDraws);
    for (WARPDraw& draw : draws) {
      TextureFetch& fetch = draw.fetch;
      fetch.dimension = axis_count == 1               ? DataDimension::k1D
                        : axis_count == 3 && below(2) ? DataDimension::k3D
                                                      : DataDimension::k2DOrStacked;
      const u32 size[3] = {1 + below(64), axis_count > 1 ? 1 + below(64) : 1,
                           axis_count > 2 ? 1 + below(32) : 1};
      if (fetch.dimension == DataDimension::k1D) {
        fetch.size_1d.width = size[0] - 1;
      } else if (fetch.dimension == DataDimension::k3D) {
        fetch.size_3d.width = size[0] - 1;
        fetch.size_3d.height = size[1] - 1;
        fetch.size_3d.depth = size[2] - 1;
      } else {
        fetch.size_2d.width = size[0] - 1;
        fetch.size_2d.height = size[1] - 1;
        fetch.size_2d.stack_depth = size[2] - 1;
      }
      fetch.clamp_x = static_cast<ClampMode>(below(8));
      fetch.clamp_y = static_cast<ClampMode>(below(8));
      fetch.clamp_z = static_cast<ClampMode>(below(8));
      fetch.mag_filter = static_cast<TextureFilter>(below(2));
      fetch.min_filter = static_cast<TextureFilter>(below(2));
      fetch.mip_filter = static_cast<TextureFilter>(below(3));
      fetch.vol_mag_filter = below(2);
      fetch.vol_min_filter = below(2);
      fetch.mip_min_level = below(2);
      fetch.mip_max_level = below(6);
      fetch.lod_bias = static_cast<i32>(below(129)) - 64;
      fetch.grad_exp_adjust_h = static_cast<i32>(below(5)) - 2;
      fetch.grad_exp_adjust_v = static_cast<i32>(below(5)) - 2;
      for (u32 i = 0; i < axis_count; ++i) {
        // Multiples of 2^-12, so that every pixel's coordinate is exact.
        const f32 extent = options.unnormalized ? static_cast<f32>(size[i]) : 1.0f;
        const f32 start = (static_cast<f32>(below(4096)) / 4096.0f * 1.5f - 0.25f) * extent;
        draw.constants[0][i] = std::floor(start * 4096.0f) / 4096.0f;
        draw.constants[1][i] =
            (static_cast<f32>(below(257)) - 128.0f) / (options.unnormalized ? 64.0f : 4096.0f);
      }
    }
    Options draw_options;
    draw_options.param_gen = true;
    const auto results = Draw(device,
                              corpus::AssembleExecs({CoordinatesFromPosition(), Fetch(options),
                                                     corpus::Export(kColor0, 1)}),
                              draws, kSize, kSize, nullptr, draw_options);

    rex::gpu::TextureBorderColorFracFetch instr;
    instr.axis_count = axis_count;
    instr.unnormalized_coordinates = options.unnormalized;
    instr.offsets.fill(static_cast<f32>(options.offset) * 0.5f);
    instr.mag_filter = options.mag_filter;
    instr.min_filter = options.min_filter;
    instr.mip_filter = options.mip_filter;
    instr.vol_mag_filter = options.vol_mag_filter;
    instr.vol_min_filter = options.vol_min_filter;
    instr.use_computed_lod = options.use_computed_lod;
    for (u32 i = 0; i < kDraws; ++i) {
      const WARPDraw& draw = draws[i];
      for (u32 pixel = 0; pixel < kSize * kSize; ++pixel) {
        // Z follows X, as the mad swizzles the position.
        const f32 position[3] = {static_cast<f32>(pixel % kSize), static_cast<f32>(pixel / kSize),
                                 static_cast<f32>(pixel % kSize)};
        for (u32 axis = 0; axis < 3; ++axis) {
          const f32 step = draw.constants[1][axis];
          instr.coordinates[axis] = position[axis] * step + draw.constants[0][axis];
          instr.gradient_h[axis] = axis == 1 ? 0.0f : step;
          instr.gradient_v[axis] = axis == 1 ? step : 0.0f;
        }
        const Float4 expected = rex::gpu::GetTextureBorderColorFrac(draw.fetch, instr);
        const Float4& actual = results[i][pixel];
        borders += expected[0] > 0.0f;
        // The device's logarithm is approximate, so a blend of 2 mips may floor to the next 1/256.
        const f32 tolerance = options.use_computed_lod ? 3.0f / 256.0f / 255.0f : 0.0f;
        CAPTURE(shader, i, pixel, axis_count, expected, actual);
        for (u32 j = 0; j < 4; ++j) {
          CHECK(std::abs(expected[j] - actual[j]) <= tolerance);
        }
      }
    }
  }
  // The cases reach the border often.
  CHECK(borders > kShaders * kDraws);
}

namespace {

/** A host texture of 2 host texels per guest texel, each with its coordinates. */
WARPTexture HostTexture(u32 guest_size) {
  WARPTexture texture;
  texture.width = guest_size * 2;
  texture.height = guest_size * 2;
  texture.resolution_scaled = true;
  texture.texel = [](u32, u32 x, u32 y) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), 0.0f, 1.0f};
  };
  return texture;
}

/** floor r3.xy, r2, so that the position has to be whole. */
corpus::Instruction RoundPosition() {
  return corpus::Alu(Vector::kFloor, 3, false, 0b0011, {kParamGenRegister, true},
                     {kParamGenRegister, true}, {0, true});
}

}  // namespace

REX_TEST_CASE("A DXBC shader rounding the position gets the guest pixel behind a setting",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  const std::vector<WARPDraw> draws(1);
  const corpus::Instruction export_position = corpus::Export(kColor0, kParamGenRegister);
  Options options;
  options.param_gen = true;
  options.scale = 3;
  for (bool enabled : {false, true}) {
    options.dxbc.param_gen_guest_pixel = enabled;
    for (bool rounds : {false, true}) {
      const std::vector<u32> words = rounds
                                         ? corpus::AssembleExecs({RoundPosition(), export_position})
                                         : corpus::AssembleExecs({export_position});
      const auto pixels = Draw(device, words, draws, 9, 6, nullptr, options)[0];
      for (u32 y = 0; y < 6; ++y) {
        for (u32 x = 0; x < 9; ++x) {
          CAPTURE(enabled, rounds, x, y);
          const Float4& pixel = pixels[y * 9 + x];
          if (enabled && rounds) {
            CHECK(pixel[0] == static_cast<f32>(x / 3));
            CHECK(pixel[1] == static_cast<f32>(y / 3));
          } else {
            CHECK(std::abs(pixel[0] - static_cast<f32>(x) / 3.0f) < 1e-5f);
            CHECK(std::abs(pixel[1] - static_cast<f32>(y) / 3.0f) < 1e-5f);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC draws at 1x with resolution scaling take the position in guest pixels",
              "[gpu][shader][resolution_scale][dxbc][warp]") {
  REQUIRE_WARP(device);
  std::vector<WARPDraw> draws(2);
  draws[1].draw_resolution_scale_native = 1;
  Options options;
  options.param_gen = true;
  options.scale = 3;
  options.dxbc.resolution_scale_native_draws = true;
  for (bool guest_pixel : {false, true}) {
    options.dxbc.param_gen_guest_pixel = guest_pixel;
    const auto pixels =
        Draw(device,
             corpus::AssembleExecs({RoundPosition(), corpus::Export(kColor0, kParamGenRegister)}),
             draws, 9, 6, nullptr, options);
    for (u32 y = 0; y < 6; ++y) {
      for (u32 x = 0; x < 9; ++x) {
        CAPTURE(guest_pixel, x, y);
        const Float4& scaled = pixels[0][y * 9 + x];
        const f32 scaled_x = guest_pixel ? static_cast<f32>(x / 3) : static_cast<f32>(x) / 3.0f;
        const f32 scaled_y = guest_pixel ? static_cast<f32>(y / 3) : static_cast<f32>(y) / 3.0f;
        CHECK(std::abs(scaled[0] - scaled_x) < 1e-5f);
        CHECK(std::abs(scaled[1] - scaled_y) < 1e-5f);
        const Float4& native = pixels[1][y * 9 + x];
        CHECK(native[0] == static_cast<f32>(x));
        CHECK(native[1] == static_cast<f32>(y));
      }
    }
  }
}

REX_TEST_CASE("DXBC draws at 1x with resolution scaling take the alpha to mask offset per pixel",
              "[gpu][shader][resolution_scale][alpha_to_mask][dxbc][warp]") {
  REQUIRE_WARP(device);
  XenosOwner settings;
  rex::gpu::DXBCOptions options;
  options.resolution_scale_native_draws = true;
  rex::test::PreparedDXBC prepared(
      corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
      rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel.interpolator_mask = 0;
      },
      2, options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  // Only the left pixels of a quad have an offset, which the alpha passes the threshold with.
  std::vector<WARPDraw> draws(2);
  for (size_t i = 0; i < draws.size(); ++i) {
    draws[i].constants[0] = {1.0f, 1.0f, 1.0f, 0.2f};
    draws[i].alpha_to_mask = (1 << 8) | 0b00110011;
    draws[i].draw_resolution_scale_native = static_cast<u32>(i);
  }
  const rex::test::WARPMultisample multisample = {4, 0b0001};
  const auto results = device.Run(prepared.Bytes(), prepared.Shader(), draws, 8, 1, nullptr, {},
                                  nullptr, nullptr, &multisample);
  std::array<bool, 2> offset_pixels = {};
  for (u32 x = 0; x < 8; ++x) {
    CAPTURE(x);
    const bool scaled = results[0][x][0] != -12345.0f;
    const bool native = results[1][x][0] != -12345.0f;
    // Pairs of host pixels in one guest pixel, then single ones.
    CHECK(scaled == (results[0][x ^ 1][0] != -12345.0f));
    CHECK(native != (results[1][x ^ 1][0] != -12345.0f));
    offset_pixels[scaled] = true;
  }
  CHECK((offset_pixels[0] && offset_pixels[1]));
}

REX_TEST_CASE("DXBC fetches at the guest pixel restore the host pixel in scissor sized textures",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 4;
  Options options;
  options.param_gen = true;
  options.scale = 2;
  options.dxbc.param_gen_guest_pixel = true;
  const std::vector<u32> words = corpus::AssembleExecs(
      {RoundPosition(), CoordinatesFromPosition(), Fetch({}), corpus::Export(kColor0, 1)});
  // Point sampled and filtered, at the corner and at the center of the guest texel.
  for (bool linear : {false, true}) {
    for (bool scissor_sized : {false, true}) {
      for (f32 fraction : {0.0f, 0.5f}) {
        if (linear && fraction == 0.0f) {
          continue;
        }
        WARPTexture texture = HostTexture(kSize);
        texture.linear = linear;
        texture.scissor_sized = scissor_sized;
        std::vector<WARPDraw> draws(1);
        draws[0].fetch = MakeFetch(kSize, kSize);
        draws[0].fetch.mag_filter = linear ? TextureFilter::kLinear : TextureFilter::kPoint;
        draws[0].fetch.min_filter = draws[0].fetch.mag_filter;
        draws[0].constants[0] = {fraction / kSize, fraction / kSize, 0.0f, 0.0f};
        draws[0].constants[1] = {1.0f / kSize, 1.0f / kSize, 0.0f, 0.0f};
        const auto pixels = Draw(device, words, draws, kSize * 2, kSize * 2, &texture, options)[0];
        for (u32 y = 0; y < kSize * 2; ++y) {
          for (u32 x = 0; x < kSize * 2; ++x) {
            CAPTURE(linear, scissor_sized, fraction, x, y);
            const Float4& pixel = pixels[y * kSize * 2 + x];
            if (scissor_sized) {
              CHECK(std::abs(pixel[0] - static_cast<f32>(x)) < 0.02f);
              CHECK(std::abs(pixel[1] - static_cast<f32>(y)) < 0.02f);
            } else {
              // The same for the whole guest pixel.
              CHECK(pixel == pixels[(y & ~1u) * kSize * 2 + (x & ~1u)]);
            }
          }
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC keeps a texel fraction added to the position within the host texel",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 4;
  Options options;
  options.param_gen = true;
  options.scale = 2;
  const std::vector<u32> words =
      corpus::AssembleExecs({CoordinatesFromPosition(), Fetch({}), corpus::Export(kColor0, 1)});
  const WARPTexture texture = HostTexture(kSize);
  options.dxbc.resolution_scale_native_draws = true;
  // Half a texel added in a fetch at the size of the target, then in a magnifying one.
  std::vector<WARPDraw> draws(2);
  for (size_t i = 0; i < draws.size(); ++i) {
    const f32 step = i ? 0.5f : 1.0f;
    draws[i].fetch = MakeFetch(kSize, kSize);
    draws[i].constants[0] = {0.5f / kSize, 0.5f / kSize, 0.0f, 0.0f};
    draws[i].constants[1] = {step / kSize, step / kSize, 0.0f, 0.0f};
  }
  const auto off = Draw(device, words, draws, kSize * 2, kSize * 2, &texture, options);
  options.dxbc.param_gen_texel_fraction = true;
  const auto on = Draw(device, words, draws, kSize * 2, kSize * 2, &texture, options);
  for (u32 y = 0; y < kSize * 2; ++y) {
    for (u32 x = 0; x < kSize * 2; ++x) {
      CAPTURE(x, y);
      const u32 pixel = y * kSize * 2 + x;
      CHECK(off[0][pixel][0] == static_cast<f32>(std::min(x + 1, kSize * 2 - 1)));
      CHECK(off[0][pixel][1] == static_cast<f32>(std::min(y + 1, kSize * 2 - 1)));
      CHECK(on[0][pixel][0] == static_cast<f32>(x));
      CHECK(on[0][pixel][1] == static_cast<f32>(y));
      CHECK(on[1][pixel] == off[1][pixel]);
    }
  }
  // Draws at 1x keep the coordinates.
  for (WARPDraw& draw : draws) {
    draw.draw_resolution_scale_native = 1;
  }
  const auto native_on = Draw(device, words, draws, kSize * 2, kSize * 2, &texture, options);
  options.dxbc.param_gen_texel_fraction = false;
  CHECK(native_on == Draw(device, words, draws, kSize * 2, kSize * 2, &texture, options));
}

REX_TEST_CASE("DXBC flat interpolators have the value of the first vertex",
              "[gpu][shader][dxbc][flat_interpolation][warp]") {
  REQUIRE_WARP(device);
  // Interpolators 0, 1, 4 of the guest, packed.
  Options options;
  options.interpolator_mask = 0b10011;
  options.vertex_shader = WARPDevice::CompileVertexShader(
      "struct Output { float4 a : TEXCOORD0; float4 b : TEXCOORD1; float4 c : TEXCOORD2;"
      "  float4 position : SV_Position; };"
      "Output main(uint id : SV_VertexID) {"
      "  Output output;"
      "  output.position = float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);"
      "  output.a = float4(id + 1, 0.0, 0.0, 0.0);"
      "  output.b = float4(id + 11, 0.0, 0.0, 0.0);"
      "  output.c = float4(id + 21, 0.0, 0.0, 0.0);"
      "  return output;"
      "}");
  if (options.vertex_shader.empty()) {
    SKIP("no shader compiler");
  }
  constexpr u32 kSize = 4;
  constexpr u32 kRegisters[] = {0, 1, 4};
  for (u32 flat = 0; flat < 8; ++flat) {
    options.flat_interpolators = 0;
    for (u32 i = 0; i < 3; ++i) {
      options.flat_interpolators |= ((flat >> i) & 1) << kRegisters[i];
    }
    for (u32 i = 0; i < 3; ++i) {
      CAPTURE(flat, i);
      const auto pixels =
          Draw(device, corpus::AssembleExecs({corpus::Export(kColor0, kRegisters[i])}), {{}}, kSize,
               kSize, nullptr, options)[0];
      const f32 first = static_cast<f32>(i * 10 + 1);
      u32 equal = 0;
      for (const Float4& pixel : pixels) {
        equal += pixel[0] == first;
      }
      CHECK(equal == (((flat >> i) & 1) ? kSize * kSize : 0));
    }
  }
}

REX_TEST_CASE("The DXBC pixel modification keeps flat interpolators apart from centroid ones",
              "[gpu][shader][dxbc][flat_interpolation]") {
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  const auto make = [](u32 mask, u32 centroid, u32 param_gen, u32 flat) {
    Modification modification;
    modification.pixel.interpolator_mask = mask;
    modification.pixel.interpolators_centroid = centroid;
    if (param_gen != UINT32_MAX) {
      modification.SetParamGenInterpolator(param_gen);
    }
    modification.SetFlatInterpolators(flat);
    CHECK(modification.GetParamGenInterpolator() == param_gen);
    return modification;
  };
  Modification modification = make(0b1111, 0b0101, UINT32_MAX, 0);
  CHECK_FALSE(modification.pixel.interpolators_flat);
  CHECK(modification.GetFlatInterpolators() == 0);
  CHECK(modification.GetCentroidInterpolators() == 0b0101);
  // All of the others at the centroid.
  modification = make(0b1111, 0b0101, UINT32_MAX, 0b1010);
  CHECK(modification.GetFlatInterpolators() == 0b1010);
  CHECK(modification.GetCentroidInterpolators() == 0b0101);
  CHECK(modification.pixel_rtv.interpolators_flat == 1);
  CHECK(modification.pixel_rtv.interpolators_smooth_centroid == 1);
  // Only a part of them.
  modification = make(0b1111, 0b0001, UINT32_MAX, 0b1010);
  CHECK(modification.GetFlatInterpolators() == 0b1010);
  CHECK(modification.GetCentroidInterpolators() == 0);
  // The parameter generator's register is neither, nor is one outside of the mask.
  modification = make(0b1111, 0b1111, 2, 0b10110);
  CHECK(modification.pixel.interpolator_mask == 0b1011);
  CHECK(modification.GetFlatInterpolators() == 0b0010);
  CHECK(modification.GetCentroidInterpolators() == 0b1001);
  modification = make(0b0011, 0b0011, UINT32_MAX, 0b0011);
  CHECK(modification.GetFlatInterpolators() == 0b0011);
  CHECK(modification.GetCentroidInterpolators() == 0);
}

REX_TEST_CASE("DXBC takes interpolants reaching a vertex fetch at the guest pixel center",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  Options options;
  options.interpolator_mask = 0b1;
  options.scale = 3;
  // The position in host pixels of a target of 9 by 6, in XY and WZ.
  options.vertex_shader = WARPDevice::CompileVertexShader(
      "void main(uint id : SV_VertexID, out float4 i : TEXCOORD0, out float4 p : SV_Position) {"
      "  float2 t = float2(id == 1 ? 2.0 : 0.0, id == 2 ? 2.0 : 0.0);"
      "  p = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);"
      "  i = (t * float2(9.0, 6.0)).xyyx;"
      "}");
  if (options.vertex_shader.empty()) {
    SKIP("no shader compiler");
  }
  // A vertex fetch indexed by r0.x, which r0 is exported along with.
  const std::vector<u32> words =
      corpus::AssembleExecs({corpus::VertexFetchPosition(3, 0), corpus::Export(kColor0, 0)});
  std::vector<WARPDraw> draws(2);
  draws[1].draw_resolution_scale_native = 1;
  options.dxbc.resolution_scale_native_draws = true;
  for (bool enabled : {false, true}) {
    options.dxbc.vertex_fetch_guest_center = enabled;
    const auto results = Draw(device, words, draws, 9, 6, nullptr, options);
    for (u32 y = 0; y < 6; ++y) {
      for (u32 x = 0; x < 9; ++x) {
        CAPTURE(enabled, x, y);
        const Float4& pixel = results[0][y * 9 + x];
        const f32 host_x = static_cast<f32>(x) + 0.5f;
        const f32 guest_x = static_cast<f32>(x / 3) * 3.0f + 1.5f;
        CHECK(std::abs(pixel[0] - (enabled ? guest_x : host_x)) < 1e-3f);
        CHECK(std::abs(pixel[1] - (static_cast<f32>(y) + 0.5f)) < 1e-3f);
        CHECK(std::abs(pixel[3] - host_x) < 1e-3f);
        // A draw at 1x is at the guest pixel center already.
        CHECK(std::abs(results[1][y * 9 + x][0] - host_x) < 1e-3f);
      }
    }
  }
}

REX_TEST_CASE("The DXBC trilinear threshold moves the LOD like the CPU model",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // The filtered mip index is the LOD.
  WARPTexture texture;
  texture.width = 64;
  texture.height = 64;
  texture.mip_count = 7;
  texture.linear = true;
  texture.texel = [](u32 mip, u32, u32) {
    const f32 value = static_cast<f32>(mip);
    return Float4{value, value, value, value};
  };
  enum class LOD { kExplicit, kImplicit, kRegisterGradients };
  Options options;
  options.param_gen = true;
  options.dxbc.texture_tri_clamp = true;
  for (FetchOpDimension dimension :
       {FetchOpDimension::k1D, FetchOpDimension::k2D, FetchOpDimension::k3DOrStacked}) {
    for (TextureFilter mip_filter :
         {TextureFilter::kUseFetchConst, TextureFilter::kLinear, TextureFilter::kPoint}) {
      for (LOD lod_source : {LOD::kExplicit, LOD::kImplicit, LOD::kRegisterGradients}) {
        std::vector<WARPDraw> draws;
        std::vector<f32> expected;
        for (u32 i = 0; i < 4 * 2 * 25; ++i) {
          WARPDraw draw;
          draw.fetch = MakeFetch(64, 64);
          if (dimension == FetchOpDimension::k1D) {
            draw.fetch.dimension = DataDimension::k1D;
            draw.fetch.dword_2 = 64 - 1;
          }
          draw.fetch.mip_max_level = 6;
          draw.fetch.tri_clamp = i % 4;
          draw.fetch.mip_filter = (i / 4) % 2 ? TextureFilter::kLinear : TextureFilter::kPoint;
          // A part of the LOD from the bias, and the rest from the gradients if there are any.
          const f32 lod = 0.5f + static_cast<f32>(i / 8) * 0.125f;
          f32 gradient = 0.0f;
          if (lod_source == LOD::kExplicit) {
            draw.fetch.lod_bias = static_cast<i32>(lod * 32.0f);
          } else {
            draw.fetch.lod_bias = 16;
            gradient = std::exp2(lod - 0.5f) / 64.0f;
          }
          draw.constants[0] = {0.25f, 0.25f, 0.0f, 0.0f};
          draw.constants[1] = {gradient, gradient * 0.5f, 0.0f, 0.0f};
          draw.constants[2] = {gradient, 0.0f, 0.0f, 0.0f};
          draw.constants[3] = {0.0f, gradient * 0.5f, 0.0f, 0.0f};
          draws.push_back(draw);
          expected.push_back(rex::gpu::GetTriClampLOD(
              lod, rex::gpu::GetTextureFetchTriClamp(draw.fetch, mip_filter)));
        }
        FetchOptions fetch;
        fetch.dimension = dimension;
        fetch.mip_filter = mip_filter;
        fetch.use_computed_lod = lod_source != LOD::kExplicit;
        fetch.use_register_gradients = lod_source == LOD::kRegisterGradients;
        const auto results =
            Draw(device,
                 corpus::AssembleExecs(
                     {CoordinatesFromPosition(), LoadConstant(3, 2), LoadConstant(4, 3),
                      SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3),
                      SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4), Fetch(fetch),
                      corpus::Export(kColor0, 1)}),
                 draws, 2, 2, &texture, options);
        for (size_t i = 0; i < draws.size(); ++i) {
          CAPTURE(static_cast<int>(dimension), static_cast<int>(mip_filter),
                  static_cast<int>(lod_source), i, expected[i]);
          for (const Float4& pixel : results[i]) {
            CHECK(std::abs(pixel[0] - expected[i]) < 0.03f);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC 2D fetches read 3D and stacked textures at the third source component",
              "[gpu][shader][dxbc][texture][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 4;
  constexpr u32 kSlices = 8;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = kSlices;
  texture.slice_texel = [](u32, u32 x, u32 y, u32 z) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(z), 1.0f};
  };
  // The source swizzle takes the third component from W.
  corpus::Instruction fetch = Fetch(FetchOptions{});
  fetch.words[0] = (fetch.words[0] & ~(u32{0b111111} << 26)) | (u32{0b11'01'00} << 26);
  const std::vector<u32> words =
      corpus::AssembleExecs({LoadConstant(0, 0), fetch, corpus::Export(kColor0, 1)});
  for (const bool is_3d : {false, true}) {
    texture.is_3d = is_3d;
    std::vector<WARPDraw> draws;
    for (u32 slice = 0; slice < kSlices; ++slice) {
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      if (is_3d) {
        draw.fetch.dimension = DataDimension::k3D;
        draw.fetch.size_3d.width = kSize - 1;
        draw.fetch.size_3d.height = kSize - 1;
        draw.fetch.size_3d.depth = kSlices - 1;
      } else {
        draw.fetch.stacked = 1;
        draw.fetch.size_2d.stack_depth = kSlices - 1;
      }
      const f32 z = (static_cast<f32>(slice) + 0.5f) / static_cast<f32>(kSlices);
      draw.constants[0] = {0.375f, 0.625f, 100.0f, z};
      draws.push_back(draw);
    }
    Options options;
    options.dxbc.fetch_2d_as_3d = true;
    options.fetch_2d_as_3d_modification = true;
    const auto results = Draw(device, words, draws, 1, 1, &texture, options);
    for (u32 slice = 0; slice < kSlices; ++slice) {
      CAPTURE(is_3d, slice);
      CHECK(results[slice][0] == Float4{1.0f, 2.0f, static_cast<f32>(slice), 1.0f});
    }
    if (!is_3d) {
      // The first slice without the modification, for which the third component is nothing.
      options.fetch_2d_as_3d_modification = false;
      for (const auto& result : Draw(device, words, draws, 1, 1, &texture, options)) {
        CHECK(result[0] == Float4{1.0f, 2.0f, 0.0f, 1.0f});
      }
    }
  }
}

REX_TEST_CASE("DXBC 2D fetches bind the 3D textures of their fetch constant in every modification",
              "[gpu][shader][dxbc][texture]") {
  using BindingTuple = std::tuple<u32, FetchOpDimension, bool>;
  const std::vector<BindingTuple> bindings_2d = {{0, FetchOpDimension::k2D, false},
                                                 {0, FetchOpDimension::k2D, true}};
  std::vector<BindingTuple> bindings_2d_3d = bindings_2d;
  bindings_2d_3d.emplace_back(0, FetchOpDimension::k3DOrStacked, false);
  bindings_2d_3d.emplace_back(0, FetchOpDimension::k3DOrStacked, true);
  XenosOwner settings;
  CHECK_FALSE(rex::gpu::DXBCOptions{}.fetch_2d_as_3d);
  for (const auto type : {rex::xenos::ShaderType::kPixel, rex::xenos::ShaderType::kVertex}) {
    const auto export_register = type == rex::xenos::ShaderType::kVertex
                                     ? std::to_underlying(ucode::ExportRegister::kVSPosition)
                                     : kColor0;
    const std::vector<u32> words =
        corpus::AssembleExecs({Fetch(FetchOptions{}), corpus::Export(export_register, 1)});
    for (const bool rov : {false, true}) {
      for (const bool modification_bit : {false, true}) {
        for (const bool option : {false, true}) {
          CAPTURE(std::to_underlying(type), rov, modification_bit, option);
          rex::gpu::DXBCOptions options;
          options.fetch_2d_as_3d = option;
          rex::test::PreparedDXBC prepared(
              words, type, rov, settings, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
              [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                if (type == rex::xenos::ShaderType::kVertex) {
                  modification.vertex.fetch_2d_as_3d = modification_bit;
                } else {
                  modification.pixel.fetch_2d_as_3d = modification_bit;
                }
              },
              1, options);
          REQUIRE(prepared.Translate());
          REQUIRE(prepared.IsValid());
          std::vector<BindingTuple> bindings;
          for (const auto& binding : prepared.Shader().GetTextureBindingsAfterTranslation()) {
            bindings.emplace_back(binding.fetch_constant, binding.dimension,
                                  static_cast<bool>(binding.is_signed));
          }
          CHECK(bindings == (option ? bindings_2d_3d : bindings_2d));
        }
      }
    }
  }
}

REX_TEST_CASE("The DXBC fetch_2d_as_3d bit is the same in both pixel modifications",
              "[gpu][shader][dxbc][texture]") {
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  Modification modification;
  modification.pixel.fetch_2d_as_3d = 1;
  CHECK(modification.pixel_rtv.fetch_2d_as_3d == 1);
  CHECK(modification.value == rex::u64{1} << 36);
}

REX_TEST_CASE("DXBC truncates texture coordinates to 1/64 of a host texel",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 16;
  const std::vector<u32> words = corpus::AssembleExecs(
      {LoadConstant(0, 0), Fetch(FetchOptions{}), corpus::Export(kColor0, 1)});
  for (u32 scale : {1u, 2u}) {
    for (bool resolution_scaled : {false, true}) {
      for (bool linear : {false, true}) {
        const u32 host_size = resolution_scaled ? kSize * scale : kSize;
        WARPTexture texture;
        texture.width = host_size;
        texture.height = host_size;
        texture.resolution_scaled = resolution_scaled;
        texture.linear = linear;
        texture.texel = [](u32, u32 x, u32 y) {
          return Float4{static_cast<f32>(x), static_cast<f32>(y), 0.0f, 1.0f};
        };
        std::vector<WARPDraw> draws;
        std::vector<std::array<f32, 2>> expected;
        for (u32 i = 64; i < (host_size - 1) * 64; i += 37) {
          WARPDraw draw;
          draw.fetch = MakeFetch(kSize, kSize);
          // On either side of a step, and nearer to texel edges than the rounding offset.
          const std::array<f32, 2> texels = {(static_cast<f32>(i) - 1.0f / 16.0f) / 64.0f,
                                             (static_cast<f32>(i) + 15.0f / 16.0f) / 64.0f};
          draw.constants[0] = {texels[0] / static_cast<f32>(host_size),
                               texels[1] / static_cast<f32>(host_size), 0.0f, 0.0f};
          draws.push_back(draw);
          std::array<f32, 2>& result = expected.emplace_back();
          for (u32 j = 0; j < 2; ++j) {
            const f32 truncated = std::trunc(texels[j] * 64.0f) / 64.0f;
            result[j] = linear ? truncated - 0.5f : std::floor(truncated);
          }
        }
        Options options;
        options.scale = scale;
        options.dxbc.texture_coordinate_snap = true;
        const auto results = Draw(device, words, draws, 1, 1, &texture, options);
        for (size_t i = 0; i < draws.size(); ++i) {
          CAPTURE(scale, resolution_scaled, linear, i);
          CHECK(std::abs(results[i][0][0] - expected[i][0]) <= 0x1p-18f);
          CHECK(std::abs(results[i][0][1] - expected[i][1]) <= 0x1p-18f);
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC cube map fetches don't blend across the edges of their faces",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 8;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = 6;
  texture.linear = true;
  texture.slice_texel = [](u32, u32 x, u32 y, u32 z) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(z), 1.0f};
  };
  constexpr std::pair<f32, u32> kFaces[] = {{0.0f, 0},  {1.0f, 1},  {2.9f, 2}, {3.0f, 3},
                                            {4.5f, 4},  {5.99f, 5}, {6.0f, 0}, {7.5f, 0},
                                            {-1.0f, 1}, {-5.5f, 5}, {kInf, 0}, {kNaN, 0}};
  std::vector<WARPDraw> draws;
  for (const auto& [face, layer] : kFaces) {
    for (f32 coordinate : {1.0f, 1.5f, 2.0f}) {
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = DataDimension::kCube;
      draw.constants[0] = {coordinate, 1.0f + 2.5f / kSize, face, 0.0f};
      draws.push_back(draw);
    }
  }
  FetchOptions fetch;
  fetch.dimension = FetchOpDimension::kCube;
  Options options;
  options.dxbc.texture_coordinate_snap = true;
  for (bool use_computed_lod : {false, true}) {
    fetch.use_computed_lod = use_computed_lod;
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture, options);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(use_computed_lod, i);
      constexpr f32 kX[] = {0.0f, 3.5f, 7.0f};
      CHECK(results[i][0] == Float4{kX[i % 3], 2.0f, static_cast<f32>(kFaces[i / 3].second), 1.0f});
    }
  }
}

REX_TEST_CASE("DXBC fetches take the edge, the border or the other side as the clamp mode says",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr i32 kSize = 8;
  // The modes with a border of the console are clamped and mirrored by the shader.
  constexpr D3D12_TEXTURE_ADDRESS_MODE kAddressModes[] = {
      D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
      D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER};
  const auto texel_value = [](ClampMode mode, i32 texel) {
    const auto modulo = [](i32 value, i32 divisor) {
      return ((value % divisor) + divisor) % divisor;
    };
    switch (mode) {
      case ClampMode::kRepeat:
        texel = modulo(texel, kSize);
        break;
      case ClampMode::kMirroredRepeat:
        texel = modulo(texel, 2 * kSize);
        texel = std::min(texel, 2 * kSize - 1 - texel);
        break;
      case ClampMode::kMirrorClampToEdge:
      case ClampMode::kMirrorClampToHalfway:
      case ClampMode::kMirrorClampToBorder:
        texel = std::max(texel, -1 - texel);
        break;
      default:
        break;
    }
    // The border is 0.
    if (std::to_underlying(mode) >= std::to_underlying(ClampMode::kClampToHalfway) &&
        (texel < 0 || texel >= kSize)) {
      return 0.0f;
    }
    return static_cast<f32>(1 + std::clamp(texel, 0, kSize - 1));
  };
  for (bool is_cube : {false, true}) {
    for (u32 mode = 0; mode < 8; ++mode) {
      const auto clamp_mode = static_cast<ClampMode>(mode);
      WARPTexture texture;
      texture.width = kSize;
      texture.height = kSize;
      texture.depth_or_array_size = is_cube ? 6 : 1;
      texture.linear = true;
      texture.address_u = texture.address_v = kAddressModes[mode];
      texture.slice_texel = [](u32, u32 x, u32 y, u32 z) {
        return Float4{static_cast<f32>(1 + x), static_cast<f32>(1 + y), static_cast<f32>(z), 1.0f};
      };
      texture.texel = [](u32, u32 x, u32 y) {
        return Float4{static_cast<f32>(1 + x), static_cast<f32>(1 + y), 2.0f, 1.0f};
      };
      std::vector<WARPDraw> draws;
      std::vector<f32> expected;
      for (i32 i = -8; i <= 24; ++i) {
        // Faces clamp the coordinate, and the halfway modes do so with both sides.
        f32 coordinate = static_cast<f32>(i) / 16.0f;
        WARPDraw draw;
        draw.fetch = MakeFetch(kSize, kSize);
        draw.fetch.clamp_x = draw.fetch.clamp_y = clamp_mode;
        if (is_cube) {
          draw.fetch.dimension = DataDimension::kCube;
        }
        const f32 base = is_cube ? 1.0f : 0.0f;
        draw.constants[0] = {base + coordinate, base + 2.5f / kSize, 2.0f, 0.0f};
        draws.push_back(draw);
        if (is_cube || clamp_mode == ClampMode::kClampToHalfway) {
          coordinate = std::clamp(coordinate, 0.0f, 1.0f);
        } else if (clamp_mode == ClampMode::kMirrorClampToHalfway) {
          coordinate = std::min(std::abs(coordinate), 1.0f);
        }
        const f32 position = coordinate * static_cast<f32>(kSize) - 0.5f;
        const f32 first = std::floor(position);
        const f32 weight = position - first;
        expected.push_back((1.0f - weight) * texel_value(clamp_mode, static_cast<i32>(first)) +
                           weight * texel_value(clamp_mode, static_cast<i32>(first) + 1));
      }
      FetchOptions fetch;
      fetch.dimension = is_cube ? FetchOpDimension::kCube : FetchOpDimension::k2D;
      const auto results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture, Options());
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(is_cube, mode, i);
        // The shader adds 1.5 / 1024 of a texel.
        CHECK(std::abs(results[i][0][0] - expected[i]) <= 1.0f / 32.0f);
      }
      // Point sampling takes the last texel in the halfway modes.
      if (is_cube) {
        continue;
      }
      texture.linear = false;
      const auto point_results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture, Options());
      const bool halfway = clamp_mode == ClampMode::kClampToHalfway ||
                           clamp_mode == ClampMode::kMirrorClampToHalfway;
      for (i32 i = -8; halfway && i <= 24; ++i) {
        CAPTURE(mode, i);
        i32 texel = i >> 1;
        if (clamp_mode == ClampMode::kMirrorClampToHalfway && i < 0) {
          texel = -1 - texel;
        }
        CHECK(point_results[static_cast<size_t>(i + 8)][0][0] ==
              static_cast<f32>(1 + std::clamp(texel, 0, kSize - 1)));
      }
    }
  }
}

REX_TEST_CASE("The DXBC LOD of a cube map is the one of its coordinates within the faces",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 64;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = 6;
  texture.mip_count = 7;
  texture.linear = true;
  texture.slice_texel = [](u32 mip, u32, u32, u32) {
    const f32 value = static_cast<f32>(mip);
    return Float4{value, value, value, value};
  };
  // The directions along S and T of each face, per unit of a coordinate spanning the face.
  constexpr f32 kS[6][3] = {{0, 0, -2}, {0, 0, 2}, {2, 0, 0}, {2, 0, 0}, {2, 0, 0}, {-2, 0, 0}};
  constexpr f32 kT[6][3] = {{0, -2, 0}, {0, -2, 0}, {0, 0, 2}, {0, 0, -2}, {0, -2, 0}, {0, -2, 0}};
  std::vector<WARPDraw> draws;
  std::vector<f32> expected;
  for (u32 face = 0; face < 6; ++face) {
    for (u32 i = 0; i < 8; ++i) {
      const f32 lod = 0.5f + 0.5f * static_cast<f32>(i);
      const f32 gradient = std::exp2(lod) / kSize;
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = DataDimension::kCube;
      draw.fetch.mip_max_level = 6;
      draw.constants[0] = {1.5f, 1.5f, static_cast<f32>(face), 0.0f};
      draw.constants[1] = {gradient, gradient * 0.5f, 0.0f, 0.0f};
      for (u32 j = 0; j < 3; ++j) {
        draw.constants[2][j] = kS[face][j] * gradient;
        draw.constants[3][j] = kT[face][j] * gradient * 0.5f;
      }
      draws.push_back(draw);
      expected.push_back(lod);
    }
  }
  Options options;
  options.param_gen = true;
  for (bool use_register_gradients : {false, true}) {
    FetchOptions fetch;
    fetch.dimension = FetchOpDimension::kCube;
    fetch.mip_filter = TextureFilter::kLinear;
    fetch.use_register_gradients = use_register_gradients;
    const auto results = Draw(
        device,
        corpus::AssembleExecs({CoordinatesFromPosition(), LoadConstant(3, 2), LoadConstant(4, 3),
                               SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3),
                               SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4),
                               Fetch(fetch), corpus::Export(kColor0, 1)}),
        draws, 2, 2, &texture, options);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(use_register_gradients, i, expected[i]);
      for (const Float4& pixel : results[i]) {
        CHECK(std::abs(pixel[0] - expected[i]) < 0.05f);
      }
    }
  }
}

REX_TEST_CASE("DXBC unnormalized coordinates are in texels with the clamp modes of the console",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 16;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.texel = [](u32, u32 x, u32 y) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), 0.0f, 1.0f};
  };
  std::vector<WARPDraw> draws;
  for (u32 clamp_mode = 0; clamp_mode < 8; ++clamp_mode) {
    WARPDraw draw;
    draw.fetch = MakeFetch(kSize, kSize);
    draw.fetch.clamp_x = static_cast<ClampMode>(clamp_mode);
    draw.fetch.clamp_y = static_cast<ClampMode>(7 - clamp_mode);
    draw.constants[0] = {0.6875f, 0.6875f, 0.0f, 0.0f};
    draws.push_back(draw);
  }
  FetchOptions fetch;
  fetch.unnormalized = true;
  for (bool snap : {false, true}) {
    Options options;
    options.dxbc.texture_coordinate_snap = snap;
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture, options);
    for (u32 i = 0; i < 8; ++i) {
      CAPTURE(snap, i);
      const bool is_x_in_texels = i == 2 || i == 4 || i == 6;
      const bool is_y_in_texels = 7 - i == 2 || 7 - i == 4 || 7 - i == 6;
      CHECK(results[i][0][0] == (is_x_in_texels ? 0.0f : 11.0f));
      CHECK(results[i][0][1] == (is_y_in_texels ? 0.0f : 11.0f));
    }
  }
}

REX_TEST_CASE("DXBC layers of stacked textures take the clamp mode and filters of the depth",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr i32 kLayers = 4;
  WARPTexture texture;
  texture.depth_or_array_size = kLayers;
  texture.linear = true;
  texture.slice_texel = [](u32, u32, u32, u32 z) {
    const f32 value = static_cast<f32>(1 + z);
    return Float4{value, value, value, value};
  };
  const auto layer_value = [](ClampMode mode, i32 layer) {
    const auto modulo = [](i32 value, i32 divisor) {
      return ((value % divisor) + divisor) % divisor;
    };
    switch (mode) {
      case ClampMode::kRepeat:
        layer = modulo(layer, kLayers);
        break;
      case ClampMode::kMirroredRepeat:
        layer = modulo(layer, 2 * kLayers);
        layer = std::min(layer, 2 * kLayers - 1 - layer);
        break;
      case ClampMode::kMirrorClampToEdge:
      case ClampMode::kMirrorClampToHalfway:
      case ClampMode::kMirrorClampToBorder:
        layer = std::max(layer, -1 - layer);
        break;
      default:
        break;
    }
    // The border is black.
    if (rex::xenos::ClampModeUsesBorder(mode) && (layer < 0 || layer >= kLayers)) {
      return 0.0f;
    }
    return static_cast<f32>(1 + std::clamp(layer, 0, kLayers - 1));
  };
  for (bool linear : {false, true}) {
    for (bool from_fetch_constant : {false, true}) {
      std::vector<WARPDraw> draws;
      std::vector<f32> expected;
      for (u32 mode = 0; mode < 8; ++mode) {
        for (i32 i = -40; i < 72; ++i) {
          const f32 z = static_cast<f32>(i) * 0.125f;
          const auto clamp_mode = static_cast<ClampMode>(mode);
          WARPDraw draw;
          draw.fetch = MakeFetch(1, 1);
          draw.fetch.clamp_z = clamp_mode;
          draw.fetch.stacked = 1;
          draw.fetch.size_2d.stack_depth = kLayers - 1;
          draw.fetch.vol_mag_filter = draw.fetch.vol_min_filter = linear;
          draw.constants[0] = {0.5f, 0.5f, z / static_cast<f32>(kLayers), 0.0f};
          draws.push_back(draw);
          const f32 layer = std::floor(linear ? z - 0.5f : z);
          const f32 weight = linear ? z - 0.5f - layer : 0.0f;
          const f32 first = layer_value(clamp_mode, static_cast<i32>(layer));
          const f32 second = layer_value(clamp_mode, static_cast<i32>(layer) + 1);
          expected.push_back(first + (second - first) * weight);
        }
      }
      FetchOptions fetch;
      fetch.dimension = FetchOpDimension::k3DOrStacked;
      if (!from_fetch_constant) {
        fetch.vol_mag_filter = fetch.vol_min_filter =
            linear ? TextureFilter::kLinear : TextureFilter::kPoint;
      }
      Options options;
      options.dxbc.texture_coordinate_snap = true;
      const auto results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture, options);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(linear, from_fetch_constant, i / 112, draws[i].constants[0][2] * kLayers);
        CHECK(std::abs(results[i][0][0] - expected[i]) <= 0x1p-20f);
      }
    }
  }
}

REX_TEST_CASE("DXBC 3D fetches filter the depth apart from the slices",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 4;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = kSize;
  texture.is_3d = true;
  texture.linear = true;
  texture.slice_texel = [](u32, u32 x, u32 y, u32 z) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), static_cast<f32>(z), 1.0f};
  };
  for (bool linear : {false, true}) {
    std::vector<WARPDraw> draws;
    for (u32 i = 4; i < 28; ++i) {
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = DataDimension::k3D;
      draw.fetch.size_3d.width = kSize - 1;
      draw.fetch.size_3d.height = kSize - 1;
      draw.fetch.size_3d.depth = kSize - 1;
      draw.fetch.clamp_z = ClampMode::kClampToEdge;
      draw.fetch.vol_mag_filter = linear;
      draw.constants[0] = {0.5f, 0.5f, static_cast<f32>(i) / 32.0f, 0.0f};
      draws.push_back(draw);
    }
    FetchOptions fetch;
    fetch.dimension = FetchOpDimension::k3DOrStacked;
    Options options;
    options.dxbc.texture_coordinate_snap = true;
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture, options);
    for (size_t i = 0; i < draws.size(); ++i) {
      const f32 z = static_cast<f32>(i + 4) / 8.0f;
      CAPTURE(linear, z);
      CHECK(std::abs(results[i][0][0] - 1.5f) <= 0x1p-18f);
      CHECK(std::abs(results[i][0][2] - (linear ? z - 0.5f : std::floor(z))) <= 0x1p-18f);
    }
  }
}

REX_TEST_CASE("DXBC converts fixed point fetches like the CPU model", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  using Format = rex::xenos::TextureFormat;
  using Sign = rex::xenos::TextureSign;
  constexpr Format kFormats[] = {Format::k_8_8_8_8,     Format::k_5_6_5,
                                 Format::k_1_5_5_5,     Format::k_4_4_4_4,
                                 Format::k_2_10_10_10,  Format::k_2_10_10_10_AS_16_16_16_16,
                                 Format::k_16_16_16_16, Format::k_24_8,
                                 Format::k_32_32_32_32, Format::k_32_32_32_32_FLOAT};
  constexpr u32 kSize = 16;
  for (TextureFilter mag_filter : {TextureFilter::kUseFetchConst, TextureFilter::kLinear}) {
    std::vector<WARPDraw> draws;
    std::vector<u32> variants;
    std::vector<Float4> expected;
    for (Format format : kFormats) {
      for (u32 num_format : {0u, 1u}) {
        for (bool point_sampled : {false, true}) {
          for (Sign sign : {Sign::kUnsigned, Sign::kSigned, Sign::kUnsignedBiased, Sign::kGamma}) {
            for (u32 texel = 0; texel < kSize * kSize; texel += 5) {
              WARPDraw draw;
              draw.fetch = MakeFetch(kSize, kSize);
              TextureFetch guest = draw.fetch;
              guest.format = format;
              guest.num_format = num_format;
              guest.mip_filter = TextureFilter::kBaseMap;
              guest.mag_filter = guest.min_filter =
                  point_sampled ? TextureFilter::kPoint : TextureFilter::kLinear;
              draw.texture_swizzled_signs = static_cast<u8>(std::to_underlying(sign) * 0b01010101);
              draw.texture_conversion_bits =
                  rex::gpu::GetTextureConversionBits(guest, draw.texture_swizzled_signs);
              draw.constants[0] = {(static_cast<f32>(texel % kSize) + 0.5f) / kSize,
                                   (static_cast<f32>(texel / kSize) + 0.5f) / kSize, 0.0f, 0.0f};
              Float4 value;
              for (u32 i = 0; i < 4; ++i) {
                const u32 field = (draw.texture_conversion_bits >> (i * 6)) & 0x3F;
                value[i] = (static_cast<f32>(texel) + 0.25f * static_cast<f32>(i)) / 256.0f;
                const u32 fixed_bits = rex::gpu::kTextureConversionPointSampledBit - 1;
                const bool point_sampling_possible = mag_filter != TextureFilter::kLinear;
                if (sign == Sign::kUnsignedBiased) {
                  value[i] = rex::gpu::DecodeTextureUnsignedBiased(value[i], field);
                } else if (sign == Sign::kGamma) {
                  value[i] = rex::gpu::ConvertTextureGamma(
                      value[i], point_sampling_possible && point_sampled);
                }
                if (draw.texture_conversion_bits & rex::gpu::kTextureConversionFractionBit) {
                  const u32 min_field =
                      draw.texture_conversion_bits >> rex::gpu::kTextureConversionMinFieldShift;
                  value[i] = rex::gpu::ConvertTextureFraction(
                      value[i], field,
                      point_sampling_possible
                          ? min_field
                          : std::max(min_field, rex::gpu::kTextureConversionFilteredMinField),
                      point_sampling_possible &&
                          (draw.texture_conversion_bits & rex::gpu::kTextureConversionSnapBit));
                } else if (draw.texture_conversion_bits & fixed_bits) {
                  value[i] = rex::gpu::ConvertTextureInteger(
                      value[i], field, point_sampling_possible && point_sampled);
                }
              }
              draws.push_back(draw);
              variants.push_back(rex::gpu::GetTextureFetchVariant(
                  guest, draw.texture_swizzled_signs, draw.texture_conversion_bits));
              expected.push_back(value);
            }
          }
        }
      }
    }
    WARPTexture texture;
    texture.width = kSize;
    texture.height = kSize;
    texture.texel = [](u32, u32 x, u32 y) {
      const f32 value = static_cast<f32>(y * kSize + x);
      return Float4{value / 256.0f, (value + 0.25f) / 256.0f, (value + 0.5f) / 256.0f,
                    (value + 0.75f) / 256.0f};
    };
    FetchOptions fetch;
    fetch.mag_filter = mag_filter;
    Options options;
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture, options);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(static_cast<int>(mag_filter), i, draws[i].texture_conversion_bits,
              draws[i].texture_swizzled_signs, draws[i].constants[0]);
      for (u32 component = 0; component < 4; ++component) {
        const f32 tolerance = std::max(std::abs(expected[i][component]), 1.0f) * 0x1p-22f;
        CHECK(std::abs(results[i][0][component] - expected[i][component]) <= tolerance);
      }
    }
    // Every variant gives the same as the general translation for its textures.
    for (u32 variant = rex::gpu::kTextureFetchPlainBit;
         variant < (u32{1} << rex::gpu::kTextureFetchVariantBits); variant += 2) {
      std::vector<WARPDraw> variant_draws;
      std::vector<size_t> indices;
      for (size_t i = 0; i < draws.size(); ++i) {
        if (rex::gpu::CombineTextureFetchVariants(variant, variants[i]) == variant) {
          variant_draws.push_back(draws[i]);
          indices.push_back(i);
        }
      }
      REQUIRE_FALSE(variant_draws.empty());
      options.texture_fetch_variant = variant;
      const auto variant_results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          variant_draws, 1, 1, &texture, options);
      for (size_t i = 0; i < indices.size(); ++i) {
        const WARPDraw& draw = variant_draws[i];
        CAPTURE(static_cast<int>(mag_filter), variant, draw.texture_conversion_bits,
                draw.texture_swizzled_signs, draw.constants[0]);
        CHECK(std::bit_cast<std::array<u32, 4>>(variant_results[i][0]) ==
              std::bit_cast<std::array<u32, 4>>(results[indices[i]][0]));
      }
    }
  }
}

REX_TEST_CASE("DXBC variants for plain textures address like the general translation",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  WARPTexture texture;
  texture.width = 16;
  texture.height = 16;
  texture.texel = [](u32, u32 x, u32 y) {
    return Float4{static_cast<f32>(x), static_cast<f32>(y), 0.5f, 1.0f};
  };
  for (const FetchOpDimension dimension : {FetchOpDimension::k2D, FetchOpDimension::kCube}) {
    std::vector<WARPDraw> draws;
    for (u32 clamp = 0; clamp < 8; ++clamp) {
      for (i32 x = -40; x <= 40; ++x) {
        WARPDraw draw;
        draw.fetch = MakeFetch(texture.width, texture.height);
        draw.fetch.clamp_x = draw.fetch.clamp_y = static_cast<ClampMode>(clamp);
        if (rex::gpu::GetTextureFetchVariant(draw.fetch, 0, 0) != rex::gpu::kTextureFetchPlainBit) {
          continue;
        }
        draw.constants[0] = {static_cast<f32>(x) / 19.0f, static_cast<f32>(-x) / 23.0f,
                             static_cast<f32>(x & 1), 0.0f};
        draws.push_back(draw);
      }
    }
    REQUIRE(draws.size() == 5 * 81);
    FetchOptions fetch;
    fetch.dimension = dimension;
    for (const bool coordinate_snap : {false, true}) {
      Options options;
      options.dxbc.texture_coordinate_snap = coordinate_snap;
      const std::vector<u32> words =
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)});
      const auto general = Draw(device, words, draws, 1, 1, &texture, options);
      options.texture_fetch_variant = rex::gpu::kTextureFetchPlainBit;
      const auto plain = Draw(device, words, draws, 1, 1, &texture, options);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(static_cast<int>(dimension), coordinate_snap, i, draws[i].constants[0]);
        CHECK(std::bit_cast<std::array<u32, 4>>(plain[i][0]) ==
              std::bit_cast<std::array<u32, 4>>(general[i][0]));
      }
    }
  }
}

REX_TEST_CASE("DXBC adds the exponent bias of 32-bit float textures to the exponent field",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // Component values by texel, with mantissas to keep when the exponent doesn't fit.
  constexpr u32 kTexels[][4] = {{0x3FC00000, 0xBFC00000, 0x00812345, 0x80812345},
                                {0x7F412345, 0xFF412345, 0x7F7FFFFF, 0x00800000},
                                {0x70412345, 0x10412345, 0x00000000, 0x80000000}};
  WARPTexture texture;
  texture.width = static_cast<u32>(std::size(kTexels));
  texture.texel = [&](u32, u32 x, u32) { return std::bit_cast<Float4>(kTexels[x]); };
  std::vector<WARPDraw> draws;
  for (i32 bias = -32; bias < 32; ++bias) {
    for (u32 x = 0; x < texture.width; ++x) {
      WARPDraw draw;
      draw.fetch = MakeFetch(texture.width, 1);
      draw.fetch.format = rex::xenos::TextureFormat::k_32_32_32_32_FLOAT;
      draw.fetch.exp_adjust = bias;
      draw.texture_conversion_bits = rex::gpu::GetTextureConversionBits(draw.fetch, 0);
      draw.constants[0] = {(static_cast<f32>(x) + 0.5f) / static_cast<f32>(texture.width), 0.5f,
                           0.0f, 0.0f};
      draws.push_back(draw);
    }
  }
  const auto results = Draw(
      device, corpus::AssembleExecs({LoadConstant(0, 0), Fetch({}), corpus::Export(kColor0, 1)}),
      draws, 1, 1, &texture, Options());
  for (size_t i = 0; i < draws.size(); ++i) {
    const i32 bias = draws[i].fetch.exp_adjust;
    for (u32 j = 0; j < 4; ++j) {
      const u32 bits = kTexels[i % texture.width][j];
      rex::gpu::fetch::HostCodeEmitter emitter;
      u32 expected =
          rex::gpu::fetch::EmitTextureExponentBias(emitter, bits, static_cast<u32>(bias));
      if (!(expected & 0x7F800000)) {
        // The export to the render target flushes denormals.
        expected &= 0x80000000;
      }
      CAPTURE(bias, bits);
      CHECK(std::bit_cast<u32>(results[i][0][j]) == expected);
    }
  }
}

REX_TEST_CASE("DXBC register gradients take the anisotropic taps of the CPU model",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 64;
  constexpr u32 kMips = 7;
  constexpr u32 kDraws = 256;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(11);
  std::uniform_real_distribution<f32> unit(0.0f, 1.0f);
  std::vector<std::vector<Float4>> texels(kMips);
  for (u32 mip = 0; mip < kMips; ++mip) {
    texels[mip].resize(size_t{kSize >> mip} * (kSize >> mip));
    for (Float4& texel : texels[mip]) {
      texel = {unit(random), unit(random), unit(random), static_cast<f32>(mip) / 8.0f};
    }
  }
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.mip_count = kMips;
  texture.linear = true;
  texture.texel = [&](u32 mip, u32 x, u32 y) { return texels[mip][y * (kSize >> mip) + x]; };
  const auto sample = [&](f32 u, f32 v, f32 lod) {
    lod = std::clamp(lod, 0.0f, static_cast<f32>(kMips - 1));
    Float4 result = {};
    for (u32 level = 0; level < 2; ++level) {
      const f32 level_weight = level ? lod - std::floor(lod) : 1.0f - (lod - std::floor(lod));
      const u32 mip = std::min(static_cast<u32>(lod) + level, kMips - 1);
      const i32 size = static_cast<i32>(kSize >> mip);
      const f32 x = u * static_cast<f32>(size) - 0.5f;
      const f32 y = v * static_cast<f32>(size) - 0.5f;
      for (i32 i = 0; i < 4; ++i) {
        const f32 x_fraction = x - std::floor(x);
        const f32 y_fraction = y - std::floor(y);
        const f32 weight = (i & 1 ? x_fraction : 1.0f - x_fraction) *
                           (i & 2 ? y_fraction : 1.0f - y_fraction) * level_weight;
        const i32 texel_x = std::clamp(static_cast<i32>(std::floor(x)) + (i & 1), 0, size - 1);
        const i32 texel_y = std::clamp(static_cast<i32>(std::floor(y)) + (i >> 1), 0, size - 1);
        const Float4& texel = texels[mip][static_cast<size_t>(texel_y * size + texel_x)];
        for (u32 j = 0; j < 4; ++j) {
          result[j] += texel[j] * weight;
        }
      }
    }
    return result;
  };

  std::vector<WARPDraw> draws(kDraws);
  for (u32 i = 0; i < kDraws; ++i) {
    WARPDraw& draw = draws[i];
    draw.fetch = MakeFetch(kSize, kSize);
    draw.fetch.mip_max_level = kMips - 1;
    draw.fetch.mip_filter = TextureFilter::kLinear;
    draw.fetch.aniso_filter = static_cast<rex::xenos::AnisoFilter>(i % 6);
    draw.fetch.lod_bias = static_cast<i32>(random() % 33) - 16;
    draw.fetch.tri_clamp = random() % 4;
    draw.fetch.dword_4 |= (random() % 4) << rex::gpu::kRegisterGradientAnisoMagWalkShift;
    draw.fetch.dword_5 |= (random() % 16) << rex::gpu::kRegisterGradientAnisoBiasShift;
    // Not applied to the taps.
    draw.fetch.grad_exp_adjust_h = 3;
    draw.constants[0] = {unit(random), unit(random), 0.0f, 0.0f};
    for (u32 j = 0; j < 2; ++j) {
      const f32 length = std::exp2(unit(random) * 8.0f - 2.0f) / static_cast<f32>(kSize);
      const f32 angle = unit(random) * 6.28f;
      draw.constants[1 + j] = {length * std::cos(angle), length * std::sin(angle), 0.0f, 0.0f};
    }
  }
  // No gradients, and parallel ones.
  draws[0].constants[1] = draws[0].constants[2] = {};
  draws[5].constants[2] = draws[5].constants[1];

  for (bool unnormalized : {false, true}) {
    for (bool tri_clamp : {false, true}) {
      std::vector<WARPDraw> scaled_draws = draws;
      if (unnormalized) {
        for (WARPDraw& draw : scaled_draws) {
          for (u32 constant : {0u, 1u, 2u}) {
            for (f32& value : draw.constants[constant]) {
              value *= static_cast<f32>(kSize);
            }
          }
        }
      }
      Options options;
      options.dxbc.register_gradient_aniso = true;
      options.dxbc.texture_tri_clamp = tri_clamp;
      FetchOptions fetch;
      fetch.use_register_gradients = true;
      fetch.unnormalized = unnormalized;
      const auto results =
          Draw(device,
               corpus::AssembleExecs({LoadConstant(0, 0), LoadConstant(3, 1), LoadConstant(4, 2),
                                      SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3),
                                      SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4),
                                      Fetch(fetch), corpus::Export(kColor0, 1)}),
               scaled_draws, 1, 1, &texture, options);
      u32 walks = 0;
      for (u32 i = 0; i < kDraws; ++i) {
        const WARPDraw& draw = draws[i];
        rex::gpu::RegisterGradientAnisoFetch aniso_fetch;
        aniso_fetch.gradient_h = {draw.constants[1][0], draw.constants[1][1]};
        aniso_fetch.gradient_v = {draw.constants[2][0], draw.constants[2][1]};
        const rex::gpu::RegisterGradientAnisoTaps taps =
            rex::gpu::GetRegisterGradientAnisoTaps(draw.fetch, aniso_fetch);
        const f32 lod = tri_clamp ? rex::gpu::GetTriClampLOD(
                                        taps.lod, rex::gpu::GetTextureFetchTriClamp(
                                                      draw.fetch, TextureFilter::kUseFetchConst))
                                  : taps.lod;
        walks += taps.tap_count > 1;
        Float4 expected = {};
        for (u32 tap = 0; tap < taps.tap_count; ++tap) {
          const std::array<f32, 2> offset = taps.TapOffset(tap);
          const f32 rounding = rex::gpu::kTextureCoordinateRoundingOffset / static_cast<f32>(kSize);
          const Float4 value = sample(draw.constants[0][0] + rounding + offset[0],
                                      draw.constants[0][1] + rounding + offset[1], lod);
          for (u32 j = 0; j < 4; ++j) {
            expected[j] += value[j] / static_cast<f32>(taps.tap_count);
          }
        }
        CAPTURE(unnormalized, tri_clamp, i, taps.tap_count, taps.lod, taps.walk_fraction, expected,
                results[i][0]);
        for (u32 j = 0; j < 4; ++j) {
          CHECK(std::abs(results[i][0][j] - expected[j]) < 0.02f);
        }
      }
      CHECK(walks > 50);
    }
  }
}

namespace {

/** Checks shaders for each format known at translation, or the one for a run-time format. */
void CheckROVFixedPointBlend(WARPDevice& device, bool known_format) {
  using Format = rex::xenos::ColorRenderTargetFormat;
  using Factor = rex::xenos::BlendFactor;
  using Op = rex::xenos::BlendOp;
  namespace model = rex::gpu::interlock_fixed_blend;
  constexpr Factor kFactors[] = {Factor::kZero,
                                 Factor::kOne,
                                 Factor::kSrcColor,
                                 Factor::kOneMinusSrcColor,
                                 Factor::kSrcAlpha,
                                 Factor::kOneMinusSrcAlpha,
                                 Factor::kDstColor,
                                 Factor::kOneMinusDstColor,
                                 Factor::kDstAlpha,
                                 Factor::kOneMinusDstAlpha,
                                 Factor::kConstantColor,
                                 Factor::kOneMinusConstantColor,
                                 Factor::kConstantAlpha,
                                 Factor::kOneMinusConstantAlpha,
                                 Factor::kSrcAlphaSaturate};
  constexpr Op kOps[] = {Op::kAdd, Op::kSubtract, Op::kMin, Op::kMax, Op::kRevSubtract};
  struct Blend {
    Op color_op;
    Factor color_source;
    Factor color_dest;
    Op alpha_op;
    Factor alpha_source;
    Factor alpha_dest;
    Float4 constant;
    u32 dest;
    bool enabled;
  };

  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(21);
  std::uniform_real_distribution<f32> unit(0.0f, 1.0f);
  // Mostly in the range, with exact 10-bit values and halves, where the rounding differs.
  const auto random_color = [&]() {
    Float4 color;
    for (f32& value : color) {
      switch (random() % 8) {
        case 0:
          value = kSpecialValues[random() % std::size(kSpecialValues)];
          break;
        case 1:
          value = -kNaN;
          break;
        case 2:
        case 3:
          value = static_cast<f32>(random() % 2047) / 2046.0f;
          break;
        default:
          value = unit(random);
          break;
      }
    }
    return color;
  };
  const std::vector<u32> words =
      corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)});

  constexpr Format kFormats[] = {Format::k_8_8_8_8, Format::k_8_8_8_8_GAMMA, Format::k_2_10_10_10,
                                 Format::k_2_10_10_10_AS_10_10_10_10, Format::k_32_FLOAT};
  for (size_t shader_index = 0; shader_index < (known_format ? std::size(kFormats) : 1);
       ++shader_index) {
    const u32 kDraws = known_format ? 2048 : 8192;
    const auto format_of = [&](size_t draw) {
      return kFormats[known_format ? shader_index : draw % std::size(kFormats)];
    };
    std::vector<WARPDraw> draws(kDraws);
    std::vector<Blend> blends(kDraws);
    rex::test::WARPEDRAM edram;
    for (u32 i = 0; i < kDraws; ++i) {
      const Format format = format_of(i);
      draws[i].constants[0] = random_color();
      const auto factor = [&]() { return kFactors[random() % std::size(kFactors)]; };
      const auto op = [&]() { return kOps[random() % std::size(kOps)]; };
      Blend& blend = blends[i];
      blend = {op(),
               factor(),
               factor(),
               op(),
               factor(),
               factor(),
               random_color(),
               static_cast<u32>(random()),
               format != Format::k_32_FLOAT && random() % 4 != 0};
      if (!blend.enabled) {
        blend.color_op = blend.alpha_op = Op::kAdd;
        blend.color_source = blend.alpha_source = Factor::kOne;
        blend.color_dest = blend.alpha_dest = Factor::kZero;
      }
      edram.dwords.push_back(blend.dest);
    }
    edram.set = [&](rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t draw) {
      const Blend& blend = blends[draw];
      system.edram_rt_format_flags[0] =
          rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(format_of(draw));
      system.edram_rt_clamp[0][0] = system.edram_rt_clamp[0][1] = -kInf;
      system.edram_rt_clamp[0][2] = system.edram_rt_clamp[0][3] = kInf;
      system.edram_rt_blend_factors_ops[0] =
          std::to_underlying(blend.color_source) | (std::to_underlying(blend.color_op) << 5) |
          (std::to_underlying(blend.color_dest) << 8) |
          (std::to_underlying(blend.alpha_source) << 16) |
          (std::to_underlying(blend.alpha_op) << 21) | (std::to_underlying(blend.alpha_dest) << 24);
      std::ranges::copy(blend.constant, system.edram_blend_constant);
    };

    // NaN converts by its sign only with the console's arithmetic.
    rex::test::ScopedAluPrecision precision(
        rex::gpu::alu::Precision{.round_toward_zero = true, .pixel_shaders = true});
    XenosOwner settings;
    rex::gpu::DXBCOptions options;
    options.interlock_fixed_point_blend = true;
    rex::test::PreparedDXBC prepared(
        words, rex::xenos::ShaderType::kPixel, true, settings,
        rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
        [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
          modification.pixel.interpolator_mask = 0;
          modification.pixel.rov_depth_stencil_disabled = 1;
          if (known_format) {
            modification.pixel.rov_rt0_format =
                rex::gpu::DXBCShaderTranslator::Modification::EncodeROVColorFormat(format_of(0));
          }
        },
        1, options);
    REQUIRE(prepared.Translate());
    REQUIRE(prepared.IsValid());
    device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {}, &edram);
    for (u32 i = 0; i < kDraws; ++i) {
      const Format format = format_of(i);
      const Blend& blend = blends[i];
      const Float4& color = draws[i].constants[0];
      if (format == Format::k_32_FLOAT) {
        CHECK(SameFloat(std::bit_cast<f32>(edram.dwords[i]),
                        std::isnan(color[0]) ? -kInf : color[0]));
        continue;
      }
      const u32 expected = blend.enabled
                               ? model::Blend(color, blend.dest, blend.constant, format,
                                              blend.color_op, blend.color_source, blend.color_dest,
                                              blend.alpha_op, blend.alpha_source, blend.alpha_dest)
                               : model::PackColor(color, format);
      CAPTURE(known_format, static_cast<int>(format), i, color, blend.dest, blend.constant,
              static_cast<int>(blend.color_op), static_cast<int>(blend.color_source),
              static_cast<int>(blend.color_dest), static_cast<int>(blend.alpha_op),
              static_cast<int>(blend.alpha_source), static_cast<int>(blend.alpha_dest));
      CHECK(edram.dwords[i] == expected);
    }
  }
}

}  // namespace

REX_TEST_CASE("DXBC ROV blends fixed point formats in integers like the CPU model",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  CheckROVFixedPointBlend(device, true);
}

// Hidden, as the software device takes a minute to compile the shader.
REX_TEST_CASE("DXBC ROV blends run-time fixed point formats in integers like the CPU model",
              "[.][gpu][shader][dxbc][warp_slow]") {
  REQUIRE_WARP(device);
  CheckROVFixedPointBlend(device, false);
}

namespace {

/**
 * Checks that the render targets from first_target up get the same EDRAM contents from shaders for
 * their formats as from one for run-time formats.
 */
void CheckROVKnownFormats(WARPDevice& device, u32 first_target, bool no_blend) {
  using Format = rex::xenos::ColorRenderTargetFormat;
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  using RTCache = rex::gpu::RenderTargetCache;
  constexpr Format kFormats[] = {Format::k_8_8_8_8,
                                 Format::k_16_16_16_16,
                                 Format::k_2_10_10_10,
                                 Format::k_16_16_FLOAT,
                                 Format::k_32_32_FLOAT,
                                 Format::k_8_8_8_8_GAMMA,
                                 Format::k_16_16_16_16_FLOAT,
                                 Format::k_2_10_10_10_FLOAT,
                                 Format::k_32_FLOAT,
                                 Format::k_16_16,
                                 Format::k_2_10_10_10_FLOAT_AS_16_16_16_16,
                                 Format::k_2_10_10_10_AS_10_10_10_10};
  constexpr u32 kShaders = std::size(kFormats);
  constexpr u32 kTargets = rex::xenos::kMaxColorRenderTargets;
  constexpr u32 kDrawsPerShader = 64;
  // Every target of a draw has 2 dwords, for the 64bpp formats.
  constexpr u32 kTargetDwords = 2;
  constexpr u32 kShaderDwords = kDrawsPerShader * kTargets * kTargetDwords;
  // Every format at every target.
  const auto format_of = [&](u32 shader, u32 rt) {
    return kFormats[(shader + rt * 5) % std::size(kFormats)];
  };

  std::vector<corpus::Instruction> instructions;
  for (u32 rt = first_target; rt < kTargets; ++rt) {
    instructions.push_back(LoadConstant(rt, rt - first_target));
    instructions.push_back(corpus::Export(kColor0 + rt, rt));
  }
  const std::vector<u32> words = corpus::AssembleExecs(instructions);

  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(33);
  std::uniform_real_distribution<f32> color(-0.25f, 1.25f);
  std::vector<WARPDraw> draws(kShaders * kDrawsPerShader);
  for (WARPDraw& draw : draws) {
    for (u32 rt = 0; rt < kTargets; ++rt) {
      std::ranges::generate(draw.constants[rt], [&]() { return color(random); });
    }
  }
  std::vector<u32> dwords(kShaders * kShaderDwords);
  std::ranges::generate(dwords, [&]() { return static_cast<u32>(random()); });

  // Draws of one shader, or of all with run-time formats.
  const auto run = [&](std::optional<u32> known_shader) {
    XenosOwner settings;
    rex::test::PreparedDXBC prepared(
        words, rex::xenos::ShaderType::kPixel, true, settings,
        rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, [&](Modification& modification) {
          modification.pixel.interpolator_mask = 0;
          modification.pixel.rov_depth_stencil_disabled = 1;
          modification.pixel.rov_no_blend = no_blend;
          modification.SetROVMSAASamples(rex::xenos::MSAASamples::k1X);
          for (u32 rt = 0; known_shader && rt < kTargets; ++rt) {
            modification.SetROVColorFormat(rt, format_of(*known_shader, rt));
          }
        });
    REQUIRE(prepared.Translate());
    REQUIRE(prepared.IsValid());
    const u32 first_shader = known_shader.value_or(0);
    const u32 shader_count = known_shader ? 1 : kShaders;
    rex::test::WARPEDRAM edram;
    edram.shared = true;
    edram.dwords.assign(dwords.begin() + first_shader * kShaderDwords,
                        dwords.begin() + (first_shader + shader_count) * kShaderDwords);
    edram.set = [&](rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t draw) {
      for (u32 rt = 0; rt < kTargets; ++rt) {
        const Format format =
            format_of(first_shader + static_cast<u32>(draw) / kDrawsPerShader, rt);
        system.edram_rt_base_dwords_scaled[rt] =
            (static_cast<u32>(draw) * kTargets + rt) * kTargetDwords;
        // A known format ignores the run-time one.
        system.edram_rt_format_flags[rt] = RTCache::AddPSIColorFormatFlags(
            known_shader ? kFormats[(draw + rt) % std::size(kFormats)] : format);
        f32(&clamp)[4] = system.edram_rt_clamp[rt];
        u32(&keep_mask)[2] = system.edram_rt_keep_mask[rt];
        RTCache::GetPSIColorClampsAndKeepMasks(format, draw % 8 ? 0b1111 : 0b0110, clamp[0],
                                               clamp[1], clamp[2], clamp[3], keep_mask[0],
                                               keep_mask[1]);
        // Over, additive, maximum and no blending.
        constexpr u32 kBlends[] = {0x07060706, 0x01010101, 0x01610161,
                                   rex::gpu::draw_state::kBlendControlNoBlend};
        system.edram_rt_blend_factors_ops[rt] = no_blend
                                                    ? rex::gpu::draw_state::kBlendControlNoBlend
                                                    : kBlends[(draw + rt) % std::size(kBlends)];
      }
    };
    device.Run(
        prepared.Bytes(), prepared.Shader(),
        std::span(draws).subspan(first_shader * kDrawsPerShader, shader_count * kDrawsPerShader), 1,
        1, nullptr, {}, &edram);
    return edram.dwords;
  };

  const std::vector<u32> run_time = run(std::nullopt);
  u32 written[kTargets] = {};
  for (u32 shader = 0; shader < kShaders; ++shader) {
    const std::vector<u32> known = run(shader);
    for (u32 i = 0; i < kShaderDwords; ++i) {
      const u32 rt = i / kTargetDwords % kTargets;
      CAPTURE(no_blend, shader, rt, static_cast<int>(format_of(shader, rt)),
              i / (kTargets * kTargetDwords));
      CHECK(known[i] == run_time[shader * kShaderDwords + i]);
      written[rt] += known[i] != dwords[shader * kShaderDwords + i];
    }
  }
  // Every target has 3 formats of 2 dwords and 9 of 1.
  constexpr u32 kWritable = kDrawsPerShader * (3 * 2 + 9);
  for (u32 rt = 0; rt < kTargets; ++rt) {
    CAPTURE(rt);
    if (rt < first_target) {
      CHECK(written[rt] == 0);
    } else {
      CHECK(written[rt] > kWritable * 8 / 10);
      CHECK(written[rt] <= kWritable);
    }
  }
}

}  // namespace

REX_TEST_CASE("DXBC ROV writes 4 render targets of known formats like those of run-time formats",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  CheckROVKnownFormats(device, 0, true);
}

REX_TEST_CASE("DXBC ROV blends render target 3 of a known format like one of a run-time format",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  CheckROVKnownFormats(device, 3, false);
}

// Hidden, as the software device takes minutes to compile the shaders.
REX_TEST_CASE("DXBC ROV blends 4 render targets of known formats like those of run-time formats",
              "[.][gpu][shader][dxbc][warp_slow]") {
  REQUIRE_WARP(device);
  CheckROVKnownFormats(device, 0, false);
}

REX_TEST_CASE("DXBC ROV keeps 16-bit fixed colors with 10 fraction bits like the CPU model",
              "[gpu][shader][fixed16_edram][dxbc][warp]") {
  REQUIRE_WARP(device);
  using Format = rex::xenos::ColorRenderTargetFormat;
  using rex::u16;
  namespace fixed16 = rex::gpu::fixed16;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(41);
  std::uniform_real_distribution<f32> unit(-34.0f, 34.0f);
  std::vector<WARPDraw> draws(1024);
  rex::test::WARPEDRAM edram;
  for (WARPDraw& draw : draws) {
    for (f32& value : draw.constants[0]) {
      switch (random() % 4) {
        case 0:
          value = kSpecialValues[random() % std::size(kSpecialValues)];
          break;
        case 1:
          // Exact values and halves.
          value = static_cast<f32>(static_cast<i32>(random() % 131072) - 65536) / 2048.0f;
          break;
        case 2:
          value = random() % 8 ? unit(random) : std::copysign(kNaN, random() % 2 ? 1.0f : -1.0f);
          break;
        default:
          value = unit(random);
          break;
      }
    }
    edram.dwords.push_back(static_cast<u32>(random()));
  }
  // Alternately written and added to the destination.
  const std::vector<u32> before = edram.dwords;
  edram.set = [&](rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t draw) {
    system.edram_rt_format_flags[0] =
        rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(Format::k_16_16);
    f32(&clamp)[4] = system.edram_rt_clamp[0];
    u32(&keep_mask)[2] = system.edram_rt_keep_mask[0];
    rex::gpu::RenderTargetCache::GetPSIColorClampsAndKeepMasks(Format::k_16_16, 0b1111, clamp[0],
                                                               clamp[1], clamp[2], clamp[3],
                                                               keep_mask[0], keep_mask[1], true);
    system.edram_rt_blend_factors_ops[0] =
        draw & 1 ? 0x01010101 : rex::gpu::draw_state::kBlendControlNoBlend;
  };
  rex::test::ScopedAluPrecision precision(
      rex::gpu::alu::Precision{.round_toward_zero = true, .pixel_shaders = true});
  XenosOwner settings;
  rex::gpu::DXBCOptions options;
  options.fixed16_s5_10 = true;
  rex::test::PreparedDXBC prepared(
      corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
      rex::xenos::ShaderType::kPixel, true, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel.interpolator_mask = 0;
        modification.pixel.rov_depth_stencil_disabled = 1;
        modification.SetROVMSAASamples(rex::xenos::MSAASamples::k1X);
        modification.SetROVColorFormat(0, Format::k_16_16);
      },
      1, options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {}, &edram);
  for (u32 i = 0; i < draws.size(); ++i) {
    for (u32 j = 0; j < 2; ++j) {
      const f32 source = draws[i].constants[0][j];
      const u16 dest = static_cast<u16>(before[i] >> (16 * j));
      CAPTURE(i, j, source, dest);
      // The source is clamped before the blending, with NaN by its sign.
      const f32 clamped = std::isnan(source)
                              ? (std::signbit(source) ? fixed16::kMin : fixed16::kS5Point10Max)
                              : std::clamp(source, fixed16::kMin, fixed16::kS5Point10Max);
      CHECK(static_cast<u16>(edram.dwords[i] >> (16 * j)) ==
            fixed16::PackS5Point10(i & 1 ? clamped + fixed16::UnpackS5Point10(dest) : clamped));
    }
  }
}

REX_TEST_CASE("DXBC host render targets remap the 16-bit fixed color and alpha separately",
              "[gpu][shader][fixed16_remap_per_channel][dual_source_blend][dxbc][warp]") {
  REQUIRE_WARP(device);
  namespace fixed16 = rex::gpu::fixed16;
  for (const bool s5_10 : {false, true}) {
    const f32 remap = fixed16::GetHostRemap(s5_10);
    WARPDraw draw;
    draw.constants[0] = {8.0f, -4.0f, 31.0f, 0.25f};
    draw.color_exp_bias = 2.0f * remap;
    draw.color_alpha_exp_bias = 2.0f;
    for (const bool per_channel : {false, true}) {
      rex::gpu::DXBCOptions options;
      options.fixed16_s5_10 = s5_10;
      options.fixed16_remap_per_channel = per_channel;
      XenosOwner settings;
      rex::test::PreparedDXBC prepared(
          corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
          rex::xenos::ShaderType::kPixel, false, settings,
          rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
          [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
            modification.pixel.interpolator_mask = 0;
            modification.pixel_rtv.rt0_dual_source_blend = 1;
          },
          1, options);
      REQUIRE(prepared.Translate());
      REQUIRE(prepared.IsValid());
      // The source, and the source multiplied by the one the factors read.
      D3D12_RENDER_TARGET_BLEND_DESC blend = {};
      blend.BlendEnable = TRUE;
      blend.SrcBlend = D3D12_BLEND_ONE;
      blend.DestBlend = D3D12_BLEND_ZERO;
      blend.BlendOp = D3D12_BLEND_OP_ADD;
      blend.SrcBlendAlpha = D3D12_BLEND_ONE;
      blend.DestBlendAlpha = D3D12_BLEND_ZERO;
      blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      const Float4 source = device.Run(prepared.Bytes(), prepared.Shader(), {{draw}}, 1, 1, nullptr,
                                       {}, nullptr, &blend)[0][0];
      blend.SrcBlend = D3D12_BLEND_SRC1_COLOR;
      blend.SrcBlendAlpha = D3D12_BLEND_SRC1_ALPHA;
      const Float4 product = device.Run(prepared.Bytes(), prepared.Shader(), {{draw}}, 1, 1,
                                        nullptr, {}, nullptr, &blend)[0][0];
      for (u32 i = 0; i < 4; ++i) {
        CAPTURE(s5_10, per_channel, i);
        const f32 guest = draw.constants[0][i] * 2.0f;
        const f32 scaled = i == 3 && per_channel ? guest : guest * remap;
        CHECK(source[i] == Catch::Approx(scaled));
        CHECK(product[i] == Catch::Approx(scaled * guest));
      }
    }
  }
}

REX_TEST_CASE(
    "The DXBC shader for 24-bit float depth without a guest pixel shader needs a position",
    "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  using DepthStencilMode = rex::gpu::DXBCShaderTranslator::Modification::DepthStencilMode;
  XenosOwner settings;
  rex::gpu::DXBCShaderTranslator translator(
      settings, {}, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, true, false);
  const std::vector<u8> unconverted = translator.CreateDepthOnlyPixelShader();
  for (DepthStencilMode mode :
       {DepthStencilMode::kFloat24Truncating, DepthStencilMode::kFloat24Rounding}) {
    const std::vector<u8> shader = translator.CreateDepthOnlyPixelShader(mode);
    CHECK(shader.size() > unconverted.size());
    CHECK(device.CanDrawDepthOnly(shader));
  }
}

REX_TEST_CASE("The DXBC alpha test compares like the console", "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  using rex::xenos::CompareFunction;
  constexpr f32 kDenormal = std::numeric_limits<f32>::denorm_min();
  const f32 values[] = {0.0f,   -0.0f,  kDenormal, -kDenormal, 0.5f,  0.49999997f, 1.0f,
                        -0.25f, -0.75f, -1.0f,     kInf,       -kInf, kNaN,        -kNaN};
  std::vector<WARPDraw> draws;
  for (const f32 reference : values) {
    for (const f32 alpha : values) {
      for (u32 function = 0; function < 8; ++function) {
        WARPDraw draw;
        draw.constants[0] = {1.0f, 1.0f, 1.0f, alpha};
        draw.alpha_function = static_cast<CompareFunction>(function);
        draw.alpha_reference = reference;
        draws.push_back(draw);
      }
    }
  }
  const auto results = Draw(
      device, corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}), draws, 1, 1);
  for (size_t i = 0; i < draws.size(); ++i) {
    const f32 alpha = draws[i].constants[0][3];
    const f32 reference = draws[i].alpha_reference;
    const u32 function = std::to_underlying(draws[i].alpha_function);
    CAPTURE(alpha, reference, function);
    bool passes;
    if (std::isunordered(alpha, reference)) {
      passes = draws[i].alpha_function == CompareFunction::kNotEqual ||
               draws[i].alpha_function == CompareFunction::kAlways;
    } else if (alpha == reference) {
      passes = (function & 0b010) != 0;
    } else {
      // Of two negative numbers, the alpha is always the lesser one.
      const bool less = alpha < reference || (std::signbit(alpha) && std::signbit(reference));
      passes = (function & (less ? 0b001 : 0b100)) != 0;
    }
    CHECK((results[i][0][0] != -12345.0f) == passes);
  }
}

REX_TEST_CASE("DXBC alpha to mask covers the host samples in the order of the guest ones",
              "[gpu][shader][alpha_to_mask][dxbc][warp]") {
  REQUIRE_WARP(device);
  XenosOwner settings;
  rex::test::PreparedDXBC prepared(
      corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
      rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel.interpolator_mask = 0;
      });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  // With offset 0, the threshold of guest sample n of 4 is (n + 1) / 4.
  constexpr f32 kAlphas[] = {0.2f, 0.3f, 0.6f, 0.8f, 1.0f};
  std::vector<WARPDraw> draws(std::size(kAlphas));
  for (size_t i = 0; i < draws.size(); ++i) {
    draws[i].constants[0] = {1.0f, 1.0f, 1.0f, kAlphas[i]};
    draws[i].alpha_to_mask = 1 << 8;
  }
  // Guest sample 1 is at the bottom left and 2 at the top right, the other way around in D3D.
  constexpr u32 kHostSamples[] = {0, 2, 1, 3};
  for (u32 guest_sample = 0; guest_sample < 4; ++guest_sample) {
    const rex::test::WARPMultisample multisample = {4, u32{1} << kHostSamples[guest_sample]};
    const auto results = device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {},
                                    nullptr, nullptr, &multisample);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(guest_sample, kAlphas[i], results[i][0][0]);
      CHECK((results[i][0][0] != -12345.0f) ==
            (kAlphas[i] >= static_cast<f32>(guest_sample + 1) / 4.0f));
    }
  }
}

REX_TEST_CASE("DXBC host render targets take the float16 bits of the color only where selected",
              "[gpu][shader][float16_render_target_bits][dxbc][warp]") {
  REQUIRE_WARP(device);
  struct Value {
    f32 value;
    u32 bits;
    u32 extended_bits;
  };
  // All exact, except those the conversion clamps.
  constexpr Value kValues[] = {{0.0f, 0x0000, 0x0000},
                               {-0.0f, 0x8000, 0x8000},
                               {1.0f, 0x3C00, 0x3C00},
                               {-2.5f, 0xC100, 0xC100},
                               {65504.0f, 0x7BFF, 0x7BFF},
                               {-65504.0f, 0xFBFF, 0xFBFF},
                               {65536.0f, 0x7BFF, 0x7C00},
                               {-98304.0f, 0xFBFF, 0xFE00},
                               {1.0e9f, 0x7BFF, 0x7FFF},
                               {kInf, 0x7BFF, 0x7FFF},
                               {-kInf, 0xFBFF, 0xFFFF},
                               {kNaN, 0x0000, 0x0000},
                               {0.00006103515625f, 0x0400, 0x0400}};
  std::vector<WARPDraw> draws(std::size(kValues) * 2);
  for (size_t i = 0; i < draws.size(); ++i) {
    const size_t value = i % std::size(kValues);
    for (u32 j = 0; j < 4; ++j) {
      draws[i].constants[0][j] = kValues[(value + j) % std::size(kValues)].value;
    }
    // Only the bit of this target selects it.
    draws[i].color_float16_bits = i < std::size(kValues) ? 0b0001 : 0b1110;
  }
  for (const bool extended : {false, true}) {
    const rex::test::ScopedFloat16ExtendedRange scope(extended, extended);
    XenosOwner settings;
    rex::gpu::DXBCOptions options;
    options.float16_render_target_bits = true;
    rex::test::PreparedDXBC prepared(
        corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
        rex::xenos::ShaderType::kPixel, false, settings,
        rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
        [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
          modification.pixel.interpolator_mask = 0;
        },
        1, options);
    REQUIRE(prepared.Translate());
    REQUIRE(prepared.IsValid());
    const auto results = device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1);
    for (size_t i = 0; i < draws.size(); ++i) {
      for (u32 j = 0; j < 4; ++j) {
        const Value& value = kValues[(i + j) % std::size(kValues)];
        const f32 result = results[i][0][j];
        CAPTURE(extended, i, j, value.value, result);
        if (i < std::size(kValues)) {
          // What a 16-bit unorm target stores.
          CHECK(static_cast<u32>(result * 65535.0f + 0.5f) ==
                (extended ? value.extended_bits : value.bits));
        } else {
          CHECK(SameFloat(result, value.value));
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC rounds host render target colors to their 16-bit format like the CPU model",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  namespace model = rex::gpu::host_render_target_color;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(23);
  std::vector<WARPDraw> draws(8192);
  for (size_t i = 0; i < draws.size(); ++i) {
    draws[i].color_conversion = i % 2 ? model::kFixed16 : model::kFloat16;
    const u32 exp_bias = random() % 3;
    draws[i].color_exp_bias = std::ldexp(i % 2 ? 1024.0f / 32767.0f : 1.0f, exp_bias);
    for (f32& value : draws[i].constants[0]) {
      switch (random() % 4) {
        case 0:
          value = kSpecialValues[random() % std::size(kSpecialValues)];
          break;
        case 1:
          // Halfway between two values.
          value = i % 2 ? (static_cast<f32>(random() % 8192) - 4095.5f) / 1024.0f
                        : std::bit_cast<f32>(0x38001000 + ((random() % 0x8000) << 13));
          break;
        case 2:
          // Where float16 is denormal.
          value = std::bit_cast<f32>(static_cast<u32>(0x33000000 + random() % 0x05800000));
          break;
        default:
          value = std::bit_cast<f32>(static_cast<u32>(0x38800000 + random() % 0x0F000000));
          break;
      }
      value = std::ldexp(random() % 2 ? -value : value, -static_cast<rex::i32>(exp_bias));
    }
  }
  Options options;
  options.dxbc.host_render_target_exact_color = true;
  options.dxbc.fixed16_s5_10 = true;
  const auto results =
      Draw(device, corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}), draws,
           1, 1, nullptr, options);
  for (size_t i = 0; i < draws.size(); ++i) {
    for (u32 j = 0; j < 4; ++j) {
      const f32 result = results[i][0][j];
      f32 value = draws[i].constants[0][j];
      CAPTURE(i, j, value, draws[i].color_exp_bias, result);
      if (i % 2) {
        if (std::isnan(value)) {
          CHECK(result == -kInf);
        } else {
          value *= draws[i].color_exp_bias * (32767.0f / 1024.0f);
          CHECK(SameFloat(result, model::ConvertToFixed16(value)));
        }
      } else {
        const u32 half = model::GetFloat16(value * draws[i].color_exp_bias);
        const f32 magnitude = (half & 0x7C00)
                                  ? std::bit_cast<f32>(((half & 0x7FFF) << 13) + 0x38000000)
                                  : static_cast<f32>(half & 0x3FF) * 0x1p-24f;
        CHECK(SameFloat(result, (half & 0x8000) ? -magnitude : magnitude));
      }
    }
  }
}

REX_TEST_CASE("DXBC converts host render target colors to their unorm value like the CPU model",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  using Format = rex::xenos::ColorRenderTargetFormat;
  namespace model = rex::gpu::host_render_target_color;
  constexpr Format kFormats[] = {Format::k_8_8_8_8, Format::k_2_10_10_10,
                                 Format::k_2_10_10_10_AS_10_10_10_10, Format::k_32_FLOAT};
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(22);
  std::uniform_real_distribution<f32> unit(-0.1f, 1.1f);
  std::vector<WARPDraw> draws(4096);
  for (size_t i = 0; i < draws.size(); ++i) {
    draws[i].color_conversion = model::GetColorConversion(kFormats[i % std::size(kFormats)], false);
    for (f32& value : draws[i].constants[0]) {
      switch (random() % 8) {
        case 0:
          value = kSpecialValues[random() % std::size(kSpecialValues)];
          break;
        case 1:
          value = -kNaN;
          break;
        case 2:
          value = static_cast<f32>(random() % 2047) / 2046.0f;
          break;
        case 3:
          // Around a half, where the rounding of the host varies.
          value = std::nextafter((static_cast<f32>(random() % 255) + 0.5f) / 255.0f,
                                 random() % 2 ? 1.0f : 0.0f);
          break;
        default:
          value = unit(random);
          break;
      }
    }
  }
  Options options;
  options.dxbc.host_render_target_exact_color = true;
  for (const bool exact_arithmetic : {false, true}) {
    rex::test::ScopedAluPrecision precision(rex::gpu::alu::Precision{
        .round_toward_zero = exact_arithmetic, .pixel_shaders = exact_arithmetic});
    const auto results =
        Draw(device, corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}), draws,
             1, 1, nullptr, options);
    for (size_t i = 0; i < draws.size(); ++i) {
      for (u32 j = 0; j < 4; ++j) {
        const f32 value = draws[i].constants[0][j];
        const u32 max_value = (draws[i].color_conversion >> (j == 3 ? 16 : 0)) & 0xFFFF;
        CAPTURE(i, j, value, max_value);
        if (max_value) {
          // Without the console's arithmetic, the sign of a NaN isn't known.
          CHECK(results[i][0][j] == (std::isnan(value) && !exact_arithmetic
                                         ? 0.0f
                                         : model::ConvertComponent(value, max_value)));
        } else if (!std::isnan(value)) {
          CHECK(SameFloat(results[i][0][j], value));
        }
      }
    }
  }
}

namespace {

/** Translates a vertex shader with one interpolator for WARPDevice::Run. */
std::vector<rex::u8> TranslateVertexShader(const std::vector<u32>& words,
                                           const rex::test::DXBCModificationEdit& edit) {
  XenosOwner settings;
  rex::test::PreparedDXBC prepared(words, rex::xenos::ShaderType::kVertex, false, settings,
                                   rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                                   [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                                     modification.vertex.interpolator_mask = 0b1;
                                     edit(modification);
                                   });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  return {prepared.Bytes().begin(), prepared.Bytes().end()};
}

/** Appends dest = c<first> + x * c<first + 1> + x * x * c<first + 2>, x and x * x in temps. */
void AppendQuadratic(std::vector<corpus::Instruction>& instructions, u32 dest, u32 x, u32 x_squared,
                     u32 first_constant) {
  instructions.push_back(LoadConstant(dest, first_constant));
  instructions.push_back(corpus::Alu(Vector::kMad, dest, false, 0b1111, {x, true},
                                     {first_constant + 1, false}, {dest, true}));
  instructions.push_back(corpus::Alu(Vector::kMad, dest, false, 0b1111, {x_squared, true},
                                     {first_constant + 2, false}, {dest, true}));
}

/** The constants of AppendQuadratic passing through a value at x of 0, 1 and 2. */
std::array<Float4, 3> Quadratic(const std::array<Float4, 3>& values) {
  std::array<Float4, 3> constants;
  for (u32 i = 0; i < 4; ++i) {
    const f32 second = (values[2][i] - 2.0f * values[1][i] + values[0][i]) / 2.0f;
    constants[0][i] = values[0][i];
    constants[1][i] = values[1][i] - values[0][i] - second;
    constants[2][i] = second;
  }
  return constants;
}

constexpr u32 kVSPosition = std::to_underlying(ucode::ExportRegister::kVSPosition);
constexpr u32 kVSInterpolator0 = std::to_underlying(ucode::ExportRegister::kVSInterpolator0);

}  // namespace

REX_TEST_CASE("DXBC writes the vertex index before the base offset to r2.x",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // r3 = r<n>.xxxx, r4 its square, the position from r2.x, the interpolator from r0.x or r2.x.
  const auto build = [](u32 interpolator_temp) {
    corpus::Instruction splat =
        corpus::Alu(Vector::kMax, 3, false, 0b1111, {2, true}, {2, true}, {0, true});
    SetSwizzle(splat, 1, 0b01'10'11'00);
    SetSwizzle(splat, 2, 0b01'10'11'00);
    std::vector<corpus::Instruction> instructions = {
        splat, corpus::Alu(Vector::kMul, 4, false, 0b1111, {3, true}, {3, true}, {0, true})};
    AppendQuadratic(instructions, 5, 3, 4, 0);
    instructions.push_back(corpus::Export(kVSPosition, 5));
    instructions.push_back(corpus::Export(kVSInterpolator0, interpolator_temp));
    return corpus::AssembleExecs(instructions);
  };
  const std::array<Float4, 3> position =
      Quadratic({Float4{-1.0f, 1.0f, 0.0f, 1.0f}, Float4{3.0f, 1.0f, 0.0f, 1.0f},
                 Float4{-1.0f, -3.0f, 0.0f, 1.0f}});
  std::vector<WARPDraw> draws(2);
  for (WARPDraw& draw : draws) {
    std::ranges::copy(position, draw.constants.begin());
  }
  draws[1].vertex_index_offset = 5;
  for (u32 temp : {0u, 2u}) {
    Options options;
    options.interpolator_mask = 0b1;
    options.vertex_shader = TranslateVertexShader(
        build(temp), [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
          modification.vertex.gen_index_vtx = 1;
        });
    const auto results = Draw(device, corpus::AssembleExecs({corpus::Export(kColor0, 0)}), draws, 1,
                              1, nullptr, options);
    // The vertices 1 and 2 weigh a quarter each at the center.
    CHECK(std::abs(results[0][0][0] - 0.75f) < 1e-4f);
    CHECK(std::abs(results[1][0][0] - (temp ? 0.75f : 5.75f)) < 1e-4f);
  }
}

REX_TEST_CASE("DXBC interpolates in screen space without perspective correction",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 16;
  corpus::Instruction splat =
      corpus::Alu(Vector::kMax, 3, false, 0b1111, {0, true}, {0, true}, {0, true});
  SetSwizzle(splat, 1, 0b01'10'11'00);
  SetSwizzle(splat, 2, 0b01'10'11'00);
  std::vector<corpus::Instruction> instructions = {
      splat, corpus::Alu(Vector::kMul, 4, false, 0b1111, {3, true}, {3, true}, {0, true})};
  AppendQuadratic(instructions, 5, 3, 4, 0);
  AppendQuadratic(instructions, 6, 3, 4, 3);
  instructions.push_back(corpus::Export(kVSPosition, 5));
  instructions.push_back(corpus::Export(kVSInterpolator0, 6));
  const std::vector<u32> words = corpus::AssembleExecs(instructions);

  // A triangle around the target, the W of each vertex scaling its clip space position.
  constexpr f32 kW[] = {1.0f, 4.0f, 0.5f};
  constexpr f32 kXY[][2] = {{-1.0f, 1.0f}, {3.0f, 1.0f}, {-1.0f, -3.0f}};
  const std::array<Float4, 3> colors = {Float4{0.0f, 1.0f, 0.25f, 8.0f},
                                        Float4{1.0f, 0.0f, 0.5f, -8.0f},
                                        Float4{0.0f, 0.5f, 0.75f, 4.0f}};
  std::array<Float4, 3> positions;
  for (u32 i = 0; i < 3; ++i) {
    positions[i] = {kXY[i][0] * kW[i], kXY[i][1] * kW[i], 0.25f * kW[i], kW[i]};
  }
  std::vector<WARPDraw> draws(1);
  std::ranges::copy(Quadratic(positions), draws[0].constants.begin());
  std::ranges::copy(Quadratic(colors), draws[0].constants.begin() + 3);

  // The right half of the clip plane distance is negative, in clip space.
  for (bool clip : {false, true}) {
    for (bool disabled : {false, true}) {
      Options options;
      options.interpolator_mask = 0b1;
      options.vertex_shader = TranslateVertexShader(
          words, [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
            modification.vertex.persp_corr_dis = disabled;
            modification.vertex.user_clip_plane_count = clip ? 1 : 0;
          });
      draws[0].user_clip_plane = {-1.0f, 0.0f, 0.0f, 0.0f};
      const auto pixels = Draw(device, corpus::AssembleExecs({corpus::Export(kColor0, 0)}), draws,
                               kSize, kSize, nullptr, options)[0];
      for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
          CAPTURE(clip, disabled, x, y);
          const Float4& pixel = pixels[y * kSize + x];
          if (clip && x >= kSize / 2) {
            CHECK(pixel[0] == -12345.0f);
            continue;
          }
          f32 weights[3];
          weights[1] = (static_cast<f32>(x) + 0.5f) / (2 * kSize);
          weights[2] = (static_cast<f32>(y) + 0.5f) / (2 * kSize);
          weights[0] = 1.0f - weights[1] - weights[2];
          if (!disabled) {
            f32 sum = 0.0f;
            for (u32 i = 0; i < 3; ++i) {
              weights[i] /= kW[i];
              sum += weights[i];
            }
            for (f32& weight : weights) {
              weight /= sum;
            }
          }
          for (u32 j = 0; j < 4; ++j) {
            const f32 expected =
                weights[0] * colors[0][j] + weights[1] * colors[1][j] + weights[2] * colors[2][j];
            CHECK(std::abs(pixel[j] - expected) < 1e-3f);
          }
        }
      }
    }
  }
}

namespace {

constexpr u32 kFetchMemoryAddress = 0x100;
constexpr u32 kFetchMemoryDwords = 64;

/** Random dwords in the memory of both the device and the interpreter. */
void FillFetchMemory(WARPDevice& device, bool normal_floats, bool unordered = false) {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(7);
  std::vector<u32> memory(kFetchMemoryAddress / sizeof(u32) + kFetchMemoryDwords + 64);
  for (u32& dword : memory) {
    dword = random();
    if (normal_floats) {
      // An exponent that no bias takes out of range.
      dword = (dword & 0x807FFFFF) | (((dword >> 23) % 100 + 70) << 23);
    }
  }
  device.SetSharedMemory(memory, unordered);
  std::memcpy(rex::test::GetTestMemory().TranslatePhysical<u32*>(0), memory.data(),
              memory.size() * sizeof(u32));
}

WARPDraw VertexFetchDraw(f32 index, u32 size, u32 flags = 0) {
  WARPDraw draw;
  draw.constants[0] = {index, 11.0f, 12.0f, 13.0f};
  rex::xenos::VertexFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kVertex;
  fetch.address = kFetchMemoryAddress / sizeof(u32);
  fetch.size = size;
  fetch.dword_1 |= flags;
  std::memcpy(&draw.fetch, &fetch, sizeof(fetch));
  return draw;
}

/** c0 to r0 and r1, then fetch constant 0 indexed by r0.x to r1, exported. */
std::vector<u32> VertexFetchUcode(u32 format, u32 swizzle, u32 stride, u32 fields) {
  corpus::Instruction instruction = corpus::VertexFetchPosition(1, 0);
  // The helper's fetch constant is the last one, VertexFetchDraw sets the first.
  instruction.words[0] &= ~(u32{0b1111111} << 20);
  instruction.words[1] = swizzle | (format << 16) | fields;
  instruction.words[2] = stride;
  return corpus::AssembleExecs(
      {LoadConstant(0, 0), LoadConstant(1, 0), instruction, corpus::Export(kColor0, 1)});
}

}  // namespace

REX_TEST_CASE("DXBC converts vertex fetches like the interpreter", "[gpu][shader][dxbc][warp]") {
  using rex::xenos::VertexFormat;
  REQUIRE_WARP(device);
  std::vector<WARPDraw> draws;
  for (u32 i = 0; i < 16; ++i) {
    draws.push_back(VertexFetchDraw(static_cast<f32>(i) + 0.75f, kFetchMemoryDwords));
  }
  constexpr u32 kSwizzleXYZW = 0b011'010'001'000;
  const auto check = [&](u32 format, u32 swizzle, u32 fields) {
    CAPTURE(format, swizzle, fields);
    CheckLikeInterpreter(device, VertexFetchUcode(format, swizzle, 4, fields), draws);
  };
  for (const VertexFormat format :
       {VertexFormat::k_8_8_8_8, VertexFormat::k_2_10_10_10, VertexFormat::k_10_11_11,
        VertexFormat::k_11_11_10, VertexFormat::k_16_16, VertexFormat::k_16_16_16_16,
        VertexFormat::k_16_16_FLOAT, VertexFormat::k_16_16_16_16_FLOAT, VertexFormat::k_32,
        VertexFormat::k_32_32, VertexFormat::k_32_32_32_32, VertexFormat::k_32_FLOAT,
        VertexFormat::k_32_32_FLOAT, VertexFormat::k_32_32_32_FLOAT,
        VertexFormat::k_32_32_32_32_FLOAT}) {
    FillFetchMemory(device, !rex::gpu::fetch::IsExponentBiasExact(format));
    const u32 format_bits = std::to_underlying(format);
    // Unsigned and signed, normalized and integer.
    for (u32 fields : {0u, u32{1} << 12, u32{1} << 13, u32{3} << 12}) {
      check(format_bits, kSwizzleXYZW, fields);
    }
    for (rex::i32 exp_adjust : {-32, -5, 31}) {
      check(format_bits, kSwizzleXYZW,
            (u32{1} << 12) | ((static_cast<u32>(exp_adjust) & 0b111111) << 24));
    }
    // W, 1, nothing and Z.
    check(format_bits, 0b010'111'101'011, 0);
  }
  // Numbers without a name, as 8_8_8_8 and 16_16_FLOAT.
  FillFetchMemory(device, false);
  check(9, kSwizzleXYZW, 0);
  check(40, kSwizzleXYZW, 0);
}

REX_TEST_CASE("DXBC fetches every set of components with memory bound for memory export",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 k32x4Float = std::to_underlying(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  std::vector<WARPDraw> draws;
  for (u32 i = 0; i < 4; ++i) {
    draws.push_back(VertexFetchDraw(static_cast<f32>(i), kFetchMemoryDwords));
  }
  for (bool unordered : {false, true}) {
    FillFetchMemory(device, true, unordered);
    for (u32 components = 1; components < 16; ++components) {
      // 0 in place of the components left out.
      u32 swizzle = 0;
      for (u32 i = 0; i < 4; ++i) {
        swizzle |= (components & (1u << i) ? i : 4u) << (i * 3);
      }
      CAPTURE(unordered, components);
      CheckLikeInterpreter(device, VertexFetchUcode(k32x4Float, swizzle, 4, 0), draws);
    }
  }
}

REX_TEST_CASE("DXBC limits vertex fetches to the buffer like the interpreter",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  FillFetchMemory(device, true);
  std::vector<WARPDraw> draws;
  for (u32 size : {0u, 1u, 6u, 8u}) {
    for (u32 flags : {0u, u32{1} << 26, u32{1} << 30, (u32{1} << 26) | (u32{1} << 30)}) {
      for (f32 index : {-3.0f, 0.0f, 1.0f, 2.0f, 9.0f}) {
        draws.push_back(VertexFetchDraw(index, size, flags));
      }
    }
  }
  constexpr u32 k32x4Float = std::to_underlying(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  CheckLikeInterpreter(device, VertexFetchUcode(k32x4Float, 0b011'010'001'000, 4, 0), draws);
  // X and W only, which are not next to each other.
  CheckLikeInterpreter(device, VertexFetchUcode(k32x4Float, 0b011'111'111'000, 4, 0), draws);
}
