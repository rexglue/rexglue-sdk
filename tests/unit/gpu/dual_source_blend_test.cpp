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

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "dxbc_translate_helpers.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/blend_factor_map.h"
#include "gpu/xenos/xenos_settings.h"
#include "shader_translate_helpers.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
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

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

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

std::vector<SPIRVOutput> TranslateSPIRVOutputs(bool rt1, bool dual_source_blend) {
  rex::test::SPIRVTranslateOptions options;
  options.edit_modification =
      [dual_source_blend](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
        modification.pixel.rt0_dual_source_blend = dual_source_blend;
      };
  return SPIRVOutputs(rex::test::TranslateSPIRV(PixelUcode(rt1), options));
}

/** SV_Target semantic index and register of each output signature parameter named SV_Target. */
std::vector<std::pair<u32, u32>> DXBCTargets(const std::vector<rex::u8>& container) {
  namespace dxbc = rex::gpu::dxbc;
  const auto read = [&container](size_t offset) {
    u32 value = 0;
    if (offset + sizeof(value) <= container.size()) {
      std::memcpy(&value, container.data() + offset, sizeof(value));
    }
    return value;
  };
  std::vector<std::pair<u32, u32>> targets;
  const u32 blob_count = read(offsetof(dxbc::ContainerHeader, blob_count));
  for (u32 i = 0; i < blob_count; ++i) {
    const u32 blob_offset = read(sizeof(dxbc::ContainerHeader) + sizeof(u32) * i);
    if (read(blob_offset) != std::to_underlying(dxbc::BlobHeader::FourCC::kOutputSignature)) {
      continue;
    }
    const size_t body = size_t{blob_offset} + sizeof(dxbc::BlobHeader);
    dxbc::Signature signature;
    std::memcpy(&signature, container.data() + body, sizeof(signature));
    for (u32 j = 0; j < signature.parameter_count; ++j) {
      dxbc::SignatureParameter parameter;
      std::memcpy(&parameter,
                  container.data() + body + signature.parameter_info_ptr + sizeof(parameter) * j,
                  sizeof(parameter));
      const char* name =
          reinterpret_cast<const char*>(container.data() + body + parameter.semantic_name_ptr);
      if (std::string(name) == "SV_Target") {
        targets.emplace_back(parameter.semantic_index, parameter.register_index);
      }
    }
  }
  return targets;
}

std::vector<rex::u8> TranslateDXBCPixel(const XenosOwner& settings, bool rt1,
                                        bool dual_source_blend) {
  return rex::test::TranslateDXBC(
      PixelUcode(rt1), rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [dual_source_blend](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel_rtv.rt0_dual_source_blend = dual_source_blend;
      });
}

}  // namespace

