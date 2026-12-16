/**
 * @file        tests/unit/gpu/draw_state_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "test_memory.h"

namespace {

using rex::xenos::CompareFunction;
using rex::xenos::EDRAMMode;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

std::unique_ptr<RegisterFile> MakeDraw(CompareFunction zfunc, bool z_enable, bool stencil_enable) {
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = EDRAMMode::kColorDepth;
  Write(*regs, mode);
  reg::RB_SURFACE_INFO surface{};
  surface.surface_pitch = 1280;
  Write(*regs, surface);
  reg::RB_DEPTHCONTROL depth{};
  depth.z_enable = z_enable;
  depth.zfunc = zfunc;
  depth.stencil_enable = stencil_enable;
  Write(*regs, depth);
  return regs;
}

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

rex::gpu::draw_state::HostViewport ViewportWithWindowOffset(rex::i32 window_x_offset) {
  XenosOwner settings;
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_CL_VTE_CNTL vte{};
  vte.vport_x_scale_ena = 1;
  vte.vport_x_offset_ena = 1;
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  Write(*regs, vte);
  (*regs)[rex::xenos::Register::PA_CL_VPORT_XSCALE] = std::bit_cast<rex::u32>(640.0f);
  (*regs)[rex::xenos::Register::PA_CL_VPORT_XOFFSET] = std::bit_cast<rex::u32>(640.0f);
  (*regs)[rex::xenos::Register::PA_CL_VPORT_YSCALE] = std::bit_cast<rex::u32>(-360.0f);
  (*regs)[rex::xenos::Register::PA_CL_VPORT_YOFFSET] = std::bit_cast<rex::u32>(360.0f);
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.vtx_window_offset_enable = 1;
  Write(*regs, mode);
  reg::PA_SC_WINDOW_OFFSET window_offset{};
  window_offset.window_x_offset = window_x_offset;
  Write(*regs, window_offset);
  rex::gpu::draw_state::HostViewport viewport{};
  rex::gpu::draw_state::GetHostViewport(settings, *regs, 1, 1, false, 8192, 8192, true,
                                        reg::RB_DEPTHCONTROL{}, false, false, false, viewport);
  return viewport;
}

constexpr rex::u32 kResolveVerticesAddress = 0x1000;
constexpr rex::u32 kCopyDestBase = 0x200000;

rex::gpu::draw_state::ResolveRequest Resolve(rex::xenos::TextureFormat format, rex::u32 x0,
                                             rex::u32 dest_base,
                                             reg::RB_COPY_CONTROL copy_control = {},
                                             rex::u32 scale = 1,
                                             bool whole_guest_pixels_covered = false) {
  XenosOwner settings;
  REQUIRE(settings.cover_whole_guest_pixels.Set(whole_guest_pixels_covered).has_value());
  rex::test::FakeTitleContext memory(rex::test::GetTestMemory());
  const std::array<float, 6> vertices{float(x0), 0.0f, float(x0 + 32), 0.0f, float(x0 + 32), 32.0f};
  REQUIRE(memory.CopyToPhysical(kResolveVerticesAddress, std::as_bytes(std::span(vertices)))
              .has_value());

  auto regs = std::make_unique<RegisterFile>();
  rex::xenos::VertexFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kVertex;
  fetch.address = kResolveVerticesAddress >> 2;
  fetch.size = 6;
  (*regs)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0)] = fetch.dword_0;
  (*regs)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) + 1] = fetch.dword_1;
  reg::RB_SURFACE_INFO surface{};
  surface.surface_pitch = 1280;
  Write(*regs, surface);
  reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
  window_tl.window_offset_disable = 1;
  Write(*regs, window_tl);
  reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
  window_br.br_x = 1280;
  window_br.br_y = 720;
  Write(*regs, window_br);
  reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
  screen_br.br_x = 1280;
  screen_br.br_y = 720;
  Write(*regs, screen_br);
  reg::RB_COPY_DEST_INFO dest_info{};
  dest_info.copy_dest_format = static_cast<rex::xenos::ColorFormat>(format);
  Write(*regs, dest_info);
  reg::RB_COPY_DEST_PITCH dest_pitch{};
  dest_pitch.copy_dest_pitch = 1024;
  dest_pitch.copy_dest_height = 64;
  Write(*regs, dest_pitch);
  (*regs)[std::to_underlying(rex::xenos::Register::RB_COPY_DEST_BASE)] = dest_base;
  Write(*regs, copy_control);

  rex::gpu::draw_state::ResolveRequest info;
  REQUIRE(rex::gpu::draw_state::GetResolveInfo(settings, *regs, memory, scale, scale, false, false,
                                               info));
  return info;
}

auto ResolveDest(rex::xenos::TextureFormat format, rex::u32 x0, rex::u32 dest_base) {
  const rex::gpu::draw_state::ResolveRequest info = Resolve(format, x0, dest_base);
  return std::array<rex::u32, 5>{info.copy_dest_base, info.copy_dest_coordinate_info.offset_x_div_8,
                                 info.copy_dest_coordinate_info.offset_y_div_8,
                                 info.copy_dest_extent_start, info.copy_dest_extent_length};
}

// A 32x32 volume resolve to layer 5, returns the slice height in tiles and the extent start.
std::pair<rex::u32, rex::u32> ResolveVolumeDest(rex::u32 copy_dest_height,
                                                rex::u32 rb_copy_surface_slice) {
  XenosOwner settings;
  rex::test::FakeTitleContext memory(rex::test::GetTestMemory());
  const std::array<float, 6> vertices{0.0f, 0.0f, 32.0f, 0.0f, 32.0f, 32.0f};
  REQUIRE(memory.CopyToPhysical(kResolveVerticesAddress, std::as_bytes(std::span(vertices)))
              .has_value());
  auto regs = std::make_unique<RegisterFile>();
  rex::xenos::VertexFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kVertex;
  fetch.address = kResolveVerticesAddress >> 2;
  fetch.size = 6;
  (*regs)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0)] = fetch.dword_0;
  (*regs)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) + 1] = fetch.dword_1;
  reg::RB_SURFACE_INFO surface{};
  surface.surface_pitch = 1280;
  Write(*regs, surface);
  reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
  window_tl.window_offset_disable = 1;
  Write(*regs, window_tl);
  reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
  window_br.br_x = 1280;
  window_br.br_y = 720;
  Write(*regs, window_br);
  reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
  screen_br.br_x = 1280;
  screen_br.br_y = 720;
  Write(*regs, screen_br);
  reg::RB_COPY_DEST_INFO dest_info{};
  dest_info.copy_dest_format =
      static_cast<rex::xenos::ColorFormat>(rex::xenos::TextureFormat::k_8_8_8_8);
  dest_info.copy_dest_array = 1;
  dest_info.copy_dest_layer = 5;
  Write(*regs, dest_info);
  reg::RB_COPY_DEST_PITCH dest_pitch{};
  dest_pitch.copy_dest_pitch = 64;
  dest_pitch.copy_dest_height = copy_dest_height;
  Write(*regs, dest_pitch);
  (*regs)[std::to_underlying(rex::xenos::Register::RB_COPY_DEST_BASE)] = kCopyDestBase;
  (*regs)[std::to_underlying(rex::xenos::Register::RB_COPY_SURFACE_SLICE)] = rb_copy_surface_slice;
  rex::gpu::draw_state::ResolveRequest info;
  REQUIRE(rex::gpu::draw_state::GetResolveInfo(settings, *regs, memory, 1, 1, false, false, info));
  return {rex::u32(info.copy_dest_coordinate_info.height_aligned_div_32),
          info.copy_dest_extent_start};
}

}  // namespace

REX_TEST_CASE("A resolve below 32 bpp takes the x offset left in the base's low bits", "[gpu]") {
  using rex::xenos::TextureFormat;
  for (auto [format, bpp_log2] :
       {std::pair(TextureFormat::k_8, 0u), std::pair(TextureFormat::k_5_6_5, 1u)}) {
    const rex::u32 macro_tile_bytes = 1u << (10 + bpp_log2);
    for (rex::u32 phase = 1; phase < (4096 >> (10 + bpp_log2)); ++phase) {
      for (rex::u32 x0 : {0u, 96u, 448u}) {
        CAPTURE(format, phase, x0);
        CHECK(ResolveDest(format, x0, kCopyDestBase + phase * macro_tile_bytes) ==
              ResolveDest(format, x0 + phase * 32, kCopyDestBase));
      }
    }
  }
}

REX_TEST_CASE("A depth test that never passes ends rasterization without a pixel shader memexport",
              "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kNever, true, false);
  CHECK(rex::gpu::draw_state::IsRasterizationPotentiallyDone(*regs, true));
  CHECK_FALSE(rex::gpu::draw_state::IsRasterizationDone(*regs, true, false));
}

REX_TEST_CASE("A stencil test keeps rasterization after a depth test that never passes",
              "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kNever, true, true);
  CHECK(rex::gpu::draw_state::IsRasterizationDone(*regs, true, false));
}

REX_TEST_CASE("A pixel shader memexport keeps rasterization after a depth test that never passes",
              "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kNever, true, false);
  CHECK(rex::gpu::draw_state::IsRasterizationDone(*regs, true, true));
}

REX_TEST_CASE("Other depth functions keep rasterization", "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  CHECK(rex::gpu::draw_state::IsRasterizationDone(*regs, true, false));
}

REX_TEST_CASE("The depth function is ignored without the depth test", "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kNever, false, false);
  CHECK(rex::gpu::draw_state::IsRasterizationDone(*regs, true, false));
}

REX_TEST_CASE("The reasons to skip rasterization apply", "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  reg::RB_SURFACE_INFO surface{};
  Write(*regs, surface);
  CHECK_FALSE(rex::gpu::draw_state::IsRasterizationDone(*regs, true, true));

  regs = MakeDraw(CompareFunction::kLess, true, false);
  reg::SQ_PROGRAM_CNTL program{};
  program.vs_export_mode = rex::xenos::VertexShaderExportMode::kMultipass;
  Write(*regs, program);
  CHECK_FALSE(rex::gpu::draw_state::IsRasterizationDone(*regs, true, true));

  regs = MakeDraw(CompareFunction::kLess, true, false);
  reg::PA_SU_SC_MODE_CNTL culling{};
  culling.cull_front = 1;
  culling.cull_back = 1;
  Write(*regs, culling);
  CHECK_FALSE(rex::gpu::draw_state::IsRasterizationDone(*regs, true, true));
  CHECK(rex::gpu::draw_state::IsRasterizationDone(*regs, false, true));
}

REX_TEST_CASE("The normalized depth control of a never passing test is unchanged",
              "[gpu][draw_state]") {
  auto regs = MakeDraw(CompareFunction::kNever, true, false);
  const reg::RB_DEPTHCONTROL normalized = rex::gpu::draw_state::GetNormalizedDepthControl(*regs);
  CHECK(normalized.z_enable == 1);
  CHECK(normalized.zfunc == CompareFunction::kNever);
}

REX_TEST_CASE("A tile at a negative window offset keeps the viewport's size and scale", "[gpu]") {
  const auto tile_0 = ViewportWithWindowOffset(0);
  const auto tile_1 = ViewportWithWindowOffset(-608);
  CHECK(static_cast<rex::i32>(tile_0.xy_offset[0]) == 0);
  CHECK(tile_0.xy_extent[0] == 1280);
  CHECK(static_cast<rex::i32>(tile_1.xy_offset[0]) == -608);
  CHECK(tile_1.xy_extent[0] == 1280);
  CHECK(tile_1.ndc_scale[0] == tile_0.ndc_scale[0]);
  CHECK(tile_1.ndc_offset[0] == tile_0.ndc_offset[0]);
}

REX_TEST_CASE("A 64bpp color clear value has RB_COLOR_CLEAR_LO as its low half",
              "[gpu][draw_state]") {
  rex::gpu::draw_state::ResolveRequest request{};
  request.rb_copy_control.color_clear_enable = 1;
  request.color_edram_info.format_is_64bpp = 1;
  // (0, 0, 0, 1) in 16_16_16_16_FLOAT: R | G << 16 is 0, B | A << 16 is 0x3C000000.
  request.rb_color_clear_lo = 0;
  request.rb_color_clear = 0x3C000000;
  REQUIRE(request.IsClearingColor());
  rex::gpu::draw_state::ResolveClearShaderConstants constants{};
  request.GetColorClearShaderConstants(constants);
  CHECK(constants.rt_specific.clear_value[0] == 0);
  CHECK(constants.rt_specific.clear_value[1] == 0x3C000000);
}

REX_TEST_CASE("A 32bpp color clear value is RB_COLOR_CLEAR alone", "[gpu][draw_state]") {
  rex::gpu::draw_state::ResolveRequest request{};
  request.rb_copy_control.color_clear_enable = 1;
  request.rb_color_clear_lo = 0xDEADBEEF;
  request.rb_color_clear = 0x11223344;
  REQUIRE(request.IsClearingColor());
  rex::gpu::draw_state::ResolveClearShaderConstants constants{};
  request.GetColorClearShaderConstants(constants);
  CHECK(constants.rt_specific.clear_value[0] == 0x11223344);
  CHECK(constants.rt_specific.clear_value[1] == 0x11223344);
}

namespace {

void SetColorBlend(RegisterFile& regs, rex::u32 rt, rex::xenos::BlendFactor src,
                   rex::xenos::BlendFactor dest,
                   rex::xenos::BlendOp op = rex::xenos::BlendOp::kAdd) {
  reg::RB_BLENDCONTROL blend{};
  blend.color_srcblend = src;
  blend.color_destblend = dest;
  blend.color_comb_fcn = op;
  blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
  blend.alpha_destblend = rex::xenos::BlendFactor::kZero;
  regs[reg::RB_BLENDCONTROL::kRTRegisterIndices[rt]] = blend.value;
}

}  // namespace

REX_TEST_CASE("Constant alpha blending alone replicates the constant alpha", "[gpu]") {
  using rex::gpu::draw_state::IsBlendConstantAlphaReplicated;
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  constexpr rex::u32 kRT0Bound = 0b10;
  constexpr rex::u32 kRT01Bound = 0b110;
  auto regs = std::make_unique<RegisterFile>();
  SetColorBlend(*regs, 0, BlendFactor::kConstantAlpha, BlendFactor::kOneMinusConstantAlpha);
  CHECK(IsBlendConstantAlphaReplicated(*regs, 0xF, kRT0Bound));
  // A target that isn't bound or writes no color doesn't count.
  CHECK_FALSE(IsBlendConstantAlphaReplicated(*regs, 0xF, 0));
  CHECK_FALSE(IsBlendConstantAlphaReplicated(*regs, 0b1000, kRT0Bound));
  // Constant color on another target needs the four components as they are.
  SetColorBlend(*regs, 1, BlendFactor::kConstantColor, BlendFactor::kZero);
  CHECK_FALSE(IsBlendConstantAlphaReplicated(*regs, 0xFF, kRT01Bound));
  CHECK(IsBlendConstantAlphaReplicated(*regs, 0x0F, kRT01Bound));
  // The host ignores the factors of MIN and MAX.
  SetColorBlend(*regs, 0, BlendFactor::kConstantAlpha, BlendFactor::kOne, BlendOp::kMax);
  CHECK_FALSE(IsBlendConstantAlphaReplicated(*regs, 0x0F, kRT0Bound));
}

REX_TEST_CASE("The host blend constant replicates the alpha only without constant alpha factors",
              "[gpu]") {
  using rex::f32;
  using rex::gpu::draw_state::GetHostBlendConstant;
  using rex::xenos::BlendFactor;
  constexpr rex::u32 kRT0Bound = 0b10;
  constexpr rex::u32 kRT01Bound = 0b110;
  auto regs = std::make_unique<RegisterFile>();
  (*regs)[rex::xenos::Register::RB_BLEND_RED] = std::bit_cast<rex::u32>(0.25f);
  (*regs)[rex::xenos::Register::RB_BLEND_GREEN] = std::bit_cast<rex::u32>(0.5f);
  (*regs)[rex::xenos::Register::RB_BLEND_BLUE] = std::bit_cast<rex::u32>(0.75f);
  (*regs)[rex::xenos::Register::RB_BLEND_ALPHA] = std::bit_cast<rex::u32>(0.125f);
  SetColorBlend(*regs, 0, BlendFactor::kOneMinusConstantAlpha, BlendFactor::kConstantAlpha);
  const std::array<f32, 4> guest = {0.25f, 0.5f, 0.75f, 0.125f};
  const std::array<f32, 4> replicated = {0.125f, 0.125f, 0.125f, 0.125f};
  std::array<f32, 4> constant{};
  // A host with constant alpha color factors always gets the guest's constant.
  GetHostBlendConstant(*regs, 0xF, kRT0Bound, true, constant.data());
  CHECK(constant == guest);
  GetHostBlendConstant(*regs, 0xF, kRT0Bound, false, constant.data());
  CHECK(constant == replicated);
  // Unbound or color-masked targets keep the guest's constant.
  GetHostBlendConstant(*regs, 0xF, 0, false, constant.data());
  CHECK(constant == guest);
  GetHostBlendConstant(*regs, 0b1000, kRT0Bound, false, constant.data());
  CHECK(constant == guest);
  // Constant color on another written target keeps the color.
  SetColorBlend(*regs, 1, BlendFactor::kZero, BlendFactor::kOneMinusConstantColor);
  GetHostBlendConstant(*regs, 0xFF, kRT01Bound, false, constant.data());
  CHECK(constant == guest);
  GetHostBlendConstant(*regs, 0x0F, kRT01Bound, false, constant.data());
  CHECK(constant == replicated);
}

namespace {

rex::u32 MinMaxBlendControl(rex::xenos::BlendOp color_op, rex::xenos::BlendFactor color_src,
                            rex::xenos::BlendFactor color_dest, rex::xenos::BlendOp alpha_op,
                            rex::xenos::BlendFactor alpha_src, rex::xenos::BlendFactor alpha_dest) {
  reg::RB_BLENDCONTROL blend{};
  blend.color_comb_fcn = color_op;
  blend.color_srcblend = color_src;
  blend.color_destblend = color_dest;
  blend.alpha_comb_fcn = alpha_op;
  blend.alpha_srcblend = alpha_src;
  blend.alpha_destblend = alpha_dest;
  return blend.value;
}

rex::gpu::draw_state::MinMaxSourceAlphaPremultiply PremultiplyFor(
    rex::xenos::BlendOp color_op, rex::xenos::BlendFactor color_src,
    rex::xenos::BlendFactor color_dest, rex::xenos::BlendOp alpha_op,
    rex::xenos::BlendFactor alpha_src, rex::xenos::BlendFactor alpha_dest) {
  auto regs = std::make_unique<RegisterFile>();
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] =
      MinMaxBlendControl(color_op, color_src, color_dest, alpha_op, alpha_src, alpha_dest);
  return rex::gpu::draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 0);
}

}  // namespace

REX_TEST_CASE("MIN and MAX with a source alpha factor and a ONE destination pre-multiply RT0",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  auto both = PremultiplyFor(BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kOne,
                             BlendOp::kMin, BlendFactor::kSrcAlpha, BlendFactor::kOne);
  CHECK(both.color);
  CHECK(both.alpha);
  // Other factors aren't emulated, and ADD keeps its host factors.
  auto other = PremultiplyFor(BlendOp::kMax, BlendFactor::kSrcColor, BlendFactor::kOne,
                              BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kZero);
  CHECK_FALSE(other.color);
  CHECK_FALSE(other.alpha);
  auto add = PremultiplyFor(BlendOp::kAdd, BlendFactor::kSrcAlpha, BlendFactor::kOne, BlendOp::kAdd,
                            BlendFactor::kSrcAlpha, BlendFactor::kOne);
  CHECK_FALSE(add.color);
  CHECK_FALSE(add.alpha);
  // A color blend that reads the source alpha would see it squared.
  auto squared =
      PremultiplyFor(BlendOp::kAdd, BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha,
                     BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kOne);
  CHECK_FALSE(squared.color);
  CHECK_FALSE(squared.alpha);
}

REX_TEST_CASE("MIN and MAX pre-multiply RT0 alpha for a source color factor in the alpha slot",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  // SRC_COLOR in the alpha slot reads the source alpha, as the FSI blend does.
  for (BlendOp op : {BlendOp::kMin, BlendOp::kMax}) {
    auto alpha = PremultiplyFor(op, BlendFactor::kSrcColor, BlendFactor::kOne, op,
                                BlendFactor::kSrcColor, BlendFactor::kOne);
    CHECK_FALSE(alpha.color);
    CHECK(alpha.alpha);
  }
  // With an ADD color blend reading only the source color, the alpha output is free to change.
  auto add_color = PremultiplyFor(BlendOp::kAdd, BlendFactor::kSrcColor, BlendFactor::kOne,
                                  BlendOp::kMax, BlendFactor::kSrcColor, BlendFactor::kOne);
  CHECK_FALSE(add_color.color);
  CHECK(add_color.alpha);
  // Still not for a color blend that reads the source alpha, or another destination factor.
  auto reads_alpha =
      PremultiplyFor(BlendOp::kAdd, BlendFactor::kSrcAlphaSaturate, BlendFactor::kOne,
                     BlendOp::kMax, BlendFactor::kSrcColor, BlendFactor::kOne);
  CHECK_FALSE(reads_alpha.alpha);
  auto zero_dest = PremultiplyFor(BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kOne,
                                  BlendOp::kMax, BlendFactor::kSrcColor, BlendFactor::kZero);
  CHECK(zero_dest.color);
  CHECK_FALSE(zero_dest.alpha);
  // The inverse and the destination color stay unemulated.
  for (BlendFactor factor : {BlendFactor::kOneMinusSrcColor, BlendFactor::kDstColor}) {
    CHECK_FALSE(PremultiplyFor(BlendOp::kMax, BlendFactor::kOne, BlendFactor::kOne, BlendOp::kMax,
                               factor, BlendFactor::kOne)
                    .alpha);
  }
}

REX_TEST_CASE("MIN and MAX pre-multiply each written render target by its own blend control",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  namespace draw_state = rex::gpu::draw_state;
  auto regs = std::make_unique<RegisterFile>();
  // RT0 does not pre-multiply, RT1 the color, RT2 both, RT3 the alpha only.
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] =
      MinMaxBlendControl(BlendOp::kAdd, BlendFactor::kOne, BlendFactor::kZero, BlendOp::kAdd,
                         BlendFactor::kOne, BlendFactor::kZero);
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[1]] =
      MinMaxBlendControl(BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kOne, BlendOp::kMax,
                         BlendFactor::kOne, BlendFactor::kOne);
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[2]] =
      MinMaxBlendControl(BlendOp::kMin, BlendFactor::kSrcAlpha, BlendFactor::kOne, BlendOp::kMin,
                         BlendFactor::kSrcAlpha, BlendFactor::kOne);
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[3]] =
      MinMaxBlendControl(BlendOp::kMax, BlendFactor::kOne, BlendFactor::kOne, BlendOp::kMax,
                         BlendFactor::kSrcColor, BlendFactor::kOne);
  CHECK_FALSE(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 0).color);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 1).color);
  CHECK_FALSE(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 1).alpha);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 2).color);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 2).alpha);
  CHECK_FALSE(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 3).color);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiply(*regs, 3).alpha);

  draw_state::MinMaxSourceAlphaPremultiplyMasks all =
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xFFFF);
  CHECK(all.color == 0b0110);
  CHECK(all.alpha == 0b1100);
  // Render targets the draw does not write stay clear.
  draw_state::MinMaxSourceAlphaPremultiplyMasks some =
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xF00F);
  CHECK(some.color == 0);
  CHECK(some.alpha == 0b1000);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0).color == 0);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0).alpha == 0);
  // Only the written components of a render target count.
  draw_state::MinMaxSourceAlphaPremultiplyMasks partial =
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0x8710);
  CHECK(partial.color == 0b0110);
  CHECK(partial.alpha == 0b1000);
}

REX_TEST_CASE("MIN and MAX pre-multiply only render targets the color mask leaves written",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  namespace draw_state = rex::gpu::draw_state;
  auto regs = std::make_unique<RegisterFile>();
  for (u32 i = 0; i < 4; ++i) {
    (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[i]] =
        MinMaxBlendControl(BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kOne, BlendOp::kMax,
                           BlendFactor::kSrcAlpha, BlendFactor::kOne);
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = rex::xenos::ColorRenderTargetFormat::k_8_8_8_8;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[i]] = color_info.value;
  }
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = EDRAMMode::kColorDepth;
  Write(*regs, mode);
  // The shader writes all four, the color mask leaves RT0 only.
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = 0x000F;
  draw_state::MinMaxSourceAlphaPremultiplyMasks masks =
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(
          *regs, draw_state::GetNormalizedColorMask(*regs, 0b1111));
  CHECK(masks.color == 0b0001);
  CHECK(masks.alpha == 0b0001);
  // Without color writes, nothing is pre-multiplied.
  mode.edram_mode = EDRAMMode::kDepthOnly;
  Write(*regs, mode);
  masks = draw_state::GetMinMaxSourceAlphaPremultiplyMasks(
      *regs, draw_state::GetNormalizedColorMask(*regs, 0b1111));
  CHECK(masks.color == 0);
  CHECK(masks.alpha == 0);
}

REX_TEST_CASE("MIN and MAX pre-multiply undoes the 16-bit fixed divide by 32 on its alpha",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  using rex::xenos::ColorRenderTargetFormat;
  namespace draw_state = rex::gpu::draw_state;
  auto regs = std::make_unique<RegisterFile>();
  const ColorRenderTargetFormat formats[] = {
      ColorRenderTargetFormat::k_16_16_16_16, ColorRenderTargetFormat::k_16_16,
      ColorRenderTargetFormat::k_8_8_8_8, ColorRenderTargetFormat::k_16_16_16_16};
  for (u32 i = 0; i < 4; ++i) {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = formats[i];
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[i]] = color_info.value;
  }
  // RT0 to RT2 pre-multiply, RT3 does not.
  for (u32 i = 0; i < 3; ++i) {
    (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[i]] =
        MinMaxBlendControl(BlendOp::kMax, BlendFactor::kSrcAlpha, BlendFactor::kOne, BlendOp::kMax,
                           BlendFactor::kSrcAlpha, BlendFactor::kOne);
  }
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[3]] =
      MinMaxBlendControl(BlendOp::kMax, BlendFactor::kOne, BlendFactor::kOne, BlendOp::kMax,
                         BlendFactor::kOne, BlendFactor::kOne);
  CHECK(
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xFFFF, true, true).fixed16_scaled ==
      0b0011);
  CHECK(
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xFFFF, true, false).fixed16_scaled ==
      0b0010);
  CHECK(
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xFFFF, false, true).fixed16_scaled ==
      0b0001);
  CHECK(draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xFFFF).fixed16_scaled == 0);
  // Unwritten render targets stay clear.
  CHECK(
      draw_state::GetMinMaxSourceAlphaPremultiplyMasks(*regs, 0xFF00, true, true).fixed16_scaled ==
      0);

  // MAX(SRC_ALPHA * src, ONE * dst) with rgb 0.8, alpha 0.5, dst 0.1 is 0.4 on the guest. The host
  // target holds everything divided by 32, so the shader must use alpha * 32 for the factor.
  const float host_alpha = 0.5f / 32.0f;
  const float host_source = 0.8f / 32.0f * (host_alpha * 32.0f);
  CHECK(std::max(host_source, 0.1f / 32.0f) * 32.0f == Catch::Approx(0.4f));
}

REX_TEST_CASE("Vertex quantization past 1 pixel rasterizes nothing", "[gpu][draw_state]") {
  namespace draw_state = rex::gpu::draw_state;
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_MODECONTROL mode_control{};
  mode_control.edram_mode = EDRAMMode::kColorDepth;
  Write(*regs, mode_control);
  reg::RB_SURFACE_INFO surface_info{};
  surface_info.surface_pitch = 1280;
  Write(*regs, surface_info);
  for (rex::u32 mode = 0; mode < 8; ++mode) {
    reg::PA_SU_VTX_CNTL vtx_cntl{};
    vtx_cntl.quant_mode = static_cast<rex::xenos::VertexQuantization>(mode);
    Write(*regs, vtx_cntl);
    CAPTURE(mode);
    CHECK(draw_state::IsRasterizationPotentiallyDone(*regs, true) == (mode <= 4));
  }
}

REX_TEST_CASE("The decal clamp raises only small positive polygon offsets", "[gpu][draw_state]") {
  namespace draw_state = rex::gpu::draw_state;
  const auto clamp = [](float min_offset, float scale, float offset) {
    draw_state::ClampDecalPolygonOffset(min_offset, scale, offset);
    return std::pair{scale, offset};
  };
  // A small positive offset is raised, and a negative scale with it goes to 0.
  CHECK(clamp(0.01f, -4.0f, 0.00005f) == std::pair{0.0f, 0.01f});
  CHECK(clamp(0.01f, 4.0f, 0.00005f) == std::pair{4.0f, 0.01f});
  // Offsets at or above the clamp, zero and negative ones stay.
  CHECK(clamp(0.01f, -4.0f, 0.02f) == std::pair{-4.0f, 0.02f});
  CHECK(clamp(0.01f, -4.0f, 0.01f) == std::pair{-4.0f, 0.01f});
  CHECK(clamp(0.01f, -4.0f, 0.0f) == std::pair{-4.0f, 0.0f});
  CHECK(clamp(0.01f, -4.0f, -0.00005f) == std::pair{-4.0f, -0.00005f});
  // A clamp of 0 changes nothing.
  CHECK(clamp(0.0f, -4.0f, 0.00005f) == std::pair{-4.0f, 0.00005f});
}

REX_TEST_CASE("The decal clamp reaches the D3D10 depth bias and is off by default",
              "[gpu][draw_state]") {
  using rex::xenos::Register;
  namespace draw_state = rex::gpu::draw_state;
  XenosOwner settings;
  CHECK(settings.depth_bias_decal_clamp.Get() == 0.0);
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  Write(*regs, mode);
  (*regs)[std::to_underlying(Register::PA_SU_POLY_OFFSET_FRONT_OFFSET)] =
      std::bit_cast<rex::u32>(1e-6f);
  const auto unclamped = draw_state::GetD3D10DepthBias(*regs, true);
  const auto clamped = draw_state::GetD3D10DepthBias(*regs, true, 1e-4f);
  CHECK(clamped.constant > unclamped.constant);
  CHECK(clamped.constant == draw_state::GetD3D10IntegerPolygonOffset(
                                regs->Get<reg::RB_DEPTH_INFO>().depth_format, 1e-4f));
}

REX_TEST_CASE("The D3D10 depth bias rounds the offset and converts the slope to pixels",
              "[gpu][draw_state]") {
  using rex::xenos::DepthRenderTargetFormat;
  using rex::xenos::Register;
  namespace draw_state = rex::gpu::draw_state;
  const auto make_regs = [](DepthRenderTargetFormat format, float offset) {
    auto regs = std::make_unique<RegisterFile>();
    reg::PA_SU_SC_MODE_CNTL mode{};
    mode.poly_offset_front_enable = 1;
    Write(*regs, mode);
    (*regs)[std::to_underlying(Register::PA_SU_POLY_OFFSET_FRONT_SCALE)] =
        std::bit_cast<rex::u32>(32.0f);
    (*regs)[std::to_underlying(Register::PA_SU_POLY_OFFSET_FRONT_OFFSET)] =
        std::bit_cast<rex::u32>(offset);
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_format = format;
    Write(*regs, depth_info);
    return regs;
  };

  auto regs = make_regs(DepthRenderTargetFormat::kD24S8, 1e-6f);
  draw_state::D3D10DepthBias bias = draw_state::GetD3D10DepthBias(*regs, true);
  CHECK(bias.constant ==
        draw_state::GetD3D10IntegerPolygonOffset(DepthRenderTargetFormat::kD24S8, 1e-6f));
  CHECK(bias.constant == 17);
  CHECK(bias.slope_scaled == 2.0f);

  regs = make_regs(DepthRenderTargetFormat::kD24FS8, 1e-6f);
  bias = draw_state::GetD3D10DepthBias(*regs, true);
  CHECK(bias.constant == 24);
  CHECK(bias.constant % 8 == 0);
  CHECK(bias.slope_scaled == 2.0f);

  regs = make_regs(DepthRenderTargetFormat::kD24S8, -1e-6f);
  CHECK(draw_state::GetD3D10DepthBias(*regs, true).constant == -17);

  // A culled front face takes the back registers.
  regs = make_regs(DepthRenderTargetFormat::kD24S8, 1e-6f);
  reg::PA_SU_SC_MODE_CNTL back{};
  back.cull_front = 1;
  back.poly_offset_front_enable = 1;
  back.poly_offset_back_enable = 1;
  Write(*regs, back);
  (*regs)[std::to_underlying(Register::PA_SU_POLY_OFFSET_BACK_SCALE)] =
      std::bit_cast<rex::u32>(16.0f);
  (*regs)[std::to_underlying(Register::PA_SU_POLY_OFFSET_BACK_OFFSET)] =
      std::bit_cast<rex::u32>(2e-6f);
  bias = draw_state::GetD3D10DepthBias(*regs, true);
  CHECK(bias.constant ==
        draw_state::GetD3D10IntegerPolygonOffset(DepthRenderTargetFormat::kD24S8, 2e-6f));
  CHECK(bias.slope_scaled == 1.0f);

  // A non-polygonal draw has no bias without poly_offset_para_enable.
  regs = make_regs(DepthRenderTargetFormat::kD24S8, 1e-6f);
  bias = draw_state::GetD3D10DepthBias(*regs, false);
  CHECK(bias.constant == 0);
  CHECK(bias.slope_scaled == 0.0f);
}

namespace {

namespace draw_state = rex::gpu::draw_state;
using rex::xenos::DepthRenderTargetFormat;
using rex::xenos::Register;

/** The arguments of GetHostViewport other than the settings and the registers. */
struct ViewportArgs {
  bool half_pixel_offset = true;
  rex::u32 scale_x = 1;
  rex::u32 scale_y = 1;
  bool origin_bottom_left = false;
  rex::u32 x_max = 8192;
  rex::u32 y_max = 8192;
  bool allow_reverse_z = true;
  reg::RB_DEPTHCONTROL depth_control{};
  bool convert_z_to_float24 = false;
  bool full_float24_in_0_to_1 = false;
  bool pixel_shader_writes_depth = false;
  rex::xenos::MSAASamples sample_positions = rex::xenos::MSAASamples::k1X;
};

