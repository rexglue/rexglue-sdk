/**
 * @file        tests/unit/gpu/d3d12/dxbc_execution_test.cpp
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
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/console_records.h"
#include "gpu/cpu_code_emitter.h"
#include "gpu/d3d12_warp_draw.h"
#include "gpu/dxbc_translate_fixture.h"
#include "gpu/fake_title_context.h"
#include "gpu/xenos/d3d12/blend_state.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/texture_border_color.h"
#include "xenos/shader/interpreter.h"
#include "xenos/shader/texture_border_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/vertex_fetch_code.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"
#include "gpu/ucode_corpus.h"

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
  rex::gpu::draw_state::Alpha2BitOutputs alpha_2bit;
  /** Required with interpolators. */
  std::vector<rex::u8> vertex_shader;
  rex::gpu::MathAccuracy texture_fetch = rex::gpu::MathAccuracy::kExact;
};

std::vector<std::vector<Float4>> Draw(WARPDevice& device, const std::vector<u32>& words,
                                      const std::vector<WARPDraw>& draws, u32 width = 1,
                                      u32 height = 1, const WARPTexture* texture = nullptr,
                                      const Options& options = {},
                                      const rex::test::WARPBlendTarget* blend_target = nullptr) {
  XenosOwner settings;
  rex::test::PreparedDXBC prepared(
      words, rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel.interpolator_mask = options.interpolator_mask;
        modification.pixel.param_gen_enable = options.param_gen;
        modification.pixel.param_gen_interpolator = kParamGenRegister;
        modification.SetFlatInterpolators(options.flat_interpolators);
        modification.SetAlpha2BitOutputs(options.alpha_2bit);
      },
      options.scale);
  rex::gpu::DXBCOptions translator_options = rex::test::ConsoleDXBCOptions();
  translator_options.texture_fetch = options.texture_fetch;
  prepared.Translator().SetOptions(translator_options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  return device.Run(prepared.Bytes(), prepared.Shader(), draws, width, height, texture,
                    options.vertex_shader, nullptr, nullptr, blend_target);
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
  /** In 1/2 texel steps, for every axis. */
  i32 offset = 0;
  /** Added to offset, one for each axis. */
  std::array<i32, 3> axis_offsets = {};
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
  const auto get_offset = [&](u32 axis) {
    return static_cast<u32>(options.offset + options.axis_offsets[axis]) & 0b11111;
  };
  fetch.words[2] = u32{options.use_register_gradients} |
                   (std::to_underlying(rex::xenos::SampleLocation::kCenter) << 1) |
                   (std::to_underlying(options.dimension) << 14) | (get_offset(0) << 16) |
                   (get_offset(1) << 21) | (get_offset(2) << 26);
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

REX_TEST_CASE("DXBC cube doubles the major axis like the interpreter", "[gpu]") {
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

REX_TEST_CASE("DXBC muls_prev2 multiplies when the interpreter does", "[gpu]") {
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

REX_TEST_CASE("DXBC dst takes w of the second operand like the interpreter", "[gpu]") {
  REQUIRE_WARP(device);
  // dst r2, r0, r1.
  const std::vector<u32> words = corpus::AssembleExecs(
      {LoadConstant(0, 0), LoadConstant(1, 1),
       corpus::Alu(Vector::kDst, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
       corpus::Export(kColor0, 2)});
  std::vector<WARPDraw> draws(1);
  draws[0].constants[0] = {1.0f, 2.0f, 3.0f, 4.0f};
  draws[0].constants[1] = {5.0f, 6.0f, 7.0f, 8.0f};
  CHECK(Interpret(words, draws[0]) == Float4{1.0f, 12.0f, 3.0f, 8.0f});
  CheckLikeInterpreter(device, words, draws);
}

REX_TEST_CASE("DXBC keeps the predicate of the vector operation as the console does (A-PREDPAIR)",
              "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("A-PREDPAIR.txt");
  REQUIRE(records.columns == "vector_opcode,scalar_opcode,a,b,c,predicate");
  constexpr u32 kPredicatedOnTrue = 0b11u << 27;
  std::map<std::pair<u32, u32>, std::vector<size_t>> pairs;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    pairs[{record[0], record[1]}].push_back(i);
  }
  CHECK(pairs.size() == 32);
  for (const auto& [opcodes, indices] : pairs) {
    std::vector<WARPDraw> draws;
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      WARPDraw draw;
      for (u32 i = 0; i < 3; ++i) {
        draw.constants[i].fill(std::bit_cast<f32>(record[2 + i]));
      }
      draw.constants[4] = {1.0f, 1.0f, 1.0f, 1.0f};
      draws.push_back(draw);
    }
    corpus::Instruction predicated = LoadConstant(5, 4);
    predicated.words[1] |= kPredicatedOnTrue;
    const auto results =
        Draw(device,
             corpus::AssembleExecs(
                 {LoadConstant(0, 0), LoadConstant(1, 1), LoadConstant(2, 2), LoadConstant(5, 3),
                  corpus::Alu(static_cast<Vector>(opcodes.first), 3, false, 0b1111, {0, true},
                              {1, true}, {2, true}, static_cast<Scalar>(opcodes.second), 4, 0b0001),
                  predicated, corpus::Export(kColor0, 5)}),
             draws);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(indices[i], opcodes.first, opcodes.second);
      CHECK(results[i][0][0] == static_cast<f32>(records.GetRecord(indices[i])[5]));
    }
  }
}

REX_TEST_CASE("DXBC calls run the subroutine and return", "[gpu]") {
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

REX_TEST_CASE("DXBC calls nest up to 4 deep", "[gpu]") {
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

REX_TEST_CASE("DXBC outputs the alpha of the 2 bit alpha blends", "[gpu]") {
  REQUIRE_WARP(device);
  std::vector<f32> alphas = {kNaN, -1.0f, 2.0f, kInf, -kInf};
  for (u32 i = 0; i < 256; ++i) {
    alphas.push_back(static_cast<f32>(i) / 255.0f);
  }
  std::vector<WARPDraw> draws(alphas.size());
  for (size_t i = 0; i < alphas.size(); ++i) {
    draws[i].constants[0] = {0.25f, 0.5f, 0.75f, alphas[i]};
  }
  using rex::gpu::draw_state::Alpha2BitOutputs;
  using rex::gpu::draw_state::RT0DualSource;
  for (const Alpha2BitOutputs& outputs : {
           Alpha2BitOutputs{0, false, RT0DualSource::kAlphaSquare},
           Alpha2BitOutputs{1, false, RT0DualSource::kAlphaSquare},
           Alpha2BitOutputs{0, true, RT0DualSource::kAlphaSquare},
           Alpha2BitOutputs{0, true, RT0DualSource::kAlphaOne},
           Alpha2BitOutputs{1, false, RT0DualSource::kNone},
           Alpha2BitOutputs{1, true, RT0DualSource::kNone},
       }) {
    Options options;
    options.alpha_2bit = outputs;
    const auto results =
        Draw(device, corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}), draws,
             1, 1, nullptr, options);
    for (size_t i = 0; i < alphas.size(); ++i) {
      CAPTURE(outputs.targets, outputs.is_cut, outputs.rt0_dual_source, alphas[i]);
      const f32 alpha = outputs.rt0_dual_source == RT0DualSource::kAlphaSquare
                            ? rex::gpu::draw_state::GetAlphaSquare2Bit(outputs.is_cut, alphas[i])
                            : rex::gpu::draw_state::GetAlpha2Bit(outputs.is_cut, alphas[i]);
      CHECK(results[i][0] == Float4{0.25f, 0.5f, 0.75f, alpha});
    }
  }
}

namespace {

constexpr f32 kUNorm8 = 1.0f / 255.0f;

/** The records of a format and an RB_BLENDCONTROL in O-BLEND2BIT, by the pair. */
std::map<std::pair<u32, u32>, std::vector<std::span<const u32>>> GetBlendCases(
    const rex::test::ConsoleRecords& records) {
  REQUIRE(records.columns == "format,control,source,dest,texel");
  std::map<std::pair<u32, u32>, std::vector<std::span<const u32>>> cases;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    cases[{record[0], record[1]}].push_back(record);
  }
  CHECK(cases.size() == 16);
  return cases;
}

std::vector<WARPDraw> GetBlendDraws(const std::vector<std::span<const u32>>& records) {
  std::vector<WARPDraw> draws(records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    const f32 source = static_cast<f32>(records[i][2]) * kUNorm8;
    draws[i].constants[0] = {source, 0.7f, 0.3f, source};
  }
  return draws;
}

D3D12_BLEND GetBlend(rex::xenos::BlendFactor factor) {
  using enum rex::xenos::BlendFactor;
  switch (factor) {
    case kZero:
      return D3D12_BLEND_ZERO;
    case kOne:
      return D3D12_BLEND_ONE;
    case kSrcAlpha:
      return D3D12_BLEND_SRC_ALPHA;
    default:
      REQUIRE(factor == kOneMinusSrcAlpha);
      return D3D12_BLEND_INV_SRC_ALPHA;
  }
}

/** Of a texel of k_2_10_10_10 with one of the console. */
u32 GetLargestColorDifference(u32 texel, u32 console) {
  u32 largest = 0;
  for (u32 shift = 0; shift < 30; shift += 10) {
    const i32 difference =
        static_cast<i32>((texel >> shift) & 1023) - static_cast<i32>((console >> shift) & 1023);
    largest = std::max(largest, static_cast<u32>(std::abs(difference)));
  }
  return largest;
}

rex::gpu::draw_state::Alpha2BitOutputs GetOutputs(ColorRenderTargetFormat format, u32 control,
                                                  bool dual_source_supported) {
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::reg::RB_MODECONTROL mode{};
  mode.edram_mode = rex::xenos::EDRAMMode::kColorDepth;
  (*registers)[rex::xenos::reg::RB_MODECONTROL::kRegisterIndex] = mode.value;
  rex::xenos::reg::RB_COLOR_INFO color_info{};
  color_info.color_format = format;
  (*registers)[rex::xenos::reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = color_info.value;
  (*registers)[rex::xenos::Register::RB_COLOR_MASK] = 0xF;
  (*registers)[rex::xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = control;
  return rex::gpu::draw_state::GetAlpha2BitOutputs(*registers, 0b1, dual_source_supported);
}

}  // namespace

REX_TEST_CASE("Direct3D 12 blends of a 2 bit alpha store the result of the console (O-BLEND2BIT)",
              "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("O-BLEND2BIT.txt");
  constexpr u32 kLerp = 0x07060706;
  constexpr u32 kAlphaZero = 0x00060006;
  constexpr u32 kOneInverse = 0x07010701;
  for (const auto& [key, case_records] : GetBlendCases(records)) {
    const auto [format_value, control_value] = key;
    const auto format = static_cast<ColorRenderTargetFormat>(format_value);
    const ColorRenderTargetFormat storage_format = rex::xenos::GetStorageColorFormat(format);
    const bool is_unorm = storage_format == ColorRenderTargetFormat::k_2_10_10_10;
    const bool is_cut = rex::gpu::draw_state::IsAlphaCutFrom10Bit(format);
    rex::xenos::reg::RB_BLENDCONTROL control{};
    control.value = control_value;
    for (const bool dual_source_supported : {true, false}) {
      Options options;
      options.alpha_2bit = GetOutputs(format, control_value, dual_source_supported);
      rex::test::WARPBlendTarget target;
      target.format = is_unorm ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
      target.blend = {.BlendEnable = TRUE,
                      .LogicOpEnable = FALSE,
                      .SrcBlend = GetBlend(control.color_srcblend),
                      .DestBlend = GetBlend(control.color_destblend),
                      .BlendOp = D3D12_BLEND_OP_ADD,
                      .SrcBlendAlpha = GetBlend(control.alpha_srcblend),
                      .DestBlendAlpha = GetBlend(control.alpha_destblend),
                      .BlendOpAlpha = D3D12_BLEND_OP_ADD,
                      .LogicOp = D3D12_LOGIC_OP_NOOP,
                      .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL};
      rex::gpu::d3d12::SetPixelShaderOutputFactors(target.blend, options.alpha_2bit.rt0_dual_source,
                                                   (options.alpha_2bit.targets & 1) != 0,
                                                   storage_format);
      for (const std::span<const u32> record : case_records) {
        const f32 dest = static_cast<f32>(record[3]) * kUNorm8;
        const f32 dest_color = std::floor(dest * 1023.0f + 0.5f) / 1023.0f;
        target.dest.push_back(
            {dest_color, dest_color, dest_color, rex::gpu::draw_state::GetAlpha2Bit(is_cut, dest)});
      }
      const auto results =
          Draw(device, corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
               GetBlendDraws(case_records), 1, 1, nullptr, options, &target);
      u32 alpha_mismatches = 0;
      for (size_t i = 0; i < case_records.size(); ++i) {
        const u32 console = case_records[i][4];
        CAPTURE(format, control_value, dual_source_supported, case_records[i][2],
                case_records[i][3]);
        u32 alpha = 0;
        if (is_unorm) {
          const u32 texel = std::bit_cast<u32>(results[i][0][0]);
          CHECK(GetLargestColorDifference(texel, console) <= (is_cut ? 2u : 1u));
          alpha = texel >> 30;
        } else {
          const u32 half = std::bit_cast<u32>(results[i][0][1]) >> 16;
          alpha = static_cast<u32>(std::lround(
              std::min(rex::xenos::HalfToFloat(static_cast<rex::u16>(half), true), 1.0f) * 3.0f));
        }
        CHECK(std::abs(static_cast<i32>(alpha) - static_cast<i32>(console >> 30)) <= 1);
        alpha_mismatches += alpha != console >> 30;
      }
      const bool is_exact = control_value == kAlphaZero
                                ? dual_source_supported || !is_cut
                                : !is_cut && ((control_value == kLerp && dual_source_supported) ||
                                              (control_value == kOneInverse && is_unorm));
      CAPTURE(format, control_value, dual_source_supported);
      if (is_exact) {
        CHECK(alpha_mismatches == 0);
      } else {
        CHECK(alpha_mismatches <= 21);
      }
    }
  }
}

namespace {

/** Draws to a target with ROV and returns the dwords of the EDRAM after the draws. */
std::vector<u32> DrawROV(WARPDevice& device, const std::vector<WARPDraw>& draws,
                         std::vector<u32> dest, ColorRenderTargetFormat format, u32 control) {
  rex::test::WARPEDRAM edram;
  edram.dwords = std::move(dest);
  edram.set = [&](rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t) {
    system.edram_rt_format_flags[0] = rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(format);
    const f32 color_max =
        rex::xenos::GetStorageColorFormat(format) == ColorRenderTargetFormat::k_2_10_10_10
            ? 1.0f
            : 31.875f;
    system.edram_rt_clamp[0][0] = system.edram_rt_clamp[0][1] = 0.0f;
    system.edram_rt_clamp[0][2] = color_max;
    system.edram_rt_clamp[0][3] = 1.0f;
    system.edram_rt_blend_factors_ops[0] =
        rex::gpu::draw_state::GetInterlockBlendFactorsOps(control);
  };
  XenosOwner settings;
  rex::test::PreparedDXBC prepared(
      corpus::AssembleExecs({LoadConstant(0, 0), corpus::Export(kColor0, 0)}),
      rex::xenos::ShaderType::kPixel, true, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel.interpolator_mask = 0;
        modification.pixel.rov_depth_stencil_disabled = 1;
        modification.SetROVMSAASamples(rex::xenos::MSAASamples::k1X);
        modification.SetROVColorFormat(0, format);
        modification.pixel.rov_no_blend = control == rex::gpu::draw_state::kBlendControlNoBlend;
        modification.pixel.rov_alpha_2bit = 1;
      });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {}, &edram);
  return edram.dwords;
}

}  // namespace

