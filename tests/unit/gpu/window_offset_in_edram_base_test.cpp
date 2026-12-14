/**
 * @file        tests/unit/gpu/window_offset_in_edram_base_test.cpp
 * @brief       Window offsets moved into the render target EDRAM bases for predicated tiling.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <memory>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "test_memory.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;
using rex::u64;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::MSAASamples;
using rex::xenos::RegisterFile;
namespace draw_state = rex::gpu::draw_state;
namespace reg = rex::xenos::reg;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

/**
 * A predicated tile: a 1280 pixel 4x MSAA surface, 32 tiles of 40x8 pixels a row, with the window
 * scissor over screen rows [top, bottom) and the window offset (x_offset, y_offset).
 */
struct Tile {
  std::unique_ptr<RegisterFile> regs = std::make_unique<RegisterFile>();

  Tile(i32 x_offset, i32 y_offset, u32 top, u32 bottom, MSAASamples msaa = MSAASamples::k4X) {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = 1280;
    surface.msaa_samples = msaa;
    Write(*regs, surface);
    reg::PA_SU_SC_MODE_CNTL mode{};
    mode.vtx_window_offset_enable = 1;
    Write(*regs, mode);
    reg::PA_SC_WINDOW_OFFSET window_offset{};
    window_offset.window_x_offset = x_offset;
    window_offset.window_y_offset = y_offset;
    Write(*regs, window_offset);
    SetScissor(static_cast<u32>(-x_offset), top, static_cast<u32>(-x_offset) + 1280, bottom);
    reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
    screen_br.br_x = 8192;
    screen_br.br_y = 8192;
    Write(*regs, screen_br);
    SetColor(0, 0, ColorRenderTargetFormat::k_8_8_8_8);
  }

  void SetScissor(u32 left, u32 top, u32 right, u32 bottom, bool offset_disable = false) const {
    reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
    window_tl.tl_x = left;
    window_tl.tl_y = top;
    window_tl.window_offset_disable = offset_disable;
    Write(*regs, window_tl);
    reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
    window_br.br_x = right;
    window_br.br_y = bottom;
    Write(*regs, window_br);
  }

  void SetScreenScissorBottom(u32 bottom) const {
    reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
    screen_br.br_x = 8192;
    screen_br.br_y = static_cast<rex::i32>(bottom);
    Write(*regs, screen_br);
  }

  void SetColor(u32 index, u32 base_tiles, ColorRenderTargetFormat format) const {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_base = base_tiles;
    color_info.color_format = format;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[index]] = color_info.value;
  }

  /** The window offset tiles with depth tested and the color render targets in color_mask. */
  i32 OffsetTiles(bool host_render_targets, bool& kept_in_viewport, u32 color_mask = 0) const {
    reg::RB_DEPTHCONTROL depth_control{};
    depth_control.z_enable = 1;
    return draw_state::GetWindowOffsetTiles(*regs, depth_control, color_mask, host_render_targets,
                                            kept_in_viewport);
  }

  draw_state::Scissor Scissor(bool window_offset_in_edram_base) const {
    draw_state::Scissor scissor;
    draw_state::GetScissor(*regs, scissor, true, window_offset_in_edram_base);
    return scissor;
  }
};

class AnalyzedShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

 protected:
  std::unique_ptr<Translation> CreateTranslationInstance(u64 modification) override {
    return std::make_unique<Translation>(*this, modification);
  }
};

constexpr std::array<u32, 6> kUcode{0, 0, 0, 0, 0, 0};

/** EstimateMaxY of the tile without running the vertex shader. */
u32 EstimateMaxY(const Tile& tile, bool window_offset_in_edram_base, bool guard_band = false) {
  XenosOwner settings;
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.guard_band", guard_band ? "true" : "false"));
  rex::test::FakeTitleContext memory{rex::test::GetTestMemory()};
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  rex::gpu::DrawExtentEstimator estimator(*tile.regs, settings, memory);
  u32 max_y = estimator.EstimateMaxY(false, shader, window_offset_in_edram_base);
  CHECK(REX_SETTINGS().Reset("gpu.xenos.guard_band"));
  return max_y;
}