struct ViewportBase {
  std::string name;
  std::unique_ptr<RegisterFile> regs;
  ViewportArgs args;
};

void SetFloat(RegisterFile& regs, Register index, float value) {
  regs[index] = std::bit_cast<rex::u32>(value);
}

std::unique_ptr<RegisterFile> MakeViewportRegisters(DepthRenderTargetFormat depth_format,
                                                    float z_scale, float z_offset) {
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_CL_VTE_CNTL vte{};
  vte.vport_x_scale_ena = 1;
  vte.vport_x_offset_ena = 1;
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  vte.vport_z_scale_ena = 1;
  vte.vport_z_offset_ena = 1;
  Write(*regs, vte);
  SetFloat(*regs, Register::PA_CL_VPORT_XSCALE, 640.0f);
  SetFloat(*regs, Register::PA_CL_VPORT_XOFFSET, 640.0f);
  SetFloat(*regs, Register::PA_CL_VPORT_YSCALE, -360.0f);
  SetFloat(*regs, Register::PA_CL_VPORT_YOFFSET, 360.0f);
  SetFloat(*regs, Register::PA_CL_VPORT_ZSCALE, z_scale);
  SetFloat(*regs, Register::PA_CL_VPORT_ZOFFSET, z_offset);
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.vtx_window_offset_enable = 1;
  Write(*regs, mode);
  reg::PA_SC_WINDOW_OFFSET window_offset{};
  window_offset.window_x_offset = 16;
  window_offset.window_y_offset = 8;
  Write(*regs, window_offset);
  reg::PA_SU_VTX_CNTL vtx{};
  vtx.pix_center = rex::xenos::PixelCenter::kD3DZero;
  Write(*regs, vtx);
  reg::PA_CL_CLIP_CNTL clip{};
  clip.dx_clip_space_def = 1;
  Write(*regs, clip);
  reg::RB_DEPTH_INFO depth_info{};
  depth_info.depth_format = depth_format;
  Write(*regs, depth_info);
  return regs;
}

