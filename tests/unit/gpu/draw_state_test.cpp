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

#include <array>
#include <bit>
#include <cstddef>
#include <memory>
#include <span>
#include <utility>

#include <rex/settings_registry.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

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

auto ResolveDest(rex::xenos::TextureFormat format, rex::u32 x0, rex::u32 dest_base) {
  XenosOwner settings;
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

  rex::gpu::draw_state::ResolveRequest info;
  REQUIRE(rex::gpu::draw_state::GetResolveInfo(settings, *regs, memory, 1, 1, false, false, info));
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

namespace {

rex::gpu::draw_state::MinMaxSourceAlphaPremultiply PremultiplyFor(
    rex::xenos::BlendOp color_op, rex::xenos::BlendFactor color_src,
    rex::xenos::BlendFactor color_dest, rex::xenos::BlendOp alpha_op,
    rex::xenos::BlendFactor alpha_src, rex::xenos::BlendFactor alpha_dest) {
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_BLENDCONTROL blend{};
  blend.color_comb_fcn = color_op;
  blend.color_srcblend = color_src;
  blend.color_destblend = color_dest;
  blend.alpha_comb_fcn = alpha_op;
  blend.alpha_srcblend = alpha_src;
  blend.alpha_destblend = alpha_dest;
  (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = blend.value;
  return rex::gpu::draw_state::GetMinMaxSourceAlphaPremultiply(*regs);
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

void SetSurfaceMSAA(RegisterFile& regs, rex::xenos::MSAASamples msaa_samples) {
  auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  surface.msaa_samples = msaa_samples;
  Write(regs, surface);
}

void SetColorFormat(RegisterFile& regs, rex::u32 rt, rex::xenos::ColorRenderTargetFormat format) {
  reg::RB_COLOR_INFO color_info{};
  color_info.color_format = format;
  regs[reg::RB_COLOR_INFO::kRTRegisterIndices[rt]] = color_info.value;
}

/** Disables blending on all four render targets. */
std::unique_ptr<RegisterFile> MakeInterlockDraw(bool z_enable, bool stencil_enable) {
  auto regs = MakeDraw(CompareFunction::kLess, z_enable, stencil_enable);
  for (rex::u32 rt = 0; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
    SetColorBlend(*regs, rt, rex::xenos::BlendFactor::kOne, rex::xenos::BlendFactor::kZero);
  }
  return regs;
}

rex::gpu::draw_state::InterlockPixelShaderState InterlockStateFor(const RegisterFile& regs,
                                                                  rex::u32 color_mask) {
  return rex::gpu::draw_state::GetInterlockPixelShaderState(regs, regs.Get<reg::RB_DEPTHCONTROL>(),
                                                            color_mask);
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

REX_TEST_CASE("Interlock depth and stencil are off only when both are off", "[gpu]") {
  CHECK(InterlockStateFor(*MakeInterlockDraw(false, false), 0xF).depth_stencil_off);
  CHECK_FALSE(InterlockStateFor(*MakeInterlockDraw(true, false), 0xF).depth_stencil_off);
  CHECK_FALSE(InterlockStateFor(*MakeInterlockDraw(false, true), 0xF).depth_stencil_off);
  CHECK_FALSE(InterlockStateFor(*MakeInterlockDraw(true, true), 0xF).depth_stencil_off);
}

REX_TEST_CASE("Interlock sample counts above 4x are left to run time", "[gpu]") {
  using rex::xenos::MSAASamples;
  auto regs = MakeInterlockDraw(false, false);
  for (MSAASamples msaa_samples : {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X}) {
    SetSurfaceMSAA(*regs, msaa_samples);
    CHECK(InterlockStateFor(*regs, 0xF).msaa_samples == msaa_samples);
  }
  SetSurfaceMSAA(*regs, static_cast<MSAASamples>(std::to_underlying(MSAASamples::k4X) + 1));
  CHECK_FALSE(InterlockStateFor(*regs, 0xF).msaa_samples.has_value());
}

REX_TEST_CASE("Interlock specialization takes the formats of written render targets only",
              "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  auto regs = MakeInterlockDraw(false, false);
  SetColorFormat(*regs, 0, ColorRenderTargetFormat::k_16_16_FLOAT);
  SetColorFormat(*regs, 1, ColorRenderTargetFormat::k_32_FLOAT);
  SetColorFormat(*regs, 2, ColorRenderTargetFormat::k_2_10_10_10);
  SetColorFormat(*regs, 3, ColorRenderTargetFormat::k_32_32_FLOAT);
  const auto state = InterlockStateFor(*regs, 0x3005);
  CHECK(state.written_mask == 0b1001);
  CHECK(state.formats[0] == ColorRenderTargetFormat::k_16_16_FLOAT);
  CHECK(state.formats[1] == ColorRenderTargetFormat::k_8_8_8_8);
  CHECK(state.formats[2] == ColorRenderTargetFormat::k_8_8_8_8);
  CHECK(state.formats[3] == ColorRenderTargetFormat::k_32_32_FLOAT);
}

REX_TEST_CASE("A render target with an empty mask neither specializes nor blocks no blending",
              "[gpu]") {
  using rex::xenos::BlendFactor;
  auto regs = MakeInterlockDraw(false, false);
  SetColorFormat(*regs, 1, rex::xenos::ColorRenderTargetFormat::k_16_16_16_16);
  SetColorBlend(*regs, 1, BlendFactor::kSrcAlpha, BlendFactor::kOneMinusSrcAlpha);
  const auto unwritten = InterlockStateFor(*regs, 0x000F);
  CHECK(unwritten.written_mask == 0b0001);
  CHECK(unwritten.formats[1] == rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
  CHECK(unwritten.no_blending);
  const auto written = InterlockStateFor(*regs, 0x00FF);
  CHECK(written.written_mask == 0b0011);
  CHECK(written.formats[1] == rex::xenos::ColorRenderTargetFormat::k_16_16_16_16);
  CHECK_FALSE(written.no_blending);
}

REX_TEST_CASE("A blending RT3 clears no blending", "[gpu]") {
  auto regs = MakeInterlockDraw(false, false);
  CHECK(InterlockStateFor(*regs, 0xF00F).no_blending);
  SetColorBlend(*regs, 3, rex::xenos::BlendFactor::kOne, rex::xenos::BlendFactor::kOne);
  CHECK_FALSE(InterlockStateFor(*regs, 0xF00F).no_blending);
  CHECK(InterlockStateFor(*regs, 0x000F).no_blending);
}

REX_TEST_CASE("Bits outside 0x1FFF1FFF of RB_BLENDCONTROL do not count as blending", "[gpu]") {
  auto regs = MakeInterlockDraw(false, false);
  const auto index = reg::RB_BLENDCONTROL::kRTRegisterIndices[0];
  (*regs)[index] = rex::gpu::draw_state::kInterlockBlendControlDisabled | 0xE000E000;
  CHECK(InterlockStateFor(*regs, 0xF).no_blending);
  (*regs)[index] = rex::gpu::draw_state::kInterlockBlendControlDisabled | 0x00000100;
  CHECK_FALSE(InterlockStateFor(*regs, 0xF).no_blending);
}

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
}