REX_TEST_CASE("DXBC ROV output of a 2 bit alpha is the one of the console (O-BLEND2BIT)", "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords stores = rex::test::ReadConsoleRecords("O-STORE2BIT.txt");
  REQUIRE(stores.columns == "format,source,texel");
  // The texel of every color without blending, by the format.
  std::map<u32, std::vector<u32>> texels;
  for (size_t i = 0; i < stores.count; ++i) {
    const std::span<const u32> record = stores.GetRecord(i);
    REQUIRE(record[1] == texels[record[0]].size());
    texels[record[0]].push_back(record[2]);
  }
  for (const auto& [format_value, console] : texels) {
    const auto format = static_cast<ColorRenderTargetFormat>(format_value);
    std::vector<WARPDraw> draws(console.size());
    for (size_t i = 0; i < draws.size(); ++i) {
      draws[i].constants[0].fill(static_cast<f32>(i) * kUNorm8);
    }
    const std::vector<u32> results = DrawROV(device, draws, std::vector<u32>(draws.size()), format,
                                             rex::gpu::draw_state::kBlendControlNoBlend);
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(format, i);
      CHECK(results[i] >> 30 == console[i] >> 30);
    }
  }

  const rex::test::ConsoleRecords blends = rex::test::ReadConsoleRecords("O-BLEND2BIT.txt");
  for (const auto& [key, case_records] : GetBlendCases(blends)) {
    const auto [format_value, control] = key;
    const auto format = static_cast<ColorRenderTargetFormat>(format_value);
    std::vector<u32> dest;
    for (const std::span<const u32> record : case_records) {
      dest.push_back(texels.at(format_value)[record[3]]);
    }
    const std::vector<u32> results =
        DrawROV(device, GetBlendDraws(case_records), std::move(dest), format, control);
    for (size_t i = 0; i < case_records.size(); ++i) {
      const u32 console = case_records[i][4];
      CAPTURE(format, control, case_records[i][2], case_records[i][3]);
      CHECK(results[i] >> 30 == console >> 30);
      if (rex::xenos::GetStorageColorFormat(format) == ColorRenderTargetFormat::k_2_10_10_10) {
        CHECK(GetLargestColorDifference(results[i], console) <=
              (rex::gpu::draw_state::IsAlphaCutFrom10Bit(format) ? 2u : 1u));
      }
    }
  }
}

REX_TEST_CASE("DXBC ignores the gradient exponent biases of the fetch constant", "[gpu]") {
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
  };
  const Case cases[] = {{0, 0}, {2, 0}, {0, 3}, {-1, -1}, {-16, 15}};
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
        CHECK(std::abs(pixel[0] - 1.0f) < 0.02f);
      }
    }
  }
}

REX_TEST_CASE("DXBC unnormalized coordinates address the texels of a locked mip", "[gpu]") {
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

REX_TEST_CASE("DXBC writes the vertex index before the base offset to r2.x", "[gpu]") {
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

REX_TEST_CASE("DXBC truncates texture coordinates to 1/64 of a host texel", "[gpu]") {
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

REX_TEST_CASE("DXBC cube map fetches don't blend across the edges of their faces", "[gpu]") {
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
  for (bool use_computed_lod : {false, true}) {
    // The console ignores the z offset of a cube map, so it selects the same face.
    for (const i32 offset_z : {0, 3}) {
      fetch.use_computed_lod = use_computed_lod;
      fetch.axis_offsets = {0, 0, offset_z};
      const auto results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture, options);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(use_computed_lod, offset_z, i);
        constexpr f32 kX[] = {0.0f, 3.5f, 7.0f};
        const size_t face = i / 3;
        CHECK(results[i][0] ==
              Float4{kX[i % 3], 2.0f, static_cast<f32>(kFaces[face].second), 1.0f});
      }
    }
  }
}

REX_TEST_CASE("DXBC cube map fetches ignore the z offset as the console does (T-CUBEOFFSETZ)",
              "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-CUBEOFFSETZ.txt");
  REQUIRE(records.columns == "offset_z,s,t,face,x,y,z,w");
  constexpr u32 kSize = 8;
  constexpr u32 kCodeStep = 256 / kSize;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = 6;
  texture.slice_texel = [](u32, u32 x, u32 y, u32 face) {
    return Float4{static_cast<f32>(40 * face + 20) / 255.0f,
                  static_cast<f32>(kCodeStep * x + 16) / 255.0f,
                  static_cast<f32>(kCodeStep * y + 16) / 255.0f, 1.0f};
  };
  // The records that one shader fetches, by the offset.
  std::map<i32, std::vector<size_t>> groups;
  for (size_t i = 0; i < records.count; ++i) {
    groups[static_cast<i32>(records.GetRecord(i)[0])].push_back(i);
  }
  for (const auto& [offset_z, indices] : groups) {
    std::vector<WARPDraw> draws;
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = DataDimension::kCube;
      draw.constants[0] = {std::bit_cast<f32>(record[1]), std::bit_cast<f32>(record[2]),
                           std::bit_cast<f32>(record[3]), 0.0f};
      draws.push_back(draw);
    }
    FetchOptions fetch;
    fetch.dimension = FetchOpDimension::kCube;
    fetch.use_computed_lod = false;
    fetch.axis_offsets = {0, 0, offset_z};
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = records.GetRecord(indices[i]);
      CAPTURE(offset_z, indices[i], results[i][0]);
      // A point fetch reads one texel code. The console holds it in fewer bits than a float.
      for (u32 j = 0; j < 4; ++j) {
        CHECK(std::abs(results[i][0][j] - std::bit_cast<f32>(record[4 + j])) < 1.0f / 4096.0f);
      }
    }
  }
}

namespace {

/** The host address modes for the clamp modes, the border ones for every mode with a border. */
constexpr D3D12_TEXTURE_ADDRESS_MODE kClampAddressModes[] = {
    D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
    D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
    D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
    D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER};

/** 1 plus the index of the texel that a clamp mode reads along an axis, or 0 for the border. */
f32 ClampModeTexel(ClampMode mode, i32 texel, i32 size) {
  const auto modulo = [](i32 value, i32 divisor) {
    return ((value % divisor) + divisor) % divisor;
  };
  switch (mode) {
    case ClampMode::kRepeat:
      texel = modulo(texel, size);
      break;
    case ClampMode::kMirroredRepeat:
      texel = modulo(texel, 2 * size);
      texel = std::min(texel, 2 * size - 1 - texel);
      break;
    case ClampMode::kMirrorClampToEdge:
    case ClampMode::kMirrorClampToHalfway:
    case ClampMode::kMirrorClampToBorder:
      texel = std::max(texel, -1 - texel);
      break;
    default:
      break;
  }
  if (std::to_underlying(mode) >= std::to_underlying(ClampMode::kClampToHalfway) &&
      (texel < 0 || texel >= size)) {
    return 0.0f;
  }
  return static_cast<f32>(1 + std::clamp(texel, 0, size - 1));
}

/** The linear sample along an axis at a coordinate, after the coordinate clamp of the mode. */
f32 ClampModeSample(ClampMode mode, f32 coordinate, i32 size, bool is_cube_face) {
  if (is_cube_face || mode == ClampMode::kClampToHalfway) {
    coordinate = std::clamp(coordinate, 0.0f, 1.0f);
  } else if (mode == ClampMode::kMirrorClampToHalfway) {
    coordinate = std::min(std::abs(coordinate), 1.0f);
  }
  const f32 position = coordinate * static_cast<f32>(size) - 0.5f;
  const f32 first = std::floor(position);
  const f32 weight = position - first;
  return (1.0f - weight) * ClampModeTexel(mode, static_cast<i32>(first), size) +
         weight * ClampModeTexel(mode, static_cast<i32>(first) + 1, size);
}

}  // namespace