/**
 * A: D24S8. B: D24FS8 with depth bounds that float24 rounds. C: a reversed depth range that the
 * host does not allow. D: 2x scaled 4x MSAA at Xenos positions, shifted onto sample 0.
 */
std::vector<ViewportBase> MakeViewportBases() {
  std::vector<ViewportBase> bases;
  ViewportArgs args;
  args.depth_control.z_enable = 1;
  bases.push_back({"A", MakeViewportRegisters(DepthRenderTargetFormat::kD24S8, 0.5f, 0.5f), args});
  ViewportArgs float24_args = args;
  float24_args.convert_z_to_float24 = true;
  float24_args.full_float24_in_0_to_1 = true;
  bases.push_back(
      {"B", MakeViewportRegisters(DepthRenderTargetFormat::kD24FS8, 0.3f, 0.1f), float24_args});
  ViewportArgs reversed_args = args;
  reversed_args.allow_reverse_z = false;
  bases.push_back(
      {"C", MakeViewportRegisters(DepthRenderTargetFormat::kD24S8, -1.0f, 1.0f), reversed_args});
  ViewportArgs xenos_samples_args = args;
  xenos_samples_args.scale_x = 2;
  xenos_samples_args.scale_y = 2;
  xenos_samples_args.sample_positions = rex::xenos::MSAASamples::k4X;
  auto xenos_samples_regs = MakeViewportRegisters(DepthRenderTargetFormat::kD24S8, 0.5f, 0.5f);
  SetFloat(*xenos_samples_regs, Register::PA_CL_VPORT_XOFFSET, 640.0f - 0.125f);
  SetFloat(*xenos_samples_regs, Register::PA_CL_VPORT_YOFFSET, 360.0f - 0.125f);
  bases.push_back({"D", std::move(xenos_samples_regs), xenos_samples_args});
  return bases;
}

