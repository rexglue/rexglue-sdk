/**
 * @file        tests/unit/gpu/alu_precision_dxbc_test.cpp
 * @brief       The DXBC translation of the console's scalar estimates and toward zero rounding.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "alu_precision_scope.h"
#include "dxbc_translate_helpers.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
namespace alu = rex::gpu::alu;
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

/** r0 * r1 into r2.x and rcp into r5.x, both indexing the vertex fetch through a sum. */
std::vector<u32> SensitiveVertexUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 2, false, 0b0001, {0, true}, {1, true}, {0, true}, Scalar::kRcp, 5,
                  0b0001),
      corpus::Alu(Vector::kAdd, 2, false, 0b0001, {2, true}, {5, true}, {0, true}),
      corpus::VertexFetchPosition(4, 2),
      corpus::Export(kPosition, 4),
  });
}

/** The same operations only reaching an interpolator. */
std::vector<u32> InsensitiveVertexUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 2, false, 0b0001, {0, true}, {1, true}, {0, true}, Scalar::kRcp, 5,
                  0b0001),
      corpus::Alu(Vector::kAdd, 2, false, 0b0001, {2, true}, {5, true}, {0, true}),
      corpus::Export(kPosition, 1),
      corpus::Export(kInterpolator0, 2),
  });
}

std::vector<u32> PixelUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 3, false, 0b1111, {0, true}, {1, true}, {0, true}, Scalar::kRcp, 3,
                  0b1000),
      corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {3, true}, {3, true}, {0, true}),
  });
}

struct Translated {
  rex::test::DXBCShaderStats stats;

  /** The rows of the immediate constant buffer, 0 when there is none. */
  u32 ImmediateConstantBufferRows() const {
    constexpr u32 kDcl =
        u32{std::to_underlying(dxbc::Opcode::kCustomData)} |
        (u32{std::to_underlying(dxbc::CustomDataClass::kDclImmediateConstantBuffer)} << 11);
    for (u32 offset : stats.offsets) {
      if (stats.code[offset] == kDcl) {
        return (stats.code[offset + 1] - 2) / 4;
      }
    }
    return 0;
  }
  /** Whether a row of the immediate constant buffer is the first of the RCP table. */
  bool HasRcpTable() const {
    constexpr u32 kDcl =
        u32{std::to_underlying(dxbc::Opcode::kCustomData)} |
        (u32{std::to_underlying(dxbc::CustomDataClass::kDclImmediateConstantBuffer)} << 11);
    for (u32 offset : stats.offsets) {
      if (stats.code[offset] == kDcl) {
        return !std::memcmp(&stats.code[offset + 2], alu::kRcpEstimate.coefficients,
                            sizeof(alu::kRcpEstimate.coefficients));
      }
    }
    return false;
  }
};

Translated Translate(const std::vector<u32>& ucode, rex::xenos::ShaderType type,
                     const alu::Precision& precision) {
  XenosOwner settings;
  rex::test::ScopedAluPrecision scope(precision);
  const std::vector<rex::u8> bytes = rex::test::TranslateDXBC(ucode, type, false, settings);
  Translated translated{rex::test::WalkDXBCShader(bytes)};
  REQUIRE(translated.stats.found);
  // The walk covers the whole chunk, the custom data length included.
  REQUIRE(translated.stats.walked_dwords == translated.stats.length_dwords);
  return translated;
}

constexpr alu::Precision kOff{};
constexpr alu::Precision kExact{true, false, false};
constexpr alu::Precision kTowardZero{false, true, false};
constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
constexpr auto kPixel = rex::xenos::ShaderType::kPixel;

REX_TEST_CASE("DXBC vertex shaders get the estimate tables only for rounding-sensitive results",
              "[gpu][shader][dxbc][alu_precision]") {
  CHECK(Translate(SensitiveVertexUcode(), kVertex, kOff).ImmediateConstantBufferRows() == 0);
  const Translated exact = Translate(SensitiveVertexUcode(), kVertex, kExact);
  CHECK(exact.ImmediateConstantBufferRows() == alu::kScalarEstimateOpCount * 32);
  CHECK(exact.HasRcpTable());
  CHECK(rex::test::CountOpcode(exact.stats, dxbc::Opcode::kDiv) <
        rex::test::CountOpcode(Translate(SensitiveVertexUcode(), kVertex, kOff).stats,
                               dxbc::Opcode::kDiv));
  CHECK(rex::test::CountOpcode(exact.stats, dxbc::Opcode::kFirstBitHi) == 0);

  CHECK(Translate(InsensitiveVertexUcode(), kVertex, kExact).ImmediateConstantBufferRows() == 0);
  CHECK(Translate(InsensitiveVertexUcode(), kVertex, alu::Precision{true, false, true})
            .ImmediateConstantBufferRows() != 0);
  CHECK(Translate(PixelUcode(), kPixel, alu::Precision{true, true, true})
            .ImmediateConstantBufferRows() == 0);
}

REX_TEST_CASE("DXBC rounding-sensitive vertex results step toward zero",
              "[gpu][shader][dxbc][alu_precision]") {
  const u32 sensitive_off =
      Translate(SensitiveVertexUcode(), kVertex, kOff).stats.instruction_count;
  CHECK(Translate(SensitiveVertexUcode(), kVertex, kTowardZero).stats.instruction_count >
        sensitive_off + 20);
  const u32 insensitive_off =
      Translate(InsensitiveVertexUcode(), kVertex, kOff).stats.instruction_count;
  CHECK(Translate(InsensitiveVertexUcode(), kVertex, kTowardZero).stats.instruction_count ==
        insensitive_off);
  CHECK(Translate(InsensitiveVertexUcode(), kVertex, alu::Precision{false, true, true})
            .stats.instruction_count > insensitive_off + 20);
  CHECK(
      Translate(PixelUcode(), kPixel, alu::Precision{false, true, true}).stats.instruction_count ==
      Translate(PixelUcode(), kPixel, kOff).stats.instruction_count);
}

}  // namespace
