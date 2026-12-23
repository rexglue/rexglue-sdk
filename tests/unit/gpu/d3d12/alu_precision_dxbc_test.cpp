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
using Vector = rex::xenos::ucode::AluVectorOpcode;
using Scalar = rex::xenos::ucode::AluScalarOpcode;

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
        corpus::Alu(opcode, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
        corpus::Export(kColor0, 2),
    });
  }
  return corpus::AssembleExecs({
      corpus::Alu(opcode, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Export(kPosition, 1),
      corpus::Export(kInterpolator0, 2),
  });
}

u32 CountProductSteps(Vector opcode, rex::xenos::ShaderType type) {
  XenosOwner settings;
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(Ucode(opcode, type), type, false, settings));
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
  return rex::test::CountOpcode(stats, dxbc::Opcode::kUMul);
}

REX_TEST_CASE("DXBC vertex shader products are cut toward zero, pixel shader ones are not",
              "[gpu]") {
  constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
  constexpr auto kPixel = rex::xenos::ShaderType::kPixel;
  const u32 vertex_max = CountProductSteps(Vector::kMax, kVertex);
  CHECK(CountProductSteps(Vector::kMul, kVertex) > vertex_max);
  CHECK(CountProductSteps(Vector::kDp4, kVertex) > vertex_max);
  CHECK(CountProductSteps(Vector::kMul, kPixel) == CountProductSteps(Vector::kMax, kPixel));
}

/** sge r2, r0, r1, then max r3, r0, r1 with setp_eq of r0, written to the position or the color. */
std::vector<u32> CompareUcode(rex::xenos::ShaderType type) {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kSge, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Alu(Vector::kMax, 3, false, 0b1111, {0, true}, {1, true}, {0, true}, Scalar::kSetpEq,
                  4, 0b0001),
      corpus::Export(type == rex::xenos::ShaderType::kPixel ? kColor0 : kPosition, 3),
  });
}

/**
 * Counts the flushes of compare operands. A flush is an and with the exponent mask, its compare
 * with 0, an and with the sign bit and the select between the sign and the value.
 */
u32 CountCompareFlushes(rex::xenos::ShaderType type) {
  XenosOwner settings;
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(CompareUcode(type), type, false, settings));
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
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

REX_TEST_CASE("DXBC vertex shader compares read flushed operands, pixel shader ones do not",
              "[gpu]") {
  // Both operands of sge and of max, and the operand of setp_eq.
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kVertex) == 5);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kPixel) == 0);
}

}  // namespace