draw_state::HostViewport ComputeViewport(rex::gpu::XenosSettings& settings,
                                         const RegisterFile& regs, const ViewportArgs& args) {
  if (!args.half_pixel_offset) {
    REQUIRE(settings.half_pixel_offset.Set(false));
  }
  draw_state::HostViewport viewport{};
  draw_state::GetHostViewport(settings, regs, args.scale_x, args.scale_y, args.origin_bottom_left,
                              args.x_max, args.y_max, args.allow_reverse_z, args.depth_control,
                              args.convert_z_to_float24, args.full_float24_in_0_to_1,
                              args.pixel_shader_writes_depth, viewport, args.sample_positions);
  if (!args.half_pixel_offset) {
    REQUIRE(settings.half_pixel_offset.Reset());
  }
  return viewport;
}

draw_state::HostViewportKey KeyOf(const RegisterFile& regs, const ViewportArgs& args) {
  return draw_state::MakeHostViewportKey(
      args.half_pixel_offset, regs, args.scale_x, args.scale_y, args.origin_bottom_left, args.x_max,
      args.y_max, args.allow_reverse_z, args.depth_control, args.convert_z_to_float24,
      args.full_float24_in_0_to_1, args.pixel_shader_writes_depth, args.sample_positions);
}

bool SameViewport(const draw_state::HostViewport& a, const draw_state::HostViewport& b) {
  using Bytes = std::array<std::byte, sizeof(draw_state::HostViewport)>;
  return std::bit_cast<Bytes>(a) == std::bit_cast<Bytes>(b);
}

constexpr size_t kKeyWords = 19;
static_assert(sizeof(draw_state::HostViewportKey) == kKeyWords * sizeof(rex::u32));
constexpr rex::u32 kKeyFlagCount = 9;
/** The guard band words before the flags, which matter only with the guard band. */
constexpr rex::u32 kGuardBandKeyWords = rex::u32{0b11} << (kKeyWords - 3);
constexpr rex::u32 kAllKeyParts =
    ((rex::u32{1} << (kKeyWords - 1 + kKeyFlagCount)) - 1) & ~kGuardBandKeyWords;

