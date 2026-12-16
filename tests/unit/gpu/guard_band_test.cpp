/**
 * @file        tests/unit/gpu/guard_band_test.cpp
 * @brief       Guard band clipping, discard band culling and unclipped rectangle lists.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <bit>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::draw_state::DrawClipping;
using rex::gpu::draw_state::DrawClippingHost;
using rex::gpu::draw_state::GetDrawClipping;
using rex::gpu::draw_state::HostViewport;
using rex::gpu::draw_state::HostViewportCache;
using rex::gpu::draw_state::HostViewportKey;
using rex::gpu::draw_state::MakeHostViewportKey;
using rex::xenos::PrimitiveType;
using rex::xenos::Register;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

void WriteFloat(RegisterFile& regs, Register index, f32 value) {
  regs[index] = std::bit_cast<u32>(value);
}

constexpr DrawClippingHost kFullHost{true, true, true};

/** A 1280x720 viewport and scissor with the Direct3D vertex formats and 8192 pixel guard bands. */
std::unique_ptr<RegisterFile> MakeClippedDraw(PrimitiveType type = PrimitiveType::kTriangleList) {
  auto regs = std::make_unique<RegisterFile>();
  reg::PA_CL_VTE_CNTL vte{};
  vte.vport_x_scale_ena = 1;
  vte.vport_x_offset_ena = 1;
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  vte.vport_z_scale_ena = 1;
  vte.vport_z_offset_ena = 1;
  vte.vtx_w0_fmt = 1;
  Write(*regs, vte);
  WriteFloat(*regs, Register::PA_CL_VPORT_XSCALE, 640.0f);
  WriteFloat(*regs, Register::PA_CL_VPORT_XOFFSET, 640.0f);
  WriteFloat(*regs, Register::PA_CL_VPORT_YSCALE, -360.0f);
  WriteFloat(*regs, Register::PA_CL_VPORT_YOFFSET, 360.0f);
  WriteFloat(*regs, Register::PA_CL_VPORT_ZSCALE, 1.0f);
  WriteFloat(*regs, Register::PA_CL_VPORT_ZOFFSET, 0.0f);
  reg::PA_CL_CLIP_CNTL clip{};
  clip.dx_clip_space_def = 1;
  Write(*regs, clip);
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = type;
  Write(*regs, initiator);
  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br{};
  scissor_br.br_x = 1280;
  scissor_br.br_y = 720;
  Write(*regs, scissor_br);
  reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
  screen_br.br_x = 8192;
  screen_br.br_y = 8192;
  Write(*regs, screen_br);
  // GPU_GUARDBANDFACTOR(8192, scale) from the XDK d3d9gpu.h.
  WriteFloat(*regs, Register::PA_CL_GB_HORZ_CLIP_ADJ, 1.0f + 8192.0f / 640.0f);
  WriteFloat(*regs, Register::PA_CL_GB_VERT_CLIP_ADJ, 1.0f + 8192.0f / 360.0f);
  WriteFloat(*regs, Register::PA_CL_GB_HORZ_DISC_ADJ, 1.0f);
  WriteFloat(*regs, Register::PA_CL_GB_VERT_DISC_ADJ, 1.0f);
  return regs;
}

void SetClip(RegisterFile& regs, bool clip_disable, u32 ucp_ena = 0) {
  auto clip = regs.Get<reg::PA_CL_CLIP_CNTL>();
  clip.clip_disable = clip_disable;
  clip.ucp_ena = ucp_ena;
  Write(regs, clip);
}

void SetVertexFormats(RegisterFile& regs, bool xy_divided_by_w, bool z_divided_by_w,
                      bool w_not_reciprocal) {
  auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  vte.vtx_xy_fmt = xy_divided_by_w;
  vte.vtx_z_fmt = z_divided_by_w;
  vte.vtx_w0_fmt = w_not_reciprocal;
  Write(regs, vte);
}

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() {
    CHECK(guard_band.Reset());
    REX_SETTINGS().Unregister(*this);
  }
};

