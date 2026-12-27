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

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <functional>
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

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "test_memory.h"
#include "ucode_corpus.h"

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

rex::gpu::draw_state::ResolveRequest Resolve(
    rex::xenos::TextureFormat format, rex::u32 x0, rex::u32 dest_base,
    rex::xenos::FetchConstantType type = rex::xenos::FetchConstantType::kVertex,
    rex::xenos::CopyCommand command = rex::xenos::CopyCommand::kRaw,
    rex::xenos::ColorRenderTargetFormat source_format =
        rex::xenos::ColorRenderTargetFormat::k_8_8_8_8) {
  XenosOwner settings;
  rex::test::FakeTitleContext memory(rex::test::GetTestMemory());
  const std::array<float, 6> vertices{float(x0), 0.0f, float(x0 + 32), 0.0f, float(x0 + 32), 32.0f};
  REQUIRE(memory.CopyToPhysical(kResolveVerticesAddress, std::as_bytes(std::span(vertices)))
              .has_value());

  auto regs = std::make_unique<RegisterFile>();
  rex::xenos::VertexFetch fetch{};
  fetch.type = type;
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
  reg::RB_COPY_CONTROL copy_control{};
  copy_control.copy_command = command;
  Write(*regs, copy_control);
  reg::RB_COLOR_INFO color_info{};
  color_info.color_format = source_format;
  Write(*regs, color_info);
  reg::RB_COPY_DEST_INFO dest_info{};
  dest_info.copy_dest_format = static_cast<rex::xenos::ColorFormat>(format);
  Write(*regs, dest_info);
  reg::RB_COPY_DEST_PITCH dest_pitch{};
  dest_pitch.copy_dest_pitch = 1024;
  dest_pitch.copy_dest_height = 64;
  Write(*regs, dest_pitch);
  (*regs)[std::to_underlying(rex::xenos::Register::RB_COPY_DEST_BASE)] = dest_base;

  rex::gpu::draw_state::ResolveRequest info;
  REQUIRE(rex::gpu::draw_state::GetResolveInfo(settings, *regs, memory, 1, 1, false, false, info));
  return info;
}

