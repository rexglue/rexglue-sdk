/**
 * @file        tests/unit/gpu/dual_source_blend_test.cpp
 * @brief       RT0 dual-source blending for 16-bit fixed host render targets divided by 32.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/blend_factor_map.h"
#include "gpu/xenos/xenos_settings.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::gpu::draw_state::RT0DualSource;
using rex::xenos::BlendFactor;
using rex::xenos::BlendOp;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

struct Rt0Draw {
  ColorRenderTargetFormat format = ColorRenderTargetFormat::k_16_16_16_16;
  u32 color_mask = 0xF;
  BlendOp color_op = BlendOp::kAdd;
  BlendFactor color_src = BlendFactor::kSrcAlpha;
  BlendFactor color_dest = BlendFactor::kOneMinusSrcAlpha;
  BlendOp alpha_op = BlendOp::kAdd;
  BlendFactor alpha_src = BlendFactor::kOne;
  BlendFactor alpha_dest = BlendFactor::kZero;
};

std::unique_ptr<RegisterFile> MakeRegs(const Rt0Draw& draw) {
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = rex::xenos::EDRAMMode::kColorDepth;
  (*regs)[reg::RB_MODECONTROL::kRegisterIndex] = mode.value;
  reg::RB_COLOR_INFO color_info{};
  color_info.color_format = draw.format;
  (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = color_info.value;
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = draw.color_mask;
  reg::RB_BLENDCONTROL blend{};
  blend.color_comb_fcn = draw.color_op;
  blend.color_srcblend = draw.color_src;
  blend.color_destblend = draw.color_dest;
  blend.alpha_comb_fcn = draw.alpha_op;
  blend.alpha_srcblend = draw.alpha_src;
  blend.alpha_destblend = draw.alpha_dest;
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = blend.value;
  return regs;
}

bool Needed(const Rt0Draw& draw, u32 writes = 0b1, bool rg16_remapped = true,
            bool rgba16_remapped = true) {
  return rex::gpu::draw_state::IsRT0DualSourceBlendNeeded(*MakeRegs(draw), writes, rg16_remapped,
                                                          rgba16_remapped);
}

/** The 2 bit alpha after a blend of GetRT0AlphaLerp over a 2 bit alpha. */
u32 BlendAlphaCode(float weight, u32 dest) {
  const float blended = weight + static_cast<float>(dest) / 3.0f * (1.0f - weight);
  return static_cast<u32>(std::lround(blended * 3.0f));
}

/** A pixel shader exporting r0 to oC0, and to oC1 with rt1. */
std::vector<u32> PixelUcode(bool rt1) {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::xenos::ucode::ExportRegister;
  std::vector<detail::Instruction> instructions{
      detail::Export(std::to_underlying(ExportRegister::kPSColor0), 0)};
  if (rt1) {
    instructions.push_back(detail::Export(std::to_underlying(ExportRegister::kPSColor1), 0));
  }
  return detail::AssembleExecs(instructions);
}

/** Location and Index decorations of the SPIR-V output variables with a location. */
struct SPIRVOutput {
  u32 location = UINT32_MAX;
  u32 index = 0;
};

std::vector<SPIRVOutput> SPIRVOutputs(const std::vector<u32>& words) {
  std::vector<u32> outputs;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpVariable &&
        static_cast<spv::StorageClass>(words[i + 3]) == spv::StorageClassOutput) {
      outputs.push_back(words[i + 2]);
    }
  }
  std::vector<SPIRVOutput> decorations(outputs.size());
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) != spv::OpDecorate || (words[i] >> 16) < 4) {
      continue;
    }
    for (size_t j = 0; j < outputs.size(); ++j) {
      if (outputs[j] != words[i + 1]) {
        continue;
      }
      switch (static_cast<spv::Decoration>(words[i + 2])) {
        case spv::DecorationLocation:
          decorations[j].location = words[i + 3];
          break;
        case spv::DecorationIndex:
          decorations[j].index = words[i + 3];
          break;
        default:
          break;
      }
    }
  }
  // Built-in outputs have no location.
  std::erase_if(decorations,
                [](const SPIRVOutput& output) { return output.location == UINT32_MAX; });
  return decorations;
}

std::vector<SPIRVOutput> TranslateSPIRVOutputs(bool rt1, RT0DualSource dual_source) {
  rex::test::SPIRVTranslateOptions options;
  options.edit_modification =
      [dual_source](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
        modification.pixel.rt0_dual_source = dual_source;
      };
  return SPIRVOutputs(rex::test::TranslateSPIRV(PixelUcode(rt1), options));
}
}  // namespace