constexpr u32 kMaxViewport = 16384;

HostViewport Viewport(const XenosOwner& settings, const RegisterFile& regs,
                      const DrawClippingHost& host = {}) {
  HostViewport viewport{};
  rex::gpu::draw_state::GetHostViewport(settings, regs, 1, 1, false, kMaxViewport, kMaxViewport,
                                        true, reg::RB_DEPTHCONTROL{}, false, false, false, viewport,
                                        rex::xenos::MSAASamples::k1X, host);
  return viewport;
}

/** The host window position of a clip space position with W = 1 on an axis. */
f32 HostWindow(const HostViewport& viewport, u32 axis, f32 clip) {
  f32 ndc = clip * viewport.ndc_scale[axis] + viewport.ndc_offset[axis];
  return static_cast<f32>(viewport.xy_offset[axis]) +
         (ndc + 1.0f) * 0.5f * static_cast<f32>(viewport.xy_extent[axis]);
}

HostViewportKey Key(const RegisterFile& regs, bool guard_band, const DrawClippingHost& host = {}) {
  return MakeHostViewportKey(true, regs, 1, 1, false, kMaxViewport, kMaxViewport, true,
                             reg::RB_DEPTHCONTROL{}, false, false, false,
                             rex::xenos::MSAASamples::k1X, guard_band, host);
}

}  // namespace

REX_TEST_CASE("The guard band adjust reset values are written only on request",
              "[gpu][draw_state][guard_band]") {
  auto regs = std::make_unique<RegisterFile>();
  CHECK((*regs)[Register::PA_CL_GB_HORZ_CLIP_ADJ] == 0);
  CHECK((*regs)[Register::PA_CL_GB_VERT_CLIP_ADJ] == 0);
  CHECK((*regs)[Register::PA_CL_GB_HORZ_DISC_ADJ] == 0);
  CHECK((*regs)[Register::PA_CL_GB_VERT_DISC_ADJ] == 0);
  regs->SetGuardBandAdjustResetValues();
  CHECK(regs->Get<f32>(Register::PA_CL_GB_HORZ_CLIP_ADJ) == 2.0f);
  CHECK(regs->Get<f32>(Register::PA_CL_GB_VERT_CLIP_ADJ) == 2.0f);
  CHECK(regs->Get<f32>(Register::PA_CL_GB_HORZ_DISC_ADJ) == 1.0f);
  CHECK(regs->Get<f32>(Register::PA_CL_GB_VERT_DISC_ADJ) == 1.0f);
  CHECK((*regs)[Register::PA_CL_CLIP_CNTL] == 0);
  CHECK((*regs)[Register::PA_SU_VTX_CNTL] == 0);
}

REX_TEST_CASE("The command processor writes the guard band adjust reset values with the setting",
              "[gpu][draw_state][guard_band]") {
  for (bool guard_band : {false, true}) {
    rex::test::ReleaseTestMemory();
    rex::test::FakeTitleContext title(rex::test::GetTestMemory());
    rex::test::FakeDriverContext context;
    rex::gpu::null::NullXenosGraphicsDriver driver;
    REQUIRE(driver.Initialize(context));
    REQUIRE(driver.guard_band.Set(guard_band));
    REQUIRE(driver.register_reset_defaults.Set(false));
    REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));
    const u32 clip_adj = guard_band ? 0x40000000u : 0u;
    const u32 disc_adj = guard_band ? 0x3F800000u : 0u;
    CHECK(driver.ReadRegister(std::to_underlying(Register::PA_CL_GB_HORZ_CLIP_ADJ)) == clip_adj);
    CHECK(driver.ReadRegister(std::to_underlying(Register::PA_CL_GB_VERT_CLIP_ADJ)) == clip_adj);
    CHECK(driver.ReadRegister(std::to_underlying(Register::PA_CL_GB_HORZ_DISC_ADJ)) == disc_adj);
    CHECK(driver.ReadRegister(std::to_underlying(Register::PA_CL_GB_VERT_DISC_ADJ)) == disc_adj);
    driver.DetachTitle();
    CHECK(driver.guard_band.Reset());
    CHECK(driver.register_reset_defaults.Reset());
    driver.Shutdown();
  }
  rex::test::ReleaseTestMemory();
}