REX_TEST_CASE("DXBC fetches take the edge, the border or the other side as the clamp mode says",
              "[gpu]") {
  REQUIRE_WARP(device);
  constexpr i32 kSize = 8;
  // The modes with a border of the console are clamped and mirrored by the shader.
  for (bool is_cube : {false, true}) {
    for (u32 mode = 0; mode < 8; ++mode) {
      const auto clamp_mode = static_cast<ClampMode>(mode);
      WARPTexture texture;
      texture.width = kSize;
      texture.height = kSize;
      texture.depth_or_array_size = is_cube ? 6 : 1;
      texture.linear = true;
      texture.address_u = texture.address_v = kClampAddressModes[mode];
      texture.slice_texel = [](u32, u32 x, u32 y, u32 z) {
        return Float4{static_cast<f32>(1 + x), static_cast<f32>(1 + y), static_cast<f32>(z), 1.0f};
      };
      texture.texel = [](u32, u32 x, u32 y) {
        return Float4{static_cast<f32>(1 + x), static_cast<f32>(1 + y), 2.0f, 1.0f};
      };
      std::vector<WARPDraw> draws;
      std::vector<f32> expected;
      for (i32 i = -8; i <= 24; ++i) {
        const f32 coordinate = static_cast<f32>(i) / 16.0f;
        WARPDraw draw;
        draw.fetch = MakeFetch(kSize, kSize);
        draw.fetch.clamp_x = draw.fetch.clamp_y = clamp_mode;
        if (is_cube) {
          draw.fetch.dimension = DataDimension::kCube;
        }
        const f32 base = is_cube ? 1.0f : 0.0f;
        draw.constants[0] = {base + coordinate, base + 2.5f / kSize, 2.0f, 0.0f};
        draws.push_back(draw);
        expected.push_back(ClampModeSample(clamp_mode, coordinate, kSize, is_cube));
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

REX_TEST_CASE("DXBC point fetches of border texels return the console's sign modes", "[gpu]") {
  REQUIRE_WARP(device);
  using Sign = rex::xenos::TextureSign;
  const std::vector<u32> words = corpus::AssembleExecs(
      {LoadConstant(0, 0), Fetch(FetchOptions{}), corpus::Export(kColor0, 1)});
  for (const Sign sign : {Sign::kUnsigned, Sign::kSigned, Sign::kUnsignedBiased, Sign::kGamma}) {
    for (u32 color = 0; color < 4; ++color) {
      for (const bool integer : {false, true}) {
        WARPDraw draw;
        draw.fetch = MakeFetch(1, 1);
        draw.fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
        draw.fetch.clamp_x = draw.fetch.clamp_y = ClampMode::kClampToBorder;
        draw.fetch.sign_x = draw.fetch.sign_y = draw.fetch.sign_z = draw.fetch.sign_w = sign;
        draw.fetch.border_color = static_cast<rex::xenos::BorderColor>(color);
        draw.fetch.num_format = integer;
        draw.constants[0] = {2.0f, 2.0f, 0.0f, 0.0f};
        // An integer point fetch reads signed components through the unsigned texture.
        const u32 twos_complement = integer && sign == Sign::kSigned ? 0b1111 : 0;
        const rex::u8 signs = rex::xenos::SwizzleSigns(draw.fetch);
        draw.texture_swizzled_signs = twos_complement ? rex::u8{0} : signs;
        draw.texture_conversion_bits =
            rex::gpu::GetTextureConversionBits(draw.fetch, signs, twos_complement);
        const std::array<f32, 4> border_color = rex::gpu::GetTextureBorderColor(
            draw.fetch.border_color, false,
            rex::gpu::GetTextureBorderValues(draw.fetch, signs, twos_complement));
        // The view swaps x with y and z with w, which have other bytes in colors 2 and 3.
        for (const bool is_swapped : {false, true}) {
          WARPTexture texture;
          texture.point_sampled = true;
          texture.address_u = texture.address_v = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
          texture.border_color = border_color;
          if (is_swapped) {
            texture.component_mapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, 3, 2);
          }
          texture.texel = [](u32, u32, u32) { return Float4{9.0f, 9.0f, 9.0f, 9.0f}; };
          const Float4 result = Draw(device, words, {draw}, 1, 1, &texture)[0][0];
          for (u32 component = 0; component < 4; ++component) {
            const u32 source = is_swapped ? component ^ 1 : component;
            const u32 byte = rex::gpu::fetch::kBorderColors8[color][source];
            f32 expected = std::bit_cast<f32>(rex::gpu::fetch::kBorderColorBits[color][source]);
            if (sign == Sign::kSigned || sign == Sign::kUnsignedBiased) {
              expected = byte != 255 ? 0.0f : integer ? 127.0f : 1.0f;
            } else if (integer) {
              expected = static_cast<f32>(byte);
            }
            CAPTURE(std::to_underlying(sign), color, integer, is_swapped, component);
            CHECK(result[component] == expected);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC fetches clamp each axis by its own clamp mode", "[gpu]") {
  REQUIRE_WARP(device);
  constexpr i32 kSize = 8;
  struct Shape {
    FetchOpDimension dimension;
    u32 axis_count;
  };
  for (const Shape shape :
       {Shape{FetchOpDimension::k1D, 1}, Shape{FetchOpDimension::k2D, 2},
        Shape{FetchOpDimension::k3DOrStacked, 3}, Shape{FetchOpDimension::kCube, 2}}) {
    const bool is_cube = shape.dimension == FetchOpDimension::kCube;
    const bool is_3d = shape.dimension == FetchOpDimension::k3DOrStacked;
    for (u32 axis = 0; axis < shape.axis_count; ++axis) {
      for (u32 mode = 0; mode < 8; ++mode) {
        const auto clamp_mode = static_cast<ClampMode>(mode);
        WARPTexture texture;
        texture.width = kSize;
        texture.height = shape.axis_count > 1 ? kSize : 1;
        texture.depth_or_array_size = is_3d ? kSize : is_cube ? 6 : 1;
        texture.is_3d = is_3d;
        texture.linear = true;
        // The other axes wrap, so only the clamp mode of the tested one changes a result.
        D3D12_TEXTURE_ADDRESS_MODE address_modes[3] = {D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                                                       D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                                                       D3D12_TEXTURE_ADDRESS_MODE_WRAP};
        address_modes[axis] = kClampAddressModes[mode];
        texture.address_u = address_modes[0];
        texture.address_v = address_modes[1];
        texture.address_w = address_modes[2];
        texture.slice_texel = [](u32, u32 x, u32 y, u32 z) {
          return Float4{static_cast<f32>(1 + x), static_cast<f32>(1 + y), static_cast<f32>(1 + z),
                        1.0f};
        };
        std::vector<WARPDraw> draws;
        std::vector<f32> expected;
        for (i32 i = -8; i <= 24; ++i) {
          const f32 coordinate = static_cast<f32>(i) / 16.0f;
          WARPDraw draw;
          draw.fetch = MakeFetch(kSize, kSize);
          if (shape.dimension == FetchOpDimension::k1D) {
            draw.fetch.dimension = DataDimension::k1D;
            draw.fetch.size_1d.width = kSize - 1;
          } else if (is_3d) {
            draw.fetch.dimension = DataDimension::k3D;
            draw.fetch.size_3d.width = kSize - 1;
            draw.fetch.size_3d.height = kSize - 1;
            draw.fetch.size_3d.depth = kSize - 1;
            draw.fetch.vol_mag_filter = draw.fetch.vol_min_filter = 1;
          } else if (is_cube) {
            draw.fetch.dimension = DataDimension::kCube;
          }
          draw.fetch.clamp_x = axis == 0 ? clamp_mode : ClampMode::kRepeat;
          draw.fetch.clamp_y = axis == 1 ? clamp_mode : ClampMode::kRepeat;
          draw.fetch.clamp_z = axis == 2 ? clamp_mode : ClampMode::kRepeat;
          // The other axes read the center of texel 2.
          Float4 coordinates = {2.5f / kSize, 2.5f / kSize, is_cube ? 2.0f : 2.5f / kSize, 0.0f};
          coordinates[axis] = coordinate;
          if (is_cube) {
            coordinates[0] += 1.0f;
            coordinates[1] += 1.0f;
          }
          draw.constants[0] = coordinates;
          draws.push_back(draw);
          expected.push_back(ClampModeSample(clamp_mode, coordinate, kSize, is_cube));
        }
        FetchOptions fetch;
        fetch.dimension = shape.dimension;
        const auto results = Draw(
            device,
            corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
            draws, 1, 1, &texture, Options());
        for (size_t i = 0; i < draws.size(); ++i) {
          CAPTURE(static_cast<int>(shape.dimension), axis, mode, i);
          // The shader adds 1.5 / 1024 of a texel.
          CHECK(std::abs(results[i][0][axis] - expected[i]) <= 1.0f / 32.0f);
        }
      }
    }
  }
}

REX_TEST_CASE("The DXBC LOD of a cube map is the one of its coordinates within the faces",
              "[gpu]") {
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
      // Register gradients are in face units, and the console ignores their z.
      draw.constants[2] = {gradient, 0.0f, gradient * 100.0f, 0.0f};
      draw.constants[3] = {0.0f, gradient * 0.5f, -100.0f, 0.0f};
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

REX_TEST_CASE("DXBC unnormalized register gradients of a cube map are in texels of the face",
              "[gpu]") {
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
  std::vector<WARPDraw> draws;
  std::vector<f32> expected;
  for (u32 i = 0; i < 8; ++i) {
    const f32 lod = 0.5f + 0.5f * static_cast<f32>(i);
    const f32 texels = std::exp2(lod);
    WARPDraw draw;
    draw.fetch = MakeFetch(kSize, kSize);
    draw.fetch.dimension = DataDimension::kCube;
    draw.fetch.mip_max_level = 6;
    // Clamp to edge, under which the coordinates and the gradients count texels.
    draw.constants[0] = {1.5f * kSize, 1.5f * kSize, 2.0f, 0.0f};
    draw.constants[1] = {texels, 0.0f, 0.0f, 0.0f};
    draw.constants[2] = {0.0f, texels * 0.5f, 0.0f, 0.0f};
    draws.push_back(draw);
    expected.push_back(lod);
  }
  FetchOptions fetch;
  fetch.dimension = FetchOpDimension::kCube;
  fetch.mip_filter = TextureFilter::kLinear;
  fetch.unnormalized = true;
  fetch.use_register_gradients = true;
  const auto results =
      Draw(device,
           corpus::AssembleExecs({LoadConstant(0, 0), LoadConstant(3, 1), LoadConstant(4, 2),
                                  SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3),
                                  SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4),
                                  Fetch(fetch), corpus::Export(kColor0, 1)}),
           draws, 1, 1, &texture);
  for (size_t i = 0; i < draws.size(); ++i) {
    CAPTURE(i, expected[i]);
    CHECK(std::abs(results[i][0][0] - expected[i]) < 0.05f);
  }
}

REX_TEST_CASE(
    "DXBC cube map fetches with register gradients read the console's level (T-CUBEREGGRAD)",
    "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords texels =
      rex::test::ReadConsoleRecords("T-CUBEREGGRAD.texels.txt");
  REQUIRE(texels.columns == "word");
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-CUBEREGGRAD.txt");
  REQUIRE(records.columns == "op,linear,mip_linear,mode,s,t,face,h_x,h_y,h_z,v_x,v_y,v_z,x,y,z,w");
  constexpr u32 kSize = 64;
  // The file holds levels 2 to 6, and no record reads a lower level.
  constexpr u32 kFirstLevel = 2;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = 6;
  texture.mip_count = 7;
  texture.slice_texel = [&texels](u32 mip, u32 x, u32 y, u32 face) {
    if (mip < kFirstLevel) {
      return Float4{};
    }
    size_t offset = 0;
    for (u32 level = kFirstLevel; level < mip; ++level) {
      offset += size_t{kSize >> level} * (kSize >> level) * 6;
    }
    const u32 size = kSize >> mip;
    const u32 word = texels.words[offset + (size_t{face} * size + y) * size + x];
    Float4 texel;
    for (u32 i = 0; i < 4; ++i) {
      texel[i] = static_cast<f32>((word >> (8 * i)) & 0xFF) / 255.0f;
    }
    return texel;
  };
  // The console computes the level of these records as 3.547 and 5.516, where the exact values are
  // 3.490 and 5.438, and a point filter between levels rounds each pair to two different levels.
  constexpr std::array<size_t, 8> kOtherLevelRecords = {13, 25, 44, 56, 131, 143, 162, 174};
  // The records that one shader and sampler fetch, by the filters and the clamp mode. The records
  // of op 1 are getCompTexLOD, which the translator refuses with register gradients.
  std::map<std::array<u32, 3>, std::vector<size_t>> groups;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[0] == 0 && std::find(kOtherLevelRecords.begin(), kOtherLevelRecords.end(), i) ==
                              kOtherLevelRecords.end()) {
      groups[{record[1], record[2], record[3]}].push_back(i);
    }
  }
  for (const auto& [key, indices] : groups) {
    const auto [linear, mip_linear, mode] = key;
    texture.linear = linear != 0;
    texture.linear_mips = mip_linear != 0;
    texture.address_u = kClampAddressModes[mode];
    texture.address_v = kClampAddressModes[mode];
    // A point fetch of one level reads one texel. The console holds a position in 64ths of a texel.
    // Its level is up to 0.09 above the exact one, which changes the blend of two levels.
    const f32 tolerance = mip_linear ? 3.0f / 32.0f : linear ? 1.0f / 64.0f : 1.0f / 4096.0f;
    std::vector<WARPDraw> draws;
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = DataDimension::kCube;
      draw.fetch.mip_max_level = 6;
      draw.fetch.clamp_x = static_cast<ClampMode>(mode);
      draw.fetch.clamp_y = static_cast<ClampMode>(mode);
      for (u32 i = 0; i < 3; ++i) {
        draw.constants[0][i] = std::bit_cast<f32>(record[4 + i]);
        draw.constants[1][i] = std::bit_cast<f32>(record[7 + i]);
        draw.constants[2][i] = std::bit_cast<f32>(record[10 + i]);
      }
      draws.push_back(draw);
    }
    FetchOptions fetch;
    fetch.dimension = FetchOpDimension::kCube;
    fetch.use_register_gradients = true;
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), LoadConstant(3, 1), LoadConstant(4, 2),
                                    SetGradients(ucode::FetchOpcode::kSetTextureGradientsHorz, 3),
                                    SetGradients(ucode::FetchOpcode::kSetTextureGradientsVert, 4),
                                    Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = records.GetRecord(indices[i]);
      f32 difference = 0.0f;
      for (u32 j = 0; j < 4; ++j) {
        difference =
            std::max(difference, std::abs(results[i][0][j] - std::bit_cast<f32>(record[13 + j])));
      }
      CAPTURE(linear, mip_linear, mode, indices[i], difference);
      CHECK(difference < tolerance);
    }
  }
}

REX_TEST_CASE(
    "DXBC cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET)",
    "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords texels = rex::test::ReadConsoleRecords("T-CUBEOFFSET.texels.txt");
  REQUIRE(texels.columns == "word");
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-CUBEOFFSET.txt");
  REQUIRE(records.columns == "linear,mode_x,mode_y,offset_x,offset_y,lod,s,t,face,x,y,z,w");
  constexpr u32 kSize = 4;
  WARPTexture texture;
  texture.width = kSize;
  texture.height = kSize;
  texture.depth_or_array_size = 6;
  texture.slice_texel = [&texels](u32, u32 x, u32 y, u32 face) {
    const u32 word = texels.words[(size_t{face} * kSize + y) * kSize + x];
    Float4 texel;
    for (u32 i = 0; i < 4; ++i) {
      texel[i] = static_cast<f32>((word >> (8 * i)) & 0xFF) / 255.0f;
    }
    return texel;
  };
  // The point records of level 0, by the offsets and the clamp modes. The translator takes an
  // offset in texels of level 0, the console in texels of the level that is read.
  std::map<std::array<u32, 4>, std::vector<size_t>> groups;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    if (record[0] == 0 && record[5] == 0) {
      groups[{record[3], record[4], record[1], record[2]}].push_back(i);
    }
  }
  for (const auto& [key, indices] : groups) {
    const auto [offset_x, offset_y, mode_x, mode_y] = key;
    texture.address_u = kClampAddressModes[mode_x];
    texture.address_v = kClampAddressModes[mode_y];
    std::vector<WARPDraw> draws;
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      WARPDraw draw;
      draw.fetch = MakeFetch(kSize, kSize);
      draw.fetch.dimension = DataDimension::kCube;
      draw.fetch.clamp_x = static_cast<ClampMode>(mode_x);
      draw.fetch.clamp_y = static_cast<ClampMode>(mode_y);
      draw.constants[0] = {std::bit_cast<f32>(record[6]), std::bit_cast<f32>(record[7]),
                           std::bit_cast<f32>(record[8]), 0.0f};
      draws.push_back(draw);
    }
    FetchOptions fetch;
    fetch.dimension = FetchOpDimension::kCube;
    fetch.use_computed_lod = false;
    fetch.axis_offsets = {static_cast<i32>(offset_x), static_cast<i32>(offset_y), 0};
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws, 1, 1, &texture);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = records.GetRecord(indices[i]);
      CAPTURE(static_cast<i32>(offset_x), static_cast<i32>(offset_y), mode_x, mode_y, indices[i],
              results[i][0]);
      // A point fetch reads one texel code. The console holds it in fewer bits than a float.
      for (u32 j = 0; j < 4; ++j) {
        CHECK(std::abs(results[i][0][j] - std::bit_cast<f32>(record[9 + j])) < 1.0f / 4096.0f);
      }
    }
  }
}