/** Enables the Y viewport scale and offset, 360 each. */
void SetViewportY(RegisterFile& regs) {
  reg::PA_CL_VTE_CNTL vte{};
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  vte.vtx_w0_fmt = 1;
  Write(regs, vte);
  regs[rex::xenos::Register::PA_CL_VPORT_YSCALE] = std::bit_cast<u32>(360.0f);
  regs[rex::xenos::Register::PA_CL_VPORT_YOFFSET] = std::bit_cast<u32>(360.0f);
  regs[rex::xenos::Register::PA_CL_GB_VERT_CLIP_ADJ] = std::bit_cast<u32>(1.0f);
}

/** Host render target cache with device-free render targets. */
class TestRenderTargetCache final : public rex::gpu::RenderTargetCache {
 public:
  TestRenderTargetCache(const RegisterFile& regs, const rex::gpu::XenosSettings& settings,
                        rex::IPhysicalMemory& memory, Path path = Path::kHostRenderTargets)
      : RenderTargetCache(regs, settings, memory, 1, 1), path_(path) {
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::GetResolveCopyRectanglesToDump;
  using RenderTargetCache::PixelShaderInterlockFullEDRAMBarrierPlaced;
  using RenderTargetCache::RenderTargetKey;
  using RenderTargetCache::ResolveCopyDumpRectangle;
  using RenderTargetCache::SetWindowOffsetInEDRAMBase;
  using RenderTargetCache::Transfer;

  Path GetPath() const override { return path_; }

  u64 frame = 1;
  /** RequestPixelShaderInterlockBarrier calls, each placing a full barrier. */
  u32 barriers = 0;

 protected:
  bool IsGammaFormatHostStorageSeparate() const override { return false; }
  u32 GetMaxRenderTargetWidth() const override { return 16384; }
  u32 GetMaxRenderTargetHeight() const override { return 16384; }
  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override {
    return std::make_unique<TestRenderTarget>(key);
  }
  bool IsHostDepthEncodingDifferent(rex::xenos::DepthRenderTargetFormat) const override {
    return false;
  }
  u64 GetRenderTargetUseFrame() const override { return frame; }
  void RequestPixelShaderInterlockBarrier() override {
    ++barriers;
    PixelShaderInterlockFullEDRAMBarrierPlaced();
  }

 private:
  class TestRenderTarget final : public RenderTarget {
   public:
    explicit TestRenderTarget(RenderTargetKey key) : RenderTarget(key) {}
  };

  Path path_;
};

using RenderTargetKey = TestRenderTargetCache::RenderTargetKey;
using Transfer = TestRenderTargetCache::Transfer;
using ResolveCopyDumpRectangle = TestRenderTargetCache::ResolveCopyDumpRectangle;
using Path = TestRenderTargetCache::Path;

/** A tile drawn with a render target cache, with clipping disabled so the extent is the scissor. */
struct CacheFixture {
  XenosOwner settings;
  rex::test::FakeTitleContext memory{rex::test::GetTestMemory()};
  Tile tile;
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  TestRenderTargetCache cache;

  CacheFixture(Tile tile_in, Path path, bool window_offset_in_edram_base = true)
      : tile(std::move(tile_in)), cache(*tile.regs, settings, memory, path) {
    cache.SetWindowOffsetInEDRAMBase(window_offset_in_edram_base);
    reg::PA_CL_CLIP_CNTL clip{};
    clip.clip_disable = 1;
    Write(*tile.regs, clip);
  }

  /** Draws to the color render targets in color_mask, testing depth at depth_base if set. */
  bool Draw(u32 color_mask, bool depth = false, u32 depth_base = 0) {
    reg::RB_DEPTHCONTROL depth_control{};
    depth_control.z_enable = depth;
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_base = depth_base;
    Write(*tile.regs, depth_info);
    return cache.Update(true, depth_control, color_mask, shader);
  }

  /** The owners of rows of tiles from base, row_length tiles long. */
  std::vector<ResolveCopyDumpRectangle> Owners(u32 base, u32 rows, u32 row_length = 32) const {
    std::vector<ResolveCopyDumpRectangle> rectangles;
    cache.GetResolveCopyRectanglesToDump(base, row_length, rows, row_length, rectangles);
    return rectangles;
  }