REX_TEST_CASE("With clipping off a viewport as wide as the host maps to the identity",
              "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  // 41 is one of the widths where dividing once and multiplying rounds the scale away from 1.
  for (const u32 width : {41u, 1280u}) {
    auto regs = MakeClippedDraw();
    SetClip(*regs, true);
    WriteFloat(*regs, Register::PA_CL_VPORT_XSCALE, static_cast<f32>(width) * 0.5f);
    WriteFloat(*regs, Register::PA_CL_VPORT_XOFFSET, static_cast<f32>(width) * 0.5f);
    HostViewport viewport{};
    rex::gpu::draw_state::GetHostViewport(settings, *regs, 1, 1, false, width, kMaxViewport, true,
                                          reg::RB_DEPTHCONTROL{}, false, false, false, viewport,
                                          rex::xenos::MSAASamples::k1X, DrawClippingHost{});
    CAPTURE(width);
    CHECK(viewport.xy_extent[0] == width);
    CHECK(viewport.ndc_scale[0] == 1.0f);
  }
}

REX_TEST_CASE("Without the guard band clip_disable alone decides the clipping",
              "[gpu][draw_state][guard_band]") {
  for (PrimitiveType type :
       {PrimitiveType::kTriangleList, PrimitiveType::kRectangleList, PrimitiveType::kPointList}) {
    for (bool clip_disable : {false, true}) {
      auto regs = MakeClippedDraw(type);
      SetClip(*regs, clip_disable, 0b111);
      SetVertexFormats(*regs, true, true, false);
      const DrawClipping clipping = GetDrawClipping(*regs, false, kFullHost);
      DrawClipping expected;
      expected.primitives_clipped = !clip_disable;
      expected.depth_clamped = clip_disable;
      expected.xy_unclipped = clip_disable;
      CHECK(clipping == expected);
    }
  }
}

REX_TEST_CASE("With the guard band rectangle lists are unclipped with clamped depth",
              "[gpu][draw_state][guard_band]") {
  auto regs = MakeClippedDraw(PrimitiveType::kRectangleList);
  DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
  CHECK_FALSE(clipping.primitives_clipped);
  CHECK(clipping.xy_unclipped);
  CHECK(clipping.depth_clamped);
  CHECK_FALSE(clipping.guard_band_viewport);
  CHECK_FALSE(clipping.z_clip_distances);
  CHECK_FALSE(clipping.guard_band_clip_distances);
  CHECK_FALSE(clipping.discard_band_cull_distances);

  // Without depth clamping the host still clips rectangle lists at the Z planes.
  clipping = GetDrawClipping(*regs, true, DrawClippingHost{false, true, true});
  CHECK(clipping.xy_unclipped);
  CHECK_FALSE(clipping.depth_clamped);

  // With clip_disable the depth is clamped as without the guard band.
  SetClip(*regs, true);
  clipping = GetDrawClipping(*regs, true, DrawClippingHost{});
  CHECK(clipping.depth_clamped);
  CHECK(clipping.xy_unclipped);
}

REX_TEST_CASE("With the guard band the Direct3D formats clip X and Y in the host viewport",
              "[gpu][draw_state][guard_band]") {
  auto regs = MakeClippedDraw();
  const DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
  CHECK(clipping.primitives_clipped);
  CHECK(clipping.guard_band_viewport);
  CHECK_FALSE(clipping.xy_unclipped);
  CHECK_FALSE(clipping.depth_clamped);
  CHECK_FALSE(clipping.z_clip_distances);
  CHECK_FALSE(clipping.guard_band_clip_distances);
  // The 1.0 discard band covers the 1280x720 scissor, so triangles need no cull distances.
  CHECK_FALSE(clipping.discard_band_cull_distances);
}

