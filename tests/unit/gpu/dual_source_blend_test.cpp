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
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <SPIRV/GLSL.std.450.h>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "console_records.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/blend_factor_map.h"
#include "gpu/xenos/xenos_settings.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::draw_state::Alpha2BitOutputs;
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

bool IsRequired(const Rt0Draw& draw, u32 writes = 0b1, bool rg16_remapped = true,
                bool rgba16_remapped = true) {
  return rex::gpu::draw_state::IsRT0DualSourceBlendRequired(*MakeRegs(draw), writes, rg16_remapped,
                                                            rgba16_remapped);
}

/** The 2 bit alpha after a blend of GetAlphaSquare2Bit over a 2 bit alpha. */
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
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpVariable &&
        static_cast<spv::StorageClass>(words[i + 3]) == spv::StorageClass::Output) {
      outputs.push_back(words[i + 2]);
    }
  }
  std::vector<SPIRVOutput> decorations(outputs.size());
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) != spv::Op::OpDecorate || (words[i] >> 16) < 4) {
      continue;
    }
    for (size_t j = 0; j < outputs.size(); ++j) {
      if (outputs[j] != words[i + 1]) {
        continue;
      }
      switch (static_cast<spv::Decoration>(words[i + 2])) {
        case spv::Decoration::Location:
          decorations[j].location = words[i + 3];
          break;
        case spv::Decoration::Index:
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
  CHECK(IsRequired({}));
  Rt0Draw rg16;
  rg16.format = ColorRenderTargetFormat::k_16_16;
  CHECK(IsRequired(rg16));
  // Each format follows its own divide.
  CHECK_FALSE(IsRequired(rg16, 0b1, false, true));
  CHECK(IsRequired(rg16, 0b1, true, false));
  CHECK_FALSE(IsRequired({}, 0b1, true, false));
  CHECK(IsRequired({}, 0b1, false, true));
  for (const ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_8_8_8_8, ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
        ColorRenderTargetFormat::k_2_10_10_10, ColorRenderTargetFormat::k_16_16_FLOAT,
        ColorRenderTargetFormat::k_16_16_16_16_FLOAT, ColorRenderTargetFormat::k_32_FLOAT,
        ColorRenderTargetFormat::k_32_32_FLOAT}) {
    CAPTURE(format);
    Rt0Draw draw;
    draw.format = format;
    CHECK_FALSE(IsRequired(draw));
  }
}

REX_TEST_CASE("The 2 bit alpha blend stores what the console stores", "[gpu]") {
  using rex::gpu::draw_state::GetAlphaSquare2Bit;
  // The stored alpha by the 2 bit source alpha and the 2 bit alpha before the blend, from the
  // captures of every pair of 8 bit alphas.
  static constexpr u32 kConsole[4][4] = {{0, 1, 2, 3}, {0, 1, 2, 3}, {1, 2, 2, 3}, {3, 3, 3, 3}};
  for (u32 source = 0; source < 256; ++source) {
    // The console changes its result at 128 and 213 of 255, and 43 selects the same result as 0.
    const u32 source_code = source >= 213 ? 3 : (source >= 128 ? 2 : (source >= 43 ? 1 : 0));
    const float weight = GetAlphaSquare2Bit(false, static_cast<float>(source) / 255.0f);
    for (u32 dest = 0; dest < 4; ++dest) {
      CAPTURE(source, dest);
      CHECK(BlendAlphaCode(weight, dest) == kConsole[source_code][dest]);
    }
  }
}