  /** The key of the only owner of rows of tiles from base, which own all of them. */
  RenderTargetKey Owner(u32 base, u32 rows, u32 row_length = 32) const {
    std::vector<ResolveCopyDumpRectangle> owners = Owners(base, rows, row_length);
    REQUIRE(owners.size() == 1);
    CHECK(owners[0].row_first == 0);
    CHECK(owners[0].rows == rows);
    CHECK(owners[0].row_first_start == 0);
    CHECK(owners[0].row_last_end == row_length);
    return owners[0].render_target->GetKey();
  }
};

/** A 1280 pixel 4x MSAA render target key, 32 tiles a row at 32bpp. */
RenderTargetKey Key(u32 base_tiles, ColorRenderTargetFormat format, bool next_period = false) {
  RenderTargetKey key;
  key.base_tiles = base_tiles;
  key.pitch_tiles_at_32bpp = 32;
  key.msaa_samples = MSAASamples::k4X;
  key.resource_format = static_cast<u32>(format);
  key.next_period = next_period;
  return key;
}

void CheckScissor(const draw_state::Scissor& scissor, u32 x, u32 y, u32 width, u32 height) {
  CHECK(scissor.offset[0] == x);
  CHECK(scissor.offset[1] == y);
  CHECK(scissor.extent[0] == width);
  CHECK(scissor.extent[1] == height);
}

}  // namespace

REX_TEST_CASE("The scissor with the window offset in the EDRAM bases is at window offset 0",
              "[gpu][window_offset]") {
  // The second of three 240 row tiles, drawn at window rows [0, 240).
  Tile tile(0, -240, 240, 480);
  CheckScissor(tile.Scissor(false), 0, 0, 1280, 240);
  CheckScissor(tile.Scissor(true), 0, 240, 1280, 240);

  // Clamped to row 0 of the window before moving back, so it starts at the tile.
  tile.SetScissor(0, 200, 1280, 480);
  CheckScissor(tile.Scissor(false), 0, 0, 1280, 240);
  CheckScissor(tile.Scissor(true), 0, 240, 1280, 240);

  // The screen scissor clamps in window coordinates too.
  tile.SetScissor(0, 240, 1280, 480);
  tile.SetScreenScissorBottom(100);
  CheckScissor(tile.Scissor(false), 0, 0, 1280, 100);
  CheckScissor(tile.Scissor(true), 0, 240, 1280, 100);

  // Without the window offset on the scissor, both are the same.
  tile.SetScreenScissorBottom(8192);
  tile.SetScissor(0, 16, 1280, 64, true);
  CheckScissor(tile.Scissor(false), 0, 16, 1280, 48);
  CheckScissor(tile.Scissor(true), 0, 16, 1280, 48);
}

REX_TEST_CASE("The scissor with an x window offset in the EDRAM bases is clamped to the pitch",
              "[gpu][window_offset]") {
  Tile tile(-640, -240, 240, 480);
  tile.SetScissor(640, 240, 2560, 480);
  // 1920 window pixels wide, clamped to the 1280 pixel pitch, then moved 640 to the right.
  CheckScissor(tile.Scissor(false), 0, 0, 1280, 240);
  CheckScissor(tile.Scissor(true), 640, 240, 1280, 240);
}