REX_TEST_CASE("A blend factor reading the source divided by 32 is off by that factor", "[gpu]") {
  // Guest k_16_16_16_16 blends in the -32 to 32 range, host render targets store it divided by 32.
  const float src = 8.0f, dst = 4.0f, alpha = 0.5f;
  const float guest = src * alpha + dst * (1.0f - alpha);
  const float host_src = src / 32.0f, host_dst = dst / 32.0f, host_alpha = alpha / 32.0f;
  const float divided_factors = (host_src * host_alpha + host_dst * (1.0f - host_alpha)) * 32.0f;
  // The second output is the divided source times 32, as the shaders write it.
  const float second_alpha = host_alpha * 32.0f;
  const float dual_source = (host_src * second_alpha + host_dst * (1.0f - second_alpha)) * 32.0f;
  CHECK(dual_source == Catch::Approx(guest));
  CHECK(divided_factors != Catch::Approx(guest));
}

REX_TEST_CASE("RT0 dual-source blending is needed for source factors of a divided 16-bit RT0",
              "[gpu]") {
  CHECK(Needed({}));
  Rt0Draw rg16;
  rg16.format = ColorRenderTargetFormat::k_16_16;
  CHECK(Needed(rg16));
  // Each format follows its own divide.
  CHECK_FALSE(Needed(rg16, 0b1, false, true));
  CHECK(Needed(rg16, 0b1, true, false));
  CHECK_FALSE(Needed({}, 0b1, true, false));
  CHECK(Needed({}, 0b1, false, true));
  for (const ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_8_8_8_8, ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
        ColorRenderTargetFormat::k_2_10_10_10, ColorRenderTargetFormat::k_16_16_FLOAT,
        ColorRenderTargetFormat::k_16_16_16_16_FLOAT, ColorRenderTargetFormat::k_32_FLOAT,
        ColorRenderTargetFormat::k_32_32_FLOAT}) {
    CAPTURE(format);
    Rt0Draw draw;
    draw.format = format;
    CHECK_FALSE(Needed(draw));
  }
}

REX_TEST_CASE("The 2 bit alpha blend stores what the console stores", "[gpu]") {
  using rex::gpu::draw_state::GetAlphaLerpWeight;
  // The stored alpha by the 2 bit source alpha and the 2 bit alpha before the blend, from the
  // captures of every pair of 8 bit alphas.
  static constexpr u32 kConsole[4][4] = {{0, 1, 2, 3}, {0, 1, 2, 3}, {1, 2, 2, 3}, {3, 3, 3, 3}};
  for (u32 source = 0; source < 256; ++source) {
    // The console changes its result at 128 and 213 of 255, and 43 selects the same result as 0.
    const u32 source_code = source >= 213 ? 3 : (source >= 128 ? 2 : (source >= 43 ? 1 : 0));
    const float weight =
        GetAlphaLerpWeight(RT0DualSource::kAlphaLerp2Bit, static_cast<float>(source) / 255.0f);
    for (u32 dest = 0; dest < 4; ++dest) {
      CAPTURE(source, dest);
      CHECK(BlendAlphaCode(weight, dest) == kConsole[source_code][dest]);
    }
  }
}

REX_TEST_CASE("The 10 bit alpha blend is within a step of what the console stores", "[gpu]") {
  using rex::gpu::draw_state::GetAlphaLerpWeight;
  u32 mismatches[4] = {};
  for (u32 source = 0; source < 1024; ++source) {
    const float weight =
        GetAlphaLerpWeight(RT0DualSource::kAlphaLerp10Bit, static_cast<float>(source) / 1023.0f);
    // The console multiplies 10 bit values and keeps the top 2 bits of the sum.
    const u32 factor = source + (source >> 9);
    for (u32 dest = 0; dest < 4; ++dest) {
      CAPTURE(source, dest);
      const u32 console =
          std::min((source * factor + dest * 341 * (1024 - factor)) >> 10, u32{1023}) >> 8;
      const u32 host = BlendAlphaCode(weight, dest);
      CHECK(std::max(host, console) - std::min(host, console) <= 1);
      mismatches[dest] += host != console;
    }
  }
  CHECK(mismatches[0] == 0);
  CHECK(mismatches[1] < 150);
  CHECK(mismatches[2] < 75);
  CHECK(mismatches[3] < 60);
}