REX_TEST_CASE("The 10 bit alpha blend is within a step of what the console stores", "[gpu]") {
  using rex::gpu::draw_state::GetAlphaSquare2Bit;
  u32 mismatches[4] = {};
  for (u32 source = 0; source < 1024; ++source) {
    const float weight = GetAlphaSquare2Bit(true, static_cast<float>(source) / 1023.0f);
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
  for (const bool is_cut : {false, true}) {
    for (u32 i = 0; i < 256; ++i) {
      CAPTURE(is_cut, i);
      const float weight =
          rex::gpu::draw_state::GetAlphaSquare2Bit(is_cut, static_cast<float>(i) / 255.0f);
      float alpha = 1.0f;
      for (u32 blend = 0; blend < 64; ++blend) {
        alpha = weight + alpha * (1.0f - weight);
      }
      CHECK(alpha == Catch::Approx(1.0f));
    }
  }
}

namespace {

struct Alpha2BitExpected {
  BlendFactor alpha_src;
  BlendFactor alpha_dest;
  u32 targets;
  RT0DualSource dual_source;
};

Alpha2BitOutputs GetOutputs(const Rt0Draw& draw, bool dual_source_supported = true,
                            u32 writes = 0b1) {
  return rex::gpu::draw_state::GetAlpha2BitOutputs(*MakeRegs(draw), writes, dual_source_supported);
}

bool HasNoOutputs(const Alpha2BitOutputs& outputs) {
  return !outputs.targets && outputs.rt0_dual_source == RT0DualSource::kNone;
}

VkBlendFactor GetVkFactor(BlendFactor factor) {
  switch (factor) {
    case BlendFactor::kZero:
      return VK_BLEND_FACTOR_ZERO;
    case BlendFactor::kOne:
      return VK_BLEND_FACTOR_ONE;
    case BlendFactor::kSrcAlpha:
      return VK_BLEND_FACTOR_SRC_ALPHA;
    default:
      REQUIRE(factor == BlendFactor::kOneMinusSrcAlpha);
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  }
}

/** A color by a host blend factor that reads the source alpha of the outputs. */
f32 GetHostFactor(VkBlendFactor factor, f32 alpha_0, f32 alpha_1) {
  switch (factor) {
    case VK_BLEND_FACTOR_ZERO:
      return 0.0f;
    case VK_BLEND_FACTOR_ONE:
      return 1.0f;
    case VK_BLEND_FACTOR_SRC_ALPHA:
      return alpha_0;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      return 1.0f - alpha_0;
    case VK_BLEND_FACTOR_SRC1_ALPHA:
      return alpha_1;
    default:
      REQUIRE(factor == VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA);
      return 1.0f - alpha_1;
  }
}

}  // namespace

REX_TEST_CASE("The outputs for a 2 bit alpha follow the factors of the draw", "[gpu]") {
  using enum BlendFactor;
  using enum ColorRenderTargetFormat;
  Rt0Draw base;
  base.format = k_2_10_10_10;
  // The color takes the rounded alpha. The factors of the alpha select the rest.
  for (const Alpha2BitExpected& expected : {
           Alpha2BitExpected{kSrcAlpha, kOneMinusSrcAlpha, 0b1, RT0DualSource::kAlphaSquare},
           Alpha2BitExpected{kSrcColor, kOneMinusSrcColor, 0b1, RT0DualSource::kAlphaSquare},
           Alpha2BitExpected{kSrcAlpha, kZero, 0b1, RT0DualSource::kNone},
           Alpha2BitExpected{kSrcAlpha, kOne, 0b1, RT0DualSource::kNone},
           Alpha2BitExpected{kOne, kOneMinusSrcAlpha, 0b1, RT0DualSource::kNone},
           Alpha2BitExpected{kOne, kZero, 0b1, RT0DualSource::kNone},
           Alpha2BitExpected{kZero, kOne, 0b1, RT0DualSource::kNone},
           Alpha2BitExpected{kOne, kConstantAlpha, 0b0, RT0DualSource::kNone},
           Alpha2BitExpected{kDstAlpha, kZero, 0b0, RT0DualSource::kNone},
       }) {
    for (const ColorRenderTargetFormat format : {k_2_10_10_10, k_2_10_10_10_FLOAT}) {
      CAPTURE(format, expected.alpha_src, expected.alpha_dest);
      Rt0Draw draw = base;
      draw.format = format;
      draw.alpha_src = expected.alpha_src;
      draw.alpha_dest = expected.alpha_dest;
      const Alpha2BitOutputs outputs = GetOutputs(draw);
      CHECK(outputs.targets == expected.targets);
      CHECK_FALSE(outputs.is_cut);
      CHECK(outputs.rt0_dual_source == expected.dual_source);
      // Without a second output, the first one has the rounded alpha.
      const Alpha2BitOutputs single = GetOutputs(draw, false);
      CHECK(single.targets == expected.targets);
      CHECK(single.rt0_dual_source == RT0DualSource::kNone);
    }
  }
  // The color takes 10 bits, so only the alpha changes.
  for (const Alpha2BitExpected& expected : {
           Alpha2BitExpected{kSrcAlpha, kOneMinusSrcAlpha, 0, RT0DualSource::kAlphaSquare},
           Alpha2BitExpected{kSrcAlpha, kZero, 0, RT0DualSource::kAlphaSquare},
           Alpha2BitExpected{kSrcAlpha, kOne, 0, RT0DualSource::kNone},
           Alpha2BitExpected{kOne, kOneMinusSrcAlpha, 0, RT0DualSource::kAlphaOne},
           Alpha2BitExpected{kOne, kZero, 0, RT0DualSource::kAlphaOne},
           Alpha2BitExpected{kOne, kConstantAlpha, 0, RT0DualSource::kNone},
       }) {
    for (const ColorRenderTargetFormat format :
         {k_2_10_10_10_AS_10_10_10_10, k_2_10_10_10_FLOAT_AS_16_16_16_16}) {
      CAPTURE(format, expected.alpha_src, expected.alpha_dest);
      Rt0Draw draw = base;
      draw.format = format;
      draw.alpha_src = expected.alpha_src;
      draw.alpha_dest = expected.alpha_dest;
      const Alpha2BitOutputs outputs = GetOutputs(draw);
      CHECK(outputs.targets == expected.targets);
      CHECK(outputs.rt0_dual_source == expected.dual_source);
      CHECK(HasNoOutputs(GetOutputs(draw, false)));
    }
  }
}

REX_TEST_CASE("The alpha of the 10 bit blend formats is cut without blending", "[gpu]") {
  using enum BlendFactor;
  using enum ColorRenderTargetFormat;
  Rt0Draw draw;
  draw.color_src = kOne;
  draw.color_dest = kZero;
  for (const auto& [format, targets] : {
           std::pair{k_2_10_10_10_AS_10_10_10_10, 0b1u},
           std::pair{k_2_10_10_10_FLOAT_AS_16_16_16_16, 0b1u},
           std::pair{k_2_10_10_10, 0b0u},
           std::pair{k_2_10_10_10_FLOAT, 0b0u},
           std::pair{k_8_8_8_8, 0b0u},
       }) {
    CAPTURE(format);
    draw.format = format;
    draw.color_mask = 0xF;
    for (const bool dual_source_supported : {false, true}) {
      const Alpha2BitOutputs outputs = GetOutputs(draw, dual_source_supported);
      CHECK(outputs.targets == targets);
      CHECK(outputs.is_cut == (targets != 0));
      CHECK(outputs.rt0_dual_source == RT0DualSource::kNone);
    }
    draw.color_mask = 0b0111;
    CHECK(HasNoOutputs(GetOutputs(draw)));
  }
}

REX_TEST_CASE("Draws with other blends have no outputs for a 2 bit alpha", "[gpu]") {
  using enum BlendFactor;
  using enum ColorRenderTargetFormat;
  Rt0Draw lerp;
  lerp.alpha_src = kSrcAlpha;
  lerp.alpha_dest = kOneMinusSrcAlpha;
  for (const ColorRenderTargetFormat format :
       {k_8_8_8_8, k_8_8_8_8_GAMMA, k_16_16, k_16_16_16_16, k_16_16_FLOAT, k_16_16_16_16_FLOAT,
        k_32_FLOAT, k_32_32_FLOAT}) {
    CAPTURE(format);
    Rt0Draw draw = lerp;
    draw.format = format;
    CHECK(HasNoOutputs(GetOutputs(draw)));
  }
  Rt0Draw color_max = lerp;
  color_max.color_op = BlendOp::kMax;
  Rt0Draw saturate = lerp;
  saturate.color_src = kSrcAlphaSaturate;
  Rt0Draw subtract = lerp;
  subtract.alpha_op = BlendOp::kSubtract;
  Rt0Draw alpha_min = lerp;
  alpha_min.alpha_op = BlendOp::kMin;
  Rt0Draw constant = lerp;
  constant.alpha_dest = kConstantAlpha;
  Rt0Draw masked = lerp;
  masked.color_mask = 0;
  for (Rt0Draw draw : {color_max, saturate, subtract, alpha_min, constant, masked}) {
    for (const ColorRenderTargetFormat format :
         {k_2_10_10_10, k_2_10_10_10_FLOAT, k_2_10_10_10_AS_10_10_10_10,
          k_2_10_10_10_FLOAT_AS_16_16_16_16}) {
      CAPTURE(format, draw.color_op, draw.color_src, draw.alpha_op, draw.alpha_dest);
      draw.format = format;
      CHECK(HasNoOutputs(GetOutputs(draw)));
    }
  }
  // The color of other operations keeps all bits of the source alpha.
  Rt0Draw color_subtract = lerp;
  color_subtract.format = k_2_10_10_10;
  color_subtract.color_op = BlendOp::kSubtract;
  CHECK(GetOutputs(color_subtract).targets == 0);
  CHECK(GetOutputs(color_subtract).rt0_dual_source == RT0DualSource::kAlphaSquare);
}

REX_TEST_CASE("The rounded alpha of several render targets is in their only output", "[gpu]") {
  using enum BlendFactor;
  using enum ColorRenderTargetFormat;
  Rt0Draw lerp;
  lerp.format = k_2_10_10_10;
  lerp.alpha_src = kSrcAlpha;
  lerp.alpha_dest = kOneMinusSrcAlpha;
  auto regs = MakeRegs(lerp);
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = 0xFFF;
  for (u32 i = 1; i < 3; ++i) {
    (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[i]] =
        (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]];
  }
  const auto set_format = [&](u32 index, ColorRenderTargetFormat format) {
    reg::RB_COLOR_INFO info{};
    info.color_format = format;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[index]] = info.value;
  };
  set_format(1, k_8_8_8_8);
  set_format(2, k_2_10_10_10_FLOAT);
  const Alpha2BitOutputs outputs = rex::gpu::draw_state::GetAlpha2BitOutputs(*regs, 0b111, true);
  CHECK(outputs.targets == 0b101);
  CHECK(outputs.rt0_dual_source == RT0DualSource::kNone);
}