/** One bit for each key word before flags, then one for each flag bit. */
rex::u32 ChangedKeyParts(const draw_state::HostViewportKey& a,
                         const draw_state::HostViewportKey& b) {
  const auto words_a = std::bit_cast<std::array<rex::u32, kKeyWords>>(a);
  const auto words_b = std::bit_cast<std::array<rex::u32, kKeyWords>>(b);
  rex::u32 parts = 0;
  for (size_t i = 0; i + 1 < kKeyWords; ++i) {
    if (words_a[i] != words_b[i]) {
      parts |= rex::u32{1} << i;
    }
  }
  return parts | ((a.flags ^ b.flags) << (kKeyWords - 1));
}

struct Perturbation {
  std::string name;
  std::function<void(RegisterFile&, ViewportArgs&)> apply;
};

std::vector<Perturbation> ViewportPerturbations() {
  std::vector<Perturbation> perturbations;
  const std::pair<Register, const char*> registers[] = {
      {Register::PA_CL_CLIP_CNTL, "PA_CL_CLIP_CNTL"},
      {Register::PA_CL_VTE_CNTL, "PA_CL_VTE_CNTL"},
      {Register::PA_SU_SC_MODE_CNTL, "PA_SU_SC_MODE_CNTL"},
      {Register::PA_SU_VTX_CNTL, "PA_SU_VTX_CNTL"},
      {Register::PA_SC_WINDOW_OFFSET, "PA_SC_WINDOW_OFFSET"},
      {Register::PA_CL_VPORT_XSCALE, "PA_CL_VPORT_XSCALE"},
      {Register::PA_CL_VPORT_XOFFSET, "PA_CL_VPORT_XOFFSET"},
      {Register::PA_CL_VPORT_YSCALE, "PA_CL_VPORT_YSCALE"},
      {Register::PA_CL_VPORT_YOFFSET, "PA_CL_VPORT_YOFFSET"},
      {Register::PA_CL_VPORT_ZSCALE, "PA_CL_VPORT_ZSCALE"},
      {Register::PA_CL_VPORT_ZOFFSET, "PA_CL_VPORT_ZOFFSET"},
      {Register::RB_DEPTH_INFO, "RB_DEPTH_INFO"},
  };
  for (const auto& [index, name] : registers) {
    for (rex::u32 bit = 0; bit < 32; ++bit) {
      perturbations.push_back(
          {std::string(name) + " bit " + std::to_string(bit),
           [index, bit](RegisterFile& regs, ViewportArgs&) { regs[index] ^= rex::u32{1} << bit; }});
    }
  }
  for (rex::u32 bit = 0; bit < 32; ++bit) {
    perturbations.push_back({"normalized depth control bit " + std::to_string(bit),
                             [bit](RegisterFile&, ViewportArgs& args) {
                               args.depth_control.value ^= rex::u32{1} << bit;
                             }});
  }
  const std::pair<const char*, std::function<void(ViewportArgs&)>> arguments[] = {
      {"half_pixel_offset", [](ViewportArgs& a) { a.half_pixel_offset = !a.half_pixel_offset; }},
      {"scale x 2", [](ViewportArgs& a) { a.scale_x = 2; }},
      {"scale y 2", [](ViewportArgs& a) { a.scale_y = 2; }},
      {"origin_bottom_left", [](ViewportArgs& a) { a.origin_bottom_left = !a.origin_bottom_left; }},
      {"x_max 512", [](ViewportArgs& a) { a.x_max = 512; }},
      {"y_max 512", [](ViewportArgs& a) { a.y_max = 512; }},
      {"allow_reverse_z", [](ViewportArgs& a) { a.allow_reverse_z = !a.allow_reverse_z; }},
      {"convert_z_to_float24",
       [](ViewportArgs& a) { a.convert_z_to_float24 = !a.convert_z_to_float24; }},
      {"full_float24_in_0_to_1",
       [](ViewportArgs& a) { a.full_float24_in_0_to_1 = !a.full_float24_in_0_to_1; }},
      {"pixel_shader_writes_depth",
       [](ViewportArgs& a) { a.pixel_shader_writes_depth = !a.pixel_shader_writes_depth; }},
      {"sample positions off",
       [](ViewportArgs& a) { a.sample_positions = rex::xenos::MSAASamples::k1X; }},
      {"sample positions 2x",
       [](ViewportArgs& a) { a.sample_positions = rex::xenos::MSAASamples::k2X; }},
      {"sample positions 4x",
       [](ViewportArgs& a) { a.sample_positions = rex::xenos::MSAASamples::k4X; }},
  };
  for (const auto& [name, change] : arguments) {
    perturbations.push_back({name, [change](RegisterFile&, ViewportArgs& args) { change(args); }});
  }
  return perturbations;
}

struct PerturbedViewport {
  bool viewport_changed;
  bool key_changed;
};

PerturbedViewport Perturb(rex::gpu::XenosSettings& settings, const ViewportBase& base,
                          const std::function<void(RegisterFile&, ViewportArgs&)>& apply) {
  auto regs = std::make_unique<RegisterFile>(*base.regs);
  ViewportArgs args = base.args;
  apply(*regs, args);
  return {!SameViewport(ComputeViewport(settings, *base.regs, base.args),
                        ComputeViewport(settings, *regs, args)),
          !(KeyOf(*base.regs, base.args) == KeyOf(*regs, args))};
}

}  // namespace

namespace {

rex::gpu::draw_state::InterlockPixelShaderSpecialization SpecializeInterlock(
    const RegisterFile& regs, rex::u32 shader_writes_color_targets = 0) {
  return rex::gpu::draw_state::GetInterlockPixelShaderSpecialization(
      regs, rex::gpu::draw_state::GetNormalizedDepthControl(regs),
      rex::gpu::draw_state::GetNormalizedColorMask(regs, shader_writes_color_targets));
}

bool IsInterlockDepthStencilDisabled(const RegisterFile& regs) {
  return SpecializeInterlock(regs).depth_stencil_disabled;
}

}  // namespace

REX_TEST_CASE(
    "An interlock pixel shader is specialized without depth and stencil only when both "
    "are off",
    "[gpu]") {
  CHECK_FALSE(IsInterlockDepthStencilDisabled(*MakeDraw(CompareFunction::kLess, true, false)));
  CHECK_FALSE(IsInterlockDepthStencilDisabled(*MakeDraw(CompareFunction::kLess, false, true)));
  CHECK_FALSE(IsInterlockDepthStencilDisabled(*MakeDraw(CompareFunction::kLess, true, true)));
  CHECK(IsInterlockDepthStencilDisabled(*MakeDraw(CompareFunction::kLess, false, false)));

  // A copy does not use depth and stencil whatever RB_DEPTHCONTROL says.
  auto copy = MakeDraw(CompareFunction::kLess, true, true);
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = EDRAMMode::kCopy;
  Write(*copy, mode);
  CHECK(IsInterlockDepthStencilDisabled(*copy));

  // A depth test that always passes and does not write is normalized to off.
  auto always = MakeDraw(CompareFunction::kAlways, true, false);
  CHECK(IsInterlockDepthStencilDisabled(*always));
  reg::RB_DEPTHCONTROL depth = always->Get<reg::RB_DEPTHCONTROL>();
  depth.z_write_enable = 1;
  Write(*always, depth);
  CHECK_FALSE(IsInterlockDepthStencilDisabled(*always));
}

REX_TEST_CASE("An interlock pixel shader is specialized for the guest MSAA sample count", "[gpu]") {
  using rex::xenos::MSAASamples;
  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  for (MSAASamples samples : {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X}) {
    reg::RB_SURFACE_INFO surface = regs->Get<reg::RB_SURFACE_INFO>();
    surface.msaa_samples = samples;
    Write(*regs, surface);
    CHECK(SpecializeInterlock(*regs).msaa_samples == samples);
  }
  // Register value 3 is not a sample count.
  reg::RB_SURFACE_INFO surface = regs->Get<reg::RB_SURFACE_INFO>();
  surface.msaa_samples = static_cast<MSAASamples>(3);
  Write(*regs, surface);
  CHECK_FALSE(SpecializeInterlock(*regs).msaa_samples.has_value());
}

REX_TEST_CASE(
    "An interlock pixel shader is specialized for the formats of the written render "
    "targets",
    "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  const ColorRenderTargetFormat formats[] = {
      ColorRenderTargetFormat::k_8_8_8_8, ColorRenderTargetFormat::k_16_16_16_16_FLOAT,
      ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10, ColorRenderTargetFormat::k_32_FLOAT};
  for (rex::u32 i = 0; i < 4; ++i) {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = formats[i];
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[i]] = color_info.value;
  }
  // RT1 writes no component.
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = 0xFF0F;

  const auto specialization = SpecializeInterlock(*regs, 0b1011);
  CHECK(specialization.color_formats[0] == formats[0]);
  CHECK_FALSE(specialization.color_formats[1].has_value());
  // The shader does not write RT2.
  CHECK_FALSE(specialization.color_formats[2].has_value());
  CHECK(specialization.color_formats[3] == formats[3]);

  // An invalid format never has a fixed format, whatever the mask says.
  reg::RB_COLOR_INFO invalid{};
  invalid.color_format = static_cast<ColorRenderTargetFormat>(9);
  (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = invalid.value;
  CHECK_FALSE(rex::gpu::draw_state::GetInterlockPixelShaderSpecialization(
                  *regs, rex::gpu::draw_state::GetNormalizedDepthControl(*regs), 0xF)
                  .color_formats[0]
                  .has_value());

  // A copy writes no render target.
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = EDRAMMode::kCopy;
  Write(*regs, mode);
  for (const auto& format : SpecializeInterlock(*regs, 0b1111).color_formats) {
    CHECK_FALSE(format.has_value());
  }
}

