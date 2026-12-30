/**
 * @file        tests/unit/gpu/d3d12/alu_precision_dxbc_test.cpp
 * @brief       The DXBC translation of the console's toward zero sums and products.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/ucode_corpus.h"

namespace {

using rex::u32;
namespace corpus = rex::test::ucode_corpus_detail;
namespace dxbc = rex::gpu::dxbc;
using Vector = rex::xenos::ucode::ALUVectorOpcode;
using Scalar = rex::xenos::ucode::ALUScalarOpcode;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);
constexpr u32 kInterpolator0 =
    std::to_underlying(rex::xenos::ucode::ExportRegister::kVSInterpolator0);
constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

/** The operation of r0 and r1 into r2, written to an interpolator or the color. */
std::vector<u32> Ucode(Vector opcode, rex::xenos::ShaderType type) {
  if (type == rex::xenos::ShaderType::kPixel) {
    return corpus::AssembleExecs({
        corpus::ALU(opcode, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
        corpus::Export(kColor0, 2),
    });
  }
  return corpus::AssembleExecs({
      corpus::ALU(opcode, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Export(kPosition, 1),
      corpus::Export(kInterpolator0, 2),
  });
}

constexpr rex::gpu::MathAccuracy kFast = rex::gpu::MathAccuracy::kFast;
constexpr rex::gpu::MathAccuracy kExact = rex::gpu::MathAccuracy::kExact;

rex::test::DXBCShaderStats Translate(const std::vector<u32>& ucode, rex::xenos::ShaderType type,
                                     rex::gpu::MathAccuracy vertex_math,
                                     rex::gpu::MathAccuracy pixel_math) {
  XenosOwner settings;
  rex::test::PreparedDXBC prepared(ucode, type, false, settings);
  rex::gpu::DXBCOptions options;
  options.vertex_math = vertex_math;
  options.pixel_math = pixel_math;
  prepared.Translator().SetOptions(options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(prepared.Bytes());
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
  return stats;
}

u32 CountProductSteps(Vector opcode, rex::xenos::ShaderType type,
                      rex::gpu::MathAccuracy vertex_math, rex::gpu::MathAccuracy pixel_math) {
  return rex::test::CountOpcode(Translate(Ucode(opcode, type), type, vertex_math, pixel_math),
                                dxbc::Opcode::kUMul);
}

REX_TEST_CASE("DXBC cuts products toward zero only in a stage with exact math", "[gpu]") {
  constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
  constexpr auto kPixel = rex::xenos::ShaderType::kPixel;
  for (const auto type : {kVertex, kPixel}) {
    const bool is_vertex = type == kVertex;
    CAPTURE(is_vertex);
    const auto steps = [&](Vector opcode, rex::gpu::MathAccuracy stage_math,
                           rex::gpu::MathAccuracy other_math) {
      return CountProductSteps(opcode, type, is_vertex ? stage_math : other_math,
                               is_vertex ? other_math : stage_math);
    };
    CHECK(steps(Vector::kMul, kExact, kFast) > steps(Vector::kMax, kExact, kFast));
    CHECK(steps(Vector::kDp4, kExact, kFast) > steps(Vector::kMax, kExact, kFast));
    CHECK(steps(Vector::kMul, kFast, kExact) == steps(Vector::kMax, kFast, kExact));
  }
}

/** sge r2, r0, r1, then max r3, r0, r1 with setp_eq of r0, written to the position or the color. */
std::vector<u32> CompareUcode(rex::xenos::ShaderType type) {
  return corpus::AssembleExecs({
      corpus::ALU(Vector::kSge, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::ALU(Vector::kMax, 3, false, 0b1111, {0, true}, {1, true}, {0, true}, Scalar::kSetpEq,
                  4, 0b0001),
      corpus::Export(type == rex::xenos::ShaderType::kPixel ? kColor0 : kPosition, 3),
  });
}

/**
 * Counts the flushes of compare operands. A flush is an and with the exponent mask, its compare
 * with 0, an and with the sign bit and the select between the sign and the value.
 */
u32 CountCompareFlushes(const rex::test::DXBCShaderStats& stats) {
  const auto is = [&](size_t index, dxbc::Opcode opcode) {
    return stats.sequence[index] == u32{std::to_underlying(opcode)};
  };
  const auto ands_with = [&](size_t index, u32 bits) {
    return is(index, dxbc::Opcode::kAnd) &&
           rex::test::InstructionDwords(stats, index).back() == bits;
  };
  u32 count = 0;
  for (size_t i = 0; i + 3 < stats.sequence.size(); ++i) {
    count += ands_with(i, 0x7F800000) && is(i + 1, dxbc::Opcode::kIEq) &&
             ands_with(i + 2, 0x80000000) && is(i + 3, dxbc::Opcode::kMovC);
  }
  return count;
}

u32 CountCompareFlushes(rex::xenos::ShaderType type, rex::gpu::MathAccuracy vertex_math,
                        rex::gpu::MathAccuracy pixel_math) {
  return CountCompareFlushes(Translate(CompareUcode(type), type, vertex_math, pixel_math));
}

REX_TEST_CASE("DXBC compares read flushed operands only in a stage with exact math", "[gpu]") {
  // Both operands of sge and of max, and the operand of setp_eq.
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kVertex, kExact, kFast) == 5);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kPixel, kExact, kFast) == 0);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kPixel, kFast, kExact) == 5);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kVertex, kFast, kExact) == 0);
}

