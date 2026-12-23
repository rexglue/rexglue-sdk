/**
 * @file        tests/unit/gpu/d3d12/float16_extended_range_dxbc_test.cpp
 * @brief       Xenos float16 with the extended range in DXBC vertex fetches.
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

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/ucode_corpus.h"

namespace {

using rex::u32;
namespace corpus = rex::test::ucode_corpus_detail;
namespace dxbc = rex::gpu::dxbc;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);

/** A vfetch of four float16 values to the position. */
std::vector<u32> Float16FetchVertexUcode() {
  corpus::Instruction fetch = corpus::VertexFetchPosition(4, 0);
  constexpr u32 k16x4Float = std::to_underlying(rex::xenos::VertexFormat::k_16_16_16_16_FLOAT);
  fetch.words[1] = (fetch.words[1] & ~(u32{0x3F} << 16)) | (k16x4Float << 16);
  fetch.words[2] = 2;
  return corpus::AssembleExecs({fetch, corpus::Export(kPosition, 4)});
}

REX_TEST_CASE("DXBC float16 vertex fetches convert the bits with integer operations", "[gpu]") {
  XenosOwner settings;
  const std::vector<rex::u8> bytes = rex::test::TranslateDXBC(
      Float16FetchVertexUcode(), rex::xenos::ShaderType::kVertex, false, settings);
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(bytes);
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
  // The host conversion may flush float16 denormals and read exponent 31 as infinity or NaN.
  CHECK(rex::test::CountOpcode(stats, dxbc::Opcode::kF16ToF32) == 0);
  CHECK(rex::test::CountOpcode(stats, dxbc::Opcode::kFirstBitHi) >= 1);
  // Exponents 1 to 31 move to float32 with 127 - 15 added to the exponent field.
  CHECK(std::find(stats.code.begin(), stats.code.end(), u32{127 - 15} << 23) != stats.code.end());
}

}  // namespace