REX_TEST_CASE("Window offsets go into the EDRAM bases only in whole tiles with no positive part",
              "[gpu][window_offset]") {
  bool kept = true;
  // 30 rows of 32 tiles up.
  Tile tile(0, -240, 240, 480);
  CHECK(tile.OffsetTiles(true, kept) == -960);
  CHECK_FALSE(kept);
  CHECK(tile.OffsetTiles(false, kept) == -960);
  CHECK_FALSE(kept);

  // No offset, a positive offset, or an offset the vertices don't take stays as it is.
  CHECK(Tile(0, 0, 0, 240).OffsetTiles(true, kept) == 0);
  CHECK_FALSE(kept);
  CHECK(Tile(0, 240, 0, 240).OffsetTiles(true, kept) == 0);
  CHECK_FALSE(kept);
  CHECK(Tile(-80, 240, 0, 240).OffsetTiles(false, kept) == 0);
  CHECK_FALSE(kept);
  Tile no_vertex_offset(0, -240, 240, 480);
  Write(*no_vertex_offset.regs, reg::PA_SU_SC_MODE_CNTL{});
  CHECK(no_vertex_offset.OffsetTiles(true, kept) == 0);
  CHECK_FALSE(kept);

  // A draw writing nothing doesn't use it.
  bool kept_unused = true;
  CHECK(draw_state::GetWindowOffsetTiles(*tile.regs, reg::RB_DEPTHCONTROL{}, 0, true,
                                         kept_unused) == 0);
  CHECK_FALSE(kept_unused);

  // Part of a tile stays in the viewport, 8 rows tall at 4x MSAA.
  CHECK(Tile(0, -244, 244, 484).OffsetTiles(false, kept) == 0);
  CHECK(kept);
  // As does an offset the window scissor doesn't take.
  Tile offset_disabled(0, -240, 240, 480);
  offset_disabled.SetScissor(0, 0, 1280, 240, true);
  CHECK(offset_disabled.OffsetTiles(false, kept) == 0);
  CHECK(kept);
}

REX_TEST_CASE("An x window offset goes into the EDRAM bases only with pixel shader interlock",
              "[gpu][window_offset]") {
  bool kept = false;
  Tile tile(-640, -240, 240, 480);
  // 16 tiles of 40 pixels left of 30 rows of 32 tiles up.
  CHECK(tile.OffsetTiles(false, kept) == -976);
  CHECK_FALSE(kept);
  CHECK(tile.OffsetTiles(true, kept) == 0);
  CHECK(kept);
}

REX_TEST_CASE("A window offset stays in the viewport when the rows run past one period",
              "[gpu][window_offset]") {
  bool kept = false;
  // The third tile ends 90 rows of 32 tiles down, 2880 tiles from the moved base.
  Tile tile(0, -480, 480, 720);
  CHECK(tile.OffsetTiles(true, kept) == 0);
  CHECK(kept);
  // The interlock wraps addresses.
  CHECK(tile.OffsetTiles(false, kept) == -1920);
  CHECK_FALSE(kept);
  // A screen scissor ending 32 window rows down keeps it to 64 rows, 2048 tiles.
  tile.SetScreenScissorBottom(32);
  CHECK(tile.OffsetTiles(true, kept) == -1920);
  CHECK_FALSE(kept);
  tile.SetScreenScissorBottom(33);
  CHECK(tile.OffsetTiles(true, kept) == 0);
  CHECK(kept);
}

REX_TEST_CASE("64bpp rows crossing into the next period keep the window offset in the viewport",
              "[gpu][window_offset]") {
  bool kept = false;
  // Rows [18, 36) at 64 tiles a row for 64bpp, from 1152 to 2304 tiles, crossing 2048.
  Tile crossing(0, -144, 144, 288);
  crossing.SetColor(1, 1024, ColorRenderTargetFormat::k_16_16_16_16);
  CHECK(crossing.OffsetTiles(true, kept, 0x00F) == -576);
  CHECK_FALSE(kept);
  CHECK(crossing.OffsetTiles(true, kept, 0x0F0) == 0);
  CHECK(kept);
  CHECK(crossing.OffsetTiles(false, kept, 0x0F0) == -576);
  CHECK_FALSE(kept);

  // Rows [36, 54), from 2304 to 3456 tiles, all in the next period.
  Tile next_period(0, -288, 288, 432);
  next_period.SetColor(0, 0, ColorRenderTargetFormat::k_16_16_16_16_FLOAT);
  CHECK(next_period.OffsetTiles(true, kept, 0x00F) == -1152);
  CHECK_FALSE(kept);

  // Rows [54, 72) end 2304 tiles down even at 32bpp.
  Tile past(0, -432, 432, 576);
  past.SetColor(0, 0, ColorRenderTargetFormat::k_32_32_FLOAT);
  CHECK(past.OffsetTiles(true, kept, 0x00F) == 0);
  CHECK(kept);
}