/** 4 dp4 of r0 with c0 to c3 into r2, or max of r0 alone without the dp4, then to the position. */
std::vector<u32> TransformUcode(bool dp4) {
  return corpus::AssembleExecs({
      corpus::ALU(dp4 ? Vector::kDp4 : Vector::kMax, 2, false, 0b0001, {0, true}, {0, !dp4},
                  {0, true}),
      corpus::ALU(dp4 ? Vector::kDp4 : Vector::kMax, 2, false, 0b0010, {0, true},
                  {dp4 ? 1u : 0u, !dp4}, {0, true}),
      corpus::ALU(dp4 ? Vector::kDp4 : Vector::kMax, 2, false, 0b0100, {0, true},
                  {dp4 ? 2u : 0u, !dp4}, {0, true}),
      corpus::ALU(dp4 ? Vector::kDp4 : Vector::kMax, 2, false, 0b1000, {0, true},
                  {dp4 ? 3u : 0u, !dp4}, {0, true}),
      corpus::Export(kPosition, 2),
  });
}

rex::test::DXBCShaderStats TranslateVertex(const std::vector<u32>& ucode,
                                           rex::gpu::MathAccuracy vertex_math) {
  return Translate(ucode, rex::xenos::ShaderType::kVertex, vertex_math, kFast);
}

REX_TEST_CASE("The math settings are fast by default", "[gpu]") {
  XenosOwner settings;
  CHECK(settings.vertex_math.Get() == "fast");
  CHECK(settings.pixel_math.Get() == "fast");
  CHECK(rex::gpu::DXBCOptions{}.vertex_math == kFast);
  CHECK(rex::gpu::DXBCOptions{}.pixel_math == kFast);
}

REX_TEST_CASE("DXBC 4 dp4 transform with fast vertex math is host float math", "[gpu]") {
  const rex::test::DXBCShaderStats base = TranslateVertex(TransformUcode(false), kFast);
  const rex::test::DXBCShaderStats off = TranslateVertex(TransformUcode(true), kFast);
  const rex::test::DXBCShaderStats on = TranslateVertex(TransformUcode(true), kExact);
  const auto added = [&base](const rex::test::DXBCShaderStats& stats, dxbc::Opcode opcode) {
    return rex::test::CountOpcode(stats, opcode) - rex::test::CountOpcode(base, opcode);
  };
  // Per dp4, 4 products with a zero operand test each, and 3 sums.
  CHECK(added(off, dxbc::Opcode::kMul) == 16);
  CHECK(added(off, dxbc::Opcode::kAdd) == 12);
  CHECK(added(off, dxbc::Opcode::kMin) == 16);
  CHECK(added(off, dxbc::Opcode::kEq) == 16);
  CHECK(added(off, dxbc::Opcode::kMovC) == 16);
  CHECK(added(off, dxbc::Opcode::kUMul) == 0);
  CHECK(added(on, dxbc::Opcode::kUMul) >= 16);
  INFO("instructions, exact " << on.instruction_count << ", host " << off.instruction_count);
  CHECK(on.instruction_count > off.instruction_count + 4 * 72);
}

REX_TEST_CASE("DXBC vertex shader compares read operands as they are with fast vertex math",
              "[gpu]") {
  const rex::test::DXBCShaderStats off =
      TranslateVertex(CompareUcode(rex::xenos::ShaderType::kVertex), kFast);
  CHECK(CountCompareFlushes(off) == 0);
}

}  // namespace
