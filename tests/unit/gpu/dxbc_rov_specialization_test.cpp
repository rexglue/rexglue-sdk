/**
 * @file        tests/unit/gpu/dxbc_rov_specialization_test.cpp
 * @brief       ROV pixel shaders specialized for the draw's fixed function state.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstdint>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using Modification = rex::gpu::DXBCShaderTranslator::Modification;
using Opcode = rex::gpu::dxbc::Opcode;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** Translates a ROV pixel shader with the modification edit and walks it, requiring a whole walk.
 */
rex::test::DXBCShaderStats TranslateROV(const std::vector<u32>& ucode, const XenosOwner& settings,
                                        const rex::test::DXBCModificationEdit& edit = {}) {
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, true, settings,
                               rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, edit));
  REQUIRE(stats.found);
  CHECK(stats.walked_dwords == stats.length_dwords);
  return stats;
}

void DisableDepthStencil(Modification& modification) {
  modification.pixel.rov_depth_stencil_disabled = 1;
}

/** A pixel shader that exports r0 to oC0 and r0.x to oDepth. */
std::vector<u32> DepthWritingPixelUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::xenos::ucode::ExportRegister;
  return detail::AssembleExecs({detail::Export(std::to_underlying(ExportRegister::kPSColor0), 0),
                                detail::Alu(rex::xenos::ucode::AluVectorOpcode::kMax,
                                            std::to_underlying(ExportRegister::kPSDepth), true,
                                            0b0001, {0, true}, {0, true}, {0, true})});
}

}  // namespace

REX_TEST_CASE("ROV pixel shaders of draws without depth and stencil have no depth or stencil work",
              "[gpu][shader][dxbc]") {
  XenosOwner settings;
  const std::vector<u32> trivial = rex::test::BuildTrivialPixelUcode();
  const rex::test::DXBCShaderStats generic = TranslateROV(trivial, settings);
  const rex::test::DXBCShaderStats disabled = TranslateROV(trivial, settings, DisableDepthStencil);

  // The early test loads and stores per sample, and the deferred stores store per sample.
  CHECK(rex::test::CountOpcode(disabled, Opcode::kLdUAVTyped) + 4 ==
        rex::test::CountOpcode(generic, Opcode::kLdUAVTyped));
  CHECK(rex::test::CountOpcode(disabled, Opcode::kStoreUAVTyped) + 8 ==
        rex::test::CountOpcode(generic, Opcode::kStoreUAVTyped));
  CHECK(rex::test::CountOpcode(generic, Opcode::kDerivRTXCoarse) > 0);
  CHECK(rex::test::CountOpcode(generic, Opcode::kDerivRTXFine) > 0);
  CHECK(rex::test::CountOpcode(disabled, Opcode::kDerivRTXCoarse) == 0);
  CHECK(rex::test::CountOpcode(disabled, Opcode::kDerivRTYCoarse) == 0);
  CHECK(rex::test::CountOpcode(disabled, Opcode::kDerivRTXFine) == 0);
  CHECK(disabled.instruction_count < generic.instruction_count);

  SECTION("the first EDRAM access is after the guest texture fetches") {
    const std::vector<u32> textured = rex::test::BuildPixelUcode(4, 32);
    const auto first_edram_access = [](const rex::test::DXBCShaderStats& stats) {
      return rex::test::FirstIndexOf(stats, {Opcode::kLdUAVTyped, Opcode::kStoreUAVTyped});
    };
    const auto last_texture_op = [](const rex::test::DXBCShaderStats& stats) {
      return rex::test::LastIndexOf(stats, {Opcode::kSampleL, Opcode::kSampleD, Opcode::kLOD});
    };
    const rex::test::DXBCShaderStats textured_generic = TranslateROV(textured, settings);
    const rex::test::DXBCShaderStats textured_disabled =
        TranslateROV(textured, settings, DisableDepthStencil);
    REQUIRE(last_texture_op(textured_generic) != SIZE_MAX);
    REQUIRE(last_texture_op(textured_disabled) != SIZE_MAX);
    CHECK(first_edram_access(textured_generic) < last_texture_op(textured_generic));
    CHECK(first_edram_access(textured_disabled) > last_texture_op(textured_disabled));
  }

  SECTION("a shader writing oDepth skips the late test") {
    const std::vector<u32> depth_writing = DepthWritingPixelUcode();
    const rex::test::DXBCShaderStats depth_generic = TranslateROV(depth_writing, settings);
    const rex::test::DXBCShaderStats depth_disabled =
        TranslateROV(depth_writing, settings, DisableDepthStencil);
    CHECK(rex::test::CountOpcode(depth_disabled, Opcode::kLdUAVTyped) + 4 ==
          rex::test::CountOpcode(depth_generic, Opcode::kLdUAVTyped));
    CHECK(rex::test::CountOpcode(depth_disabled, Opcode::kStoreUAVTyped) + 4 ==
          rex::test::CountOpcode(depth_generic, Opcode::kStoreUAVTyped));
  }
}