REX_TEST_CASE("The alpha blend of the 2 bit alpha formats holds an alpha of 1", "[gpu]") {
  // Render targets with more alpha bits do not round between the blends.
  for (const RT0DualSource source :
       {RT0DualSource::kAlphaLerp2Bit, RT0DualSource::kAlphaLerp10Bit}) {
    for (u32 i = 0; i < 256; ++i) {
      CAPTURE(source, i);
      const float weight =
          rex::gpu::draw_state::GetAlphaLerpWeight(source, static_cast<float>(i) / 255.0f);
      float alpha = 1.0f;
      for (u32 blend = 0; blend < 64; ++blend) {
        alpha = weight + alpha * (1.0f - weight);
      }
      CHECK(alpha == Catch::Approx(1.0f));
    }
  }
}

REX_TEST_CASE("The 2 bit alpha blend is for the source alpha interpolation of RT0", "[gpu]") {
  using rex::gpu::draw_state::GetRT0AlphaLerp;
  Rt0Draw lerp;
  lerp.format = ColorRenderTargetFormat::k_2_10_10_10_FLOAT;
  lerp.alpha_src = BlendFactor::kSrcAlpha;
  lerp.alpha_dest = BlendFactor::kOneMinusSrcAlpha;
  const std::pair<ColorRenderTargetFormat, RT0DualSource> formats[] = {
      {ColorRenderTargetFormat::k_2_10_10_10, RT0DualSource::kAlphaLerp2Bit},
      {ColorRenderTargetFormat::k_2_10_10_10_FLOAT, RT0DualSource::kAlphaLerp2Bit},
      {ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10, RT0DualSource::kAlphaLerp10Bit},
      {ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16, RT0DualSource::kAlphaLerp10Bit},
      {ColorRenderTargetFormat::k_8_8_8_8, RT0DualSource::kNone},
      {ColorRenderTargetFormat::k_16_16_16_16, RT0DualSource::kNone},
      {ColorRenderTargetFormat::k_16_16_16_16_FLOAT, RT0DualSource::kNone},
  };
  for (const auto& [format, expected] : formats) {
    CAPTURE(format);
    Rt0Draw draw = lerp;
    draw.format = format;
    CHECK(GetRT0AlphaLerp(*MakeRegs(draw), 0b1) == expected);
  }
  // In the alpha slot, the color factors read the alpha.
  Rt0Draw color_factors = lerp;
  color_factors.alpha_src = BlendFactor::kSrcColor;
  color_factors.alpha_dest = BlendFactor::kOneMinusSrcColor;
  CHECK(GetRT0AlphaLerp(*MakeRegs(color_factors), 0b1) == RT0DualSource::kAlphaLerp2Bit);

  CHECK(GetRT0AlphaLerp(*MakeRegs(lerp), 0b11) == RT0DualSource::kNone);
  CHECK(GetRT0AlphaLerp(*MakeRegs(lerp), 0b10) == RT0DualSource::kNone);
  Rt0Draw no_alpha = lerp;
  no_alpha.color_mask = 0b0111;
  Rt0Draw additive = lerp;
  additive.alpha_dest = BlendFactor::kOne;
  Rt0Draw subtract = lerp;
  subtract.alpha_op = BlendOp::kSubtract;
  Rt0Draw color_max = lerp;
  color_max.color_op = BlendOp::kMax;
  Rt0Draw saturate = lerp;
  saturate.color_src = BlendFactor::kSrcAlphaSaturate;
  for (const Rt0Draw& draw : {no_alpha, additive, subtract, color_max, saturate}) {
    CHECK(GetRT0AlphaLerp(*MakeRegs(draw), 0b1) == RT0DualSource::kNone);
  }
}

REX_TEST_CASE("RT0 dual-source blending needs RT0 written alone", "[gpu]") {
  CHECK_FALSE(Needed({}, 0b0));
  CHECK_FALSE(Needed({}, 0b11));
  CHECK_FALSE(Needed({}, 0b1001));
  CHECK_FALSE(Needed({}, 0b10));
  Rt0Draw masked;
  masked.color_mask = 0;
  CHECK_FALSE(Needed(masked));
  // Masked components of other targets don't matter.
  masked.color_mask = 0xF0 | 0b1000;
  CHECK(Needed(masked));
  auto regs = MakeRegs({});
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = rex::xenos::EDRAMMode::kDepthOnly;
  (*regs)[reg::RB_MODECONTROL::kRegisterIndex] = mode.value;
  CHECK_FALSE(rex::gpu::draw_state::IsRT0DualSourceBlendNeeded(*regs, 0b1, true, true));
}