REX_TEST_CASE("Window offset tiles move EDRAM bases twice as far for 64bpp, wrapping",
              "[gpu][window_offset]") {
  STATIC_REQUIRE(draw_state::AddWindowOffsetToEDRAMBase(0, -960, false) == 1088);
  STATIC_REQUIRE(draw_state::AddWindowOffsetToEDRAMBase(0, -960, true) == 128);
  STATIC_REQUIRE(draw_state::AddWindowOffsetToEDRAMBase(1000, -960, false) == 40);
  STATIC_REQUIRE(draw_state::AddWindowOffsetToEDRAMBase(1000, -976, true) == 1096);
  STATIC_REQUIRE(draw_state::AddWindowOffsetToEDRAMBase(1000, 0, true) == 1000);
}

REX_TEST_CASE("The host viewport with the window offset in the EDRAM bases is at window offset 0",
              "[gpu][window_offset]") {
  XenosOwner settings;
  auto viewport = [&](i32 x_offset, i32 y_offset, bool window_offset_in_edram_base) {
    Tile tile(x_offset, y_offset, 0, 720);
    RegisterFile& regs = *tile.regs;
    reg::PA_CL_VTE_CNTL vte{};
    vte.vport_x_scale_ena = 1;
    vte.vport_x_offset_ena = 1;
    vte.vport_y_scale_ena = 1;
    vte.vport_y_offset_ena = 1;
    Write(regs, vte);
    regs[rex::xenos::Register::PA_CL_VPORT_XSCALE] = std::bit_cast<u32>(640.0f);
    regs[rex::xenos::Register::PA_CL_VPORT_XOFFSET] = std::bit_cast<u32>(640.0f);
    regs[rex::xenos::Register::PA_CL_VPORT_YSCALE] = std::bit_cast<u32>(-360.0f);
    regs[rex::xenos::Register::PA_CL_VPORT_YOFFSET] = std::bit_cast<u32>(360.0f);
    draw_state::HostViewport host_viewport{};
    draw_state::GetHostViewport(settings, regs, 1, 1, false, 8192, 8192, true,
                                reg::RB_DEPTHCONTROL{}, false, false, false, host_viewport,
                                MSAASamples::k1X, {}, window_offset_in_edram_base);
    return host_viewport;
  };
  draw_state::HostViewport at_zero = viewport(0, 0, false);
  draw_state::HostViewport offset = viewport(-640, -240, false);
  draw_state::HostViewport in_bases = viewport(-640, -240, true);
  CHECK(offset.xy_offset[0] == at_zero.xy_offset[0] - 640);
  CHECK(offset.xy_offset[1] == at_zero.xy_offset[1] - 240);
  for (u32 i = 0; i < 2; ++i) {
    CHECK(in_bases.xy_offset[i] == at_zero.xy_offset[i]);
    CHECK(in_bases.xy_extent[i] == at_zero.xy_extent[i]);
    CHECK(in_bases.ndc_scale[i] == at_zero.ndc_scale[i]);
    CHECK(in_bases.ndc_offset[i] == at_zero.ndc_offset[i]);
  }
}

REX_TEST_CASE("The host viewport key and cache follow the window offset in the EDRAM bases",
              "[gpu][window_offset]") {
  XenosOwner settings;
  Tile tile(-640, -240, 240, 480);
  auto key = [&](bool window_offset_in_edram_base) {
    return draw_state::MakeHostViewportKey(
        true, *tile.regs, 1, 1, false, 8192, 8192, true, reg::RB_DEPTHCONTROL{}, false, false,
        false, MSAASamples::k1X, false, {}, window_offset_in_edram_base);
  };
  CHECK(key(false).pa_sc_window_offset == (*tile.regs)[rex::xenos::Register::PA_SC_WINDOW_OFFSET]);
  CHECK(key(true).pa_sc_window_offset == 0);

  draw_state::HostViewportCache cache;
  draw_state::HostViewport host_viewport{};
  auto get = [&](bool window_offset_in_edram_base) {
    return cache.Get(settings, *tile.regs, 1, 1, false, 8192, 8192, true, reg::RB_DEPTHCONTROL{},
                     false, false, false, host_viewport, MSAASamples::k1X, {},
                     window_offset_in_edram_base);
  };
  CHECK(get(false));
  CHECK_FALSE(get(false));
  CHECK(get(true));
  CHECK_FALSE(get(true));
  CHECK(get(false));
}