auto ResolveDest(rex::xenos::TextureFormat format, rex::u32 x0, rex::u32 dest_base) {
  const rex::gpu::draw_state::ResolveRequest info = Resolve(format, x0, dest_base);
  return std::array<rex::u32, 5>{info.copy_dest_base, info.copy_dest_coordinate_info.offset_x_div_8,
                                 info.copy_dest_coordinate_info.offset_y_div_8,
                                 info.copy_dest_extent_start, info.copy_dest_extent_length};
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

REX_TEST_CASE("A resolve reads its rectangle through a fetch constant of every type", "[gpu]") {
  using rex::xenos::FetchConstantType;
  using rex::xenos::TextureFormat;
  const rex::gpu::draw_state::ResolveRequest expected =
      Resolve(TextureFormat::k_8_8_8_8, 96, kCopyDestBase);
  for (const FetchConstantType type :
       {FetchConstantType::kInvalidTexture, FetchConstantType::kInvalidVertex,
        FetchConstantType::kTexture}) {
    CAPTURE(static_cast<rex::u32>(type));
    const rex::gpu::draw_state::ResolveRequest info =
        Resolve(TextureFormat::k_8_8_8_8, 96, kCopyDestBase, type);
    CHECK(info.copy_dest_base == expected.copy_dest_base);
    CHECK(info.copy_dest_coordinate_info.packed == expected.copy_dest_coordinate_info.packed);
    CHECK(info.coordinate_info.packed == expected.coordinate_info.packed);
    CHECK(info.height_div_8 == expected.height_div_8);
  }
}

REX_TEST_CASE("A resolve of one gamma sample copies the bits only without the convert command",
              "[gpu]") {
  using rex::gpu::draw_state::ResolveCopyShaderIndex;
  using rex::xenos::ColorRenderTargetFormat;
  using rex::xenos::CopyCommand;
  for (const CopyCommand command : {CopyCommand::kRaw, CopyCommand::kConvert}) {
    for (const ColorRenderTargetFormat format :
         {ColorRenderTargetFormat::k_8_8_8_8, ColorRenderTargetFormat::k_8_8_8_8_GAMMA}) {
      const bool is_convert = command == CopyCommand::kConvert;
      CAPTURE(is_convert, static_cast<rex::u32>(format));
      const rex::gpu::draw_state::ResolveRequest info =
          Resolve(rex::xenos::TextureFormat::k_8_8_8_8, 0, kCopyDestBase,
                  rex::xenos::FetchConstantType::kVertex, command, format);
      rex::gpu::draw_state::ResolveCopyShaderConstants constants;
      rex::u32 group_count_x = 0;
      rex::u32 group_count_y = 0;
      const ResolveCopyShaderIndex shader =
          info.GetCopyShader(1, 1, constants, group_count_x, group_count_y);
      CHECK(shader == (is_convert && format == ColorRenderTargetFormat::k_8_8_8_8_GAMMA
                           ? ResolveCopyShaderIndex::kFull32bpp
                           : ResolveCopyShaderIndex::kFast32bpp1x2xMSAA));
      CHECK((constants.dest_relative.dest_coordinate_info.is_copy_command_convert != 0) ==
            is_convert);
    }
  }
}

REX_TEST_CASE("A resolve of 2x color averages both samples for every choice above 1",
              "[gpu][draw_state]") {
  using enum rex::xenos::CopySampleSelect;
  using rex::gpu::draw_state::SanitizeCopySampleSelect;
  constexpr auto k2X = rex::xenos::MSAASamples::k2X;
  CHECK(SanitizeCopySampleSelect(k0, k2X, false) == k0);
  CHECK(SanitizeCopySampleSelect(k1, k2X, false) == k1);
  for (const auto choice : {k2, k3, k01, k23, k0123}) {
    CAPTURE(static_cast<rex::u32>(choice));
    CHECK(SanitizeCopySampleSelect(choice, k2X, false) == k01);
  }
}

REX_TEST_CASE("A resolve of 2x depth reads one sample for every choice", "[gpu][draw_state]") {
  using enum rex::xenos::CopySampleSelect;
  using rex::gpu::draw_state::SanitizeCopySampleSelect;
  constexpr auto k2X = rex::xenos::MSAASamples::k2X;
  for (const auto choice : {k0, k2, k01, k23, k0123}) {
    CAPTURE(static_cast<rex::u32>(choice));
    CHECK(SanitizeCopySampleSelect(choice, k2X, true) == k0);
  }
  for (const auto choice : {k1, k3}) {
    CAPTURE(static_cast<rex::u32>(choice));
    CHECK(SanitizeCopySampleSelect(choice, k2X, true) == k1);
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

REX_TEST_CASE("With clipping off a viewport as wide as the host maps to the identity", "[gpu]") {
  XenosOwner settings;
  // 41 is one of the widths where dividing once and multiplying rounds the scale away from 1.
  for (const rex::u32 width : {41u, 1280u}) {
    auto regs = std::make_unique<RegisterFile>();
    reg::PA_CL_VTE_CNTL vte{};
    vte.vport_x_scale_ena = 1;
    vte.vport_x_offset_ena = 1;
    Write(*regs, vte);
    reg::PA_CL_CLIP_CNTL clip_cntl{};
    clip_cntl.clip_disable = 1;
    Write(*regs, clip_cntl);
    (*regs)[rex::xenos::Register::PA_CL_VPORT_XSCALE] =
        std::bit_cast<rex::u32>(static_cast<rex::f32>(width) * 0.5f);
    (*regs)[rex::xenos::Register::PA_CL_VPORT_XOFFSET] =
        std::bit_cast<rex::u32>(static_cast<rex::f32>(width) * 0.5f);
    rex::gpu::draw_state::HostViewport viewport{};
    rex::gpu::draw_state::GetHostViewport(settings, *regs, 1, 1, false, width, 8192, true,
                                          reg::RB_DEPTHCONTROL{}, false, false, false, viewport);
    CAPTURE(width);
    CHECK(viewport.xy_extent[0] == width);
    CHECK(viewport.ndc_scale[0] == 1.0f);
  }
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

REX_TEST_CASE("Only rectangle lists are drawn whole with clipping on", "[gpu][draw_state]") {
  using rex::xenos::PrimitiveType;
  namespace draw_state = rex::gpu::draw_state;
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_CL_CLIP_CNTL clip{};
  clip.ucp_ena = 0b100101;
  clip.ucp_cull_only_ena = 1;
  for (const PrimitiveType type :
       {PrimitiveType::kPointList, PrimitiveType::kLineList, PrimitiveType::kTriangleList,
        PrimitiveType::kTriangleStrip, PrimitiveType::kRectangleList, PrimitiveType::kQuadList,
        PrimitiveType::kTrianglePatch}) {
    CAPTURE(type);
    reg::VGT_DRAW_INITIATOR initiator{};
    initiator.prim_type = type;
    Write(*regs, initiator);
    const bool rectangles = type == PrimitiveType::kRectangleList;
    clip.clip_disable = 0;
    Write(*regs, clip);
    CHECK(draw_state::IsClippedByPlanes(*regs) == !rectangles);
    CHECK(draw_state::GetUserClipPlanes(*regs) == (rectangles ? 0 : 0b100101));
    clip.clip_disable = 1;
    Write(*regs, clip);
    CHECK_FALSE(draw_state::IsClippedByPlanes(*regs));
    CHECK(draw_state::GetUserClipPlanes(*regs) == 0);
  }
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

  reg::RB_DEPTHCONTROL depth_control{};
  depth_control.z_enable = 1;
  auto regs = make_regs(DepthRenderTargetFormat::kD24S8, 1e-6f);
  draw_state::D3D10DepthBias bias =
      draw_state::GetD3D10DepthBias(*regs, true, depth_control, false);
  CHECK(bias.constant ==
        draw_state::GetD3D10IntegerPolygonOffset(DepthRenderTargetFormat::kD24S8, 1e-6f));
  CHECK(bias.constant == 17);
  CHECK(bias.slope_scaled == 2.0f);

  regs = make_regs(DepthRenderTargetFormat::kD24FS8, -1e-6f);
  bias = draw_state::GetD3D10DepthBias(*regs, true, depth_control, false);
  CHECK(bias.constant == -24);
  CHECK(bias.constant % 8 == 0);
  CHECK(bias.slope_scaled == 2.0f);

  regs = make_regs(DepthRenderTargetFormat::kD24S8, -1e-6f);
  CHECK(draw_state::GetD3D10DepthBias(*regs, true, depth_control, false).constant == -17);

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
  bias = draw_state::GetD3D10DepthBias(*regs, true, depth_control, false);
  CHECK(bias.constant ==
        draw_state::GetD3D10IntegerPolygonOffset(DepthRenderTargetFormat::kD24S8, 2e-6f));
  CHECK(bias.slope_scaled == 1.0f);

  // A non-polygonal draw has no bias without poly_offset_para_enable.
  regs = make_regs(DepthRenderTargetFormat::kD24S8, 1e-6f);
  bias = draw_state::GetD3D10DepthBias(*regs, false, depth_control, false);
  CHECK(bias.constant == 0);
  CHECK(bias.slope_scaled == 0.0f);
}

REX_TEST_CASE("20e4 depth rounds halfway values up", "[gpu]") {
  struct Case {
    rex::u32 depth;
    rex::u32 rounded;
    rex::u32 cut;
  };
  // Depth that pixel shaders exported on the GPU, with the value it stored.
  constexpr Case kCases[] = {
      {0x37FDE010, 0x07EF01, 0x07EF00}, {0x38BC6FE4, 0x178DFD, 0x178DFC},
      {0x3B008084, 0x601011, 0x601010}, {0x3C1FEDD4, 0x83FDBB, 0x83FDBA},
      {0x3E028284, 0xC05051, 0xC05050}, {0x3F590E44, 0xEB21C9, 0xEB21C8},
      {0x3F800000, 0xF00000, 0xF00000}, {0x00800000, 0x000000, 0x000000},
  };
  for (const Case& test : kCases) {
    CAPTURE(test.depth);
    const float depth = std::bit_cast<float>(test.depth);
    CHECK(rex::xenos::Float32To20e4(depth, true) == test.rounded);
    CHECK(rex::xenos::Float32To20e4(depth, false) == test.cut);
  }
  // Around a tie, with an odd and an even value below it.
  for (const rex::u32 base : {0x3F000000u, 0x3F000008u}) {
    CAPTURE(base);
    const rex::u32 cut = rex::xenos::Float32To20e4(std::bit_cast<float>(base), true);
    CHECK(rex::xenos::Float32To20e4(std::bit_cast<float>(base + 3), true) == cut);
    CHECK(rex::xenos::Float32To20e4(std::bit_cast<float>(base + 4), true) == cut + 1);
    CHECK(rex::xenos::Float32To20e4(std::bit_cast<float>(base + 5), true) == cut + 1);
  }
}

REX_TEST_CASE("Positive float24 polygon offsets move the viewport in place of the constant bias",
              "[gpu][draw_state]") {
  using rex::xenos::DepthRenderTargetFormat;
  using rex::xenos::Register;
  namespace draw_state = rex::gpu::draw_state;
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  Write(*regs, mode);
  (*regs)[Register::PA_SU_POLY_OFFSET_FRONT_SCALE] = std::bit_cast<rex::u32>(32.0f);
  struct Case {
    float offset;
    DepthRenderTargetFormat format;
    bool z_enable;
    bool pixel_shader_writes_depth;
    bool in_viewport;
  };
  for (const Case& test : {Case{0.01f, DepthRenderTargetFormat::kD24FS8, true, false, true},
                           Case{-0.01f, DepthRenderTargetFormat::kD24FS8, true, false, false},
                           Case{0.01f, DepthRenderTargetFormat::kD24S8, true, false, false},
                           Case{0.01f, DepthRenderTargetFormat::kD24FS8, false, false, false},
                           Case{0.01f, DepthRenderTargetFormat::kD24FS8, true, true, false}}) {
    CAPTURE(test.offset, test.format, test.z_enable, test.pixel_shader_writes_depth);
    (*regs)[Register::PA_SU_POLY_OFFSET_FRONT_OFFSET] = std::bit_cast<rex::u32>(test.offset);
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_format = test.format;
    Write(*regs, depth_info);
    reg::RB_DEPTHCONTROL depth_control{};
    depth_control.z_enable = test.z_enable;
    CHECK(draw_state::GetFloat24ViewportPolygonOffset(*regs, true, depth_control,
                                                      test.pixel_shader_writes_depth) ==
          (test.in_viewport ? test.offset : 0.0f));
    const draw_state::D3D10DepthBias bias =
        draw_state::GetD3D10DepthBias(*regs, true, depth_control, test.pixel_shader_writes_depth);
    CHECK(bias.constant ==
          (test.in_viewport ? 0
                            : draw_state::GetD3D10IntegerPolygonOffset(test.format, test.offset)));
    CHECK(bias.slope_scaled == 2.0f);
  }
}

REX_TEST_CASE("The float24 polygon offset moves both ends of the viewport depth range",
              "[gpu][draw_state]") {
  namespace draw_state = rex::gpu::draw_state;
  const auto offset_range = [](float z_min, float z_max, float offset, bool convert) {
    draw_state::HostViewport viewport{};
    viewport.z_min = z_min;
    viewport.z_max = z_max;
    draw_state::OffsetFloat24ViewportDepth(offset, convert, viewport);
    return std::pair(viewport.z_min, viewport.z_max);
  };
  using Range = std::pair<float, float>;
  CHECK(offset_range(0.0f, 0.5f, 0.0f, false) == Range(0.0f, 0.5f));
  CHECK(offset_range(0.0f, 0.5f, 0.25f, false) == Range(0.125f, 0.625f));
  CHECK(offset_range(0.5f, 0.0f, 0.25f, false) == Range(0.625f, 0.125f));
  CHECK(offset_range(0.25f, 0.25f, 0.25f, false) == Range(0.375f, 0.375f));
  // The guest stores 1 at every depth.
  CHECK(offset_range(0.0f, 0.5f, 2.0f, false) == Range(0.5f, 0.5f));
  CHECK(offset_range(0.4f, 0.5f, 0.25f, false) == Range(0.5f, 0.5f));

  const Range rounded = offset_range(0.0f, 0.5f, 0.01f, true);
  CHECK(rounded.first * 2.0f == rex::xenos::Float20e4To32(rex::xenos::Float32To20e4(0.01f, true)));
  CHECK(rounded.second * 2.0f ==
        rex::xenos::Float20e4To32(rex::xenos::Float32To20e4(1.0f + 0.01f, true)));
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
 * host does not allow.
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
                              args.pixel_shader_writes_depth, viewport);
  if (!args.half_pixel_offset) {
    REQUIRE(settings.half_pixel_offset.Reset());
  }
  return viewport;
}

draw_state::HostViewportKey KeyOf(const RegisterFile& regs, const ViewportArgs& args) {
  return draw_state::MakeHostViewportKey(
      args.half_pixel_offset, regs, args.scale_x, args.scale_y, args.origin_bottom_left, args.x_max,
      args.y_max, args.allow_reverse_z, args.depth_control, args.convert_z_to_float24,
      args.full_float24_in_0_to_1, args.pixel_shader_writes_depth);
}

bool SameViewport(const draw_state::HostViewport& a, const draw_state::HostViewport& b) {
  using Bytes = std::array<std::byte, sizeof(draw_state::HostViewport)>;
  return std::bit_cast<Bytes>(a) == std::bit_cast<Bytes>(b);
}

constexpr size_t kKeyWords = 17;
static_assert(sizeof(draw_state::HostViewportKey) == kKeyWords * sizeof(rex::u32));
constexpr rex::u32 kKeyFlagCount = 7;
constexpr rex::u32 kAllKeyParts = (rex::u32{1} << (kKeyWords - 1 + kKeyFlagCount)) - 1;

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

REX_TEST_CASE("An interlock pixel shader has the 2 bit alpha of the console for its blends",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  using rex::xenos::ColorRenderTargetFormat;
  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  (*regs)[rex::xenos::Register::RB_COLOR_MASK] = 0xFFFF;
  const auto set_format = [&](rex::u32 rt, ColorRenderTargetFormat format) {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = format;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[rt]] = color_info.value;
  };
  for (rex::u32 i = 0; i < 4; ++i) {
    set_format(i, ColorRenderTargetFormat::k_8_8_8_8);
    SetColorBlend(*regs, i, BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha);
  }
  CHECK_FALSE(SpecializeInterlock(*regs, 0b1111).alpha_2bit);
  set_format(1, ColorRenderTargetFormat::k_2_10_10_10);
  CHECK(SpecializeInterlock(*regs, 0b0010).alpha_2bit);
  CHECK(SpecializeInterlock(*regs, 0b0011).alpha_2bit);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0001).alpha_2bit);

  // Without blending, only the formats with 10 bit blends store the alpha another way.
  SetColorBlend(*regs, 1, BlendFactor::kOne, BlendFactor::kZero);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0010).alpha_2bit);
  set_format(1, ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10);
  CHECK(SpecializeInterlock(*regs, 0b0010).alpha_2bit);

  // A target with another blend keeps every target unchanged.
  set_format(2, ColorRenderTargetFormat::k_2_10_10_10);
  SetColorBlend(*regs, 2, BlendFactor::kSrcAlpha, BlendFactor::kOne, BlendOp::kSubtract);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b0110).alpha_2bit);
  SetColorBlend(*regs, 2, BlendFactor::kSrcAlpha, BlendFactor::kOne);
  CHECK(SpecializeInterlock(*regs, 0b0110).alpha_2bit);

  // Render target 3 has no format at translation.
  set_format(3, ColorRenderTargetFormat::k_2_10_10_10);
  CHECK_FALSE(SpecializeInterlock(*regs, 0b1000).alpha_2bit);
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
      default:
        break;
    }
    CAPTURE(i);
    draw_state::HostViewport cached{};
    if (cache.Get(settings, *regs, args.scale_x, args.scale_y, args.origin_bottom_left, args.x_max,
                  args.y_max, args.allow_reverse_z, args.depth_control, args.convert_z_to_float24,
                  args.full_float24_in_0_to_1, args.pixel_shader_writes_depth, cached)) {
      ++recomputes;
    }
    // The setting holds args.half_pixel_offset already.
    draw_state::HostViewport fresh{};
    draw_state::GetHostViewport(settings, *regs, args.scale_x, args.scale_y,
                                args.origin_bottom_left, args.x_max, args.y_max,
                                args.allow_reverse_z, args.depth_control, args.convert_z_to_float24,
                                args.full_float24_in_0_to_1, args.pixel_shader_writes_depth, fresh);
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