REX_TEST_CASE("Host blends of the outputs store the alpha of the console (O-BLEND2BIT)", "[gpu]") {
  using rex::gpu::vulkan::SetFragmentShaderOutputFactors;
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("O-BLEND2BIT.txt");
  REQUIRE(records.columns == "format,control,source,dest,texel");
  // The records of the format and the factors of the alpha that a host blend cannot store.
  std::map<std::tuple<u32, u32, bool>, u32> mismatches;
  for (const bool dual_source_supported : {true, false}) {
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      const auto format = static_cast<ColorRenderTargetFormat>(record[0]);
      reg::RB_BLENDCONTROL control{};
      control.value = record[1];
      Rt0Draw draw;
      draw.format = format;
      draw.color_src = draw.alpha_src = control.color_srcblend;
      draw.color_dest = draw.alpha_dest = control.color_destblend;
      const Alpha2BitOutputs outputs = GetOutputs(draw, dual_source_supported);
      const bool is_target = (outputs.targets & 1) != 0;

      const f32 alpha = static_cast<f32>(record[2]) / 255.0f;
      const f32 alpha_2bit = rex::gpu::draw_state::GetAlpha2Bit(outputs.is_cut, alpha);
      f32 alpha_0 = is_target ? alpha_2bit : alpha;
      const f32 alpha_1 = alpha_0;
      if (outputs.rt0_dual_source == RT0DualSource::kAlphaSquare) {
        alpha_0 = rex::gpu::draw_state::GetAlphaSquare2Bit(outputs.is_cut, alpha);
      } else if (outputs.rt0_dual_source == RT0DualSource::kAlphaOne) {
        alpha_0 = alpha_2bit;
      }
      VkPipelineColorBlendAttachmentState attachment = {};
      attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = GetVkFactor(draw.color_src);
      attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor =
          GetVkFactor(draw.color_dest);
      SetFragmentShaderOutputFactors(attachment, outputs.rt0_dual_source, is_target,
                                     rex::xenos::GetStorageColorFormat(format));

      const f32 dest = static_cast<f32>(record[3]) / 255.0f;
      const f32 dest_alpha = rex::gpu::draw_state::GetAlpha2Bit(
          rex::gpu::draw_state::IsAlphaCutFrom10Bit(format), dest);
      const f32 result =
          alpha_0 * GetHostFactor(attachment.srcAlphaBlendFactor, alpha_0, alpha_1) +
          dest_alpha * GetHostFactor(attachment.dstAlphaBlendFactor, alpha_0, alpha_1);
      const u32 code = static_cast<u32>(std::lround(std::min(result, 1.0f) * 3.0f));
      const u32 console = record[4] >> 30;
      CAPTURE(dual_source_supported, record[0], record[1], record[2], record[3], result);
      CHECK(std::max(code, console) - std::min(code, console) <= 1);
      mismatches[{record[0], record[1], dual_source_supported}] += code != console;

      if (rex::xenos::GetStorageColorFormat(format) == ColorRenderTargetFormat::k_2_10_10_10) {
        const std::array<f32, 3> source = {alpha, 0.7f, 0.3f};
        for (u32 j = 0; j < source.size(); ++j) {
          const f32 dest_color = std::floor(dest * 1023.0f + 0.5f) / 1023.0f;
          const f32 color =
              source[j] * GetHostFactor(attachment.srcColorBlendFactor, alpha_0, alpha_1) +
              dest_color * GetHostFactor(attachment.dstColorBlendFactor, alpha_0, alpha_1);
          const f32 host = std::floor(std::min(color, 1.0f) * 1023.0f + 0.5f);
          CHECK(std::abs(host - static_cast<f32>((record[4] >> (10 * j)) & 1023)) <= 2.0f);
        }
      }
    }
  }
  constexpr u32 kLerp = 0x07060706;
  constexpr u32 kAlphaZero = 0x00060006;
  constexpr u32 kAlphaOne = 0x01060106;
  constexpr u32 kOneInverse = 0x07010701;
  REQUIRE(mismatches.size() == 32);
  for (const auto& [format, control] :
       {std::pair{2u, kLerp}, std::pair{2u, kAlphaZero}, std::pair{2u, kOneInverse},
        std::pair{3u, kLerp}, std::pair{3u, kAlphaZero}, std::pair{10u, kAlphaZero},
        std::pair{12u, kAlphaZero}}) {
    CAPTURE(format, control);
    CHECK(mismatches.at({format, control, true}) == 0);
  }
  // Without a second output.
  for (const auto& [format, control] :
       {std::pair{2u, kAlphaZero}, std::pair{2u, kOneInverse}, std::pair{3u, kAlphaZero}}) {
    CAPTURE(format, control);
    CHECK(mismatches.at({format, control, false}) == 0);
  }
  // The factors of the host do not reach a sum above the one with ONE.
  for (const u32 format : {2u, 3u, 10u, 12u}) {
    CAPTURE(format);
    CHECK(mismatches.at({format, kAlphaOne, true}) <= 16);
  }
}