REX_TEST_CASE("The scissor extent with the window offset in the EDRAM bases is at window offset 0",
              "[gpu][window_offset]") {
  Tile tile(0, -480, 480, 720);
  reg::PA_CL_CLIP_CNTL clip{};
  clip.clip_disable = 1;
  Write(*tile.regs, clip);
  CHECK(EstimateMaxY(tile, false) == 240);
  CHECK(EstimateMaxY(tile, true) == 720);
  // The screen scissor is in window coordinates.
  tile.SetScreenScissorBottom(200);
  CHECK(EstimateMaxY(tile, false) == 200);
  CHECK(EstimateMaxY(tile, true) == 680);
}

REX_TEST_CASE("The viewport extent with the window offset in the EDRAM bases is at window offset 0",
              "[gpu][window_offset]") {
  Tile tile(0, -480, 480, 8000);
  SetViewportY(*tile.regs);
  // 360 + 360 + 0.5 for the pixel center, and the offset.
  CHECK(EstimateMaxY(tile, false) == 240);
  CHECK(EstimateMaxY(tile, true) == 720);
  // The guard band of 1 times the scale, to the rows with their centers above it.
  CHECK(EstimateMaxY(tile, false, true) == 240);
  CHECK(EstimateMaxY(tile, true, true) == 720);
}

REX_TEST_CASE("Render targets in the next period hold their tiles a period of rows down",
              "[gpu][window_offset]") {
  RenderTargetKey first = Key(1792, ColorRenderTargetFormat::k_16_16_16_16);
  RenderTargetKey next = Key(1792, ColorRenderTargetFormat::k_16_16_16_16, true);
  CHECK(first != next);
  CHECK(first.GetDebugName() == "RT @ 1792t, <64t>, 4xMSAA, k_16_16_16_16");
  CHECK(next.GetDebugName() == "RT @ 1792t, <64t>, 4xMSAA, k_16_16_16_16, next period");

  CHECK(first.GetUnwrappedTileIndex(1800) == 1800);
  CHECK(first.GetUnwrappedTileIndex(100) == 2148);
  CHECK(first.GetRowsTileIndex(1800) == 8);
  CHECK(first.GetRowsTileIndex(100) == 356);
  CHECK(next.GetUnwrappedTileIndex(100) == 2148);
  CHECK(next.GetRowsTileIndex(100) == 2404);

  // Tiles [0, 128) are rows [4, 6) of 64 tiles from 256, 20 pixels wide at 4x MSAA, 8 tall.
  Transfer::Rectangle rectangles[Transfer::kMaxRectanglesWithoutCutout];
  REQUIRE(Transfer::GetRangeRectangles(0, 128, first, rectangles) == 1);
  CHECK(rectangles[0].x_pixels == 0);
  CHECK(rectangles[0].y_pixels == 32);
  CHECK(rectangles[0].width_pixels == 1280);
  CHECK(rectangles[0].height_pixels == 16);
  // A period further, rows [36, 38).
  REQUIRE(Transfer::GetRangeRectangles(0, 128, next, rectangles) == 1);
  CHECK(rectangles[0].x_pixels == 0);
  CHECK(rectangles[0].y_pixels == 288);
  CHECK(rectangles[0].width_pixels == 1280);
  CHECK(rectangles[0].height_pixels == 16);
  // The same as with the separate parameters in the first period.
  Transfer::Rectangle separate[Transfer::kMaxRectanglesWithoutCutout];
  REQUIRE(Transfer::GetRangeRectangles(1800, 1900, first, rectangles) == 2);
  REQUIRE(Transfer::GetRangeRectangles(1800, 1900, 1792, 64, MSAASamples::k4X, true, separate) ==
          2);
  for (u32 i = 0; i < 2; ++i) {
    CHECK(rectangles[i].x_pixels == separate[i].x_pixels);
    CHECK(rectangles[i].y_pixels == separate[i].y_pixels);
    CHECK(rectangles[i].width_pixels == separate[i].width_pixels);
    CHECK(rectangles[i].height_pixels == separate[i].height_pixels);
  }
}

