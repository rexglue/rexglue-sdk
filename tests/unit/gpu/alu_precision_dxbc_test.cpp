/**
 * @file        tests/unit/gpu/alu_precision_dxbc_test.cpp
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

#include "dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
namespace corpus = rex::test::ucode_corpus_detail;
namespace dxbc = rex::gpu::dxbc;
using Vector = rex::xenos::ucode::AluVectorOpcode;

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

}  // namespace
