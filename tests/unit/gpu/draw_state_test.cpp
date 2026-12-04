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

#include <bit>
#include <memory>

#include <rex/settings_registry.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/xenos_settings.h"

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

/**
 * Returns the host viewport of a 1280x720 guest viewport drawn with a window offset, as a tile of
 * predicated tiling is.
 */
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

}  // namespace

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

REX_TEST_CASE("A tile at a negative window offset keeps the viewport's size and scale",
              "[gpu][draw_state]") {
  const auto tile_0 = ViewportWithWindowOffset(0);
  const auto tile_1 = ViewportWithWindowOffset(-608);
  CHECK(static_cast<rex::i32>(tile_0.xy_offset[0]) == 0);
  CHECK(tile_0.xy_extent[0] == 1280);
  CHECK(static_cast<rex::i32>(tile_1.xy_offset[0]) == -608);
  CHECK(tile_1.xy_extent[0] == 1280);
  CHECK(tile_1.ndc_scale[0] == tile_0.ndc_scale[0]);
  CHECK(tile_1.ndc_offset[0] == tile_0.ndc_offset[0]);
}