REX_TEST_CASE("Window offsets stay in the viewport unless the backend allows the EDRAM bases",
              "[gpu][window_offset]") {
  CacheFixture fixture(Tile(0, -240, 240, 480), Path::kHostRenderTargets, false);
  REQUIRE(fixture.Draw(0xF, true, 960));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == 0);
  // The 240 rows of the window from the bases.
  RenderTargetKey color = fixture.Owner(0, 30);
  CHECK(color.base_tiles == 0);
  CHECK_FALSE(color.is_depth);
  RenderTargetKey depth = fixture.Owner(960, 30);
  CHECK(depth.base_tiles == 960);
  CHECK(depth.is_depth);
}

REX_TEST_CASE("The window offset in the EDRAM bases moves the render targets back from the tile",
              "[gpu][window_offset]") {
  CacheFixture fixture(Tile(0, -240, 240, 480), Path::kHostRenderTargets);
  REQUIRE(fixture.Draw(0xF, true, 960));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == -960);
  // Bases 960 tiles back, owning the tiles of rows [30, 60) from there, the same EDRAM.
  RenderTargetKey color = fixture.Owner(0, 30);
  CHECK(color.base_tiles == 1088);
  CHECK_FALSE(color.is_depth);
  CHECK_FALSE(color.next_period);
  RenderTargetKey depth = fixture.Owner(960, 30);
  CHECK(depth.base_tiles == 0);
  CHECK(depth.is_depth);
  // Nothing between a base and the scissor top.
  CHECK(fixture.Owners(1920, 4).empty());
  CHECK(fixture.cache.GetLastUpdateBoundRenderTargets() == 0b11);

  // A draw without the offset is at the guest bases again.
  Write(*fixture.tile.regs, reg::PA_SC_WINDOW_OFFSET{});
  fixture.tile.SetScissor(0, 0, 1280, 240);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == 0);
  CHECK(fixture.Owner(0, 30).base_tiles == 0);
}

REX_TEST_CASE("Render targets with the window offset in the EDRAM bases alias by guest bases",
              "[gpu][window_offset]") {
  // 32bpp and 64bpp at one guest base, at 896 and 1792 with the offset in the bases.
  {
    CacheFixture same_guest(Tile(0, -288, 288, 432), Path::kHostRenderTargets);
    same_guest.tile.SetColor(1, 0, ColorRenderTargetFormat::k_16_16_16_16);
    REQUIRE(same_guest.Draw(0xFF));
    CHECK(same_guest.cache.GetLastUpdateWindowOffsetTiles() == -1152);
    CHECK(same_guest.cache.GetLastUpdateBoundRenderTargets() == 0b010);
  }
  // Apart, both at 896 with the offset in the bases.
  {
    CacheFixture same_moved(Tile(0, -288, 288, 432), Path::kHostRenderTargets);
    same_moved.tile.SetColor(1, 1152, ColorRenderTargetFormat::k_16_16_16_16);
    REQUIRE(same_moved.Draw(0xFF));
    CHECK(same_moved.cache.GetLastUpdateWindowOffsetTiles() == -1152);
    CHECK(same_moved.cache.GetLastUpdateBoundRenderTargets() == 0b110);
  }
}

REX_TEST_CASE("A tile keeps its window offset in the viewport until a frame passes without it",
              "[gpu][window_offset]") {
  // The third tile's rows end past the period of a host render target.
  CacheFixture fixture(Tile(0, -480, 480, 720), Path::kHostRenderTargets);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == 0);
  CHECK(fixture.Owner(0, 30).base_tiles == 0);

  // Ending 64 rows down, the tile could take the bases, but stays as it was.
  fixture.tile.SetScreenScissorBottom(32);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == 0);
  fixture.cache.frame = 2;
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == 0);

  // Another tile is unaffected.
  Write(*fixture.tile.regs, [] {
    reg::PA_SC_WINDOW_OFFSET window_offset{};
    window_offset.window_y_offset = -240;
    return window_offset;
  }());
  fixture.tile.SetScissor(0, 240, 1280, 480);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == -960);

  // Frame 3 has no draw of the third tile.
  Write(*fixture.tile.regs, [] {
    reg::PA_SC_WINDOW_OFFSET window_offset{};
    window_offset.window_y_offset = -480;
    return window_offset;
  }());
  fixture.tile.SetScissor(0, 480, 1280, 720);
  fixture.cache.frame = 4;
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == -1920);
  CHECK(fixture.Owner(0, 2).base_tiles == 128);
}

