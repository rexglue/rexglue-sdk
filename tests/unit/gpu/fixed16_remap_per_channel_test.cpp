/**
 * @file        tests/unit/gpu/fixed16_remap_per_channel_test.cpp
 * @brief       Separate remaps of the color and the alpha of 16-bit fixed host render targets.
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
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::SPIRVShaderTranslator;
using rex::gpu::draw_state::Fixed16RemappedOutputs;
using rex::gpu::draw_state::GetFixed16RemappedOutputs;
using rex::xenos::BlendFactor;
using rex::xenos::BlendOp;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;
namespace fixed16 = rex::gpu::fixed16;

struct Blend {
  BlendOp color_op = BlendOp::kAdd;
  BlendFactor color_src = BlendFactor::kOne;
  BlendFactor color_dest = BlendFactor::kZero;
  BlendOp alpha_op = BlendOp::kAdd;
  BlendFactor alpha_src = BlendFactor::kOne;
  BlendFactor alpha_dest = BlendFactor::kZero;
};

reg::RB_BLENDCONTROL MakeBlendControl(const Blend& blend) {
  reg::RB_BLENDCONTROL blend_control{};
  blend_control.color_comb_fcn = blend.color_op;
  blend_control.color_srcblend = blend.color_src;
  blend_control.color_destblend = blend.color_dest;
  blend_control.alpha_comb_fcn = blend.alpha_op;
  blend_control.alpha_srcblend = blend.alpha_src;
  blend_control.alpha_destblend = blend.alpha_dest;
  return blend_control;
}

Fixed16RemappedOutputs Remapped(const Blend& blend, bool has_alpha = true,
                                bool alpha_written = true) {
  return GetFixed16RemappedOutputs(MakeBlendControl(blend), has_alpha, alpha_written);
}

REX_TEST_CASE("A 16-bit fixed alpha takes the remap only where the target stores it",
              "[gpu][fixed16_remap_per_channel]") {
  CHECK(Remapped({}).color);
  CHECK(Remapped({}).alpha);
  // k_16_16 stores no alpha.
  CHECK(Remapped({}, false).color);
  CHECK_FALSE(Remapped({}, false).alpha);
  CHECK_FALSE(Remapped({}, true, false).alpha);
  Blend alpha_blend;
  alpha_blend.color_src = BlendFactor::kSrcAlpha;
  alpha_blend.color_dest = BlendFactor::kOneMinusSrcAlpha;
  CHECK(Remapped(alpha_blend).color);
  CHECK(Remapped(alpha_blend).alpha);
  CHECK(Remapped(alpha_blend, false).color);
  CHECK_FALSE(Remapped(alpha_blend, false).alpha);
}

REX_TEST_CASE("A 16-bit fixed output multiplied by its destination stays unremapped",
              "[gpu][fixed16_remap_per_channel]") {
  Blend color_dst;
  color_dst.color_src = BlendFactor::kDstColor;
  CHECK_FALSE(Remapped(color_dst).color);
  CHECK(Remapped(color_dst).alpha);
  CHECK_FALSE(Remapped(color_dst, false).color);
  // The destination alpha of k_16_16 is 1, which takes no remap.
  Blend color_dst_alpha;
  color_dst_alpha.color_src = BlendFactor::kDstAlpha;
  CHECK_FALSE(Remapped(color_dst_alpha).color);
  CHECK(Remapped(color_dst_alpha, false).color);
  // In the alpha slot, DST_COLOR is the destination alpha.
  for (BlendFactor factor : {BlendFactor::kDstColor, BlendFactor::kDstAlpha}) {
    CAPTURE(factor);
    Blend alpha_dst;
    alpha_dst.alpha_src = factor;
    CHECK(Remapped(alpha_dst).color);
    CHECK_FALSE(Remapped(alpha_dst).alpha);
  }
  // Destination factors, the one minus forms and MIN and MAX keep the remap.
  Blend dest_slot;
  dest_slot.color_dest = BlendFactor::kDstColor;
  dest_slot.alpha_dest = BlendFactor::kDstAlpha;
  CHECK(Remapped(dest_slot).color);
  CHECK(Remapped(dest_slot).alpha);
  Blend one_minus;
  one_minus.color_src = BlendFactor::kOneMinusDstColor;
  one_minus.alpha_src = BlendFactor::kOneMinusDstAlpha;
  CHECK(Remapped(one_minus).color);
  CHECK(Remapped(one_minus).alpha);
  for (BlendOp op : {BlendOp::kMin, BlendOp::kMax}) {
    CAPTURE(op);
    Blend min_max;
    min_max.color_op = op;
    min_max.color_src = BlendFactor::kDstColor;
    min_max.alpha_op = op;
    min_max.alpha_src = BlendFactor::kDstAlpha;
    CHECK(Remapped(min_max).color);
    CHECK(Remapped(min_max).alpha);
  }
  for (BlendOp op : {BlendOp::kSubtract, BlendOp::kRevSubtract}) {
    CAPTURE(op);
    Blend subtract = color_dst;
    subtract.color_op = op;
    CHECK_FALSE(Remapped(subtract).color);
  }
}

REX_TEST_CASE("Blending 16-bit fixed host targets remapped per channel gives the guest result",
              "[gpu][fixed16_remap_per_channel]") {
  const f32 remap = fixed16::GetHostRemap(true);
  const f32 src = 8.0f, dst = 4.0f, alpha = 0.25f;
  // k_16_16 with SRC_ALPHA and ONE_MINUS_SRC_ALPHA: the unstored alpha keeps the guest scale.
  const f32 guest_alpha_blend = src * alpha + dst * (1.0f - alpha);
  CHECK(src * remap * alpha + dst * remap * (1.0f - alpha) ==
        Catch::Approx(guest_alpha_blend * remap));
  CHECK(src * remap * (alpha * remap) + dst * remap * (1.0f - alpha * remap) !=
        Catch::Approx(guest_alpha_blend * remap));
  // DST_COLOR and ZERO: the destination is stored remapped, the source keeps the guest scale.
  const f32 guest_modulate = src * dst;
  CHECK(src * (dst * remap) == Catch::Approx(guest_modulate * remap));
  CHECK(src * remap * (dst * remap) != Catch::Approx(guest_modulate * remap));
}

struct Rt0Draw {
  ColorRenderTargetFormat format = ColorRenderTargetFormat::k_16_16_16_16;
  u32 color_mask = 0xF;
  Blend blend;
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
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = MakeBlendControl(draw.blend).value;
  return regs;
}

bool DualSourceNeeded(const Rt0Draw& draw, bool per_channel) {
  return rex::gpu::draw_state::IsRT0DualSourceBlendNeeded(*MakeRegs(draw), 0b1, true, true,
                                                          per_channel);
}

REX_TEST_CASE("RT0 dual-source blending per channel needs factors reading a remapped channel",
              "[gpu][fixed16_remap_per_channel][dual_source_blend]") {
  Rt0Draw alpha_blend;
  alpha_blend.blend.color_src = BlendFactor::kSrcAlpha;
  alpha_blend.blend.color_dest = BlendFactor::kOneMinusSrcAlpha;
  CHECK(DualSourceNeeded(alpha_blend, false));
  CHECK(DualSourceNeeded(alpha_blend, true));
  // The alpha is unremapped where it isn't stored or written.
  Rt0Draw rg16 = alpha_blend;
  rg16.format = ColorRenderTargetFormat::k_16_16;
  CHECK(DualSourceNeeded(rg16, false));
  CHECK_FALSE(DualSourceNeeded(rg16, true));
  Rt0Draw alpha_masked = alpha_blend;
  alpha_masked.color_mask = 0x7;
  CHECK(DualSourceNeeded(alpha_masked, false));
  CHECK_FALSE(DualSourceNeeded(alpha_masked, true));
  // A source color factor still reads the remapped color.
  Rt0Draw color_blend = rg16;
  color_blend.blend.color_src = BlendFactor::kSrcColor;
  CHECK(DualSourceNeeded(color_blend, true));
  Rt0Draw alpha_slot = rg16;
  alpha_slot.blend.color_src = BlendFactor::kOne;
  alpha_slot.blend.color_dest = BlendFactor::kZero;
  alpha_slot.blend.alpha_src = BlendFactor::kSrcColor;
  CHECK(DualSourceNeeded(alpha_slot, false));
  CHECK_FALSE(DualSourceNeeded(alpha_slot, true));
  // An unremapped color takes the guest scale from the shader.
  Rt0Draw modulate;
  modulate.blend.color_src = BlendFactor::kDstColor;
  modulate.blend.color_dest = BlendFactor::kSrcColor;
  CHECK(DualSourceNeeded(modulate, false));
  CHECK_FALSE(DualSourceNeeded(modulate, true));
}

REX_TEST_CASE("The MIN and MAX pre-multiply undoes the remap only of a remapped alpha",
              "[gpu][fixed16_remap_per_channel]") {
  auto masks = [](const Rt0Draw& draw, bool per_channel) {
    return rex::gpu::draw_state::GetMinMaxSourceAlphaPremultiplyMasks(
        *MakeRegs(draw), draw.color_mask, true, true, per_channel);
  };
  Rt0Draw max_draw;
  max_draw.blend.color_op = BlendOp::kMax;
  max_draw.blend.color_src = BlendFactor::kSrcAlpha;
  max_draw.blend.color_dest = BlendFactor::kOne;
  CHECK(masks(max_draw, false).color == 0b1);
  CHECK(masks(max_draw, false).fixed16_scaled == 0b1);
  CHECK(masks(max_draw, true).color == 0b1);
  CHECK(masks(max_draw, true).fixed16_scaled == 0b1);
  Rt0Draw rg16 = max_draw;
  rg16.format = ColorRenderTargetFormat::k_16_16;
  rg16.color_mask = 0x3;
  CHECK(masks(rg16, false).fixed16_scaled == 0b1);
  CHECK(masks(rg16, true).color == 0b1);
  CHECK(masks(rg16, true).fixed16_scaled == 0);
  Rt0Draw alpha_masked = max_draw;
  alpha_masked.color_mask = 0x7;
  CHECK(masks(alpha_masked, false).fixed16_scaled == 0b1);
  CHECK(masks(alpha_masked, true).fixed16_scaled == 0);
  Rt0Draw alpha_dst = max_draw;
  alpha_dst.blend.alpha_src = BlendFactor::kDstAlpha;
  alpha_dst.blend.alpha_dest = BlendFactor::kZero;
  CHECK(masks(alpha_dst, true).fixed16_scaled == 0);
}

constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

std::vector<u32> Translate(bool per_channel, bool fsi = false, bool dual_source = false) {
  namespace corpus = rex::test::ucode_corpus_detail;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  rex::test::SPIRVTranslateOptions options;
  options.fsi = fsi;
  options.fixed16_remap_per_channel = per_channel;
  if (dual_source) {
    options.edit_modification = [](SPIRVShaderTranslator::Modification& modification) {
      modification.pixel.rt0_dual_source_blend = 1;
    };
  }
  return rex::test::TranslateSPIRV(
      corpus::AssembleExecs(
          {corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {1, true}, {1, true}, {0, true})}),
      options);
}

template <typename F>
void ForEachInstruction(const std::vector<u32>& words, F&& f) {
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    f(static_cast<spv::Op>(words[i] & 0xFFFF), i);
  }
}

u32 CountOps(const std::vector<u32>& words, spv::Op op_counted) {
  u32 count = 0;
  ForEachInstruction(words,
                     [&](spv::Op op, size_t) { count += static_cast<u32>(op == op_counted); });
  return count;
}

/** The member index of the struct member of the name, or UINT32_MAX. */
u32 MemberIndex(const std::vector<u32>& words, const std::string& name) {
  u32 member = UINT32_MAX;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    if (op == spv::OpMemberName && name == reinterpret_cast<const char*>(&words[i + 3])) {
      member = words[i + 2];
    }
  });
  return member;
}