REX_TEST_CASE("DXBC cube map offsets start inside the face of scaled and unnormalized fetches",
              "[gpu]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 8;
  constexpr u32 kScale = 3;
  struct Case {
    bool unnormalized;
    bool resolution_scaled;
    ClampMode mode;
    f32 coordinate;
    /** The offset in halves of a texel. */
    i32 offset;
    u32 texel;
  };
  constexpr Case kCases[] = {
      {false, false, ClampMode::kClampToEdge, 2.5f, -4, 6},
      {false, false, ClampMode::kClampToEdge, 0.25f, 4, 2},
      // An unnormalized coordinate that counts texels is limited after the offset.
      {true, false, ClampMode::kClampToEdge, 17.0f, -4, 7},
      // Under repeat it is a normalized coordinate.
      {true, false, ClampMode::kRepeat, 2.5f, -4, 6},
      // The offset is in texels of the guest, one host texel here.
      {false, true, ClampMode::kClampToEdge, 2.5f, -4, kSize * kScale - 2},
  };
  for (const Case& c : kCases) {
    const u32 scale = c.resolution_scaled ? kScale : 1;
    WARPTexture texture;
    texture.width = kSize * scale;
    texture.height = kSize * scale;
    texture.depth_or_array_size = 6;
    texture.resolution_scaled = c.resolution_scaled;
    texture.slice_texel = [](u32, u32 x, u32, u32) {
      return Float4{static_cast<f32>(x), 0.0f, 0.0f, 1.0f};
    };
    WARPDraw draw;
    draw.fetch = MakeFetch(kSize, kSize);
    draw.fetch.dimension = DataDimension::kCube;
    draw.fetch.clamp_x = c.mode;
    draw.fetch.clamp_y = c.mode;
    draw.constants[0] = {c.coordinate,
                         c.unnormalized && c.mode != ClampMode::kRepeat ? 12.0f : 1.5f, 0.0f, 0.0f};
    FetchOptions fetch;
    fetch.dimension = FetchOpDimension::kCube;
    fetch.use_computed_lod = false;
    fetch.unnormalized = c.unnormalized;
    fetch.axis_offsets = {c.offset, 0, 0};
    Options options;
    options.scale = c.resolution_scaled ? kScale : 1;
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             {draw}, 1, 1, &texture, options);
    CAPTURE(c.unnormalized, c.resolution_scaled, std::to_underlying(c.mode), c.coordinate,
            c.offset);
    CHECK(results[0][0][0] == static_cast<f32>(c.texel));
  }
}

REX_TEST_CASE("DXBC unnormalized coordinates are in texels with the clamp modes of the console",
              "[gpu]") {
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
  const auto results = Draw(
      device, corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
      draws, 1, 1, &texture);
  for (u32 i = 0; i < 8; ++i) {
    CAPTURE(i);
    const bool is_x_in_texels = i == 2 || i == 4 || i == 6;
    const bool is_y_in_texels = 7 - i == 2 || 7 - i == 4 || 7 - i == 6;
    CHECK(results[i][0][0] == (is_x_in_texels ? 0.0f : 11.0f));
    CHECK(results[i][0][1] == (is_y_in_texels ? 0.0f : 11.0f));
  }
}

REX_TEST_CASE("DXBC layers of stacked textures take the clamp mode and filters of the depth",
              "[gpu]") {
  REQUIRE_WARP(device);
  const auto modulo = [](i32 value, i32 divisor) {
    return ((value % divisor) + divisor) % divisor;
  };
  const auto floor_64 = [&](i32 value) { return (value - modulo(value, 64)) / 64; };
  // The border is black. Linear filtering takes it in the halfway modes too.
  const auto layer_value = [&](ClampMode mode, bool linear, i32 layers, i32 layer) {
    switch (mode) {
      case ClampMode::kRepeat:
        layer = modulo(layer, layers);
        break;
      case ClampMode::kMirroredRepeat:
        layer = modulo(layer, 2 * layers);
        layer = std::min(layer, 2 * layers - 1 - layer);
        break;
      case ClampMode::kMirrorClampToEdge:
      case ClampMode::kMirrorClampToHalfway:
      case ClampMode::kMirrorClampToBorder:
        layer = std::max(layer, -1 - layer);
        break;
      default:
        break;
    }
    const bool border = rex::xenos::ClampModeUsesBorder(mode) ||
                        (linear && (mode == ClampMode::kClampToHalfway ||
                                    mode == ClampMode::kMirrorClampToHalfway));
    if (border && (layer < 0 || layer >= layers)) {
      return 0.0f;
    }
    return static_cast<f32>(1 + std::clamp(layer, 0, layers - 1));
  };
  // The value at a coordinate in 1/64 of a layer. Linear filtering clamps the coordinate in the
  // halfway modes, folds it into the first half of the period in mirrored repeat, wraps the
  // first layer in repeat, and cuts the weight toward zero to 1/32.
  const auto expected_value = [&](ClampMode mode, bool linear, i32 layers, i32 c64) {
    if (!linear) {
      return layer_value(mode, false, layers, floor_64(c64));
    }
    const i32 n64 = 64 * layers;
    if (mode == ClampMode::kClampToHalfway) {
      c64 = std::clamp(c64, 0, n64);
    } else if (mode == ClampMode::kMirrorClampToHalfway) {
      c64 = std::min(std::abs(c64), n64);
    } else if (mode == ClampMode::kMirroredRepeat) {
      c64 = modulo(c64, 2 * n64);
      if (c64 >= n64) {
        c64 = 2 * n64 - c64;
      }
    }
    i32 t64 = c64 - 32;
    if (mode == ClampMode::kRepeat) {
      t64 = modulo(t64, n64);
    }
    t64 = t64 / 2 * 2;
    const i32 layer = floor_64(t64);
    const f32 weight = static_cast<f32>(t64 - 64 * layer) / 64.0f;
    const f32 first = layer_value(mode, true, layers, layer);
    const f32 second = layer_value(mode, true, layers, layer + 1);
    return first + (second - first) * weight;
  };
  struct Case {
    u32 mode;
    i32 c64;
    f32 z;
  };
  const auto run = [&](i32 layers, const std::vector<Case>& cases) {
    WARPTexture texture;
    texture.depth_or_array_size = static_cast<u32>(layers);
    texture.linear = true;
    texture.slice_texel = [](u32, u32, u32, u32 z) {
      const f32 value = static_cast<f32>(1 + z);
      return Float4{value, value, value, value};
    };
    for (bool linear : {false, true}) {
      for (bool from_fetch_constant : {false, true}) {
        std::vector<WARPDraw> draws;
        for (const Case& c : cases) {
          WARPDraw draw;
          draw.fetch = MakeFetch(1, 1);
          draw.fetch.clamp_z = static_cast<ClampMode>(c.mode);
          draw.fetch.stacked = 1;
          draw.fetch.size_2d.stack_depth = static_cast<u32>(layers - 1);
          draw.fetch.vol_mag_filter = draw.fetch.vol_min_filter = linear;
          draw.constants[0] = {0.5f, 0.5f, c.z, 0.0f};
          draws.push_back(draw);
        }
        FetchOptions fetch;
        fetch.dimension = FetchOpDimension::k3DOrStacked;
        if (!from_fetch_constant) {
          fetch.vol_mag_filter = fetch.vol_min_filter =
              linear ? TextureFilter::kLinear : TextureFilter::kPoint;
        }
        const auto results = Draw(
            device,
            corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
            draws, 1, 1, &texture, Options());
        for (size_t i = 0; i < draws.size(); ++i) {
          const Case& c = cases[i];
          const f32 expected =
              expected_value(static_cast<ClampMode>(c.mode), linear, layers, c.c64);
          CAPTURE(layers, linear, from_fetch_constant, c.mode, c.z, c.c64, expected);
          CHECK(std::abs(results[i][0][0] - expected) <= 0x1p-20f);
        }
      }
    }
  };
  // Steps of 1/8 and 5/64 of a layer around the layers, exact in the normalized coordinate.
  constexpr i32 kLayers = 4;
  std::vector<Case> cases;
  for (u32 mode = 0; mode < 8; ++mode) {
    for (i32 i = -40; i < 72; ++i) {
      cases.push_back({mode, 8 * i, static_cast<f32>(8 * i) / (64.0f * kLayers)});
    }
    for (i32 i = -64; i < 116; ++i) {
      cases.push_back({mode, 5 * i, static_cast<f32>(5 * i) / (64.0f * kLayers)});
    }
  }
  run(kLayers, cases);
  // Repeat and mirrored repeat take NaN and infinities as 0, with a layer count that is not a power
  // of 2. The halfway modes clamp infinities.
  cases.clear();
  for (u32 mode = 0; mode < 2; ++mode) {
    for (u32 bits : {0x7FC00000u, 0xFFC00000u, 0x7F800000u, 0xFF800000u}) {
      cases.push_back({mode, 0, std::bit_cast<f32>(bits)});
    }
  }
  for (u32 mode : {4u, 5u}) {
    cases.push_back({mode, 1 << 30, kInf});
    cases.push_back({mode, -(1 << 30), -kInf});
  }
  run(3, cases);
}