REX_TEST_CASE(
    "An interlock pixel shader is specialized without blending only when no written "
    "render target blends",
    "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = 0xFFFF;
  for (rex::u32 i = 0; i < 4; ++i) {
    SetColorBlend(*regs, i, BlendFactor::kOne, BlendFactor::kZero);
  }
  CHECK(SpecializeInterlock(*regs, 0b0011).no_blend);
  // No render target written.
  CHECK(SpecializeInterlock(*regs, 0).no_blend);

  // An unwritten render target, or one with no written component, does not count.
  SetColorBlend(*regs, 2, BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha);
  CHECK(SpecializeInterlock(*regs, 0b0011).no_blend);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0111).no_blend);
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = 0xF0FF;
  CHECK(SpecializeInterlock(*regs, 0b0111).no_blend);

  // MIN with ONE and ZERO is not ADD.
  SetColorBlend(*regs, 1, BlendFactor::kOne, BlendFactor::kZero, BlendOp::kMin);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0011).no_blend);
  // Nor is an alpha blend.
  SetColorBlend(*regs, 1, BlendFactor::kOne, BlendFactor::kZero);
  reg::RB_BLENDCONTROL blend =
      regs->Get<reg::RB_BLENDCONTROL>(reg::RB_BLENDCONTROL::kRTRegisterIndices[1]);
  blend.alpha_destblend = BlendFactor::kOne;
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[1]] = blend.value;
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0011).no_blend);

  // A blending RT3 counts.
  SetColorBlend(*regs, 1, BlendFactor::kOne, BlendFactor::kZero);
  SetColorBlend(*regs, 3, BlendFactor::kOne, BlendFactor::kOne);
  CHECK(SpecializeInterlock(*regs, 0b0011).no_blend);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b1011).no_blend);

  // Bits outside kBlendControlFactorsOpsMask do not count.
  const auto rt0_blend = reg::RB_BLENDCONTROL::kRTRegisterIndices[0];
  (*regs)[rt0_blend] = rex::gpu::draw_state::kBlendControlNoBlend | 0xE000E000;
  CHECK(SpecializeInterlock(*regs, 0b0001).no_blend);
  (*regs)[rt0_blend] = rex::gpu::draw_state::kBlendControlNoBlend | 0x00000100;
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0001).no_blend);
}

REX_TEST_CASE("The host viewport key changes whenever an input changes the viewport",
              "[gpu][draw_state]") {
  XenosOwner settings;
  REQUIRE(settings.half_pixel_offset.Get());
  const auto bases = MakeViewportBases();
  const auto perturbations = ViewportPerturbations();
  auto regs = std::make_unique<RegisterFile>();
  rex::u32 parts_that_matter = 0;
  for (const auto& base : bases) {
    const auto base_viewport = ComputeViewport(settings, *base.regs, base.args);
    const auto base_key = KeyOf(*base.regs, base.args);
    for (const auto& perturbation : perturbations) {
      *regs = *base.regs;
      ViewportArgs args = base.args;
      perturbation.apply(*regs, args);
      if (SameViewport(ComputeViewport(settings, *regs, args), base_viewport)) {
        continue;
      }
      const auto key = KeyOf(*regs, args);
      CAPTURE(base.name, perturbation.name);
      CHECK_FALSE(key == base_key);
      parts_that_matter |= ChangedKeyParts(base_key, key);
    }
  }
  // Every key field and flag changes the viewport in some base, so none can be dropped.
  CHECK(parts_that_matter == kAllKeyParts);
}

REX_TEST_CASE("The host viewport key holds the depth format and the half pixel offset",
              "[gpu][draw_state]") {
  XenosOwner settings;
  const auto bases = MakeViewportBases();
  const ViewportBase& d24s8 = bases[0];
  const ViewportBase& d24fs8 = bases[1];
  const ViewportBase& reversed = bases[2];
  const auto depth_format = [](RegisterFile& regs, ViewportArgs&) {
    reg::RB_DEPTH_INFO depth_info = regs.Get<reg::RB_DEPTH_INFO>();
    depth_info.depth_format = DepthRenderTargetFormat::kD24S8;
    Write(regs, depth_info);
  };
  const std::pair<const ViewportBase*, Perturbation> guards[] = {
      {&d24fs8, {"D24FS8 to D24S8", depth_format}},
      {&d24s8,
       {"half_pixel_offset off",
        [](RegisterFile&, ViewportArgs& a) { a.half_pixel_offset = false; }}},
      {&d24fs8,
       {"convert_z_to_float24 off",
        [](RegisterFile&, ViewportArgs& a) { a.convert_z_to_float24 = false; }}},
      {&d24fs8,
       {"full_float24_in_0_to_1 off",
        [](RegisterFile&, ViewportArgs& a) { a.full_float24_in_0_to_1 = false; }}},
      {&reversed,
       {"allow_reverse_z on", [](RegisterFile&, ViewportArgs& a) { a.allow_reverse_z = true; }}},
  };
  for (const auto& [base, guard] : guards) {
    CAPTURE(base->name, guard.name);
    const PerturbedViewport result = Perturb(settings, *base, guard.apply);
    CHECK(result.viewport_changed);
    CHECK(result.key_changed);
  }
}

REX_TEST_CASE("A depth base change keeps the host viewport key", "[gpu][draw_state]") {
  XenosOwner settings;
  const auto bases = MakeViewportBases();
  for (rex::u32 bit = 0; bit < 12; ++bit) {
    CAPTURE(bit);
    const PerturbedViewport result =
        Perturb(settings, bases[0], [bit](RegisterFile& regs, ViewportArgs&) {
          regs[Register::RB_DEPTH_INFO] ^= rex::u32{1} << bit;
        });
    CHECK_FALSE(result.viewport_changed);
    CHECK_FALSE(result.key_changed);
  }
  // Only z_enable of the depth control is read.
  reg::RB_DEPTHCONTROL z_enable{};
  z_enable.z_enable = 1;
  for (rex::u32 bit = 0; bit < 32; ++bit) {
    if ((rex::u32{1} << bit) == z_enable.value) {
      continue;
    }
    CAPTURE(bit);
    const PerturbedViewport result =
        Perturb(settings, bases[1], [bit](RegisterFile&, ViewportArgs& args) {
          args.depth_control.value ^= rex::u32{1} << bit;
        });
    CHECK_FALSE(result.viewport_changed);
    CHECK_FALSE(result.key_changed);
  }
}

REX_TEST_CASE("A host viewport cache hit is bit-identical to a recomputation",
              "[gpu][draw_state]") {
  XenosOwner settings;
  auto regs = MakeViewportRegisters(DepthRenderTargetFormat::kD24S8, 0.5f, 0.5f);
  ViewportArgs args;
  args.depth_control.z_enable = 1;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(0x5EED);
  const auto pick = [&random](rex::u32 count) {
    return std::uniform_int_distribution<rex::u32>(0, count - 1)(random);
  };
  const float z_scales[] = {0.5f, 0.3f, -1.0f};
  const float z_offsets[] = {0.5f, 0.1f, 1.0f};
  draw_state::HostViewportCache cache;
  rex::u32 recomputes = 0;
  rex::u32 key_changes = 0;
  draw_state::HostViewportKey previous_key{};
  for (rex::u32 i = 0; i < 2000; ++i) {
    // Change at most one input, so consecutive keys often repeat.
    switch (pick(16)) {
      case 0: {
        reg::RB_DEPTH_INFO depth_info = regs->Get<reg::RB_DEPTH_INFO>();
        depth_info.depth_format =
            pick(2) ? DepthRenderTargetFormat::kD24FS8 : DepthRenderTargetFormat::kD24S8;
        Write(*regs, depth_info);
        break;
      }
      case 1:
        SetFloat(*regs, Register::PA_CL_VPORT_ZSCALE, z_scales[pick(3)]);
        break;
      case 2:
        SetFloat(*regs, Register::PA_CL_VPORT_ZOFFSET, z_offsets[pick(3)]);
        break;
      case 3: {
        reg::PA_SC_WINDOW_OFFSET window_offset{};
        window_offset.window_x_offset = pick(2) ? 16 : -608;
        window_offset.window_y_offset = 8;
        Write(*regs, window_offset);
        break;
      }
      case 4: {
        reg::PA_SU_VTX_CNTL vtx{};
        vtx.pix_center =
            pick(2) ? rex::xenos::PixelCenter::kD3DZero : rex::xenos::PixelCenter::kOGLHalf;
        Write(*regs, vtx);
        break;
      }
      case 5:
        args.half_pixel_offset = pick(2) != 0;
        REQUIRE(settings.half_pixel_offset.Set(args.half_pixel_offset));
        break;
      case 6:
        args.origin_bottom_left = pick(2) != 0;
        break;
      case 7:
        args.allow_reverse_z = pick(2) != 0;
        break;
      case 8:
        args.depth_control.z_enable = pick(2);
        break;
      case 9:
        args.convert_z_to_float24 = pick(2) != 0;
        break;
      case 10:
        args.full_float24_in_0_to_1 = pick(2) != 0;
        break;
      case 11:
        args.pixel_shader_writes_depth = pick(2) != 0;
        break;
      case 12:
        args.sample_positions = static_cast<rex::xenos::MSAASamples>(pick(3));
        break;
      default:
        break;
    }
    CAPTURE(i);
    draw_state::HostViewport cached{};
    if (cache.Get(settings, *regs, args.scale_x, args.scale_y, args.origin_bottom_left, args.x_max,
                  args.y_max, args.allow_reverse_z, args.depth_control, args.convert_z_to_float24,
                  args.full_float24_in_0_to_1, args.pixel_shader_writes_depth, cached,
                  args.sample_positions)) {
      ++recomputes;
    }
    // The setting holds args.half_pixel_offset already.
    draw_state::HostViewport fresh{};
    draw_state::GetHostViewport(
        settings, *regs, args.scale_x, args.scale_y, args.origin_bottom_left, args.x_max,
        args.y_max, args.allow_reverse_z, args.depth_control, args.convert_z_to_float24,
        args.full_float24_in_0_to_1, args.pixel_shader_writes_depth, fresh, args.sample_positions);
    CHECK(SameViewport(cached, fresh));
    const auto key = KeyOf(*regs, args);
    if (i != 0 && !(key == previous_key)) {
      ++key_changes;
    }
    previous_key = key;
  }
  REQUIRE(settings.half_pixel_offset.Reset());
  CHECK(key_changes > 100);
  CHECK(recomputes == key_changes + 1);
}