u32 MemberOffset(const std::vector<u32>& words, u32 member) {
  u32 offset = UINT32_MAX;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    if (op == spv::OpMemberDecorate && words[i + 2] == member &&
        words[i + 3] == spv::DecorationOffset) {
      offset = words[i + 4];
    }
  });
  return offset;
}

/** Whether an int constant of the value exists, as access chains index members with them. */
bool HasIntConstant(const std::vector<u32>& words, u32 value) {
  bool found = false;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    found |= op == spv::OpConstant && (words[i] >> 16) == 4 && words[i + 3] == value;
  });
  return found;
}

REX_TEST_CASE("SPIR-V host render targets take the alpha exponent bias only per channel",
              "[gpu][shader][fixed16_remap_per_channel]") {
  const std::vector<u32> off = Translate(false);
  const std::vector<u32> on = Translate(true);
  const u32 member = MemberIndex(on, "color_alpha_exp_bias");
  REQUIRE(member != UINT32_MAX);
  CHECK(MemberOffset(on, member) ==
        offsetof(SPIRVShaderTranslator::SystemConstants, color_alpha_exp_bias));
  CHECK_FALSE(HasIntConstant(off, member));
  CHECK(HasIntConstant(on, member));
  CHECK(CountOps(on, spv::OpAccessChain) == CountOps(off, spv::OpAccessChain) + 1);
  // The four scales are combined, and the interlock path is unchanged.
  CHECK(CountOps(on, spv::OpCompositeConstruct) == CountOps(off, spv::OpCompositeConstruct) + 1);
  CHECK(Translate(true, true) == Translate(false, true));
}

REX_TEST_CASE("SPIR-V per channel dual-source output takes the color scale for every channel",
              "[gpu][shader][fixed16_remap_per_channel][dual_source_blend]") {
  const std::vector<u32> off = Translate(false, false, true);
  const std::vector<u32> on = Translate(true, false, true);
  // The color scale times 32 multiplies the unbiased color, instead of 32 the biased one.
  CHECK(CountOps(on, spv::OpFMul) == CountOps(off, spv::OpFMul) + 2);
  CHECK(CountOps(on, spv::OpVectorTimesScalar) + 1 == CountOps(off, spv::OpVectorTimesScalar));
}

}  // namespace