REX_TEST_CASE("DXBC layers outside stacked textures return the console's sign modes", "[gpu]") {
  REQUIRE_WARP(device);
  using Sign = rex::xenos::TextureSign;
  WARPTexture texture;
  texture.point_sampled = true;
  texture.depth_or_array_size = 2;
  texture.slice_texel = [](u32, u32, u32, u32) { return Float4{9.0f, 9.0f, 9.0f, 9.0f}; };
  // The fetch constant's own order, y z x 1, and w 0 1 x.
  constexpr u32 kSwizzles[] = {0b011'010'001'000, 0b101'000'010'001, 0b000'101'100'011};
  struct Case {
    Sign sign;
    u32 color;
    bool force_w_to_max;
    bool integer;
    u32 swizzle;
  };
  std::vector<Case> cases;
  std::vector<WARPDraw> draws;
  for (const Sign sign : {Sign::kUnsigned, Sign::kSigned, Sign::kUnsignedBiased, Sign::kGamma}) {
    for (u32 color = 0; color < 4; ++color) {
      for (u32 options = 0; options < 4; ++options) {
        for (const u32 swizzle : kSwizzles) {
          const Case c = {sign, color, (options & 1) != 0, (options & 2) != 0, swizzle};
          WARPDraw draw;
          draw.fetch = MakeFetch(1, 1);
          draw.fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
          draw.fetch.swizzle = c.swizzle;
          draw.fetch.clamp_z = ClampMode::kClampToBorder;
          draw.fetch.stacked = 1;
          draw.fetch.size_2d.stack_depth = 1;
          draw.fetch.sign_x = draw.fetch.sign_y = draw.fetch.sign_z = draw.fetch.sign_w = sign;
          draw.fetch.border_color = static_cast<rex::xenos::BorderColor>(color);
          draw.fetch.force_bc_w_to_max = c.force_w_to_max;
          draw.fetch.num_format = c.integer;
          draw.constants[0] = {0.5f, 0.5f, 2.0f, 0.0f};
          // An integer point fetch reads signed components through the unsigned texture.
          u32 twos_complement = 0;
          for (u32 component = 0; component < 4; ++component) {
            if (c.integer && sign == Sign::kSigned && ((c.swizzle >> (component * 3)) & 4) == 0) {
              twos_complement |= 1u << component;
            }
          }
          const rex::u8 signs = rex::xenos::SwizzleSigns(draw.fetch);
          draw.texture_swizzled_signs = signs;
          for (u32 component = 0; component < 4; ++component) {
            if ((twos_complement >> component) & 1) {
              draw.texture_swizzled_signs &= static_cast<rex::u8>(~(3u << (component * 2)));
            }
          }
          draw.texture_conversion_bits =
              rex::gpu::GetTextureConversionBits(draw.fetch, signs, twos_complement);
          draw.layer_border_color = rex::gpu::GetTextureLayerBorderColor(
              draw.fetch, rex::gpu::GetTextureBorderValues(draw.fetch, signs, twos_complement));
          cases.push_back(c);
          draws.push_back(draw);
        }
      }
    }
  }
  FetchOptions fetch;
  fetch.dimension = FetchOpDimension::k3DOrStacked;
  const auto results = Draw(
      device, corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
      draws, 1, 1, &texture, Options());
  for (size_t i = 0; i < draws.size(); ++i) {
    const Case& c = cases[i];
    for (u32 component = 0; component < 4; ++component) {
      const u32 source = (c.swizzle >> (component * 3)) & 0b111;
      f32 expected = source == 5 ? 1.0f : 0.0f;
      if (source < 4) {
        const bool forced = c.force_w_to_max && source == 3;
        const u32 byte = forced ? 255 : rex::gpu::fetch::kBorderColors8[c.color][source];
        expected =
            std::bit_cast<f32>(rex::gpu::fetch::kBorderColorBits[forced ? 1 : c.color][source]);
        if (c.sign == Sign::kSigned || c.sign == Sign::kUnsignedBiased) {
          expected = byte != 255 ? 0.0f : c.integer ? 127.0f : 1.0f;
        } else if (c.integer) {
          expected = static_cast<f32>(byte);
        }
      }
      CAPTURE(std::to_underlying(c.sign), c.color, c.force_w_to_max, c.integer, c.swizzle,
              component);
      CHECK(results[i][0][component] == expected);
    }
  }
}

REX_TEST_CASE("DXBC getWeights returns the console's weights (T-GETWEIGHTS)", "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-GETWEIGHTS.txt");
  REQUIRE(records.columns == "width,height,depth,linear,layer_linear,layer_mode,x,y,z,wx,wy,wz");
  /** The records that one shader fetches, with the filters of the instruction. */
  struct Group {
    FetchOpDimension dimension;
    bool is_linear;
    bool is_layer_linear;
    std::vector<size_t> records;
  };
  std::vector<Group> groups;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const FetchOpDimension dimension = record[2]   ? FetchOpDimension::k3DOrStacked
                                       : record[1] ? FetchOpDimension::k2D
                                                   : FetchOpDimension::k1D;
    const bool is_linear = record[3] != 0;
    const bool is_layer_linear = record[4] != 0;
    auto group = std::ranges::find_if(groups, [&](const Group& other) {
      return other.dimension == dimension && other.is_linear == is_linear &&
             other.is_layer_linear == is_layer_linear;
    });
    if (group == groups.end()) {
      group = groups.insert(group, Group{dimension, is_linear, is_layer_linear, {}});
    }
    group->records.push_back(i);
  }
  const auto get_filter = [](bool is_linear) {
    return is_linear ? TextureFilter::kLinear : TextureFilter::kPoint;
  };
  size_t fetched = 0;
  for (const Group& group : groups) {
    for (const bool is_3d : {false, true}) {
      // The layers of a stack and the depth of a 3D texture take the same weights.
      if (is_3d && group.dimension != FetchOpDimension::k3DOrStacked) {
        continue;
      }
      std::vector<WARPDraw> draws;
      for (const size_t index : group.records) {
        const std::span<const u32> record = records.GetRecord(index);
        WARPDraw draw;
        draw.fetch = MakeFetch(1, 1);
        draw.fetch.clamp_x = ClampMode::kRepeat;
        draw.fetch.clamp_y = ClampMode::kRepeat;
        draw.fetch.clamp_z = static_cast<ClampMode>(record[5]);
        if (group.dimension == FetchOpDimension::k1D) {
          draw.fetch.dimension = DataDimension::k1D;
          draw.fetch.size_1d.width = record[0] - 1;
        } else if (is_3d) {
          draw.fetch.dimension = DataDimension::k3D;
          draw.fetch.size_3d.width = record[0] - 1;
          draw.fetch.size_3d.height = record[1] - 1;
          draw.fetch.size_3d.depth = record[2] - 1;
        } else {
          draw.fetch.size_2d.width = record[0] - 1;
          draw.fetch.size_2d.height = record[1] - 1;
          if (record[2]) {
            draw.fetch.stacked = 1;
            draw.fetch.size_2d.stack_depth = record[2] - 1;
          }
        }
        draw.constants[0] = {std::bit_cast<f32>(record[6]), std::bit_cast<f32>(record[7]),
                             std::bit_cast<f32>(record[8]), 0.0f};
        draws.push_back(draw);
      }
      for (const bool from_fetch_constant : {false, true}) {
        FetchOptions fetch;
        fetch.opcode = ucode::FetchOpcode::kGetTextureWeights;
        fetch.dimension = group.dimension;
        if (!from_fetch_constant) {
          fetch.mag_filter = fetch.min_filter = get_filter(group.is_linear);
          fetch.vol_mag_filter = fetch.vol_min_filter = get_filter(group.is_layer_linear);
        }
        // The fetch constant has the opposite filters when the instruction sets its own.
        for (WARPDraw& draw : draws) {
          draw.fetch.mag_filter = draw.fetch.min_filter =
              get_filter(group.is_linear == from_fetch_constant);
          draw.fetch.vol_mag_filter = draw.fetch.vol_min_filter =
              group.is_layer_linear == from_fetch_constant;
        }
        const auto results = Draw(
            device,
            corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
            draws);
        for (size_t i = 0; i < draws.size(); ++i) {
          const std::span<const u32> record = records.GetRecord(group.records[i]);
          const auto actual = std::bit_cast<std::array<u32, 4>>(results[i][0]);
          CAPTURE(group.records[i], is_3d, from_fetch_constant, results[i][0]);
          CHECK(actual == std::array<u32, 4>{record[9], record[10], record[11], 0});
        }
        fetched += is_3d ? 0 : draws.size();
      }
    }
  }
  CHECK(fetched == 2 * records.count);
}