REX_TEST_CASE("A resolve to an 8-bit alias format resolves to the format it aliases", "[gpu]") {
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

REX_TEST_CASE("Interlock blending treats the invalid blend operations as ADD", "[gpu]") {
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

REX_TEST_CASE("the host tessellation factor range is the guest level range plus one", "[gpu]") {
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

// Host segment counts: fractional even partitioning rounds up to even.
float FractionalEvenSegments(float factor) {
  return 2.0f * std::ceil(std::max(factor, 2.0f) / 2.0f);
}

}  // namespace

REX_TEST_CASE("continuous tessellation adds segments only after odd levels", "[gpu]") {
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

REX_TEST_CASE("Float constants are packed, and a whole file is followed by the first constant",
              "[gpu]") {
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

namespace {

using rex::gpu::draw_state::ClearComponentType;
using rex::xenos::ColorRenderTargetFormat;

/** The float bits of the four components of a color clear value. */
std::array<rex::u32, 4> FloatBits(rex::f32 r, rex::f32 g, rex::f32 b, rex::f32 a) {
  return {std::bit_cast<rex::u32>(r), std::bit_cast<rex::u32>(g), std::bit_cast<rex::u32>(b),
          std::bit_cast<rex::u32>(a)};
}

}  // namespace

REX_TEST_CASE("A color resolve clear decodes the 8 and 10 bit formats", "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetResolveColorClearValue;
  // Every clear component type gives the same value.
  for (ClearComponentType type :
       {ClearComponentType::kUint, ClearComponentType::kFloat, ClearComponentType::kSnorm}) {
    const auto unorm8 =
        GetResolveColorClearValue(ColorRenderTargetFormat::k_8_8_8_8, 0xFF804000, type);
    CHECK_FALSE(unorm8.is_uint);
    CHECK(unorm8.bits == FloatBits(0.0f, 0x40 * (1.0f / 0xFF), 0x80 * (1.0f / 0xFF), 1.0f));
    const auto gamma =
        GetResolveColorClearValue(ColorRenderTargetFormat::k_8_8_8_8_GAMMA, 0x80604020, type);
    CHECK_FALSE(gamma.is_uint);
    CHECK(gamma.bits == FloatBits(rex::xenos::PWLGammaByteToRoundTripLinear(0x20),
                                  rex::xenos::PWLGammaByteToRoundTripLinear(0x40),
                                  rex::xenos::PWLGammaByteToRoundTripLinear(0x60),
                                  0x80 * (1.0f / 0xFF)));
    const rex::u32 packed = 0x1 | (0x200 << 10) | (0x3FF << 20) | (rex::u32{0x2} << 30);
    CHECK(GetResolveColorClearValue(ColorRenderTargetFormat::k_2_10_10_10, packed, type).bits ==
          FloatBits(1.0f / 0x3FF, 0x200 * (1.0f / 0x3FF), 1.0f, 2 * (1.0f / 0x3)));
    CHECK(
        GetResolveColorClearValue(ColorRenderTargetFormat::k_2_10_10_10_FLOAT, packed, type).bits ==
        FloatBits(rex::xenos::Float7e3To32(0x1), rex::xenos::Float7e3To32(0x200),
                  rex::xenos::Float7e3To32(0x3FF), 2 * (1.0f / 0x3)));
  }
}

REX_TEST_CASE("A color resolve clear gives 16 bit components in the type of the host target",
              "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetResolveColorClearValue;
  constexpr rex::u64 kClear = 0x7FFF'3C00'0000'8000;
  const auto uint_value = GetResolveColorClearValue(ColorRenderTargetFormat::k_16_16_16_16, kClear,
                                                    ClearComponentType::kUint);
  CHECK(uint_value.is_uint);
  CHECK(uint_value.bits == std::array<rex::u32, 4>{0x8000, 0, 0x3C00, 0x7FFF});
  const auto float_value = GetResolveColorClearValue(ColorRenderTargetFormat::k_16_16_16_16_FLOAT,
                                                     kClear, ClearComponentType::kFloat);
  CHECK_FALSE(float_value.is_uint);
  CHECK(float_value.bits ==
        FloatBits(rex::xenos::HalfToFloat(0x8000), 0.0f, 1.0f, rex::xenos::HalfToFloat(0x7FFF)));
  const auto snorm_value = GetResolveColorClearValue(ColorRenderTargetFormat::k_16_16_16_16, kClear,
                                                     ClearComponentType::kSnorm);
  CHECK(snorm_value.bits == FloatBits(-1.0f, 0.0f, 0x3C00 * (1.0f / 32767.0f), 1.0f));
  CHECK(
      GetResolveColorClearValue(ColorRenderTargetFormat::k_16_16, kClear, ClearComponentType::kUint)
          .bits == std::array<rex::u32, 4>{0x8000, 0, 0, 0});
}

REX_TEST_CASE("A color resolve clear keeps the bits of 32 bit components", "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetResolveColorClearValue;
  // A NaN with a payload and a denormal.
  constexpr rex::u64 kClear = 0x0000'0001'7FC0'1234;
  for (ClearComponentType type : {ClearComponentType::kUint, ClearComponentType::kSnorm}) {
    const auto one = GetResolveColorClearValue(ColorRenderTargetFormat::k_32_FLOAT, kClear, type);
    CHECK(one.is_uint == (type == ClearComponentType::kUint));
    CHECK(one.bits == std::array<rex::u32, 4>{0x7FC01234, 0, 0, 0});
    const auto two =
        GetResolveColorClearValue(ColorRenderTargetFormat::k_32_32_FLOAT, kClear, type);
    CHECK(two.is_uint == (type == ClearComponentType::kUint));
    CHECK(two.bits == std::array<rex::u32, 4>{0x7FC01234, 1, 0, 0});
  }
}

REX_TEST_CASE("A depth resolve clear splits the depth and the stencil", "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetResolveDepthClearValue;
  using rex::xenos::DepthRenderTargetFormat;
  const auto unorm = GetResolveDepthClearValue(DepthRenderTargetFormat::kD24S8, 0x800000A5);
  CHECK(unorm.depth == rex::xenos::UNorm24To32(0x800000));
  CHECK(unorm.stencil == 0xA5);
  const auto float24 = GetResolveDepthClearValue(DepthRenderTargetFormat::kD24FS8, 0xE000005A);
  CHECK(float24.depth == rex::xenos::Float20e4To32(0xE00000) * 0.5f);
  CHECK(float24.stencil == 0x5A);
}

namespace {

using rex::gpu::draw_state::GetRasterizerState;
using rex::gpu::draw_state::RasterizerState;
using rex::xenos::PolygonModeEnable;
using rex::xenos::PolygonType;

std::unique_ptr<RegisterFile> MakeModeControl(const reg::PA_SU_SC_MODE_CNTL& mode_control) {
  auto regs = std::make_unique<RegisterFile>();
  Write(*regs, mode_control);
  return regs;
}

}  // namespace

REX_TEST_CASE("The rasterizer state of a polygonal draw takes the culling and front face",
              "[gpu][draw_state]") {
  for (rex::u32 flags = 0; flags < 8; ++flags) {
    CAPTURE(flags);
    reg::PA_SU_SC_MODE_CNTL mode_control{};
    mode_control.cull_front = flags & 1;
    mode_control.cull_back = (flags >> 1) & 1;
    mode_control.face = (flags >> 2) & 1;
    const RasterizerState state = GetRasterizerState(*MakeModeControl(mode_control), true);
    CHECK(state.cull_front == ((flags & 1) != 0));
    CHECK(state.cull_back == ((flags & 2) != 0));
    CHECK(state.front_face_clockwise == ((flags & 4) != 0));
    CHECK(state.front_polygon_type == PolygonType::kTriangles);
    CHECK(state.back_polygon_type == PolygonType::kTriangles);
  }
}

REX_TEST_CASE("A draw that is not polygonal has no culling, front face or polygon mode",
              "[gpu][draw_state]") {
  reg::PA_SU_SC_MODE_CNTL mode_control{};
  mode_control.cull_front = 1;
  mode_control.cull_back = 1;
  mode_control.face = 1;
  mode_control.poly_mode = PolygonModeEnable::kDualMode;
  mode_control.polymode_front_ptype = PolygonType::kLines;
  mode_control.polymode_back_ptype = PolygonType::kPoints;
  const RasterizerState state = GetRasterizerState(*MakeModeControl(mode_control), false);
  CHECK_FALSE(state.cull_front);
  CHECK_FALSE(state.cull_back);
  CHECK_FALSE(state.front_face_clockwise);
  CHECK(state.front_polygon_type == PolygonType::kTriangles);
  CHECK(state.back_polygon_type == PolygonType::kTriangles);
}

REX_TEST_CASE("The polygon types apply to the drawn faces in dual mode alone",
              "[gpu][draw_state]") {
  reg::PA_SU_SC_MODE_CNTL mode_control{};
  mode_control.polymode_front_ptype = PolygonType::kLines;
  mode_control.polymode_back_ptype = PolygonType::kPoints;
  const RasterizerState disabled = GetRasterizerState(*MakeModeControl(mode_control), true);
  CHECK(disabled.front_polygon_type == PolygonType::kTriangles);
  CHECK(disabled.back_polygon_type == PolygonType::kTriangles);

  mode_control.poly_mode = PolygonModeEnable::kDualMode;
  const RasterizerState dual = GetRasterizerState(*MakeModeControl(mode_control), true);
  CHECK(dual.front_polygon_type == PolygonType::kLines);
  CHECK(dual.back_polygon_type == PolygonType::kPoints);

  mode_control.cull_front = 1;
  const RasterizerState culled = GetRasterizerState(*MakeModeControl(mode_control), true);
  CHECK(culled.front_polygon_type == PolygonType::kTriangles);
  CHECK(culled.back_polygon_type == PolygonType::kPoints);

  // A reserved type is returned unchanged.
  mode_control.cull_front = 0;
  mode_control.polymode_front_ptype = static_cast<PolygonType>(5);
  CHECK(GetRasterizerState(*MakeModeControl(mode_control), true).front_polygon_type ==
        static_cast<PolygonType>(5));
}

namespace {

using rex::gpu::draw_state::DepthStencilState;
using rex::gpu::draw_state::GetDepthStencilState;
using rex::xenos::StencilOp;

/** Every stencil field with a different value for each face. */
reg::RB_DEPTHCONTROL MakeStencilControl() {
  reg::RB_DEPTHCONTROL control{};
  control.stencilfunc = CompareFunction::kLess;
  control.stencilfail = StencilOp::kZero;
  control.stencilzfail = StencilOp::kReplace;
  control.stencilzpass = StencilOp::kIncrementClamp;
  control.stencilfunc_bf = CompareFunction::kGreater;
  control.stencilfail_bf = StencilOp::kDecrementClamp;
  control.stencilzfail_bf = StencilOp::kInvert;
  control.stencilzpass_bf = StencilOp::kIncrementWrap;
  return control;
}

}  // namespace

REX_TEST_CASE("The depth state without the depth test always passes and writes nothing",
              "[gpu][draw_state]") {
  reg::RB_DEPTHCONTROL control{};
  control.z_write_enable = 1;
  control.zfunc = CompareFunction::kLess;
  const DepthStencilState off = GetDepthStencilState(control, true);
  CHECK(off.depth_func == CompareFunction::kAlways);
  CHECK_FALSE(off.depth_write);

  control.z_enable = 1;
  const DepthStencilState on = GetDepthStencilState(control, true);
  CHECK(on.depth_func == CompareFunction::kLess);
  CHECK(on.depth_write);
}

REX_TEST_CASE("The stencil state takes the back face only for a polygonal draw that has one",
              "[gpu][draw_state]") {
  reg::RB_DEPTHCONTROL control = MakeStencilControl();
  const DepthStencilState off = GetDepthStencilState(control, true);
  CHECK_FALSE(off.stencil_enable);
  CHECK(off.front.func == CompareFunction::kNever);
  CHECK(off.back.pass_op == StencilOp::kKeep);

  control.stencil_enable = 1;
  const DepthStencilState one_face = GetDepthStencilState(control, true);
  CHECK(one_face.stencil_enable);
  CHECK(one_face.front.func == CompareFunction::kLess);
  CHECK(one_face.front.fail_op == StencilOp::kZero);
  CHECK(one_face.front.depth_fail_op == StencilOp::kReplace);
  CHECK(one_face.front.pass_op == StencilOp::kIncrementClamp);
  CHECK(one_face.back.func == CompareFunction::kLess);
  CHECK(one_face.back.pass_op == StencilOp::kIncrementClamp);

  control.backface_enable = 1;
  const DepthStencilState two_faces = GetDepthStencilState(control, true);
  CHECK(two_faces.front.func == CompareFunction::kLess);
  CHECK(two_faces.back.func == CompareFunction::kGreater);
  CHECK(two_faces.back.fail_op == StencilOp::kDecrementClamp);
  CHECK(two_faces.back.depth_fail_op == StencilOp::kInvert);
  CHECK(two_faces.back.pass_op == StencilOp::kIncrementWrap);

  const DepthStencilState line = GetDepthStencilState(control, false);
  CHECK(line.back.func == CompareFunction::kLess);
  CHECK(line.back.fail_op == StencilOp::kZero);
}

REX_TEST_CASE("The stencil reference and masks of each face follow the culling",
              "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetStencilReferenceMasks;
  using rex::gpu::draw_state::StencilReferenceMasks;
  constexpr rex::u32 kFront = 0x00112233;
  constexpr rex::u32 kBack = 0x00445566;
  reg::RB_DEPTHCONTROL one_face{};
  reg::RB_DEPTHCONTROL two_faces{};
  two_faces.backface_enable = 1;
  for (rex::u32 flags = 0; flags < 16; ++flags) {
    CAPTURE(flags);
    const bool cull_front = (flags & 1) != 0;
    const bool cull_back = (flags & 2) != 0;
    const bool separate = (flags & 4) != 0;
    const bool polygonal = (flags & 8) != 0;
    reg::PA_SU_SC_MODE_CNTL mode_control{};
    mode_control.cull_front = cull_front;
    mode_control.cull_back = cull_back;
    auto regs = MakeModeControl(mode_control);
    (*regs)[rex::xenos::Register::RB_STENCILREFMASK] = kFront;
    (*regs)[rex::xenos::Register::RB_STENCILREFMASK_BF] = kBack;

    const StencilReferenceMasks without =
        GetStencilReferenceMasks(*regs, polygonal, one_face, separate);
    CHECK(without.front.value == kFront);
    CHECK(without.back.value == kFront);

    const StencilReferenceMasks with =
        GetStencilReferenceMasks(*regs, polygonal, two_faces, separate);
    const rex::u32 front = polygonal && cull_front ? kBack : kFront;
    const rex::u32 back = polygonal && (cull_front || (!cull_back && separate)) ? kBack : kFront;
    CHECK(with.front.value == front);
    CHECK(with.back.value == back);
  }
}

REX_TEST_CASE("The alpha slot reads color factors as alpha factors", "[gpu][draw_state]") {
  using rex::gpu::draw_state::GetAlphaSlotFactor;
  using rex::xenos::BlendFactor;
  for (rex::u32 i = 0; i < 32; ++i) {
    CAPTURE(i);
    const auto factor = static_cast<BlendFactor>(i);
    BlendFactor expected = factor;
    if (factor == BlendFactor::kSrcColor) {
      expected = BlendFactor::kSrcAlpha;
    } else if (factor == BlendFactor::kOneMinusSrcColor) {
      expected = BlendFactor::kOneMinusSrcAlpha;
    } else if (factor == BlendFactor::kDstColor) {
      expected = BlendFactor::kDstAlpha;
    } else if (factor == BlendFactor::kOneMinusDstColor) {
      expected = BlendFactor::kOneMinusDstAlpha;
    } else if (factor == BlendFactor::kConstantAlpha) {
      expected = BlendFactor::kConstantColor;
    } else if (factor == BlendFactor::kOneMinusConstantAlpha) {
      expected = BlendFactor::kOneMinusConstantColor;
    }
    CHECK(GetAlphaSlotFactor(factor) == expected);
  }
}

REX_TEST_CASE("The depth and stencil mode of a pixel shader follows the depth format and coverage",
              "[gpu][draw_state]") {
  using Mode = rex::gpu::draw_state::PixelShaderDepthStencilMode;
  using rex::gpu::draw_state::GetPixelShaderDepthStencilMode;
  XenosOwner settings;
  const std::vector<rex::u32> ucode = rex::test::BuildTrivialPixelUcode();
  rex::gpu::Shader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                          std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, {});
  REQUIRE(shader.IsColorTargetWritten(0));

  auto regs = MakeDraw(CompareFunction::kLess, true, false);
  const auto depth_control = regs->Get<reg::RB_DEPTHCONTROL>();
  CHECK(GetPixelShaderDepthStencilMode(*regs, shader, depth_control, true, false) ==
        Mode::kEarlyHint);

  reg::RB_DEPTH_INFO depth_info{};
  depth_info.depth_format = rex::xenos::DepthRenderTargetFormat::kD24FS8;
  Write(*regs, depth_info);
  CHECK(GetPixelShaderDepthStencilMode(*regs, shader, depth_control, true, false) ==
        Mode::kFloat24Truncating);
  CHECK(GetPixelShaderDepthStencilMode(*regs, shader, depth_control, true, true) ==
        Mode::kFloat24Rounding);
  CHECK(GetPixelShaderDepthStencilMode(*regs, shader, reg::RB_DEPTHCONTROL{}, true, false) ==
        Mode::kEarlyHint);
  CHECK(GetPixelShaderDepthStencilMode(*regs, shader, depth_control, false, false) ==
        Mode::kEarlyHint);

  reg::RB_COLORCONTROL color_control{};
  color_control.alpha_to_mask_enable = 1;
  Write(*regs, color_control);
  CHECK(GetPixelShaderDepthStencilMode(*regs, shader, depth_control, false, false) ==
        Mode::kNoModifiers);
}

namespace {

struct TestMemoryScope {
  TestMemoryScope() { rex::test::ReleaseTestMemory(); }
  ~TestMemoryScope() { rex::test::ReleaseTestMemory(); }
};

/** A draw with a color target aliasing the depth buffer and a textured, bordered pixel shader. */
struct SystemConstantDraw : TestMemoryScope {
  SystemConstantDraw() {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = rex::xenos::ColorRenderTargetFormat::k_16_16;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = color_info.value;
    rex::xenos::TextureFetch fetch = rex::test::MakeTextureFetch2D(0x01000000, 64, 64);
    fetch.clamp_z = rex::xenos::ClampMode::kClampToBorder;
    rex::test::SetTextureFetch(*regs, 0, fetch);
  }

  rex::gpu::draw_state::SystemConstantInputs Inputs() const {
    return {.viewport = viewport,
            .normalized_depth_control = regs->Get<reg::RB_DEPTHCONTROL>(),
            .normalized_color_mask = 0xF,
            .used_texture_mask = 1,
            .stacked_fetch_texture_mask = 1,
            .line_loop_closing_index = 0,
            .primitive_polygonal = false,
            .pixel_shader_interlock = false,
            .gamma_render_target_as_unorm16 = true,
            .fixed_rg16_truncated = false,
            .fixed_rgba16_truncated = false,
            .swizzle_layer_borders_to_host = false,
            .layer_borders_uploaded = false};
  }

  XenosOwner settings;
  std::unique_ptr<RegisterFile> regs = MakeDraw(CompareFunction::kLessEqual, true, false);
  rex::test::FakeTitleContext title{rex::test::GetTestMemory()};
  rex::test::TestSharedMemory shared{title};
  rex::test::TestTextureCache textures{*regs, settings, shared};
  rex::gpu::draw_state::HostViewport viewport{};
};

template <typename SystemConstants>
void CheckSystemConstants() {
  using rex::gpu::draw_state::UpdateSystemConstants;
  SystemConstantDraw draw;
  auto constants = std::make_unique<SystemConstants>();

  auto inputs = draw.Inputs();
  auto result = UpdateSystemConstants(*draw.regs, inputs, draw.textures, *constants);
  CHECK(result.dirty);
  CHECK(result.depth_stencil_enabled);
  CHECK(result.layer_borders_used);
  CHECK(constants->color_exp_bias[0] == 1.0f / 32.0f);
  CHECK(constants->color_exp_bias[1] == 1.0f);
  CHECK(constants->flags == 0);

  inputs.layer_borders_uploaded = true;
  CHECK_FALSE(UpdateSystemConstants(*draw.regs, inputs, draw.textures, *constants).dirty);

  inputs.fixed_rg16_truncated = true;
  CHECK(UpdateSystemConstants(*draw.regs, inputs, draw.textures, *constants).dirty);
  CHECK(constants->color_exp_bias[0] == 1.0f);

  inputs.pixel_shader_interlock = true;
  result = UpdateSystemConstants(*draw.regs, inputs, draw.textures, *constants);
  CHECK_FALSE(result.depth_stencil_enabled);
  CHECK(constants->edram_rt_keep_mask[0][0] != UINT32_MAX);
  inputs.normalized_color_mask = 0;
  result = UpdateSystemConstants(*draw.regs, inputs, draw.textures, *constants);
  CHECK(result.depth_stencil_enabled);
  CHECK(constants->edram_rt_keep_mask[0][0] == UINT32_MAX);

  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  Write(*draw.regs, mode);
  (*draw.regs)[std::to_underlying(rex::xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE)] =
      std::bit_cast<rex::u32>(16.0f);
  inputs.primitive_polygonal = true;
  CHECK(UpdateSystemConstants(*draw.regs, inputs, draw.textures, *constants).dirty);
  CHECK(constants->edram_poly_offset_front_scale == 1.0f);
  CHECK(constants->edram_poly_offset_back_scale == 0.0f);
}

}  // namespace

REX_TEST_CASE("The shared system constants of a DXBC draw", "[gpu][draw_state]") {
  CheckSystemConstants<rex::gpu::DXBCShaderTranslator::SystemConstants>();
}

REX_TEST_CASE("The shared system constants of a SPIR-V draw", "[gpu][draw_state]") {
  CheckSystemConstants<rex::gpu::SPIRVShaderTranslator::SystemConstants>();
}

REX_TEST_CASE("The cost of the shared system constants", "[gpu][draw_state][benchmark]") {
  SystemConstantDraw draw;
  auto constants = std::make_unique<rex::gpu::SPIRVShaderTranslator::SystemConstants>();
  const auto inputs = draw.Inputs();
  BENCHMARK("the system constants of an unchanged draw") {
    return rex::gpu::draw_state::UpdateSystemConstants(*draw.regs, inputs, draw.textures,
                                                       *constants)
        .dirty;
  };
}