REX_TEST_CASE("With the guard band the divided formats clip the raw position with clip distances",
              "[gpu][draw_state][guard_band]") {
  SECTION("Z divided by W") {
    auto regs = MakeClippedDraw();
    SetVertexFormats(*regs, false, true, true);
    const DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
    CHECK(clipping.z_clip_distances);
    CHECK_FALSE(clipping.z_clip_near_at_minus_w);
    CHECK(clipping.depth_clamped);
    CHECK_FALSE(clipping.guard_band_clip_distances);
    CHECK(clipping.guard_band_viewport);
  }
  SECTION("XY divided by W") {
    auto regs = MakeClippedDraw();
    SetVertexFormats(*regs, true, false, true);
    const DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
    CHECK_FALSE(clipping.z_clip_distances);
    CHECK_FALSE(clipping.depth_clamped);
    CHECK(clipping.guard_band_clip_distances);
    CHECK(clipping.xy_unclipped);
    CHECK_FALSE(clipping.guard_band_viewport);
  }
  SECTION("W given as 1/W converts every component") {
    auto regs = MakeClippedDraw();
    SetVertexFormats(*regs, false, false, false);
    auto clip = regs->Get<reg::PA_CL_CLIP_CNTL>();
    clip.dx_clip_space_def = 0;
    Write(*regs, clip);
    const DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
    CHECK(clipping.z_clip_distances);
    CHECK(clipping.z_clip_near_at_minus_w);
    CHECK(clipping.guard_band_clip_distances);
    CHECK(clipping.depth_clamped);
    CHECK(clipping.xy_unclipped);
  }
  SECTION("hosts without clip distances or depth clamping clip the converted position") {
    for (const DrawClippingHost& host :
         {DrawClippingHost{false, true, true}, DrawClippingHost{true, false, true}}) {
      auto regs = MakeClippedDraw();
      SetVertexFormats(*regs, true, true, false);
      const DrawClipping clipping = GetDrawClipping(*regs, true, host);
      CHECK_FALSE(clipping.z_clip_distances);
      CHECK_FALSE(clipping.guard_band_clip_distances);
      CHECK_FALSE(clipping.depth_clamped);
      CHECK(clipping.guard_band_viewport);
    }
  }
}

REX_TEST_CASE("Raw position distances fit in 8 after the user clip planes and vertex kill",
              "[gpu][draw_state][guard_band]") {
  // ucp count + 1 (vertex kill) + 2 (Z) + 4 (XY) must stay within 8.
  for (u32 ucp_ena = 0; ucp_ena < 64; ++ucp_ena) {
    const u32 ucp_count = static_cast<u32>(std::popcount(ucp_ena));
    auto regs = MakeClippedDraw();
    SetClip(*regs, false, ucp_ena);
    SetVertexFormats(*regs, false, false, false);
    const DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
    CHECK(clipping.z_clip_distances == (ucp_count + 1 + 2 <= 8));
    CHECK(clipping.guard_band_clip_distances ==
          (ucp_count + 1 + (clipping.z_clip_distances ? 2 : 0) + 4 <= 8));
    const u32 used = ucp_count + 1 + (clipping.z_clip_distances ? 2 : 0) +
                     (clipping.guard_band_clip_distances ? 4 : 0) +
                     (clipping.discard_band_cull_distances ? 4 : 0);
    CHECK(used <= 8);
    // The host viewport clips X and Y whenever the clip distances don't.
    CHECK(clipping.guard_band_viewport == !clipping.guard_band_clip_distances);
    CHECK(clipping.depth_clamped == clipping.z_clip_distances);
  }
}

