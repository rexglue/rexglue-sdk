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
#include <optional>
#include <ostream>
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

/** An EDRAM access through the depth address, at its offset from the address of sample 0. */
struct DepthAccess {
  Opcode opcode;
  rex::i32 offset;
  bool operator==(const DepthAccess&) const = default;
};

std::ostream& operator<<(std::ostream& stream, const DepthAccess& access) {
  return stream << '{' << static_cast<u32>(access.opcode) << ", " << access.offset << '}';
}

/**
 * The EDRAM accesses through the address of the first EDRAM load, offset by the immediate steps of
 * that address, up to the first other write to it.
 */
std::vector<DepthAccess> DepthAccesses(const rex::test::DXBCShaderStats& stats) {
  const size_t first_load = rex::test::FirstIndexOf(stats, {Opcode::kLdUAVTyped});
  REQUIRE(first_load != SIZE_MAX);
  const std::optional<rex::test::DXBCTempComponent> address =
      rex::test::DecodeDXBCUAVTypedAddress(stats, first_load);
  REQUIRE(address.has_value());
  std::vector<DepthAccess> accesses;
  rex::i32 offset = 0;
  for (size_t i = first_load; i < stats.sequence.size(); ++i) {
    const std::optional<rex::test::DXBCTempStep> step = rex::test::DecodeDXBCTempStep(stats, i);
    if (step && step->target == *address) {
      offset += step->step;
    } else if (rex::test::WritesDXBCTempComponent(stats, i, *address)) {
      break;
    } else if (rex::test::DecodeDXBCUAVTypedAddress(stats, i) == address) {
      accesses.push_back({static_cast<Opcode>(stats.sequence[i]), offset});
    }
  }
  return accesses;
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

REX_TEST_CASE("ROV sample work follows the guest MSAA sample count", "[gpu][shader][dxbc]") {
  using rex::xenos::MSAASamples;
  SECTION("the modification keeps the sample count") {
    Modification modification;
    CHECK_FALSE(modification.GetROVMSAASamples().has_value());
    for (MSAASamples samples : {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X}) {
      modification.SetROVMSAASamples(samples);
      CHECK(modification.GetROVMSAASamples() == samples);
    }
  }

  XenosOwner settings;
  const std::vector<u32> trivial = rex::test::BuildTrivialPixelUcode();
  const auto translate = [&](std::optional<MSAASamples> samples, bool depth_stencil) {
    return TranslateROV(trivial, settings, [samples, depth_stencil](Modification& modification) {
      modification.pixel.rov_depth_stencil_disabled = static_cast<u32>(!depth_stencil);
      if (samples) {
        modification.SetROVMSAASamples(*samples);
      }
    });
  };
  const rex::test::DXBCShaderStats x1 = translate(MSAASamples::k1X, false);
  const rex::test::DXBCShaderStats x2 = translate(MSAASamples::k2X, false);
  const rex::test::DXBCShaderStats x4 = translate(MSAASamples::k4X, false);
  const rex::test::DXBCShaderStats generic = translate(std::nullopt, false);

  // The color loop loads and stores 2 dwords per sample, the second for 64bpp.
  const struct {
    const rex::test::DXBCShaderStats& stats;
    u32 edram_accesses;
  } rows[] = {{x1, 2}, {x2, 4}, {x4, 8}, {generic, 8}};
  for (const auto& row : rows) {
    CHECK(rex::test::CountOpcode(row.stats, Opcode::kLdUAVTyped) == row.edram_accesses);
    CHECK(rex::test::CountOpcode(row.stats, Opcode::kStoreUAVTyped) == row.edram_accesses);
  }
  CHECK(x1.instruction_count < x2.instruction_count);
  CHECK(x2.instruction_count < x4.instruction_count);
  CHECK(x4.instruction_count <= generic.instruction_count);

  // The early test and the deferred store add a load and a store, and a store.
  const rex::test::DXBCShaderStats x1_depth = translate(MSAASamples::k1X, true);
  CHECK(rex::test::CountOpcode(x1_depth, Opcode::kLdUAVTyped) == 1 + 2);
  CHECK(rex::test::CountOpcode(x1_depth, Opcode::kStoreUAVTyped) == 2 + 2);

  // The early test loads and stores each sample, then the deferred stores start from sample 0.
  constexpr auto kRow = static_cast<rex::i32>(rex::xenos::kEDRAMTileWidthSamples);
  constexpr Opcode kLd = Opcode::kLdUAVTyped;
  constexpr Opcode kSt = Opcode::kStoreUAVTyped;
  const rex::test::DXBCShaderStats x2_depth = translate(MSAASamples::k2X, true);
  const rex::test::DXBCShaderStats x4_depth = translate(MSAASamples::k4X, true);
  const rex::test::DXBCShaderStats generic_depth = translate(std::nullopt, true);
  CHECK(rex::test::CountOpcode(x2_depth, kLd) == 2 + 4);
  CHECK(rex::test::CountOpcode(x2_depth, kSt) == 2 + 2 + 4);
  CHECK(rex::test::CountOpcode(x4_depth, kLd) == 4 + 8);
  CHECK(rex::test::CountOpcode(x4_depth, kSt) == 4 + 4 + 8);
  CHECK(DepthAccesses(x1_depth) == std::vector<DepthAccess>{{kLd, 0}, {kSt, 0}, {kSt, 0}});
  CHECK(DepthAccesses(x2_depth) ==
        std::vector<DepthAccess>{
            {kLd, 0}, {kSt, 0}, {kLd, kRow}, {kSt, kRow}, {kSt, 0}, {kSt, kRow}});
  const std::vector<DepthAccess> four_samples{
      {kLd, 0},        {kSt, 0},        {kLd, kRow}, {kSt, kRow}, {kLd, 1}, {kSt, 1},
      {kLd, kRow + 1}, {kSt, kRow + 1}, {kSt, 0},    {kSt, kRow}, {kSt, 1}, {kSt, kRow + 1}};
  CHECK(DepthAccesses(x4_depth) == four_samples);
  CHECK(DepthAccesses(generic_depth) == four_samples);

  // A shader writing oDepth tests late, with no deferred stores.
  const rex::test::DXBCShaderStats x2_late = TranslateROV(
      DepthWritingPixelUcode(), settings,
      [](Modification& modification) { modification.SetROVMSAASamples(MSAASamples::k2X); });
  CHECK(rex::test::CountOpcode(x2_late, kLd) == 2 + 4);
  CHECK(rex::test::CountOpcode(x2_late, kSt) == 2 + 4);
  CHECK(DepthAccesses(x2_late) ==
        std::vector<DepthAccess>{{kLd, 0}, {kSt, 0}, {kLd, kRow}, {kSt, kRow}});
}

REX_TEST_CASE("RTV pixel shaders ignore the ROV sample count", "[gpu][shader][dxbc]") {
  using DepthStencilMode = Modification::DepthStencilMode;
  XenosOwner settings;
  const std::vector<u32> trivial = rex::test::BuildTrivialPixelUcode();
  const auto count_ge = [&](DepthStencilMode mode) {
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(rex::test::TranslateDXBC(
        trivial, rex::xenos::ShaderType::kPixel, false, settings,
        rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
        [mode](Modification& modification) { modification.pixel.depth_stencil_mode = mode; }));
    REQUIRE(stats.found);
    return rex::test::CountOpcode(stats, Opcode::kGE);
  };
  // Alpha to mask compares alpha for 4, 2 and 1 samples.
  const u32 no_modifiers = count_ge(DepthStencilMode::kNoModifiers);
  CHECK(no_modifiers == 7);
  CHECK(count_ge(DepthStencilMode::kFloat24Truncating) == no_modifiers);
  CHECK(count_ge(DepthStencilMode::kFloat24Rounding) == no_modifiers);
}