REX_TEST_CASE("RT0 dual-source blending follows the factors the host blend reads", "[gpu]") {
  Rt0Draw draw;
  draw.color_src = BlendFactor::kOne;
  draw.color_dest = BlendFactor::kZero;
  CHECK_FALSE(Needed(draw));
  for (const BlendFactor factor : {BlendFactor::kSrcColor, BlendFactor::kOneMinusSrcColor,
                                   BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha}) {
    CAPTURE(factor);
    Rt0Draw color_src = draw;
    color_src.color_src = factor;
    CHECK(Needed(color_src));
    Rt0Draw color_dest = draw;
    color_dest.color_dest = factor;
    CHECK(Needed(color_dest));
    Rt0Draw alpha_src = draw;
    alpha_src.alpha_src = factor;
    CHECK(Needed(alpha_src));
    Rt0Draw alpha_dest = draw;
    alpha_dest.alpha_dest = factor;
    CHECK(Needed(alpha_dest));
    // The host ignores the factors of MIN and MAX.
    for (const BlendOp op : {BlendOp::kMin, BlendOp::kMax}) {
      color_src.color_op = op;
      CHECK_FALSE(Needed(color_src));
      alpha_dest.alpha_op = op;
      CHECK_FALSE(Needed(alpha_dest));
    }
    for (const BlendOp op : {BlendOp::kSubtract, BlendOp::kRevSubtract}) {
      color_dest.color_op = op;
      CHECK(Needed(color_dest));
    }
  }
  // Destination, constant and saturate factors have no second source variant.
  for (const BlendFactor factor :
       {BlendFactor::kDstColor, BlendFactor::kOneMinusDstColor, BlendFactor::kDstAlpha,
        BlendFactor::kOneMinusDstAlpha, BlendFactor::kConstantColor,
        BlendFactor::kOneMinusConstantColor, BlendFactor::kConstantAlpha,
        BlendFactor::kOneMinusConstantAlpha, BlendFactor::kSrcAlphaSaturate}) {
    CAPTURE(factor);
    Rt0Draw other = draw;
    other.color_src = factor;
    other.color_dest = factor;
    other.alpha_src = factor;
    other.alpha_dest = factor;
    CHECK_FALSE(Needed(other));
  }
}

REX_TEST_CASE("RT0 dual-source blending takes only RT0 bound on the host", "[gpu]") {
  using rex::gpu::draw_state::IsRT0DualSourceBlendBindable;
  CHECK(IsRT0DualSourceBlendBindable(0b0000));
  CHECK(IsRT0DualSourceBlendBindable(0b0001));
  // RT1 to RT3 kept bound from an earlier draw that the shader does not write.
  for (u32 bound = 0b0010; bound <= 0b1111; ++bound) {
    CAPTURE(bound);
    CHECK_FALSE(IsRT0DualSourceBlendBindable(bound));
  }
  static_assert(!IsRT0DualSourceBlendBindable(0b11));
}

REX_TEST_CASE("Vulkan dual-source factors replace only the source factors", "[gpu]") {
  using rex::gpu::vulkan::GetDualSourceBlendFactor;
  CHECK(GetDualSourceBlendFactor(VK_BLEND_FACTOR_SRC_COLOR) == VK_BLEND_FACTOR_SRC1_COLOR);
  CHECK(GetDualSourceBlendFactor(VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR) ==
        VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR);
  CHECK(GetDualSourceBlendFactor(VK_BLEND_FACTOR_SRC_ALPHA) == VK_BLEND_FACTOR_SRC1_ALPHA);
  CHECK(GetDualSourceBlendFactor(VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) ==
        VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA);
  for (const VkBlendFactor factor :
       {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE}) {
    CAPTURE(factor);
    CHECK(GetDualSourceBlendFactor(factor) == factor);
  }
}

REX_TEST_CASE("SPIR-V RT0 has a location 0 index 1 output only with dual-source blending",
              "[gpu]") {
  const std::vector<SPIRVOutput> plain = TranslateSPIRVOutputs(false, RT0DualSource::kNone);
  REQUIRE(plain.size() == 1);
  CHECK(plain[0].location == 0);
  CHECK(plain[0].index == 0);

  for (const RT0DualSource source :
       {RT0DualSource::kTimes32, RT0DualSource::kAlphaLerp2Bit, RT0DualSource::kAlphaLerp10Bit}) {
    CAPTURE(source);
    const std::vector<SPIRVOutput> dual = TranslateSPIRVOutputs(false, source);
    REQUIRE(dual.size() == 2);
    u32 index_1_count = 0;
    for (const SPIRVOutput& output : dual) {
      CHECK(output.location == 0);
      index_1_count += output.index == 1;
    }
    CHECK(index_1_count == 1);
  }

  // A shader writing another target never gets the second output.
  const std::vector<SPIRVOutput> two_targets = TranslateSPIRVOutputs(true, RT0DualSource::kTimes32);
  REQUIRE(two_targets.size() == 2);
  for (const SPIRVOutput& output : two_targets) {
    CHECK(output.index == 0);
  }
}