REX_TEST_CASE("The discard band culls where it doesn't cover the scissor or reaches past vertices",
              "[gpu][draw_state][guard_band]") {
  SECTION("a discard band inside the scissor") {
    auto regs = MakeClippedDraw();
    WriteFloat(*regs, Register::PA_CL_GB_HORZ_DISC_ADJ, 0.5f);
    CHECK(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
    CHECK_FALSE(GetDrawClipping(*regs, true, kFullHost, false).discard_band_cull_distances);
    CHECK_FALSE(GetDrawClipping(*regs, true, DrawClippingHost{true, true, false})
                    .discard_band_cull_distances);
    CHECK_FALSE(GetDrawClipping(*regs, false, kFullHost).discard_band_cull_distances);
  }
  SECTION("a NaN discard band") {
    auto regs = MakeClippedDraw();
    WriteFloat(*regs, Register::PA_CL_GB_VERT_DISC_ADJ, std::bit_cast<f32>(0x7FC00000u));
    CHECK(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
  }
  SECTION("points and lines") {
    for (PrimitiveType type : {PrimitiveType::kPointList, PrimitiveType::kLineList}) {
      auto regs = MakeClippedDraw(type);
      CHECK(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
    }
  }
  SECTION("triangles drawn as lines") {
    auto regs = MakeClippedDraw();
    reg::PA_SU_SC_MODE_CNTL mode{};
    mode.poly_mode = rex::xenos::PolygonModeEnable::kDualMode;
    mode.polymode_front_ptype = rex::xenos::PolygonType::kLines;
    mode.polymode_back_ptype = rex::xenos::PolygonType::kTriangles;
    Write(*regs, mode);
    CHECK(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
  }
  SECTION("an empty scissor") {
    auto regs = MakeClippedDraw();
    WriteFloat(*regs, Register::PA_CL_GB_HORZ_DISC_ADJ, 0.5f);
    reg::PA_SC_WINDOW_SCISSOR_BR scissor_br{};
    Write(*regs, scissor_br);
    CHECK_FALSE(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
  }
  SECTION("not with the divided XY or reciprocal W formats") {
    auto regs = MakeClippedDraw(PrimitiveType::kPointList);
    SetVertexFormats(*regs, true, false, true);
    CHECK_FALSE(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
    SetVertexFormats(*regs, false, false, false);
    CHECK_FALSE(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
  }
  SECTION("not past 8 distances") {
    auto regs = MakeClippedDraw(PrimitiveType::kPointList);
    SetClip(*regs, false, 0b111);
    CHECK(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
    SetClip(*regs, false, 0b1111);
    CHECK_FALSE(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
    // With Z divided by W, the Z clip distances come first.
    SetClip(*regs, false, 0b1);
    SetVertexFormats(*regs, false, true, true);
    const DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
    CHECK(clipping.z_clip_distances);
    CHECK(clipping.discard_band_cull_distances);
    SetClip(*regs, false, 0b11);
    const DrawClipping clipping_2 = GetDrawClipping(*regs, true, kFullHost);
    CHECK(clipping_2.z_clip_distances);
    CHECK_FALSE(clipping_2.discard_band_cull_distances);
  }
  SECTION("not for unclipped draws") {
    auto regs = MakeClippedDraw(PrimitiveType::kPointList);
    SetClip(*regs, true);
    CHECK_FALSE(GetDrawClipping(*regs, true, kFullHost).discard_band_cull_distances);
  }
}

REX_TEST_CASE("The guard band setting is off by default", "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  CHECK_FALSE(settings.guard_band.Get());
}

REX_TEST_CASE("The guard band host viewport covers the guard band pixel centers",
              "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  auto regs = MakeClippedDraw();
  WriteFloat(*regs, Register::PA_CL_GB_HORZ_CLIP_ADJ, 2.0f);
  WriteFloat(*regs, Register::PA_CL_GB_VERT_CLIP_ADJ, 3.0f);

  const HostViewport viewport_off = Viewport(settings, *regs);
  REQUIRE(settings.guard_band.Set(true));
  const HostViewport viewport = Viewport(settings, *regs);

  // Without the guard band the host viewport is the guest viewport.
  CHECK(viewport_off.xy_offset[0] == 0);
  CHECK(viewport_off.xy_extent[0] == 1280);
  CHECK(viewport_off.xy_offset[1] == 0);
  CHECK(viewport_off.xy_extent[1] == 720);

  // X: 640.5 +- 1280 is -639.5 to 1920.5, pixels -640 to 1919 have their centers inside.
  CHECK(viewport.xy_offset[0] == -640);
  CHECK(viewport.xy_extent[0] == 2560);
  // Y: 360.5 +- 1080 is -719.5 to 1440.5.
  CHECK(viewport.xy_offset[1] == -720);
  CHECK(viewport.xy_extent[1] == 2160);

  // Both map the clip space to the same guest window positions, with the half pixel offset.
  for (f32 clip : {-3.0f, -2.0f, -1.0f, -0.25f, 0.0f, 1.0f, 2.0f}) {
    CHECK(HostWindow(viewport, 0, clip) == Catch::Approx(640.5f + 640.0f * clip).margin(1e-3));
    CHECK(HostWindow(viewport_off, 0, clip) == Catch::Approx(640.5f + 640.0f * clip).margin(1e-3));
    CHECK(HostWindow(viewport, 1, clip) == Catch::Approx(360.5f - 360.0f * clip).margin(1e-3));
  }
  // The guard band edges are within half a pixel of the host viewport edges.
  CHECK(std::abs(HostWindow(viewport, 0, 2.0f) - 1920.0f) <= 0.5f);
  CHECK(std::abs(HostWindow(viewport, 0, -2.0f) - -640.0f) <= 0.5f);
  // The depth is still clipped at the viewport's Z range.
  CHECK(viewport.z_min == viewport_off.z_min);
  CHECK(viewport.z_max == viewport_off.z_max);
  CHECK(viewport.ndc_scale[2] == viewport_off.ndc_scale[2]);
}

REX_TEST_CASE(
    "The guard band host viewport is limited to 8192 pixels each way and the host maximum",
    "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  REQUIRE(settings.guard_band.Set(true));
  auto regs = MakeClippedDraw();
  const HostViewport viewport = Viewport(settings, *regs);
  // GPU_GUARDBANDFACTOR(8192, 640) * 640 is 8832, limited to 8192.
  CHECK(viewport.xy_offset[0] == 640 - 8192);
  CHECK(viewport.xy_extent[0] == kMaxViewport);
  CHECK(HostWindow(viewport, 0, 1.0f) == Catch::Approx(1280.5f).margin(1e-2));

  SECTION("a NaN or negative guard band keeps no pixel") {
    WriteFloat(*regs, Register::PA_CL_GB_HORZ_CLIP_ADJ, -1.0f);
    const HostViewport negative = Viewport(settings, *regs);
    CHECK(negative.xy_extent[0] <= 1);
  }
}

REX_TEST_CASE("Rectangle lists get an unclipped host viewport with the depth clamped to 0...1",
              "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  auto regs = MakeClippedDraw(PrimitiveType::kRectangleList);
  WriteFloat(*regs, Register::PA_CL_VPORT_ZSCALE, 0.5f);
  WriteFloat(*regs, Register::PA_CL_VPORT_ZOFFSET, 0.25f);
  const DrawClippingHost clamp_host{true, false, false};
  const HostViewport viewport_off = Viewport(settings, *regs, clamp_host);
  CHECK(viewport_off.xy_extent[0] == 1280);
  CHECK(viewport_off.z_min == 0.25f);
  CHECK(viewport_off.z_max == 0.75f);

  REQUIRE(settings.guard_band.Set(true));
  const HostViewport viewport = Viewport(settings, *regs, clamp_host);
  CHECK(viewport.xy_offset[0] == 640 - 8192);
  CHECK(viewport.xy_extent[0] == kMaxViewport);
  CHECK(viewport.z_min == 0.0f);
  CHECK(viewport.z_max == 1.0f);
  CHECK(viewport.ndc_scale[2] == 0.5f);
  CHECK(viewport.ndc_offset[2] == 0.25f);

  // Without depth clamping the host clips at the viewport's Z range.
  const HostViewport viewport_no_clamp = Viewport(settings, *regs);
  CHECK(viewport_no_clamp.z_min == 0.25f);
  CHECK(viewport_no_clamp.z_max == 0.75f);
}

REX_TEST_CASE("Raw position clip distances move the clipping out of the host viewport",
              "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  REQUIRE(settings.guard_band.Set(true));
  auto regs = MakeClippedDraw();
  SetVertexFormats(*regs, true, true, true);
  const DrawClippingHost full_host{true, true, true};
  const HostViewport viewport = Viewport(settings, *regs, full_host);
  CHECK(viewport.xy_extent[0] == kMaxViewport);
  CHECK(viewport.z_min == 0.0f);
  CHECK(viewport.z_max == 1.0f);
  // Without clip distances the host viewport clips the converted position at the guard band.
  const HostViewport viewport_no_distances = Viewport(settings, *regs, {true, false, true});
  CHECK(viewport_no_distances.xy_extent[0] == kMaxViewport);
  WriteFloat(*regs, Register::PA_CL_GB_HORZ_CLIP_ADJ, 2.0f);
  CHECK(Viewport(settings, *regs, {true, false, true}).xy_extent[0] == 2560);
  CHECK(Viewport(settings, *regs, full_host).xy_extent[0] == kMaxViewport);
}

REX_TEST_CASE("Point user planes keep a zero viewport scale out of the host NDC scale",
              "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  REQUIRE(settings.guard_band.Set(true));
  auto regs = MakeClippedDraw(PrimitiveType::kPointList);
  SetClip(*regs, false, 0b1);
  auto clip = regs->Get<reg::PA_CL_CLIP_CNTL>();
  clip.ps_ucp_mode = 2;
  Write(*regs, clip);
  SetVertexFormats(*regs, true, true, true);

  // A nonzero scale still uses the raw distances.
  DrawClipping clipping = GetDrawClipping(*regs, true, kFullHost);
  CHECK(clipping.z_clip_distances);
  CHECK(clipping.guard_band_clip_distances);

  // Z: the host clips the converted Z as without the guard band.
  WriteFloat(*regs, Register::PA_CL_VPORT_ZSCALE, 0.0f);
  clipping = GetDrawClipping(*regs, true, kFullHost);
  CHECK_FALSE(clipping.z_clip_distances);
  CHECK_FALSE(clipping.depth_clamped);
  CHECK(clipping.guard_band_clip_distances);
  CHECK(Viewport(settings, *regs, kFullHost).ndc_scale[2] != 0.0f);

  // X and Y: the host viewport clips at the guard band.
  WriteFloat(*regs, Register::PA_CL_VPORT_ZSCALE, 1.0f);
  for (Register scale : {Register::PA_CL_VPORT_XSCALE, Register::PA_CL_VPORT_YSCALE}) {
    auto zero_scale = std::make_unique<RegisterFile>(*regs);
    WriteFloat(*zero_scale, scale, 0.0f);
    clipping = GetDrawClipping(*zero_scale, true, kFullHost);
    CHECK(clipping.z_clip_distances);
    CHECK_FALSE(clipping.guard_band_clip_distances);
    CHECK(clipping.guard_band_viewport);
    const HostViewport viewport = Viewport(settings, *zero_scale, kFullHost);
    CHECK(viewport.ndc_scale[0] != 0.0f);
    CHECK(viewport.ndc_scale[1] != 0.0f);
  }

  // Without the per corner planes, or for other primitives, the zero scale is kept.
  WriteFloat(*regs, Register::PA_CL_VPORT_ZSCALE, 0.0f);
  clip.ps_ucp_mode = 1;
  Write(*regs, clip);
  CHECK(GetDrawClipping(*regs, true, kFullHost).z_clip_distances);
  CHECK(Viewport(settings, *regs, kFullHost).ndc_scale[2] == 0.0f);
  clip.ps_ucp_mode = 2;
  Write(*regs, clip);
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = PrimitiveType::kTriangleList;
  Write(*regs, initiator);
  CHECK(GetDrawClipping(*regs, true, kFullHost).z_clip_distances);
}

REX_TEST_CASE("The host viewport key holds the guard band only where it applies",
              "[gpu][draw_state][guard_band]") {
  auto regs = MakeClippedDraw();
  const HostViewportKey off = Key(*regs, false);
  const HostViewportKey on = Key(*regs, true);
  CHECK(off != on);
  WriteFloat(*regs, Register::PA_CL_GB_HORZ_CLIP_ADJ, 3.0f);
  CHECK(Key(*regs, false) == off);
  CHECK(Key(*regs, true) != on);
  // Rectangle lists ignore the guard band but not the host depth clamping.
  auto rectangles = MakeClippedDraw(PrimitiveType::kRectangleList);
  const HostViewportKey rectangles_key = Key(*rectangles, true, {true, false, false});
  WriteFloat(*rectangles, Register::PA_CL_GB_HORZ_CLIP_ADJ, 3.0f);
  CHECK(Key(*rectangles, true, {true, false, false}) == rectangles_key);
  CHECK(Key(*rectangles, true, {false, false, false}) != rectangles_key);
}

REX_TEST_CASE("The host viewport cache follows the guard band setting",
              "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  auto regs = MakeClippedDraw();
  HostViewportCache cache;
  HostViewport viewport{};
  const auto get = [&] {
    return cache.Get(settings, *regs, 1, 1, false, kMaxViewport, kMaxViewport, true,
                     reg::RB_DEPTHCONTROL{}, false, false, false, viewport);
  };
  CHECK(get());
  CHECK(viewport.xy_extent[0] == 1280);
  CHECK_FALSE(get());
  REQUIRE(settings.guard_band.Set(true));
  CHECK(get());
  CHECK(viewport.xy_extent[0] == kMaxViewport);
  CHECK_FALSE(get());
  WriteFloat(*regs, Register::PA_CL_GB_HORZ_CLIP_ADJ, 2.0f);
  CHECK(get());
  CHECK(viewport.xy_extent[0] == 2560);
}

REX_TEST_CASE("The draw extent estimate follows the guard band", "[gpu][draw_state][guard_band]") {
  XenosOwner settings;
  rex::test::FakeTitleContext memory(rex::test::GetTestMemory());
  auto regs = MakeClippedDraw();
  WriteFloat(*regs, Register::PA_CL_GB_VERT_CLIP_ADJ, 1.5f);
  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br{};
  scissor_br.br_x = 4096;
  scissor_br.br_y = 4096;
  Write(*regs, scissor_br);
  const std::vector<u32> ucode = rex::test::BuildVertexUcode(1, 1);
  rex::gpu::Shader shader(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                          std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::DrawExtentEstimator estimator(*regs, settings, memory);

  // The viewport bottom, 360.5 + 360.
  CHECK(estimator.EstimateMaxY(false, shader) == 720);
  REQUIRE(settings.guard_band.Set(true));
  // 360.5 + 540 = 900.5, rows 0 to 899 have their centers above it.
  CHECK(estimator.EstimateMaxY(false, shader) == 900);
  // XY divided by W isn't bounded by the guard band.
  SetVertexFormats(*regs, true, false, true);
  CHECK(estimator.EstimateMaxY(false, shader) == 4096);
  // Rectangle lists are unclipped, bound by the scissor without the vertex estimate.
  SetVertexFormats(*regs, false, false, true);
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = PrimitiveType::kRectangleList;
  Write(*regs, initiator);
  CHECK(estimator.EstimateMaxY(false, shader) == 4096);
}