REX_TEST_CASE("RT0 dual-source blending needs RT0 written alone", "[gpu]") {
  CHECK_FALSE(IsRequired({}, 0b0));
  CHECK_FALSE(IsRequired({}, 0b11));
  CHECK_FALSE(IsRequired({}, 0b1001));
  CHECK_FALSE(IsRequired({}, 0b10));
  Rt0Draw masked;
  masked.color_mask = 0;
  CHECK_FALSE(IsRequired(masked));
  // Masked components of other targets don't matter.
  masked.color_mask = 0xF0 | 0b1000;
  CHECK(IsRequired(masked));
  auto regs = MakeRegs({});
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = rex::xenos::EDRAMMode::kDepthOnly;
  (*regs)[reg::RB_MODECONTROL::kRegisterIndex] = mode.value;
  CHECK_FALSE(rex::gpu::draw_state::IsRT0DualSourceBlendRequired(*regs, 0b1, true, true));
}

REX_TEST_CASE("RT0 dual-source blending follows the factors the host blend reads", "[gpu]") {
  Rt0Draw draw;
  draw.color_src = BlendFactor::kOne;
  draw.color_dest = BlendFactor::kZero;
  CHECK_FALSE(IsRequired(draw));
  for (const BlendFactor factor : {BlendFactor::kSrcColor, BlendFactor::kOneMinusSrcColor,
                                   BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha}) {
    CAPTURE(factor);
    Rt0Draw color_src = draw;
    color_src.color_src = factor;
    CHECK(IsRequired(color_src));
    Rt0Draw color_dest = draw;
    color_dest.color_dest = factor;
    CHECK(IsRequired(color_dest));
    Rt0Draw alpha_src = draw;
    alpha_src.alpha_src = factor;
    CHECK(IsRequired(alpha_src));
    Rt0Draw alpha_dest = draw;
    alpha_dest.alpha_dest = factor;
    CHECK(IsRequired(alpha_dest));
    // The host ignores the factors of MIN and MAX.
    for (const BlendOp op : {BlendOp::kMin, BlendOp::kMax}) {
      color_src.color_op = op;
      CHECK_FALSE(IsRequired(color_src));
      alpha_dest.alpha_op = op;
      CHECK_FALSE(IsRequired(alpha_dest));
    }
    for (const BlendOp op : {BlendOp::kSubtract, BlendOp::kRevSubtract}) {
      color_dest.color_op = op;
      CHECK(IsRequired(color_dest));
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
    CHECK_FALSE(IsRequired(other));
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
       {RT0DualSource::kTimes32, RT0DualSource::kAlphaSquare, RT0DualSource::kAlphaOne}) {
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

REX_TEST_CASE("SPIR-V rounds the alpha of the outputs for a 2 bit alpha", "[gpu]") {
  const auto translate = [](const Alpha2BitOutputs& outputs) {
    rex::test::SPIRVTranslateOptions options;
    options.edit_modification =
        [&outputs](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
          modification.SetAlpha2BitOutputs(outputs);
        };
    return rex::test::TranslateSPIRV(PixelUcode(false), options);
  };
  const auto count = [](const std::vector<u32>& words, u32 instruction) {
    u32 result = 0;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      result += static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpExtInst &&
                words[i + 4] == instruction;
    }
    return result;
  };
  const auto instructions = [](const std::vector<u32>& words) {
    u32 result = 0;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
      result += op != spv::Op::OpConstant && op != spv::Op::OpVariable &&
                op != spv::Op::OpDecorate && op != spv::Op::OpName && op != spv::Op::OpEntryPoint;
    }
    return result;
  };
  const std::vector<u32> plain = translate({});
  const u32 plain_floors = count(plain, GLSLstd450Floor);
  struct Case {
    Alpha2BitOutputs outputs;
    u32 floors;
    u32 added;
  };
  for (const Case& expected : {
           // The extraction and the insertion of the alpha, and 5 for its value.
           Case{{1, false, RT0DualSource::kNone}, 1, 7},
           Case{{1, true, RT0DualSource::kNone}, 1, 7},
           // The zero and the color stored to the second output, 2 more.
           Case{{0, true, RT0DualSource::kAlphaOne}, 1, 9},
           Case{{0, true, RT0DualSource::kAlphaSquare}, 1, 9},
           Case{{0, false, RT0DualSource::kAlphaSquare}, 0, 10},
           Case{{1, false, RT0DualSource::kAlphaSquare}, 1, 16},
       }) {
    CAPTURE(expected.outputs.targets, expected.outputs.is_cut, expected.outputs.rt0_dual_source);
    const std::vector<u32> words = translate(expected.outputs);
    CHECK(count(words, GLSLstd450Floor) == plain_floors + expected.floors);
    CHECK(instructions(words) == instructions(plain) + expected.added);
  }
}

REX_TEST_CASE("The interlock stores the alpha of the console (O-BLEND2BIT, O-STORE2BIT)", "[gpu]") {
  using rex::gpu::draw_state::AlphaStoreScale;
  using rex::gpu::draw_state::GetAlphaStoreScale;
  const auto store = [](ColorRenderTargetFormat format, f32 alpha, bool is_blended) {
    const AlphaStoreScale store_scale = GetAlphaStoreScale(format, is_blended);
    return static_cast<u32>(alpha * store_scale.scale + store_scale.offset);
  };
  const rex::test::ConsoleRecords stores = rex::test::ReadConsoleRecords("O-STORE2BIT.txt");
  REQUIRE(stores.columns == "format,source,texel");
  for (size_t i = 0; i < stores.count; ++i) {
    const std::span<const u32> record = stores.GetRecord(i);
    CAPTURE(record[0], record[1]);
    CHECK(store(static_cast<ColorRenderTargetFormat>(record[0]),
                static_cast<f32>(record[1]) / 255.0f, false) == record[2] >> 30);
  }
  const rex::test::ConsoleRecords blends = rex::test::ReadConsoleRecords("O-BLEND2BIT.txt");
  for (size_t i = 0; i < blends.count; ++i) {
    const std::span<const u32> record = blends.GetRecord(i);
    const auto format = static_cast<ColorRenderTargetFormat>(record[0]);
    const bool is_cut = rex::gpu::draw_state::IsAlphaCutFrom10Bit(format);
    reg::RB_BLENDCONTROL control{};
    control.value = record[1];
    f32 alpha = static_cast<f32>(record[2]) / 255.0f;
    if (!is_cut) {
      alpha = rex::gpu::draw_state::GetAlpha2Bit(false, alpha);
    }
    const f32 dest =
        rex::gpu::draw_state::GetAlpha2Bit(is_cut, static_cast<f32>(record[3]) / 255.0f);
    const f32 result = alpha * GetHostFactor(GetVkFactor(control.alpha_srcblend), alpha, alpha) +
                       dest * GetHostFactor(GetVkFactor(control.alpha_destblend), alpha, alpha);
    CAPTURE(record[0], record[1], record[2], record[3], result);
    CHECK(store(format, std::min(result, 1.0f), true) == record[4] >> 30);
  }
}

REX_TEST_CASE("The SPIR-V interlock changes only for the formats with a 2 bit alpha", "[gpu]") {
  using enum ColorRenderTargetFormat;
  const auto translate = [](ColorRenderTargetFormat format, bool alpha_2bit) {
    rex::test::SPIRVTranslateOptions options;
    options.fsi = true;
    options.edit_modification = [=](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
      rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
      specialization.depth_stencil_disabled = true;
      specialization.msaa_samples = rex::xenos::MSAASamples::k1X;
      specialization.color_formats[0] = format;
      specialization.no_blend = false;
      specialization.alpha_2bit = alpha_2bit;
      rex::gpu::SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
    };
    return rex::test::TranslateSPIRV(PixelUcode(false), options);
  };
  const auto count = [](const std::vector<u32>& words, spv::Op op) {
    u32 result = 0;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      result += static_cast<spv::Op>(words[i] & 0xFFFF) == op;
    }
    return result;
  };
  for (const ColorRenderTargetFormat format :
       {k_8_8_8_8, k_8_8_8_8_GAMMA, k_16_16, k_16_16_16_16, k_16_16_FLOAT, k_16_16_16_16_FLOAT,
        k_32_FLOAT, k_32_32_FLOAT}) {
    CAPTURE(format);
    CHECK(translate(format, true) == translate(format, false));
  }
  for (const auto& [format, added] :
       {std::pair{k_2_10_10_10, 2u}, std::pair{k_2_10_10_10_FLOAT, 2u},
        std::pair{k_2_10_10_10_AS_10_10_10_10, 0u},
        std::pair{k_2_10_10_10_FLOAT_AS_16_16_16_16, 0u}}) {
    CAPTURE(format);
    const std::vector<u32> plain = translate(format, false);
    const std::vector<u32> alpha_2bit = translate(format, true);
    CHECK(plain != alpha_2bit);
    // The floor and the clamp of the rounded source alpha.
    CHECK(count(alpha_2bit, spv::Op::OpExtInst) == count(plain, spv::Op::OpExtInst) + added);
    CHECK(count(alpha_2bit, spv::Op::OpFMul) == count(plain, spv::Op::OpFMul) + (added ? 2u : 0u));
  }
}