REX_TEST_CASE("Invalidating the host viewport cache computes the viewport again",
              "[gpu][draw_state]") {
  XenosOwner settings;
  const auto regs = MakeViewportRegisters(DepthRenderTargetFormat::kD24S8, 0.5f, 0.5f);
  reg::RB_DEPTHCONTROL depth_control{};
  depth_control.z_enable = 1;
  draw_state::HostViewportCache cache;
  const auto get = [&](draw_state::HostViewport& viewport) {
    return cache.Get(settings, *regs, 1, 1, false, 8192, 8192, true, depth_control, false, false,
                     false, viewport);
  };
  draw_state::HostViewport first{};
  draw_state::HostViewport second{};
  draw_state::HostViewport third{};
  CHECK(get(first));
  CHECK_FALSE(get(second));
  cache.Invalidate();
  CHECK(get(third));
  CHECK(SameViewport(first, second));
  CHECK(SameViewport(first, third));
}

REX_TEST_CASE("Volume resolve slices are spaced by the surface slice size", "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetResolveCopyDestSliceHeight;
  reg::RB_COPY_DEST_INFO volume{};
  volume.copy_dest_array = 1;
  reg::RB_COPY_DEST_PITCH pitch{};
  pitch.copy_dest_pitch = 64;
  pitch.copy_dest_height = 40;
  CHECK(GetResolveCopyDestSliceHeight(volume, pitch, 64 * 64) == 64);
  CHECK(GetResolveCopyDestSliceHeight(volume, pitch, 0) == 40);
  reg::RB_COPY_DEST_INFO flat{};
  CHECK(GetResolveCopyDestSliceHeight(flat, pitch, 64 * 64) == 40);
  reg::RB_COPY_DEST_PITCH no_pitch{};
  no_pitch.copy_dest_height = 40;
  CHECK(GetResolveCopyDestSliceHeight(volume, no_pitch, 64 * 64) == 40);
}

REX_TEST_CASE("A volume resolve takes its slice height from the surface slice size",
              "[gpu][draw_state]") {
  // A destination rectangle 48 rows down a 64 row level leaves copy_dest_height at 16.
  const auto from_slice = ResolveVolumeDest(16, 64 * 64);
  const auto from_level = ResolveVolumeDest(64, 0);
  CHECK(from_slice.first == 2);
  CHECK(from_slice == from_level);
  const auto from_height = ResolveVolumeDest(16, 0);
  CHECK(from_height.first == 1);
  CHECK(from_height.second != from_level.second);
}

REX_TEST_CASE("A resolve to an 8-bit alias format resolves to the format it aliases",
              "[gpu][draw_state][texture_format]") {
  using rex::xenos::TextureFormat;
  for (auto [alias, base] : {std::pair(TextureFormat::k_8_A, TextureFormat::k_8),
                             std::pair(TextureFormat::k_8_B, TextureFormat::k_8),
                             std::pair(TextureFormat::k_8_8_8_8_A, TextureFormat::k_8_8_8_8)}) {
    CAPTURE(alias);
    const auto from_alias = Resolve(alias, 96, kCopyDestBase);
    const auto from_base = Resolve(base, 96, kCopyDestBase);
    CHECK(TextureFormat(from_alias.copy_dest_info.copy_dest_format) == base);
    CHECK(from_alias.copy_dest_info.value == from_base.copy_dest_info.value);
    CHECK(from_alias.copy_dest_extent_start == from_base.copy_dest_extent_start);
    CHECK(from_alias.copy_dest_extent_length == from_base.copy_dest_extent_length);
  }
}

REX_TEST_CASE("Interlock blending treats the invalid blend operations as ADD",
              "[gpu][draw_state][blend]") {
  using rex::gpu::draw_state::GetInterlockBlendFactorsOps;
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  for (rex::u32 color_op = 0; color_op < 8; ++color_op) {
    for (rex::u32 alpha_op = 0; alpha_op < 8; ++alpha_op) {
      CAPTURE(color_op, alpha_op);
      reg::RB_BLENDCONTROL blend{};
      blend.color_srcblend = BlendFactor::kSrcAlpha;
      blend.color_comb_fcn = static_cast<BlendOp>(color_op);
      blend.color_destblend = BlendFactor::kOneMinusSrcAlpha;
      blend.alpha_srcblend = BlendFactor::kOne;
      blend.alpha_comb_fcn = static_cast<BlendOp>(alpha_op);
      blend.alpha_destblend = BlendFactor::kDstAlpha;
      blend.pad_13 = 0b111;
      blend.pad_29 = 0b111;
      reg::RB_BLENDCONTROL result{};
      result.value = GetInterlockBlendFactorsOps(blend.value);
      CHECK(rex::u32(result.color_comb_fcn) == (color_op <= 4 ? color_op : 0));
      CHECK(rex::u32(result.alpha_comb_fcn) == (alpha_op <= 4 ? alpha_op : 0));
      // The factors are kept and the padding is dropped.
      CHECK(result.color_srcblend == BlendFactor::kSrcAlpha);
      CHECK(result.color_destblend == BlendFactor::kOneMinusSrcAlpha);
      CHECK(result.alpha_srcblend == BlendFactor::kOne);
      CHECK(result.alpha_destblend == BlendFactor::kDstAlpha);
      CHECK(result.pad_13 == 0);
      CHECK(result.pad_29 == 0);
    }
  }
  // An invalid operation with ONE and ZERO becomes no blending.
  CHECK(GetInterlockBlendFactorsOps(0x00010001 | (6 << 5) | (7 << 21)) ==
        rex::gpu::draw_state::kBlendControlNoBlend);
}

REX_TEST_CASE("Xenos sample positions change only a scaled viewport shifted onto a sample",
              "[gpu][draw_state][sample_positions]") {
  XenosOwner settings;
  const auto bases = MakeViewportBases();
  const ViewportBase& shifted = bases[3];
  REQUIRE(shifted.name == "D");
  ViewportArgs standard_args = shifted.args;
  standard_args.sample_positions = rex::xenos::MSAASamples::k1X;
  const auto standard = ComputeViewport(settings, *shifted.regs, standard_args);
  const auto xenos = ComputeViewport(settings, *shifted.regs, shifted.args);
  // The rectangle is the same, only the sub-pixel offset differs.
  for (rex::u32 i = 0; i < 2; ++i) {
    CAPTURE(i);
    CHECK(xenos.xy_offset[i] == standard.xy_offset[i]);
    CHECK(xenos.xy_extent[i] == standard.xy_extent[i]);
    CHECK(xenos.ndc_scale[i] == standard.ndc_scale[i]);
    // 1/16 of a guest pixel back, half of the -1/8 shift at 2x scale, in NDC of the unscaled
    // extent.
    const float unscaled_extent = static_cast<float>(xenos.xy_extent[i]) / 2.0f;
    CHECK(xenos.ndc_offset[i] - standard.ndc_offset[i] ==
          Catch::Approx(0.0625f * 2.0f / unscaled_extent).margin(1e-6));
  }
  CHECK_FALSE(KeyOf(*shifted.regs, shifted.args) == KeyOf(*shifted.regs, standard_args));

  // Unscaled, or without the shift, the Xenos positions leave the viewport as is.
  for (const auto& base : bases) {
    if (base.name == "D") {
      continue;
    }
    CAPTURE(base.name);
    ViewportArgs args = base.args;
    args.sample_positions = rex::xenos::MSAASamples::k4X;
    CHECK(SameViewport(ComputeViewport(settings, *base.regs, base.args),
                       ComputeViewport(settings, *base.regs, args)));
    args.scale_x = 2;
    args.scale_y = 2;
    ViewportArgs scaled_standard = base.args;
    scaled_standard.scale_x = 2;
    scaled_standard.scale_y = 2;
    CHECK(SameViewport(ComputeViewport(settings, *base.regs, scaled_standard),
                       ComputeViewport(settings, *base.regs, args)));
  }
}

namespace {

std::unique_ptr<RegisterFile> MakeTessellationRegisters(rex::xenos::TessellationMode mode,
                                                        float min_level, float max_level) {
  auto regs = std::make_unique<RegisterFile>();
  reg::VGT_HOS_CNTL hos_cntl = {};
  hos_cntl.tess_mode = mode;
  Write(*regs, hos_cntl);
  (*regs)[rex::xenos::Register::VGT_HOS_MIN_TESS_LEVEL] = std::bit_cast<rex::u32>(min_level);
  (*regs)[rex::xenos::Register::VGT_HOS_MAX_TESS_LEVEL] = std::bit_cast<rex::u32>(max_level);
  return regs;
}

}  // namespace

REX_TEST_CASE("the host tessellation factor range is the guest level range plus one",
              "[gpu][draw_state][tessellation]") {
  for (rex::xenos::TessellationMode mode :
       {rex::xenos::TessellationMode::kContinuous, rex::xenos::TessellationMode::kAdaptive}) {
    CAPTURE(static_cast<int>(mode));
    auto regs = MakeTessellationRegisters(mode, 2.25f, 7.5f);
    const auto range = rex::gpu::draw_state::GetHostTessellationFactorRange(*regs);
    CHECK(range.min == 3.25f);
    CHECK(range.max == 8.5f);
  }
}

namespace {

// Host segment counts: integer partitioning rounds up, fractional even rounds up to even.
float IntegerSegments(float factor) {
  return std::ceil(std::max(factor, 1.0f));
}
float FractionalEvenSegments(float factor) {
  return 2.0f * std::ceil(std::max(factor, 2.0f) / 2.0f);
}

}  // namespace

REX_TEST_CASE("the discrete tessellation factor truncates the guest level",
              "[gpu][draw_state][tessellation]") {
  using rex::gpu::draw_state::GetDiscreteTessellationFactor;
  // Level 3 subdivides each edge with 3 points into 4 segments.
  CHECK(GetDiscreteTessellationFactor(3.0f) == 4.0f);
  CHECK(GetDiscreteTessellationFactor(3.5f) == 4.0f);
  CHECK(GetDiscreteTessellationFactor(3.99f) == 4.0f);
  CHECK(GetDiscreteTessellationFactor(1.0f) == 2.0f);
  CHECK(GetDiscreteTessellationFactor(14.0f) == 15.0f);
  CHECK(GetDiscreteTessellationFactor(0.5f) == 1.0f);
  CHECK(GetDiscreteTessellationFactor(0.0f) == 1.0f);
  CHECK(GetDiscreteTessellationFactor(-2.5f) == 1.0f);
  CHECK(GetDiscreteTessellationFactor(std::numeric_limits<float>::quiet_NaN()) == 1.0f);
}