REX_TEST_CASE("DXBC getWeights takes unnormalized coordinates and the size of a scaled texture",
              "[gpu]") {
  REQUIRE_WARP(device);
  constexpr u32 kWidth = 36;
  constexpr u32 kHeight = 28;
  constexpr u32 kScale = 3;
  constexpr f32 kCoordinates[] = {0.0f,   0.3f,    0.7109375f, 1.0f, 1.37f, 5.8125f,
                                  27.77f, 36.125f, 100.4f,     kInf, -kInf, kNaN};
  rex::test::CPUCodeEmitter emitter;
  rex::gpu::fetch::TexelCoordinateCodeEmitter coordinates(emitter);
  const auto expected_weight = [&](f32 coordinate, u32 size, u32 mode, bool unnormalized) {
    const auto texel_coordinate =
        coordinates.Coordinate(std::bit_cast<u32>(coordinate), size, mode, unnormalized);
    return static_cast<f32>(coordinates.LinearWeight(texel_coordinate, size, mode)) / 64.0f;
  };
  struct Case {
    f32 coordinate;
    u32 mode;
  };
  std::vector<Case> cases;
  std::vector<WARPDraw> draws;
  for (u32 mode = 0; mode < 8; ++mode) {
    for (const f32 magnitude : kCoordinates) {
      for (const f32 coordinate : {magnitude, -magnitude}) {
        WARPDraw draw;
        draw.fetch = MakeFetch(kWidth, kHeight);
        draw.fetch.clamp_x = static_cast<ClampMode>(mode);
        draw.fetch.clamp_y = static_cast<ClampMode>(7 - mode);
        draw.fetch.mag_filter = TextureFilter::kLinear;
        draw.constants[0] = {coordinate, coordinate, 0.0f, 0.0f};
        draws.push_back(draw);
        cases.push_back({coordinate, mode});
      }
    }
  }
  WARPTexture texture;
  texture.texel = [](u32, u32, u32) { return Float4{}; };
  for (const bool unnormalized : {false, true}) {
    FetchOptions fetch;
    fetch.opcode = ucode::FetchOpcode::kGetTextureWeights;
    fetch.unnormalized = unnormalized;
    const std::vector<u32> words =
        corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)});
    for (const bool resolution_scaled : {false, true}) {
      texture.resolution_scaled = resolution_scaled;
      Options options;
      options.scale = kScale;
      const auto results = Draw(device, words, draws, 1, 1, &texture, options);
      const u32 scale = resolution_scaled ? kScale : 1;
      for (size_t i = 0; i < draws.size(); ++i) {
        const Case& c = cases[i];
        const auto expected = [&](u32 size, u32 mode) {
          const bool is_in_texels = unnormalized && (mode == 2 || mode == 4 || mode == 6);
          const f32 coordinate =
              is_in_texels ? c.coordinate * static_cast<f32>(scale) : c.coordinate;
          return expected_weight(coordinate, size * scale, mode, unnormalized);
        };
        CAPTURE(c.coordinate, c.mode, unnormalized, resolution_scaled);
        CHECK(results[i][0][0] == expected(kWidth, c.mode));
        CHECK(results[i][0][1] == expected(kHeight, 7 - c.mode));
      }
    }
  }
  CHECK(!emitter.IsMisused());
}

REX_TEST_CASE("DXBC getWeights adds the offsets as the console does (T-WEIGHTOFFSET)", "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-WEIGHTOFFSET.txt");
  REQUIRE(records.columns ==
          "width,height,depth,mode,layer_mode,offset_x,offset_y,offset_z,x,y,z,wx,wy,wz");
  // The records that one shader fetches, by the depth and the offsets.
  std::map<std::array<u32, 4>, std::vector<size_t>> groups;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    groups[{record[2], record[5], record[6], record[7]}].push_back(i);
  }
  for (const auto& [key, indices] : groups) {
    const auto [depth, offset_x, offset_y, offset_z] = key;
    std::vector<WARPDraw> draws;
    for (const size_t index : indices) {
      const std::span<const u32> record = records.GetRecord(index);
      WARPDraw draw;
      draw.fetch = MakeFetch(record[0], record[1]);
      draw.fetch.mag_filter = TextureFilter::kLinear;
      draw.fetch.clamp_x = static_cast<ClampMode>(record[3]);
      draw.fetch.clamp_y = static_cast<ClampMode>(record[3]);
      draw.fetch.clamp_z = static_cast<ClampMode>(record[4]);
      if (depth) {
        draw.fetch.stacked = 1;
        draw.fetch.size_2d.stack_depth = depth - 1;
        draw.fetch.vol_mag_filter = 1;
      }
      draw.constants[0] = {std::bit_cast<f32>(record[8]), std::bit_cast<f32>(record[9]),
                           std::bit_cast<f32>(record[10]), 0.0f};
      draws.push_back(draw);
    }
    FetchOptions fetch;
    fetch.opcode = ucode::FetchOpcode::kGetTextureWeights;
    fetch.dimension = depth ? FetchOpDimension::k3DOrStacked : FetchOpDimension::k2D;
    fetch.axis_offsets = {static_cast<i32>(offset_x), static_cast<i32>(offset_y),
                          static_cast<i32>(offset_z)};
    const auto results =
        Draw(device,
             corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
             draws);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = records.GetRecord(indices[i]);
      CAPTURE(indices[i], results[i][0]);
      CHECK(std::bit_cast<std::array<u32, 4>>(results[i][0]) ==
            std::array<u32, 4>{record[11], record[12], record[13], 0});
    }
  }
}

REX_TEST_CASE("DXBC getWeights of cube maps clamps to the face as the console does (T-WEIGHTCUBE)",
              "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-WEIGHTCUBE.txt");
  REQUIRE(records.columns == "size,linear,mode,s,t,wx,wy,wz");
  std::vector<WARPDraw> draws;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    WARPDraw draw;
    draw.fetch = MakeFetch(record[0], record[0]);
    draw.fetch.dimension = DataDimension::kCube;
    draw.fetch.mag_filter = record[1] ? TextureFilter::kLinear : TextureFilter::kPoint;
    draw.fetch.clamp_x = static_cast<ClampMode>(record[2]);
    draw.fetch.clamp_y = static_cast<ClampMode>(record[2]);
    draw.constants[0] = {std::bit_cast<f32>(record[3]), std::bit_cast<f32>(record[4]), 0.0f, 0.0f};
    draws.push_back(draw);
  }
  FetchOptions fetch;
  fetch.opcode = ucode::FetchOpcode::kGetTextureWeights;
  fetch.dimension = FetchOpDimension::kCube;
  const auto results = Draw(
      device, corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
      draws);
  for (size_t i = 0; i < draws.size(); ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    CAPTURE(i, results[i][0]);
    CHECK(std::bit_cast<std::array<u32, 4>>(results[i][0]) ==
          std::array<u32, 4>{record[5], record[6], record[7], 0});
  }
}

REX_TEST_CASE("DXBC getWeights with offsets gives the weights of the CPU steps", "[gpu]") {
  REQUIRE_WARP(device);
  constexpr u32 kSize = 16;
  constexpr u32 kScale = 3;
  constexpr std::array<i32, 3> kOffsets = {-3, 5, 1};
  constexpr f32 kCoordinates[] = {0.0f, 0.03f, 0.7109375f, 1.0f,  1.37f, 1.96f,
                                  2.5f, 15.4f, 17.25f,     31.8f, 100.4f};
  rex::test::CPUCodeEmitter emitter;
  rex::gpu::fetch::TexelCoordinateCodeEmitter coordinates(emitter);
  WARPTexture texture;
  texture.texel = [](u32, u32, u32) { return Float4{}; };
  for (const DataDimension dimension : {DataDimension::k1D, DataDimension::k2DOrStacked,
                                        DataDimension::k3D, DataDimension::kCube}) {
    const bool is_cube = dimension == DataDimension::kCube;
    const u32 axis_count = is_cube ? 2 : std::to_underlying(dimension) + 1;
    std::vector<WARPDraw> draws;
    for (u32 mode = 0; mode < 8; ++mode) {
      for (const f32 magnitude : kCoordinates) {
        for (const f32 coordinate : {magnitude, -magnitude}) {
          WARPDraw draw;
          draw.fetch = MakeFetch(kSize, kSize);
          draw.fetch.dimension = dimension;
          if (dimension == DataDimension::k1D) {
            draw.fetch.size_1d.width = kSize - 1;
          } else if (dimension == DataDimension::k3D) {
            draw.fetch.size_3d.width = kSize - 1;
            draw.fetch.size_3d.height = kSize - 1;
            draw.fetch.size_3d.depth = kSize - 1;
          }
          draw.fetch.clamp_x = static_cast<ClampMode>(mode);
          draw.fetch.clamp_y = static_cast<ClampMode>(mode);
          draw.fetch.clamp_z = static_cast<ClampMode>(mode);
          draw.fetch.mag_filter = TextureFilter::kLinear;
          draw.fetch.vol_mag_filter = 1;
          draw.constants[0] = {coordinate, coordinate, coordinate, 0.0f};
          draws.push_back(draw);
        }
      }
    }
    for (const bool unnormalized : {false, true}) {
      FetchOptions fetch;
      fetch.opcode = ucode::FetchOpcode::kGetTextureWeights;
      fetch.dimension = static_cast<FetchOpDimension>(std::to_underlying(dimension));
      fetch.unnormalized = unnormalized;
      fetch.axis_offsets = kOffsets;
      const std::vector<u32> words =
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)});
      for (const bool resolution_scaled : {false, true}) {
        texture.resolution_scaled = resolution_scaled;
        Options options;
        options.scale = kScale;
        const auto results = Draw(device, words, draws, 1, 1, &texture, options);
        for (size_t i = 0; i < draws.size(); ++i) {
          const u32 mode = std::to_underlying(ClampMode{draws[i].fetch.clamp_x});
          const bool is_in_texels = unnormalized && (mode == 2 || mode == 4 || mode == 6);
          Float4 expected = {};
          for (u32 axis = 0; axis < axis_count; ++axis) {
            const u32 scale = resolution_scaled && axis < 2 ? kScale : 1;
            const u32 size = kSize * scale;
            const u32 bits = std::bit_cast<u32>(draws[i].constants[0][axis] *
                                                static_cast<f32>(is_in_texels ? scale : 1));
            const auto coordinate = is_cube
                                        ? coordinates.FaceCoordinate(bits, size, mode, unnormalized)
                                        : coordinates.Coordinate(bits, size, mode, unnormalized);
            const auto sum =
                coordinates.AddOffset(coordinate, static_cast<u32>(kOffsets[axis] * 32));
            const u32 weight = coordinates.LinearWeight(sum, size, is_cube ? 4 : mode);
            expected[axis] = static_cast<f32>(weight) / 64.0f;
          }
          CAPTURE(static_cast<u32>(dimension), draws[i].constants[0][0], mode, unnormalized,
                  resolution_scaled);
          CHECK(results[i][0] == expected);
        }
      }
    }
  }
  CHECK(!emitter.IsMisused());
}

