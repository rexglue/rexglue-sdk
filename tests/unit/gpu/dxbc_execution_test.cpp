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

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <limits>
#include <memory>
#include <random>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "fake_title_context.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "gpu/xenos/texture_border_color_frac.h"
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
using rex::xenos::ColorRenderTargetFormat;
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
        modification.pixel.param_gen_enable = options.param_gen;
        modification.pixel.param_gen_interpolator = kParamGenRegister;
        modification.SetFlatInterpolators(options.flat_interpolators);
      },
      options.scale);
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

#define REQUIRE_WARP(device)                \
  WARPDevice device;                        \
  if (!device.IsAvailable()) {              \
    SKIP("no software Direct3D 12 device"); \
  }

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
  const auto make = [](u32 mask, u32 centroid, u32 flat) {
    Modification modification;
    modification.pixel.interpolator_mask = mask;
    modification.pixel.interpolators_centroid = centroid;
    modification.SetFlatInterpolators(flat);
    return modification;
  };
  Modification modification = make(0b1111, 0b0101, 0);
  CHECK_FALSE(modification.pixel.interpolators_flat);
  CHECK(modification.GetFlatInterpolators() == 0);
  CHECK(modification.GetCentroidInterpolators() == 0b0101);
  // All of the others at the centroid.
  modification = make(0b1111, 0b0101, 0b1010);
  CHECK(modification.GetFlatInterpolators() == 0b1010);
  CHECK(modification.GetCentroidInterpolators() == 0b0101);
  CHECK(modification.pixel_rtv.interpolators_flat == 1);
  CHECK(modification.pixel_rtv.interpolators_smooth_centroid == 1);
  // Only a part of them.
  modification = make(0b1111, 0b0001, 0b1010);
  CHECK(modification.GetFlatInterpolators() == 0b1010);
  CHECK(modification.GetCentroidInterpolators() == 0);
  // One outside of the mask is neither.
  modification = make(0b0111, 0b0111, 0b1010);
  CHECK(modification.GetFlatInterpolators() == 0b0010);
  CHECK(modification.GetCentroidInterpolators() == 0b0101);
  modification = make(0b0011, 0b0011, 0b0011);
  CHECK(modification.GetFlatInterpolators() == 0b0011);
  CHECK(modification.GetCentroidInterpolators() == 0);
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
                                    nullptr, &multisample);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(guest_sample, kAlphas[i], results[i][0][0]);
      CHECK((results[i][0][0] != -12345.0f) ==
            (kAlphas[i] >= static_cast<f32>(guest_sample + 1) / 4.0f));
    }
  }
}

REX_TEST_CASE("DXBC ROV output wraps around the end of the EDRAM",
              "[gpu][window_offset][dxbc][warp][rov]") {
  REQUIRE_WARP(device);
  // The rows of a tile with the window offset in its base can go past the last EDRAM tile.
  constexpr u32 kEDRAMDwords = rex::xenos::kEDRAMSizeBytes / sizeof(u32);
  std::vector<WARPDraw> draws(2);
  rex::test::WARPEDRAM edram;
  for (u32 i = 0; i < draws.size(); ++i) {
    draws[i].constants[0] = {1.0f, 0.0f, 0.0f, static_cast<f32>(i) / 255.0f};
    edram.dwords.push_back(0xDEADBEEF);
  }
  edram.set = [&](rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t draw) {
    system.edram_rt_base_dwords_scaled[0] = kEDRAMDwords + static_cast<u32>(draw);
    system.edram_rt_format_flags[0] =
        rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(ColorRenderTargetFormat::k_8_8_8_8);
    std::ranges::fill(system.edram_rt_clamp[0], 1.0f);
    system.edram_rt_clamp[0][0] = system.edram_rt_clamp[0][1] = 0.0f;
    system.edram_rt_blend_factors_ops[0] =
        std::to_underlying(rex::xenos::BlendFactor::kOne) * 0x00010001u;
  };
  XenosOwner settings;
  const std::vector<u32> words = corpus::AssembleExecs(
      {corpus::Alu(ucode::AluVectorOpcode::kMax, 0, false, 0b1111, {0, false}, {0, false},
                   {0, true}),
       corpus::Export(std::to_underlying(ucode::ExportRegister::kPSColor0), 0)});
  rex::test::PreparedDXBC prepared(words, rex::xenos::ShaderType::kPixel, true, settings,
                                   rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                                   [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                                     modification.pixel.interpolator_mask = 0;
                                     modification.pixel.rov_depth_stencil_disabled = 1;
                                   });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {}, &edram);
  for (u32 i = 0; i < draws.size(); ++i) {
    CAPTURE(i);
    CHECK(edram.dwords[i] == ((i << 24) | 0xFF));
  }
}