REX_TEST_CASE("A blend factor reading the source divided by 32 is off by that factor",
              "[gpu][dual_source_blend]") {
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
              "[gpu][dual_source_blend]") {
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

REX_TEST_CASE("RT0 dual-source blending needs RT0 written alone", "[gpu][dual_source_blend]") {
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

REX_TEST_CASE("RT0 dual-source blending follows the factors the host blend reads",
              "[gpu][dual_source_blend]") {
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

REX_TEST_CASE("RT0 dual-source blending takes only RT0 bound on the host",
              "[gpu][dual_source_blend]") {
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

REX_TEST_CASE("Vulkan dual-source factors replace only the source factors",
              "[gpu][vulkan][dual_source_blend]") {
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
              "[gpu][shader][dual_source_blend]") {
  const std::vector<SPIRVOutput> plain = TranslateSPIRVOutputs(false, false);
  REQUIRE(plain.size() == 1);
  CHECK(plain[0].location == 0);
  CHECK(plain[0].index == 0);

  const std::vector<SPIRVOutput> dual = TranslateSPIRVOutputs(false, true);
  REQUIRE(dual.size() == 2);
  u32 index_1_count = 0;
  for (const SPIRVOutput& output : dual) {
    CHECK(output.location == 0);
    index_1_count += output.index == 1;
  }
  CHECK(index_1_count == 1);

  // A shader writing another target never gets the second output.
  const std::vector<SPIRVOutput> two_targets = TranslateSPIRVOutputs(true, true);
  REQUIRE(two_targets.size() == 2);
  for (const SPIRVOutput& output : two_targets) {
    CHECK(output.index == 0);
  }
}

REX_TEST_CASE("DXBC RT0 writes SV_Target1 only with dual-source blending",
              "[gpu][shader][dxbc][dual_source_blend]") {
  using rex::gpu::dxbc::Opcode;
  XenosOwner settings;
  const std::vector<rex::u8> plain = TranslateDXBCPixel(settings, false, false);
  const std::vector<rex::u8> dual = TranslateDXBCPixel(settings, false, true);
  CHECK(DXBCTargets(plain) == std::vector<std::pair<u32, u32>>{{0, 0}});
  CHECK(DXBCTargets(dual) == std::vector<std::pair<u32, u32>>{{0, 0}, {1, 1}});
  const rex::test::DXBCShaderStats plain_stats = rex::test::WalkDXBCShader(plain);
  const rex::test::DXBCShaderStats dual_stats = rex::test::WalkDXBCShader(dual);
  REQUIRE(dual_stats.found);
  CHECK(dual_stats.walked_dwords == dual_stats.length_dwords);
  CHECK(rex::test::CountOpcode(dual_stats, Opcode::kDclOutput) ==
        rex::test::CountOpcode(plain_stats, Opcode::kDclOutput) + 1);
  CHECK(rex::test::CountOpcode(dual_stats, Opcode::kMul) ==
        rex::test::CountOpcode(plain_stats, Opcode::kMul) + 1);

  // A shader writing another target never gets the second output.
  const std::vector<rex::u8> two_targets = TranslateDXBCPixel(settings, true, true);
  CHECK(DXBCTargets(two_targets) == std::vector<std::pair<u32, u32>>{{0, 0}, {1, 1}});
  CHECK(rex::test::CountOpcode(rex::test::WalkDXBCShader(two_targets), Opcode::kDclOutput) ==
        rex::test::CountOpcode(rex::test::WalkDXBCShader(TranslateDXBCPixel(settings, true, false)),
                               Opcode::kDclOutput));
}

REX_TEST_CASE("The DXBC render target view modification shares the common pixel fields",
              "[gpu][shader][dxbc][dual_source_blend]") {
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  Modification modification;
  modification.pixel.interpolator_mask = 0x8421;
  modification.pixel.interpolators_centroid = 0x0180;
  modification.pixel.param_gen_enable = 1;
  modification.pixel.param_gen_interpolator = 0b1010;
  modification.pixel.param_gen_point = 1;
  modification.pixel.dynamic_addressable_register_count = 0xA5;
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Rounding;
  modification.pixel.rt0_premultiply_color_by_source_alpha = 1;
  modification.pixel.rt0_premultiply_alpha_by_source_alpha = 1;
  CHECK(modification.pixel_rtv.interpolator_mask == 0x8421);
  CHECK(modification.pixel_rtv.interpolators_centroid == 0x0180);
  CHECK(modification.pixel_rtv.param_gen_enable == 1);
  CHECK(modification.pixel_rtv.param_gen_interpolator == 0b1010);
  CHECK(modification.pixel_rtv.param_gen_point == 1);
  CHECK(modification.pixel_rtv.dynamic_addressable_register_count == 0xA5);
  CHECK(modification.pixel_rtv.depth_stencil_mode ==
        Modification::DepthStencilMode::kFloat24Rounding);
  CHECK(modification.pixel_rtv.rt0_premultiply_color_by_source_alpha == 1);
  CHECK(modification.pixel_rtv.rt0_premultiply_alpha_by_source_alpha == 1);
  CHECK(modification.pixel_rtv.rt0_dual_source_blend == 0);

  Modification dual;
  dual.pixel_rtv.rt0_dual_source_blend = 1;
  CHECK(dual.value == rex::u64{1} << 50);
  CHECK(dual.pixel.rov_depth_stencil_disabled == 1);
}
