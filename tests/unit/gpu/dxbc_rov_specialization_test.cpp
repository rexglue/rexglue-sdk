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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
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
              "[gpu]") {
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

REX_TEST_CASE("ROV sample work follows the guest MSAA sample count", "[gpu]") {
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

REX_TEST_CASE("RTV pixel shaders ignore the ROV sample count", "[gpu]") {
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

namespace {

constexpr rex::xenos::ColorRenderTargetFormat kColorFormats[] = {
    rex::xenos::ColorRenderTargetFormat::k_8_8_8_8,
    rex::xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_16_16,
    rex::xenos::ColorRenderTargetFormat::k_16_16_16_16,
    rex::xenos::ColorRenderTargetFormat::k_16_16_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16,
    rex::xenos::ColorRenderTargetFormat::k_32_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_32_32_FLOAT,
};

/** No depth and stencil and 1x MSAA, with RT0's format fixed if given. */
rex::test::DXBCModificationEdit SingleSampleColorOnly(
    std::optional<rex::xenos::ColorRenderTargetFormat> rt0_format) {
  return [rt0_format](Modification& modification) {
    modification.pixel.rov_depth_stencil_disabled = 1;
    modification.SetROVMSAASamples(rex::xenos::MSAASamples::k1X);
    if (rt0_format) {
      modification.SetROVColorFormat(0, *rt0_format);
    }
  };
}

/** A pixel shader that exports r0 to oC0 and oC3. */
std::vector<u32> RT0AndRT3PixelUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::xenos::ucode::ExportRegister;
  return detail::AssembleExecs({detail::Export(std::to_underlying(ExportRegister::kPSColor0), 0),
                                detail::Export(std::to_underlying(ExportRegister::kPSColor3), 0)});
}

}  // namespace

REX_TEST_CASE("ROV color packing is fixed for a known render target format", "[gpu]") {
  SECTION("the modification keeps the format of every render target") {
    CHECK_FALSE(Modification::DecodeROVColorFormat(0).has_value());
    for (const rex::xenos::ColorRenderTargetFormat format : kColorFormats) {
      CHECK(Modification::EncodeROVColorFormat(format) != 0);
      CHECK(Modification::DecodeROVColorFormat(Modification::EncodeROVColorFormat(format)) ==
            format);
      for (u32 rt = 0; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
        Modification modification;
        modification.SetROVColorFormat(rt, format);
        for (u32 other = 0; other < rex::xenos::kMaxColorRenderTargets; ++other) {
          CHECK(modification.GetROVColorFormat(other) ==
                (other == rt ? std::optional(format) : std::nullopt));
        }
        // No other field has the bits.
        CHECK(std::popcount(modification.value) ==
              std::popcount(Modification::EncodeROVColorFormat(format)));
        CHECK(modification.GetParamGenInterpolator() == UINT32_MAX);
        CHECK(modification.pixel.param_gen_point == 0);
        CHECK_FALSE(modification.GetROVMSAASamples().has_value());
      }
    }
  }

  XenosOwner settings;
  const std::vector<u32> trivial = rex::test::BuildTrivialPixelUcode();
  const rex::test::DXBCShaderStats run_time =
      TranslateROV(trivial, settings, SingleSampleColorOnly(std::nullopt));
  const u32 run_time_switches = rex::test::CountOpcode(run_time, Opcode::kSwitch);
  CHECK(rex::test::CountOpcode(run_time, Opcode::kLdUAVTyped) == 2);
  CHECK(rex::test::CountOpcode(run_time, Opcode::kStoreUAVTyped) == 2);

  for (const rex::xenos::ColorRenderTargetFormat format : kColorFormats) {
    CAPTURE(format);
    const rex::test::DXBCShaderStats fixed =
        TranslateROV(trivial, settings, SingleSampleColorOnly(format));
    // The switches before packing, at unpacking and at packing after blending.
    CHECK(rex::test::CountOpcode(fixed, Opcode::kSwitch) + 3 == run_time_switches);
    const u32 edram_dwords = rex::xenos::IsColorRenderTargetFormat64bpp(format) ? 2 : 1;
    CHECK(rex::test::CountOpcode(fixed, Opcode::kLdUAVTyped) == edram_dwords);
    CHECK(rex::test::CountOpcode(fixed, Opcode::kStoreUAVTyped) == edram_dwords);
    CHECK(fixed.instruction_count < run_time.instruction_count);
  }

  SECTION("render target 3 has its own format") {
    const std::vector<u32> rt0_and_rt3 = RT0AndRT3PixelUcode();
    const rex::test::DXBCShaderStats both_run_time =
        TranslateROV(rt0_and_rt3, settings, SingleSampleColorOnly(std::nullopt));
    const rex::test::DXBCShaderStats rt0_fixed =
        TranslateROV(rt0_and_rt3, settings,
                     SingleSampleColorOnly(rex::xenos::ColorRenderTargetFormat::k_8_8_8_8));
    // RT3 adds 3 format and 4 blend factor switches, and keeps the format ones without a format.
    CHECK(rex::test::CountOpcode(both_run_time, Opcode::kSwitch) == run_time_switches + 7);
    CHECK(rex::test::CountOpcode(rt0_fixed, Opcode::kSwitch) + 3 ==
          rex::test::CountOpcode(both_run_time, Opcode::kSwitch));
    for (const rex::xenos::ColorRenderTargetFormat format : kColorFormats) {
      CAPTURE(format);
      const rex::test::DXBCShaderStats both_fixed =
          TranslateROV(rt0_and_rt3, settings, [&](Modification& modification) {
            SingleSampleColorOnly(rex::xenos::ColorRenderTargetFormat::k_8_8_8_8)(modification);
            modification.SetROVColorFormat(3, format);
          });
      CHECK(rex::test::CountOpcode(both_fixed, Opcode::kSwitch) + 6 ==
            rex::test::CountOpcode(both_run_time, Opcode::kSwitch));
      // RT0 takes one load and store.
      const u32 edram_dwords = rex::xenos::IsColorRenderTargetFormat64bpp(format) ? 2 : 1;
      CHECK(rex::test::CountOpcode(both_fixed, Opcode::kLdUAVTyped) == 1 + edram_dwords);
      CHECK(rex::test::CountOpcode(both_fixed, Opcode::kStoreUAVTyped) == 1 + edram_dwords);
      CHECK(both_fixed.instruction_count < rt0_fixed.instruction_count);
    }
  }
}

REX_TEST_CASE("ROV pixel shaders of draws that do not blend have no blend code", "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  XenosOwner settings;
  const std::vector<u32> trivial = rex::test::BuildTrivialPixelUcode();
  const auto translate = [&](std::optional<ColorRenderTargetFormat> rt0_format, bool no_blend) {
    const rex::test::DXBCModificationEdit color_only = SingleSampleColorOnly(rt0_format);
    return TranslateROV(trivial, settings, [&color_only, no_blend](Modification& modification) {
      color_only(modification);
      modification.pixel.rov_no_blend = static_cast<u32>(no_blend);
    });
  };
  const auto switches = [](const rex::test::DXBCShaderStats& stats) {
    return rex::test::CountOpcode(stats, Opcode::kSwitch);
  };
  const rex::test::DXBCShaderStats blend = translate(std::nullopt, false);
  const rex::test::DXBCShaderStats no_blend = translate(std::nullopt, true);
  const rex::test::DXBCShaderStats format_blend =
      translate(ColorRenderTargetFormat::k_8_8_8_8, false);
  const rex::test::DXBCShaderStats format_no_blend =
      translate(ColorRenderTargetFormat::k_8_8_8_8, true);

  // The unpacking, the 4 blend factors and the packing after blending.
  CHECK(switches(no_blend) + 6 == switches(blend));
  // The packing before the sample loop is left.
  CHECK(switches(format_no_blend) + 1 == switches(no_blend));
  CHECK(switches(format_no_blend) + 4 == switches(format_blend));
  CHECK(no_blend.instruction_count < blend.instruction_count);

  // The compares with the 1 * src + 0 * dst factors: before packing, the load condition and the
  // blend gate in the sample loop.
  const auto passthrough_compares = [](const rex::test::DXBCShaderStats& stats, Opcode opcode) {
    return rex::test::CountOpcodeWithImmediate(stats, opcode, 0x00010001);
  };
  for (const rex::test::DXBCShaderStats* stats : {&blend, &format_blend}) {
    CHECK(passthrough_compares(*stats, Opcode::kIEq) == 1);
    CHECK(passthrough_compares(*stats, Opcode::kINE) == 2);
  }
  for (const rex::test::DXBCShaderStats* stats : {&no_blend, &format_no_blend}) {
    CHECK(passthrough_compares(*stats, Opcode::kIEq) == 0);
    CHECK(passthrough_compares(*stats, Opcode::kINE) == 0);
  }
}

namespace {

/** The temp registers of the source operands of the instruction, in operand order. */
std::vector<u32> SourceTemps(const rex::test::DXBCShaderStats& stats, size_t index) {
  const std::span<const u32> dwords = rex::test::InstructionDwords(stats, index);
  size_t at = 1;
  while (at < dwords.size() && (dwords[at - 1] >> 31)) {
    ++at;
  }
  std::vector<u32> temps;
  bool destination = true;
  while (at < dwords.size()) {
    const u32 length = rex::test::DXBCOperandDwords(dwords, at);
    if (!length) {
      break;
    }
    const u32 token = dwords[at];
    if (!destination &&
        ((token >> 12) & 0xFF) == u32{std::to_underlying(rex::gpu::dxbc::OperandType::kTemp)}) {
      temps.push_back(dwords[at + 1 + (token >> 31)]);
    }
    destination = false;
    at += length;
  }
  return temps;
}

/** The index of the next instruction at or after the start with the opcode, or SIZE_MAX. */
size_t NextIndexOf(const rex::test::DXBCShaderStats& stats, size_t start, Opcode opcode) {
  for (size_t i = start; i < stats.sequence.size(); ++i) {
    if (stats.sequence[i] == u32{std::to_underlying(opcode)}) {
      return i;
    }
  }
  return SIZE_MAX;
}

/** True if the last source of the instruction is the scalar immediate. */
bool EndsWithImmediate(const rex::test::DXBCShaderStats& stats, size_t index, u32 immediate) {
  const std::span<const u32> dwords = rex::test::InstructionDwords(stats, index);
  return dwords.size() >= 3 && dwords[dwords.size() - 2] == rex::test::kDXBCScalarImmediateToken &&
         dwords.back() == immediate;
}

/** A blend of a color or alpha: the ADD-family combine and the MAX and MIN after it. */
struct ROVBlendCombine {
  bool alpha = false;
  /** The destination and source terms the mad combines. */
  std::vector<u32> add_terms;
  std::vector<u32> max_terms;
  std::vector<u32> min_terms;
};

/**
 * Finds each `and ops, l(bit)`, `movc l(-1.0), l(1.0)`, `mad` combine of the ROV blend and the
 * MAX and MIN that follow the next test of the same operation bit.
 */
std::vector<ROVBlendCombine> FindROVBlendCombines(const rex::test::DXBCShaderStats& stats) {
  constexpr u32 kColorMaxBit = 1 << 5;
  constexpr u32 kAlphaMaxBit = 1 << 21;
  constexpr u32 kOne = 0x3F800000;
  std::vector<ROVBlendCombine> combines;
  for (size_t i = 1; i + 1 < stats.sequence.size(); ++i) {
    if (stats.sequence[i - 1] != u32{std::to_underlying(Opcode::kAnd)} ||
        stats.sequence[i] != u32{std::to_underlying(Opcode::kMovC)} ||
        stats.sequence[i + 1] != u32{std::to_underlying(Opcode::kMAd)} ||
        !EndsWithImmediate(stats, i, kOne)) {
      continue;
    }
    ROVBlendCombine combine;
    if (EndsWithImmediate(stats, i - 1, kAlphaMaxBit)) {
      combine.alpha = true;
    } else if (!EndsWithImmediate(stats, i - 1, kColorMaxBit)) {
      continue;
    }
    const u32 bit = combine.alpha ? kAlphaMaxBit : kColorMaxBit;
    const std::vector<u32> mad_sources = SourceTemps(stats, i + 1);
    REQUIRE(mad_sources.size() == 3);
    combine.add_terms = {mad_sources[0], mad_sources[2]};
    size_t test = i + 2;
    while (test < stats.sequence.size() &&
           !(stats.sequence[test] == u32{std::to_underlying(Opcode::kAnd)} &&
             EndsWithImmediate(stats, test, bit))) {
      ++test;
    }
    REQUIRE(test < stats.sequence.size());
    const size_t max_index = NextIndexOf(stats, test, Opcode::kMax);
    REQUIRE(max_index < stats.sequence.size());
    const size_t min_index = NextIndexOf(stats, max_index, Opcode::kMin);
    REQUIRE(min_index < stats.sequence.size());
    combine.max_terms = SourceTemps(stats, max_index);
    combine.min_terms = SourceTemps(stats, min_index);
    for (std::vector<u32>* terms : {&combine.add_terms, &combine.max_terms, &combine.min_terms}) {
      std::sort(terms->begin(), terms->end());
    }
    combines.push_back(std::move(combine));
  }
  return combines;
}

}  // namespace

REX_TEST_CASE("ROV MIN and MAX blend the same factored terms as ADD", "[gpu][shader][dxbc]") {
  using rex::xenos::ColorRenderTargetFormat;
  XenosOwner settings;
  const struct {
    const char* name;
    std::vector<u32> ucode;
    std::optional<ColorRenderTargetFormat> rt0_format;
    size_t render_targets;
  } rows[] = {
      {"RT0, run-time format", rex::test::BuildTrivialPixelUcode(), std::nullopt, 1},
      {"RT0, 8_8_8_8", rex::test::BuildTrivialPixelUcode(), ColorRenderTargetFormat::k_8_8_8_8, 1},
      {"RT0, 16_16_16_16_FLOAT", rex::test::BuildTrivialPixelUcode(),
       ColorRenderTargetFormat::k_16_16_16_16_FLOAT, 1},
      {"RT0 and RT3", RT0AndRT3PixelUcode(), ColorRenderTargetFormat::k_8_8_8_8, 2},
  };
  for (const auto& row : rows) {
    CAPTURE(row.name);
    const rex::test::DXBCShaderStats stats =
        TranslateROV(row.ucode, settings, SingleSampleColorOnly(row.rt0_format));
    const std::vector<ROVBlendCombine> combines = FindROVBlendCombines(stats);
    // A color and an alpha combine per render target at 1x.
    REQUIRE(combines.size() == 2 * row.render_targets);
    for (size_t i = 0; i < combines.size(); ++i) {
      CAPTURE(i);
      const ROVBlendCombine& combine = combines[i];
      CHECK(combine.alpha == ((i & 1) != 0));
      REQUIRE(combine.add_terms.size() == 2);
      CHECK(combine.add_terms[0] != combine.add_terms[1]);
      // MIN and MAX read the source and destination after their factors, not the raw color.
      CHECK(combine.max_terms == combine.add_terms);
      CHECK(combine.min_terms == combine.add_terms);
    }
  }
}