REX_TEST_CASE("DXBC 3D fetches filter the depth apart from the slices", "[gpu]") {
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

REX_TEST_CASE("DXBC converts fixed point fetches like the CPU model", "[gpu]") {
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
    for (const rex::gpu::MathAccuracy texture_fetch :
         {rex::gpu::MathAccuracy::kExact, rex::gpu::MathAccuracy::kFast}) {
      std::vector<WARPDraw> draws;
      std::vector<Float4> expected;
      for (Format format : kFormats) {
        for (u32 num_format : {0u, 1u}) {
          for (bool point_sampled : {false, true}) {
            for (Sign sign :
                 {Sign::kUnsigned, Sign::kSigned, Sign::kUnsignedBiased, Sign::kGamma}) {
              for (u32 texel = 0; texel < kSize * kSize; texel += 5) {
                WARPDraw draw;
                draw.fetch = MakeFetch(kSize, kSize);
                TextureFetch guest = draw.fetch;
                guest.format = format;
                guest.num_format = num_format;
                guest.mip_filter = TextureFilter::kBaseMap;
                guest.mag_filter = guest.min_filter =
                    point_sampled ? TextureFilter::kPoint : TextureFilter::kLinear;
                draw.texture_swizzled_signs =
                    static_cast<u8>(std::to_underlying(sign) * 0b01010101);
                draw.texture_conversion_bits =
                    rex::gpu::GetTextureConversionBits(guest, draw.texture_swizzled_signs);
                const u32 column = texel % kSize;
                const u32 row = texel / kSize;
                draw.constants[0] = {(static_cast<f32>(column) + 0.5f) / kSize,
                                     (static_cast<f32>(row) + 0.5f) / kSize, 0.0f, 0.0f};
                Float4 value;
                for (u32 i = 0; i < 4; ++i) {
                  const u32 field = (draw.texture_conversion_bits >> (i * 6)) & 0x3F;
                  value[i] = (static_cast<f32>(texel) + 0.25f * static_cast<f32>(i)) / 256.0f;
                  const u32 fixed_bits = rex::gpu::kTextureConversionPointSampledBit - 1;
                  const bool point_sampling_possible = mag_filter != TextureFilter::kLinear;
                  if (sign == Sign::kUnsignedBiased) {
                    // The instruction takes no point filters, so the sample is not rounded.
                    value[i] = rex::gpu::DecodeTextureUnsignedBiased(
                        value[i], field,
                        (draw.texture_conversion_bits & rex::gpu::kTextureConversionFractionBit) !=
                            0,
                        false);
                  } else if (sign == Sign::kGamma) {
                    value[i] = rex::gpu::ConvertTextureGamma(
                        value[i], point_sampling_possible && point_sampled);
                  }
                  if (draw.texture_conversion_bits & rex::gpu::kTextureConversionFractionBit) {
                    const u32 min_field =
                        draw.texture_conversion_bits >> rex::gpu::kTextureConversionMinFieldShift;
                    value[i] =
                        texture_fetch == rex::gpu::MathAccuracy::kFast
                            ? std::max(value[i], -1.0f)
                            : rex::gpu::ConvertTextureFraction(
                                  value[i], field,
                                  point_sampling_possible
                                      ? min_field
                                      : std::max(min_field,
                                                 rex::gpu::kTextureConversionFilteredMinField),
                                  point_sampling_possible && (draw.texture_conversion_bits &
                                                              rex::gpu::kTextureConversionSnapBit));
                  } else if (draw.texture_conversion_bits & fixed_bits) {
                    value[i] = rex::gpu::ConvertTextureInteger(
                        value[i], field, point_sampling_possible && point_sampled);
                  }
                }
                draws.push_back(draw);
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
      options.texture_fetch = texture_fetch;
      const auto results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture, options);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(static_cast<int>(mag_filter), static_cast<int>(texture_fetch), i,
                draws[i].texture_conversion_bits, draws[i].texture_swizzled_signs,
                draws[i].constants[0]);
        for (u32 component = 0; component < 4; ++component) {
          const f32 tolerance = std::max(std::abs(expected[i][component]), 1.0f) * 0x1p-22f;
          CHECK(std::abs(results[i][0][component] - expected[i][component]) <= tolerance);
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC fetches clamp only fractions to -1", "[gpu]") {
  REQUIRE_WARP(device);
  using Format = rex::xenos::TextureFormat;
  using Sign = rex::xenos::TextureSign;
  constexpr f32 kValues[] = {-2.0f, -1.5f, -1.0078125f, -1.0f, -0.75f, 0.3f, 1.0f, 2.5f};
  WARPTexture texture;
  texture.width = static_cast<u32>(std::size(kValues));
  texture.texel = [&](u32, u32 x, u32) {
    return Float4{kValues[x], kValues[x], kValues[x], kValues[x]};
  };
  /** A fraction, an integer and a float, which has no conversion. */
  struct Class {
    Format format;
    u32 num_format;
    Sign sign;
  };
  for (const Class texture_class :
       {Class{Format::k_8_8_8_8, 0, Sign::kSigned}, Class{Format::k_8_8_8_8, 1, Sign::kSigned},
        Class{Format::k_32_32_32_32_FLOAT, 0, Sign::kUnsigned}}) {
    for (const rex::gpu::MathAccuracy texture_fetch :
         {rex::gpu::MathAccuracy::kExact, rex::gpu::MathAccuracy::kFast}) {
      for (bool point_sampled : {false, true}) {
        std::vector<WARPDraw> draws;
        std::vector<f32> expected;
        for (u32 x = 0; x < texture.width; ++x) {
          WARPDraw draw;
          draw.fetch = MakeFetch(texture.width, 1);
          TextureFetch guest = draw.fetch;
          guest.format = texture_class.format;
          guest.num_format = texture_class.num_format;
          guest.mip_filter = TextureFilter::kBaseMap;
          guest.mag_filter = guest.min_filter =
              point_sampled ? TextureFilter::kPoint : TextureFilter::kLinear;
          draw.texture_swizzled_signs =
              static_cast<u8>(std::to_underlying(texture_class.sign) * 0b01010101);
          draw.texture_conversion_bits =
              rex::gpu::GetTextureConversionBits(guest, draw.texture_swizzled_signs);
          draw.constants[0] = {(static_cast<f32>(x) + 0.5f) / static_cast<f32>(texture.width), 0.5f,
                               0.0f, 0.0f};
          draws.push_back(draw);
          const u32 field = draw.texture_conversion_bits & rex::gpu::kTextureConversionFieldMask;
          f32 value = kValues[x];
          if (draw.texture_conversion_bits & rex::gpu::kTextureConversionFractionBit) {
            value =
                texture_fetch == rex::gpu::MathAccuracy::kFast
                    ? std::max(value, -1.0f)
                    : rex::gpu::ConvertTextureFraction(
                          value, field,
                          draw.texture_conversion_bits >> rex::gpu::kTextureConversionMinFieldShift,
                          draw.texture_conversion_bits & rex::gpu::kTextureConversionSnapBit);
          } else if (draw.texture_conversion_bits &
                     (rex::gpu::kTextureConversionPointSampledBit - 1)) {
            value = rex::gpu::ConvertTextureInteger(value, field, point_sampled);
          }
          expected.push_back(value);
        }
        Options options;
        options.texture_fetch = texture_fetch;
        const auto results = Draw(device,
                                  corpus::AssembleExecs({LoadConstant(0, 0), Fetch(FetchOptions{}),
                                                         corpus::Export(kColor0, 1)}),
                                  draws, 1, 1, &texture, options);
        for (size_t i = 0; i < draws.size(); ++i) {
          CAPTURE(std::to_underlying(texture_class.format), texture_class.num_format,
                  static_cast<int>(texture_fetch), point_sampled, kValues[i], expected[i]);
          for (u32 component = 0; component < 4; ++component) {
            const f32 tolerance = std::max(std::abs(expected[i]), 1.0f) * 0x1p-22f;
            CHECK(std::abs(results[i][0][component] - expected[i]) <= tolerance);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC multiplies the integers of loaded gamma components by the field", "[gpu]") {
  REQUIRE_WARP(device);
  using Format = rex::xenos::TextureFormat;
  using Sign = rex::xenos::TextureSign;
  constexpr u32 kSize = 16;
  for (TextureFilter mag_filter : {TextureFilter::kUseFetchConst, TextureFilter::kLinear}) {
    std::vector<WARPDraw> draws;
    std::vector<Float4> expected;
    for (Format format : {Format::k_2_10_10_10, Format::k_11_11_10}) {
      for (u32 mask : {0u, 0b0111u, 0b1111u}) {
        for (bool point_sampled : {false, true}) {
          for (u32 texel = 0; texel < kSize * kSize; texel += 3) {
            WARPDraw draw;
            draw.fetch = MakeFetch(kSize, kSize);
            TextureFetch guest = draw.fetch;
            guest.format = format;
            guest.num_format = 1;
            guest.mip_filter = TextureFilter::kBaseMap;
            guest.mag_filter = guest.min_filter =
                point_sampled ? TextureFilter::kPoint : TextureFilter::kLinear;
            // The cache makes the loaded components unsigned and the others stay gamma.
            u32 signs = 0;
            for (u32 i = 0; i < 4; ++i) {
              signs |= std::to_underlying((mask >> i) & 1 ? Sign::kUnsigned : Sign::kGamma)
                       << (i * 2);
            }
            draw.texture_swizzled_signs = static_cast<u8>(signs);
            draw.texture_conversion_bits = rex::gpu::GetTextureConversionBits(
                guest, static_cast<u8>(std::to_underlying(Sign::kGamma) * 0b01010101), mask);
            const u32 column = texel % kSize;
            const u32 row = texel / kSize;
            draw.constants[0] = {(static_cast<f32>(column) + 0.5f) / kSize,
                                 (static_cast<f32>(row) + 0.5f) / kSize, 0.0f, 0.0f};
            Float4 value;
            for (u32 i = 0; i < 4; ++i) {
              const u32 field = (draw.texture_conversion_bits >> (i * 6)) & 0x3F;
              const bool loaded = (draw.texture_conversion_bits >>
                                   (rex::gpu::kTextureConversionComponentFlagShift + i)) &
                                  1;
              const bool point = mag_filter != TextureFilter::kLinear && point_sampled;
              value[i] = (static_cast<f32>(texel) + 0.25f * static_cast<f32>(i)) / 256.0f;
              // A component the cache made unsigned reads its stored value.
              if (!((mask >> i) & 1)) {
                value[i] = rex::gpu::ConvertTextureGamma(value[i], point);
              }
              value[i] = rex::gpu::ConvertTextureInteger(value[i], field, point, loaded);
            }
            draws.push_back(draw);
            expected.push_back(value);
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
    for (const rex::gpu::MathAccuracy texture_fetch :
         {rex::gpu::MathAccuracy::kExact, rex::gpu::MathAccuracy::kFast}) {
      Options options;
      options.texture_fetch = texture_fetch;
      const auto results = Draw(
          device,
          corpus::AssembleExecs({LoadConstant(0, 0), Fetch(fetch), corpus::Export(kColor0, 1)}),
          draws, 1, 1, &texture, options);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(static_cast<int>(mag_filter), static_cast<int>(texture_fetch), i,
                draws[i].texture_conversion_bits, draws[i].texture_swizzled_signs,
                draws[i].constants[0]);
        for (u32 component = 0; component < 4; ++component) {
          const f32 tolerance = std::max(std::abs(expected[i][component]), 1.0f) * 0x1p-22f;
          CHECK(std::abs(results[i][0][component] - expected[i][component]) <= tolerance);
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC subtracts the range from the integers of unsigned codes read as signed",
              "[gpu]") {
  REQUIRE_WARP(device);
  using Format = rex::xenos::TextureFormat;
  using Sign = rex::xenos::TextureSign;
  constexpr u32 kSize = 16;
  constexpr u32 kSignedSigns = std::to_underlying(Sign::kSigned) * 0b01010101;
  for (Format format : {Format::k_8, Format::k_5_6_5, Format::k_1_5_5_5, Format::k_2_10_10_10,
                        Format::k_10_11_11, Format::k_16_16_16_16}) {
    const auto& info = *rex::xenos::FormatInfo::Get(format);
    u32 stored_components = 0;
    for (u32 i = 0; i < 4; ++i) {
      stored_components += info.component_bits[i] != 0;
    }
    // The code of a component at a texel, from the edges of the signed range and its neighbors.
    const auto code_of = [](u32 texel, u32 component, u32 width) {
      const u32 top = (UINT32_C(1) << width) - 1;
      const u32 half = UINT32_C(1) << (width - 1);
      const u32 codes[] = {0, 1, half - 1, half, half + 1, top - 1, top, (texel * 37) & top};
      return codes[(texel + component) % std::size(codes)];
    };
    const auto width_of = [&](u32 component) {
      return static_cast<u32>(info.component_bits[component % stored_components]);
    };
    std::vector<WARPDraw> draws;
    std::vector<Float4> expected;
    for (u32 mask : {0u, 0b1111u, 0b0101u}) {
      for (u32 texel = 0; texel < kSize * kSize; ++texel) {
        WARPDraw draw;
        draw.fetch = MakeFetch(kSize, kSize);
        TextureFetch guest = draw.fetch;
        guest.format = format;
        guest.num_format = 1;
        guest.mip_filter = TextureFilter::kBaseMap;
        guest.mag_filter = guest.min_filter = TextureFilter::kPoint;
        // The cache makes the flagged components unsigned.
        u32 signs = kSignedSigns;
        for (u32 i = 0; i < 4; ++i) {
          if ((mask >> i) & 1) {
            signs &= ~(UINT32_C(0b11) << (i * 2));
          }
        }
        draw.texture_swizzled_signs = static_cast<u8>(signs);
        draw.texture_conversion_bits =
            rex::gpu::GetTextureConversionBits(guest, static_cast<u8>(kSignedSigns), mask);
        const u32 column = texel % kSize;
        const u32 row = texel / kSize;
        draw.constants[0] = {(static_cast<f32>(column) + 0.5f) / kSize,
                             (static_cast<f32>(row) + 0.5f) / kSize, 0.0f, 0.0f};
        Float4 value;
        for (u32 i = 0; i < 4; ++i) {
          const u32 width = width_of(i);
          const u32 field = (draw.texture_conversion_bits >> (i * 6)) & 0x3F;
          const bool flagged = (draw.texture_conversion_bits >>
                                (rex::gpu::kTextureConversionComponentFlagShift + i)) &
                               1;
          const f32 unorm = static_cast<f32>(code_of(texel, i, width)) /
                            static_cast<f32>((UINT32_C(1) << width) - 1);
          value[i] = rex::gpu::ConvertTextureInteger(unorm, field, true, false, flagged);
        }
        draws.push_back(draw);
        expected.push_back(value);
      }
    }
    WARPTexture texture;
    texture.width = kSize;
    texture.height = kSize;
    texture.texel = [&](u32, u32 x, u32 y) {
      const u32 texel = y * kSize + x;
      Float4 value;
      for (u32 i = 0; i < 4; ++i) {
        const u32 width = width_of(i);
        value[i] = static_cast<f32>(code_of(texel, i, width)) /
                   static_cast<f32>((UINT32_C(1) << width) - 1);
      }
      return value;
    };
    for (const rex::gpu::MathAccuracy texture_fetch :
         {rex::gpu::MathAccuracy::kExact, rex::gpu::MathAccuracy::kFast}) {
      Options options;
      options.texture_fetch = texture_fetch;
      const auto results = Draw(device,
                                corpus::AssembleExecs({LoadConstant(0, 0), Fetch(FetchOptions{}),
                                                       corpus::Export(kColor0, 1)}),
                                draws, 1, 1, &texture, options);
      for (size_t i = 0; i < draws.size(); ++i) {
        CAPTURE(std::to_underlying(format), static_cast<int>(texture_fetch), i,
                draws[i].texture_conversion_bits, draws[i].texture_swizzled_signs,
                draws[i].constants[0]);
        for (u32 component = 0; component < 4; ++component) {
          const f32 tolerance = std::max(std::abs(expected[i][component]), 1.0f) * 0x1p-22f;
          CHECK(std::abs(results[i][0][component] - expected[i][component]) <= tolerance);
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC adds the exponent bias of 32-bit float textures to the exponent field",
              "[gpu]") {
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

REX_TEST_CASE("DXBC interpolates in screen space without perspective correction", "[gpu]") {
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

REX_TEST_CASE("DXBC flat interpolators have the value of the first vertex", "[gpu]") {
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
              "[gpu]") {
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

REX_TEST_CASE("The DXBC alpha test compares like the console", "[gpu]") {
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
              "[gpu]") {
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

REX_TEST_CASE("DXBC ROV output wraps around the end of the EDRAM", "[gpu]") {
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
                                     // The smallest ROV shader that writes a color. One format,
                                     // one sample and no blending.
                                     modification.SetROVMSAASamples(rex::xenos::MSAASamples::k1X);
                                     modification.SetROVColorFormat(
                                         0, ColorRenderTargetFormat::k_8_8_8_8);
                                     modification.pixel.rov_no_blend = 1;
                                   });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {}, &edram);
  for (u32 i = 0; i < draws.size(); ++i) {
    CAPTURE(i);
    CHECK(edram.dwords[i] == ((i << 24) | 0xFF));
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

REX_TEST_CASE("DXBC converts vertex fetches like the interpreter", "[gpu]") {
  using rex::xenos::VertexFormat;
  REQUIRE_WARP(device);
  std::vector<WARPDraw> draws;
  draws.reserve(16);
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

REX_TEST_CASE("DXBC fetches every set of components with memory bound for memory export", "[gpu]") {
  REQUIRE_WARP(device);
  constexpr u32 k32x4Float = std::to_underlying(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  std::vector<WARPDraw> draws;
  draws.reserve(4);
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

REX_TEST_CASE("DXBC limits vertex fetches to the buffer like the interpreter", "[gpu]") {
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

namespace {

constexpr u32 kExportAddress = std::to_underlying(ucode::ExportRegister::kExportAddress);
constexpr u32 kExportData0 = std::to_underlying(ucode::ExportRegister::kExportData0);
/**
 * The constants of ExportUcode with zeros and with the stream, then those of an ExportCase. The
 * shader takes the constants it uses without gaps.
 */
constexpr u32 kZeroConstant = 0;
constexpr u32 kStreamConstant = 1;
constexpr u32 kFirstExportConstant = 2;
/** The dwords of the shared memory for each draw of CheckExports. */
constexpr u32 kExportDwords = 4;

struct ExportCase {
  rex::xenos::ColorFormat format;
  bool is_signed;
  bool is_integer;
  bool swap_red_blue;
  std::array<Float4, 2> constants;
  std::array<u32, kExportDwords> expected;
};

/** A pixel shader with the exports after mad eA, c0, c0, c1. */
std::vector<u32> ExportUcode(const std::vector<corpus::Instruction>& exports) {
  std::vector<corpus::Instruction> instructions = {
      corpus::Alu(Vector::kMad, kExportAddress, true, 0b1111, {kZeroConstant, false},
                  {kZeroConstant, false}, {kStreamConstant, false})};
  instructions.insert(instructions.end(), exports.begin(), exports.end());
  instructions.push_back(corpus::Export(kColor0, 0));
  return corpus::AssembleExecs(instructions);
}

/** max eM0 with the vector mask, from a constant of the ExportCase. */
corpus::Instruction ExportConstant(u32 constant, u32 vector_mask) {
  const corpus::Source source = {kFirstExportConstant + constant, false};
  return corpus::Alu(Vector::kMax, kExportData0, true, vector_mask, source, source, {0, true});
}

void CheckExports(WARPDevice& device, const std::vector<u32>& words,
                  const std::vector<ExportCase>& cases) {
  device.SetSharedMemory(std::vector<u32>(cases.size() * kExportDwords), true);
  std::vector<WARPDraw> draws(cases.size());
  for (size_t i = 0; i < cases.size(); ++i) {
    const ExportCase& c = cases[i];
    std::ranges::copy(c.constants, draws[i].constants.begin() + kFirstExportConstant);
    // One element at index 0.
    const u32 stream[4] = {(u32{1} << 30) | static_cast<u32>(i * kExportDwords), 0x4B000000,
                           (u32{0x4B0} << 20) | (std::to_underlying(c.format) << 8) |
                               (u32{c.is_signed} << 16) | (u32{c.is_integer} << 17) |
                               (u32{c.swap_red_blue} << 19),
                           0x4B000001};
    std::memcpy(&draws[i].constants[kStreamConstant], stream, sizeof(stream));
  }
  Draw(device, words, draws);
  const std::vector<u32> memory = device.ReadSharedMemory();
  for (size_t i = 0; i < cases.size(); ++i) {
    CAPTURE(i, std::to_underlying(cases[i].format), cases[i].constants[0]);
    for (u32 j = 0; j < kExportDwords; ++j) {
      CAPTURE(j);
      CHECK(memory[i * kExportDwords + j] == cases[i].expected[j]);
    }
  }
}

}  // namespace

REX_TEST_CASE("DXBC memory export converts to float16 as the console does (M-HALF)", "[gpu]") {
  REQUIRE_WARP(device);
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("M-HALF.txt");
  REQUIRE(records.columns == "value,half");
  REQUIRE(records.count % 4 == 0);
  std::vector<ExportCase> cases;
  for (size_t i = 0; i < records.count; i += 4) {
    Float4 value{};
    std::array<u32, 4> half{};
    for (size_t j = 0; j < 4; ++j) {
      value[j] = std::bit_cast<f32>(records.GetRecord(i + j)[0]);
      half[j] = records.GetRecord(i + j)[1];
    }
    const u32 xy = half[0] | (half[1] << 16);
    const u32 zw = half[2] | (half[3] << 16);
    using enum rex::xenos::ColorFormat;
    cases.push_back({k_16_16_16_16_FLOAT, true, true, false, {value}, {xy, zw}});
    cases.push_back({k_16_16_FLOAT, true, true, false, {value}, {xy}});
    cases.push_back({k_16_FLOAT, true, true, false, {value}, {half[0]}});
  }
  CheckExports(device, ExportUcode({ExportConstant(0, 0b1111)}), cases);
}

REX_TEST_CASE("DXBC memory export converts a NaN to fixed point as the infinity with its sign",
              "[gpu]") {
  REQUIRE_WARP(device);
  using enum rex::xenos::ColorFormat;
  const Float4 value = {kNaN, -kNaN, kInf, -kInf};
  CheckExports(device, ExportUcode({ExportConstant(0, 0b1111)}),
               {{k_8_8_8_8, false, false, false, {value}, {0x00FF00FF}},
                {k_8_8_8_8, true, false, false, {value}, {0x817F817F}},
                {k_8_8_8_8, false, true, false, {value}, {0x00FF00FF}},
                {k_8_8_8_8, true, true, false, {value}, {0x807F807F}},
                {k_16_16_16_16, false, false, false, {value}, {0x0000FFFF, 0x0000FFFF}},
                {k_16_16_16_16, true, false, false, {value}, {0x80017FFF, 0x80017FFF}},
                {k_16_16_16_16, false, true, false, {value}, {0x0000FFFF, 0x0000FFFF}},
                {k_16_16_16_16, true, true, false, {value}, {0x80007FFF, 0x80007FFF}}});
}

REX_TEST_CASE("DXBC memory export swaps red and blue as the component count says", "[gpu]") {
  REQUIRE_WARP(device);
  using enum rex::xenos::ColorFormat;
  const Float4 value = {0.25f, 0.0f, 0.75f, 1.0f};
  CheckExports(
      device, ExportUcode({ExportConstant(0, 0b1111)}),
      {{k_8, false, false, false, {value}, {0x40}},
       {k_8, false, false, true, {value}, {0xFF}},
       {k_8_A, false, false, true, {value}, {0xFF}},
       {k_8_B, false, false, true, {value}, {0xFF}},
       {k_8_8, false, false, true, {value}, {0xFF40}},
       {k_8_8_8_8, false, false, false, {value}, {0xFFBF0040}},
       {k_8_8_8_8, false, false, true, {value}, {0xFF4000BF}},
       {k_16, false, false, true, {value}, {0xFFFF}},
       {k_16_16, false, false, true, {value}, {0xFFFF4000}},
       {k_16_FLOAT, true, true, true, {value}, {0x3C00}},
       {k_16_16_FLOAT, true, true, true, {value}, {0x3C003400}},
       {k_16_16_16_16_FLOAT, true, true, true, {value}, {0x00003A00, 0x3C003400}},
       {k_32_FLOAT, true, true, true, {value}, {0x3F800000}},
       {k_32_32_FLOAT, true, true, true, {value}, {0x3E800000, 0x3F800000}},
       {k_32_32_32_32_FLOAT, true, true, true, {value}, {0x3F400000, 0, 0x3E800000, 0x3F800000}}});
}

REX_TEST_CASE("DXBC memory export fills the components that no write mask has", "[gpu]") {
  REQUIRE_WARP(device);
  const Float4 first = {1.0f, 2.0f, 3.0f, 4.0f};
  const Float4 second = {21.0f, 22.0f, 23.0f, 24.0f};
  const auto check = [&](const std::vector<corpus::Instruction>& exports, const Float4& expected) {
    CheckExports(device, ExportUcode(exports),
                 {{rex::xenos::ColorFormat::k_32_32_32_32_FLOAT,
                   true,
                   true,
                   false,
                   {first, second},
                   std::bit_cast<std::array<u32, 4>>(expected)}});
  };
  check({ExportConstant(0, 0b1001)}, first);
  check({ExportConstant(0, 0b0000)}, first);
  // A later export keeps the components outside its masks.
  check({ExportConstant(0, 0b0001), ExportConstant(1, 0b0110)}, {1.0f, 22.0f, 23.0f, 4.0f});
  // max eM0.x_z_ with maxs eM0._yz_ of w and x, and 1 in the component of both masks.
  const corpus::Source vector_source = {kFirstExportConstant, false};
  check({corpus::Alu(Vector::kMax, kExportData0, true, 0b0101, vector_source, vector_source,
                     {kFirstExportConstant + 1, false}, Scalar::kMaxs, 0, 0b0110)},
        {1.0f, 24.0f, 1.0f, 4.0f});
}
