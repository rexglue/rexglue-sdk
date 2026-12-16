/**
 * @file        tests/unit/gpu/float16_extended_range_dxbc_test.cpp
 * @brief       The DXBC translation of the Xenos float16 extended range.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "dxbc_translate_fixture.h"
#include "float16_extended_range_scope.h"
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
constexpr u32 kExportAddress =
    std::to_underlying(rex::xenos::ucode::ExportRegister::kExportAddress);
constexpr u32 kExportData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);
constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);
constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
constexpr auto kPixel = rex::xenos::ShaderType::kPixel;
constexpr u32 kExtendedMaxBits = 0x47FFE000;
constexpr u32 kIEEEMaxBits = 0x477FE000;
/** Added to the bits of a float32 to move its exponent to float16 and round, once a conversion. */
constexpr u32 kFloat16Bias = 0xFFF - 0x38000000;

/** mad eA, r0, r0, c1 and r2 to eM0, with the export format chosen at run time. */
std::vector<u32> MemExportVertexUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMad, kExportAddress, true, 0b1111, {0, true}, {0, true}, {1, false}),
      corpus::Export(kExportData0, 2),
      corpus::Export(kPosition, 1),
  });
}

/** A vfetch of four float16 values to the position. */
std::vector<u32> Float16FetchVertexUcode() {
  corpus::Instruction fetch = corpus::VertexFetchPosition(4, 0);
  constexpr u32 k16x4Float = std::to_underlying(rex::xenos::VertexFormat::k_16_16_16_16_FLOAT);
  fetch.words[1] = (fetch.words[1] & ~(u32{0x3F} << 16)) | (k16x4Float << 16);
  fetch.words[2] = 2;
  return corpus::AssembleExecs({fetch, corpus::Export(kPosition, 4)});
}

std::vector<u32> ColorPixelUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {1, true}, {1, true}, {0, true}),
  });
}

rex::test::DXBCShaderStats Translate(const std::vector<u32>& ucode, rex::xenos::ShaderType type,
                                     bool rov, bool extended_range, bool render_targets = false) {
  XenosOwner settings;
  rex::test::ScopedFloat16ExtendedRange scope(extended_range, render_targets);
  const std::vector<rex::u8> bytes = rex::test::TranslateDXBC(ucode, type, rov, settings);
  rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(bytes);
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
  return stats;
}

bool HasDword(const rex::test::DXBCShaderStats& stats, u32 value) {
  return std::find(stats.code.begin(), stats.code.end(), value) != stats.code.end();
}

REX_TEST_CASE("DXBC memory exports pack float16 with the extended range only with the setting",
              "[gpu][shader][dxbc][float16_extended_range]") {
  const std::vector<u32> ucode = MemExportVertexUcode();
  const rex::test::DXBCShaderStats off = Translate(ucode, kVertex, false, false);
  const rex::test::DXBCShaderStats on = Translate(ucode, kVertex, false, true);
  CHECK_FALSE(HasDword(off, kExtendedMaxBits));
  CHECK(HasDword(on, kExtendedMaxBits));
  for (const rex::test::DXBCShaderStats& stats : {off, on}) {
    // The formats of 1, 2 and 4 components convert without the host's rounding.
    CHECK(std::ranges::count(stats.code, kFloat16Bias) == 1 + 2 + 4);
    CHECK(rex::test::CountOpcode(stats, dxbc::Opcode::kF32ToF16) == 0);
  }
}

REX_TEST_CASE("DXBC float16 vertex fetches read exponent 31 as finite with any setting",
              "[gpu][shader][dxbc][float16_extended_range]") {
  const std::vector<u32> ucode = Float16FetchVertexUcode();
  const rex::test::DXBCShaderStats off = Translate(ucode, kVertex, false, false);
  CHECK(Translate(ucode, kVertex, false, true).code == off.code);
  CHECK(rex::test::CountOpcode(off, dxbc::Opcode::kF16ToF32) == 1);
  CHECK(HasDword(off, 0x7C00));
}

REX_TEST_CASE("DXBC ROV float16 render targets use the extended range with both settings",
              "[gpu][shader][dxbc][float16_extended_range]") {
  const std::vector<u32> ucode = ColorPixelUcode();
  const rex::test::DXBCShaderStats off = Translate(ucode, kPixel, true, false);
  // The main setting alone keeps the IEEE range in render targets.
  CHECK(Translate(ucode, kPixel, true, true).code == off.code);
  CHECK(Translate(ucode, kPixel, true, false, true).code == off.code);
  const rex::test::DXBCShaderStats on = Translate(ucode, kPixel, true, true, true);
  REQUIRE(rex::test::CountOpcode(off, dxbc::Opcode::kF16ToF32) > 0);
  CHECK(HasDword(off, kIEEEMaxBits));
  CHECK_FALSE(HasDword(off, kExtendedMaxBits));
  CHECK(HasDword(on, kExtendedMaxBits));
  CHECK(HasDword(on, 0x7C00));
  const auto off_packs = std::ranges::count(off.code, kFloat16Bias);
  CHECK(off_packs > 0);
  CHECK(std::ranges::count(on.code, kFloat16Bias) == off_packs);
  CHECK(rex::test::CountOpcode(on, dxbc::Opcode::kF32ToF16) == 0);
}

}  // namespace