REX_TEST_CASE(
    "64bpp rows in the next period with the window offset in the bases are another render "
    "target",
    "[gpu][window_offset]") {
  // Rows [36, 54) of 64 tiles, from 2304 to 3456 tiles past the base 2304 tiles back.
  CacheFixture fixture(Tile(0, -288, 288, 432), Path::kHostRenderTargets);
  fixture.tile.SetColor(0, 0, ColorRenderTargetFormat::k_16_16_16_16);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == -1152);
  RenderTargetKey color = fixture.Owner(0, 18, 64);
  CHECK(color.base_tiles == 1792);
  CHECK(color.next_period);
  CHECK(fixture.Owners(1152, 14, 64).empty());
}

REX_TEST_CASE("A different window offset in the bases places an interlock barrier",
              "[gpu][window_offset]") {
  for (bool window_offset_in_edram_base : {false, true}) {
    INFO("window offset in EDRAM base " << window_offset_in_edram_base);
    // Row 1 from 32 tiles back, and 32 tiles left of row 0, with one key and range.
    CacheFixture fixture(Tile(0, -8, 8, 16), Path::kPixelShaderInterlock,
                         window_offset_in_edram_base);
    fixture.tile.SetColor(0, 64, ColorRenderTargetFormat::k_8_8_8_8);
    auto set_offset = [&](bool x) {
      reg::PA_SC_WINDOW_OFFSET window_offset{};
      if (x) {
        window_offset.window_x_offset = -1280;
        fixture.tile.SetScissor(1280, 0, 2560, 8);
      } else {
        window_offset.window_y_offset = -8;
        fixture.tile.SetScissor(0, 8, 1280, 16);
      }
      Write(*fixture.tile.regs, window_offset);
    };
    REQUIRE(fixture.Draw(0xF));
    CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() ==
          (window_offset_in_edram_base ? -32 : 0));
    CHECK(fixture.cache.barriers == 0);
    set_offset(true);
    REQUIRE(fixture.Draw(0xF));
    CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() ==
          (window_offset_in_edram_base ? -32 : 0));
    CHECK(fixture.cache.barriers == (window_offset_in_edram_base ? 1 : 0));
    REQUIRE(fixture.Draw(0xF));
    CHECK(fixture.cache.barriers == (window_offset_in_edram_base ? 1 : 0));
    set_offset(false);
    REQUIRE(fixture.Draw(0xF));
    CHECK(fixture.cache.barriers == (window_offset_in_edram_base ? 2 : 0));
    // Not after a full barrier.
    fixture.cache.PixelShaderInterlockFullEDRAMBarrierPlaced();
    set_offset(true);
    REQUIRE(fixture.Draw(0xF));
    CHECK(fixture.cache.barriers == (window_offset_in_edram_base ? 2 : 0));
  }
}

REX_TEST_CASE("Interlock ranges with the window offset in the bases run past the period",
              "[gpu][window_offset]") {
  // The third tile, 960 tiles from the moved base 1920 tiles in, at the guest base 0.
  CacheFixture fixture(Tile(0, -480, 480, 720), Path::kPixelShaderInterlock);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == -1920);
  CHECK(fixture.cache.barriers == 0);
  // One row of the tile at the guest base 900, under another key, overlaps it.
  fixture.tile.SetColor(0, 900, ColorRenderTargetFormat::k_8_8_8_8);
  fixture.tile.SetScissor(0, 480, 1280, 488);
  REQUIRE(fixture.Draw(0xF));
  CHECK(fixture.cache.GetLastUpdateWindowOffsetTiles() == -1920);
  CHECK(fixture.cache.barriers == 1);
}