REX_TEST_CASE("discrete tessellation gives one more segment than the truncated level",
              "[gpu][draw_state][tessellation]") {
  // NOLINTNEXTLINE(bugprone-float-loop-counter): any levels do
  for (float level = 1.0f; level <= 14.0f; level += 0.1f) {
    CAPTURE(level);
    auto regs = MakeTessellationRegisters(rex::xenos::TessellationMode::kDiscrete, 1.0f, level);
    const auto range = rex::gpu::draw_state::GetHostTessellationFactorRange(*regs);
    CHECK(range.max == std::trunc(range.max));
    CHECK(IntegerSegments(range.max) == std::trunc(level) + 1.0f);
    // The minimum only clamps per-edge factors and stays as is.
    CHECK(range.min == 2.0f);
  }
}

REX_TEST_CASE("continuous tessellation adds segments only after odd levels",
              "[gpu][draw_state][tessellation]") {
  auto segments = [](float level) {
    auto regs = MakeTessellationRegisters(rex::xenos::TessellationMode::kContinuous, 1.0f, level);
    return FractionalEvenSegments(rex::gpu::draw_state::GetHostTessellationFactorRange(*regs).max);
  };
  // 3 points give 4 segments, (3, 5] gives 6, 5 is 6 equal segments.
  CHECK(segments(1.0f) == 2.0f);
  CHECK(segments(3.0f) == 4.0f);
  CHECK(segments(3.1f) == 6.0f);
  CHECK(segments(4.5f) == 6.0f);
  CHECK(segments(5.0f) == 6.0f);
  CHECK(segments(5.25f) == 8.0f);
  CHECK(segments(15.0f) == 16.0f);
  // The fractional level is kept for the fractional partitioning.
  auto regs = MakeTessellationRegisters(rex::xenos::TessellationMode::kContinuous, 1.0f, 3.5f);
  CHECK(rex::gpu::draw_state::GetHostTessellationFactorRange(*regs).max == 4.5f);
}

REX_TEST_CASE("A null copy command resolves only its clear", "[gpu][draw_state]") {
  reg::RB_COPY_CONTROL copy_control{};
  copy_control.copy_command = rex::xenos::CopyCommand::kNull;
  copy_control.color_clear_enable = 1;
  const rex::gpu::draw_state::ResolveRequest info =
      Resolve(rex::xenos::TextureFormat::k_8_8_8_8, 0, kCopyDestBase, copy_control);
  CHECK(info.rb_copy_control.color_clear_enable == 1);
  CHECK(info.copy_dest_extent_length == 0);
}

REX_TEST_CASE("A raw copy command copies the bits to any format of the same size",
              "[gpu][draw_state]") {
  using rex::xenos::ColorFormat;
  using rex::xenos::ColorRenderTargetFormat;
  using rex::xenos::CopyCommand;
  using rex::xenos::CopySampleSelect;
  using Index = rex::gpu::draw_state::ResolveCopyShaderIndex;
  const auto pick = [](CopyCommand command, ColorRenderTargetFormat source, ColorFormat dest,
                       CopySampleSelect samples = CopySampleSelect::k0, rex::i32 exp_bias = 0) {
    rex::gpu::draw_state::ResolveRequest request{};
    request.rb_copy_control.copy_command = command;
    request.color_edram_info.format = std::to_underlying(source);
    request.color_edram_info.format_is_64bpp = rex::xenos::IsColorRenderTargetFormat64bpp(source);
    request.copy_dest_info.copy_dest_format = dest;
    request.copy_dest_info.copy_dest_exp_bias = exp_bias;
    request.copy_dest_coordinate_info.copy_sample_select = samples;
    rex::gpu::draw_state::ResolveCopyShaderConstants constants;
    rex::u32 group_count_x, group_count_y;
    return request.GetCopyShader(1, 1, constants, group_count_x, group_count_y);
  };
  // 1.0 of 16 bits fixed is 0x0400 in both, and 0xFFFF after a conversion.
  constexpr ColorRenderTargetFormat kFixed = ColorRenderTargetFormat::k_16_16_16_16;
  CHECK(pick(CopyCommand::kRaw, kFixed, ColorFormat::k_16_16_16_16) == Index::kFast64bpp1x2xMSAA);
  CHECK(pick(CopyCommand::kConvert, kFixed, ColorFormat::k_16_16_16_16) == Index::kFull64bpp);
  CHECK(pick(CopyCommand::kRaw, kFixed, ColorFormat::k_16_16_16_16, CopySampleSelect::k1, 3) ==
        Index::kFast64bpp1x2xMSAA);
  CHECK(pick(CopyCommand::kRaw, ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
             ColorFormat::k_2_10_10_10) == Index::kFast32bpp1x2xMSAA);
  // Samples to average, or pixels of another size, have no bits to copy.
  CHECK(pick(CopyCommand::kRaw, kFixed, ColorFormat::k_16_16_16_16, CopySampleSelect::k01) ==
        Index::kFull64bpp);
  CHECK(pick(CopyCommand::kRaw, kFixed, ColorFormat::k_16_16) == Index::kFull32bpp);
}

REX_TEST_CASE("A comparing copy command addresses the destination in blocks", "[gpu][draw_state]") {
  using rex::xenos::TextureFormat;
  reg::RB_COPY_CONTROL copy_control{};
  copy_control.copy_command = rex::xenos::CopyCommand::kConstantOne;
  for (rex::u32 scale = 1; scale <= 2; ++scale) {
    const rex::gpu::draw_state::ResolveRequest info =
        Resolve(TextureFormat::k_DXT3A_AS_1_1_1_1, 160, kCopyDestBase, copy_control, scale);
    // 8 bytes for each 4x4 pixels, 32x32 blocks to a period.
    CHECK(info.copy_dest_base ==
          kCopyDestBase + rex::u32(rex::xenos::GetTiledOffset2D(32, 0, 1024, 3)));
    CHECK(info.copy_dest_coordinate_info.offset_x_div_8 == 4);
    CHECK(info.copy_dest_coordinate_info.offset_y_div_8 == 0);
    CHECK(info.copy_dest_extent_length != 0);
    CHECK(info.GetCopyDestPixelSizeLog2() == 3);
    rex::gpu::draw_state::ResolveCopyShaderConstants constants;
    rex::u32 group_count_x, group_count_y;
    CHECK(info.GetCopyShader(scale, scale, constants, group_count_x, group_count_y) ==
          rex::gpu::draw_state::ResolveCopyShaderIndex::kCompare);
    CHECK(group_count_x == 1);
    CHECK(group_count_y == 4);
  }
}

REX_TEST_CASE("A comparing copy to an unsupported destination still clears", "[gpu][draw_state]") {
  reg::RB_COPY_CONTROL copy_control{};
  copy_control.copy_command = rex::xenos::CopyCommand::kConstantOne;
  copy_control.color_clear_enable = 1;
  const rex::gpu::draw_state::ResolveRequest info =
      Resolve(rex::xenos::TextureFormat::k_8_8_8_8, 0, kCopyDestBase, copy_control);
  CHECK(info.IsClearingColor());
  CHECK(info.copy_dest_extent_length == 0);
}

REX_TEST_CASE("A null copy command ignores a destination format it does not write",
              "[gpu][draw_state]") {
  reg::RB_COPY_CONTROL copy_control{};
  copy_control.copy_command = rex::xenos::CopyCommand::kNull;
  copy_control.depth_clear_enable = 1;
  const rex::gpu::draw_state::ResolveRequest info =
      Resolve(rex::xenos::TextureFormat::k_DXT1, 0, kCopyDestBase, copy_control);
  CHECK(info.rb_copy_control.depth_clear_enable == 1);
  CHECK(info.copy_dest_extent_length == 0);
}

REX_TEST_CASE("Resolves skip the half pixel offset fill when draws cover whole guest pixels",
              "[gpu]") {
  using rex::xenos::TextureFormat;
  for (rex::u32 scale = 1; scale <= 3; ++scale) {
    CAPTURE(scale);
    const auto filled = Resolve(TextureFormat::k_8_8_8_8, 0, kCopyDestBase, {}, scale, false);
    CHECK(filled.color_edram_info.fill_half_pixel_offset == (scale > 1 ? 1u : 0u));
    const auto covered = Resolve(TextureFormat::k_8_8_8_8, 0, kCopyDestBase, {}, scale, true);
    CHECK(covered.color_edram_info.fill_half_pixel_offset == 0u);
  }
}

REX_TEST_CASE("Float constants are packed, and a whole file is followed by the first constant",
              "[gpu][draw_state]") {
  auto regs = std::make_unique<RegisterFile>();
  for (u32 i = 0; i < 2048; ++i) {
    (*regs)[std::to_underlying(Register::SHADER_CONSTANT_000_X) + i] = i;
  }
  using Map = rex::gpu::Shader::ConstantRegisterMap;
  for (const auto shader_type : {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel}) {
    const u32 base = shader_type == rex::xenos::ShaderType::kVertex ? 0 : 1024;
    std::array<u32, size_t{258} * 4> constants{};
    constexpr u64 kSome[4] = {UINT64_C(1) << 63 | 2, 0, 1, UINT64_C(1) << 63};
    CHECK_FALSE(Map::HasOutOfRangeFloatConstant(kSome));
    rex::gpu::draw_state::CopyFloatConstants(*regs, shader_type, kSome, constants.data());
    u32 position = 0;
    for (const u32 index : {1u, 63u, 128u, 255u}) {
      for (u32 i = 0; i < 4; ++i) {
        CHECK(constants[position++] == base + index * 4 + i);
      }
    }
    CHECK(constants[position] == 0);

    constexpr u64 kAll[4] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
    CHECK(Map::HasOutOfRangeFloatConstant(kAll));
    constants.fill(UINT32_MAX);
    rex::gpu::draw_state::CopyFloatConstants(*regs, shader_type, kAll, constants.data());
    u32 mismatches = 0;
    for (u32 i = 0; i < 1024; ++i) {
      mismatches += constants[i] != base + i;
    }
    CHECK(mismatches == 0);
    for (u32 i = 0; i < 4; ++i) {
      CHECK(constants[Map::kOutOfRangeFloatConstant * 4 + i] == i);
      CHECK(constants[257 * 4 + i] == UINT32_MAX);
    }
  }
}
