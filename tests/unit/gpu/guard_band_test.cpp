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

#include <bit>
#include <memory>

#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::draw_state::DrawClipping;
using rex::gpu::draw_state::DrawClippingHost;
using rex::gpu::draw_state::GetDrawClipping;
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

}  // namespace

REX_TEST_CASE("A new register file holds the guard band adjust reset values",
              "[gpu][draw_state][guard_band]") {
  auto regs = std::make_unique<RegisterFile>();
  CHECK(regs->Get<f32>(Register::PA_CL_GB_HORZ_CLIP_ADJ) == 2.0f);
  CHECK(regs->Get<f32>(Register::PA_CL_GB_VERT_CLIP_ADJ) == 2.0f);
  CHECK(regs->Get<f32>(Register::PA_CL_GB_HORZ_DISC_ADJ) == 1.0f);
  CHECK(regs->Get<f32>(Register::PA_CL_GB_VERT_DISC_ADJ) == 1.0f);
  CHECK((*regs)[Register::PA_CL_CLIP_CNTL] == 0);
  CHECK((*regs)[Register::PA_SU_VTX_CNTL] == 0);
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
