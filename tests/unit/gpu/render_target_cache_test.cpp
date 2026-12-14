/**
 * @file        tests/unit/gpu/render_target_cache_test.cpp
 * @brief       Host render target creation, memory accounting and reuse across EDRAM bases.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <memory>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::u64;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

class AnalyzedShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

 protected:
  std::unique_ptr<Translation> CreateTranslationInstance(u64 modification) override {
    return std::make_unique<Translation>(*this, modification);
  }
};

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

/** Sets color render target index to a base and format. */
void SetColor(RegisterFile& regs, u32 index, u32 base_tiles, ColorRenderTargetFormat format) {
  reg::RB_COLOR_INFO color_info{};
  color_info.color_base = base_tiles;
  color_info.color_format = format;
  regs[reg::RB_COLOR_INFO::kRTRegisterIndices[index]] = color_info.value;
}

constexpr std::array<u32, 6> kUcode{0, 0, 0, 0, 0, 0};
constexpr u64 kRenderTargetBytes = 4096;

/** Base render target cache with device-free render targets that only count themselves. */
class TestRenderTargetCache final : public rex::gpu::RenderTargetCache {
 public:
  TestRenderTargetCache(const RegisterFile& regs, const rex::gpu::XenosSettings& settings,
                        rex::IPhysicalMemory& memory)
      : RenderTargetCache(regs, settings, memory, 1, 1) {
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::GetDirectResolveEligibility;
  using RenderTargetCache::GetLastUpdateAccumulatedRenderTargets;
  using RenderTargetCache::GetRenderTargetsHostMemoryUsage;
  using RenderTargetCache::GetResolveCopyRectanglesToDump;
  using RenderTargetCache::RenderTarget;
  using RenderTargetCache::ResolveCopyDumpRectangle;

  Path GetPath() const override { return Path::kHostRenderTargets; }

  u32 created = 0;
  u32 live = 0;
  /** When false, the frame is left to the base class, which does not track it. */
  bool track_frames = true;
  u64 frame = 1;
  /** Old and new EDRAM base of each reused render target. */
  std::vector<std::pair<u32, u32>> reused;

 protected:
  bool IsGammaFormatHostStorageSeparate() const override { return false; }
  u32 GetMaxRenderTargetWidth() const override { return 16384; }
  u32 GetMaxRenderTargetHeight() const override { return 16384; }
  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override {
    auto render_target = std::make_unique<TestRenderTarget>(key, live);
    render_target->SetHostMemoryUsage(kRenderTargetBytes);
    ++created;
    return render_target;
  }
  bool IsHostDepthEncodingDifferent(rex::xenos::DepthRenderTargetFormat) const override {
    return false;
  }
  u64 GetRenderTargetUseFrame() const override {
    return track_frames ? frame : RenderTargetCache::GetRenderTargetUseFrame();
  }
  void RenderTargetReused(RenderTarget& render_target, RenderTargetKey old_key) override {
    reused.emplace_back(u32{old_key.base_tiles}, u32{render_target.GetKey().base_tiles});
  }

 private:
  class TestRenderTarget final : public RenderTarget {
   public:
    TestRenderTarget(RenderTargetKey key, u32& live) : RenderTarget(key), live_(live) { ++live_; }
    ~TestRenderTarget() override { --live_; }

   private:
    u32& live_;
  };
};

/** Owns the registers, settings and memory a TestRenderTargetCache reads. */
struct CacheFixture {
  XenosOwner settings;
  rex::test::FakeTitleContext memory{rex::test::GetTestMemory()};
  std::unique_ptr<RegisterFile> regs = std::make_unique<RegisterFile>();
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  TestRenderTargetCache cache{*regs, settings, memory};

  /**
   * Draws to the color render targets in color_mask with a pitch of 1280 pixels (16 tiles) by
   * default. Clipping is disabled so the extent of the draw is the scissor, height pixels tall.
   */
  bool Draw(u32 height, u32 color_mask, u32 top = 0, u32 pitch = 1280) {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = pitch;
    Write(*regs, surface);
    reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
    window_tl.tl_y = top;
    window_tl.window_offset_disable = 1;
    Write(*regs, window_tl);
    reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
    window_br.br_x = pitch;
    window_br.br_y = height;
    Write(*regs, window_br);
    reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
    screen_br.br_x = 8192;
    screen_br.br_y = 8192;
    Write(*regs, screen_br);
    reg::PA_CL_CLIP_CNTL clip{};
    clip.clip_disable = 1;
    Write(*regs, clip);
    return cache.Update(true, reg::RB_DEPTHCONTROL{}, color_mask, shader);
  }

  /** Draws one color render target at a base and returns it. */
  TestRenderTargetCache::RenderTarget* DrawColor(u32 base_tiles, ColorRenderTargetFormat format,
                                                 u32 height) {
    SetColor(*regs, 0, base_tiles, format);
    REQUIRE(Draw(height, 0xF));
    return cache.GetLastUpdateAccumulatedRenderTargets()[1];
  }

  /** Draws a 2_10_10_10 render target over all of EDRAM, so no other one owns tiles. */
  void DrawCovering() { REQUIRE(DrawColor(0, ColorRenderTargetFormat::k_2_10_10_10, 2048)); }

  /** Moves an 8888 surface 16 tiles further each frame for 32 frames, covering EDRAM after it. */
  void MoveSurfaceEachFrame() {
    for (u32 f = 0; f < 32; ++f) {
      cache.frame = f + 1;
      REQUIRE(DrawColor(16 * (f + 1), ColorRenderTargetFormat::k_8_8_8_8, 720));
      DrawCovering();
    }
  }
};

}  // namespace

REX_TEST_CASE("The render target memory follows creation and ClearCache", "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;

  // At 16 tiles a row, 720 rows take 720 tiles, and 2048 rows take all of EDRAM.
  REQUIRE(fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720) != nullptr);
  REQUIRE(fixture.DrawColor(720, ColorRenderTargetFormat::k_8_8_8_8, 720) != nullptr);
  REQUIRE(fixture.DrawColor(0, ColorRenderTargetFormat::k_2_10_10_10, 2048) != nullptr);
  CHECK(cache.created == 3);
  CHECK(cache.live == 3);
  CHECK(cache.GetRenderTargetsHostMemoryUsage() == 3 * kRenderTargetBytes);

  // Only the last render target owns EDRAM tiles.
  cache.ClearCache();
  CHECK(cache.live == 1);
  CHECK(cache.GetRenderTargetsHostMemoryUsage() == kRenderTargetBytes);
}

REX_TEST_CASE("A surface moved to a new EDRAM base each frame reuses an idle render target",
              "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  fixture.MoveSurfaceEachFrame();
  // Four 8888 render targets cover the frames in which one is too recent to reuse.
  CHECK(cache.created == 5);
  CHECK(cache.live == 5);
  CHECK(cache.reused.size() == 28);
  CHECK(cache.GetRenderTargetsHostMemoryUsage() == 5 * kRenderTargetBytes);
  cache.ClearCache();
  CHECK(cache.live == 1);
}

REX_TEST_CASE("A render target that owns EDRAM tiles is not reused", "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  cache.frame = 1;
  TestRenderTargetCache::RenderTarget* owner =
      fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720);
  REQUIRE(owner != nullptr);
  // Replaces the last bound render targets, so only the ownership of tiles 0-719 keeps it.
  cache.frame = 6;
  REQUIRE(fixture.DrawColor(1900, ColorRenderTargetFormat::k_2_10_10_10, 16) != nullptr);
  cache.frame = 11;
  REQUIRE(fixture.DrawColor(1024, ColorRenderTargetFormat::k_8_8_8_8, 720) != owner);
  CHECK(cache.created == 3);
  CHECK(cache.reused.empty());
  cache.frame = 12;
  CHECK(fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720) == owner);
}

REX_TEST_CASE("Surfaces alternating between two bases keep a render target each",
              "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  std::array<TestRenderTargetCache::RenderTarget*, 2> render_targets{};
  constexpr std::array<u32, 2> kBases{16, 1024};
  for (u32 f = 0; f < 16; ++f) {
    cache.frame = f + 1;
    TestRenderTargetCache::RenderTarget* render_target =
        fixture.DrawColor(kBases[f & 1], ColorRenderTargetFormat::k_8_8_8_8, 720);
    REQUIRE(render_target != nullptr);
    if (f < 2) {
      render_targets[f] = render_target;
    } else {
      CHECK(render_target == render_targets[f & 1]);
    }
    fixture.DrawCovering();
  }
  CHECK(render_targets[0] != render_targets[1]);
  CHECK(cache.created == 3);
  CHECK(cache.reused.empty());
}

REX_TEST_CASE("One draw never gets the same reused target twice", "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  for (u32 f = 0; f < 8; ++f) {
    cache.frame = f + 1;
    u32 base = 16 * (f + 1);
    SetColor(*fixture.regs, 0, base, ColorRenderTargetFormat::k_8_8_8_8);
    SetColor(*fixture.regs, 1, base + 720, ColorRenderTargetFormat::k_8_8_8_8);
    REQUIRE(fixture.Draw(720, 0xFF));
    TestRenderTargetCache::RenderTarget* const* bound =
        cache.GetLastUpdateAccumulatedRenderTargets();
    REQUIRE(bound[1] != nullptr);
    REQUIRE(bound[2] != nullptr);
    CHECK(bound[1] != bound[2]);
    CHECK(bound[1]->GetKey().base_tiles == base);
    CHECK(bound[2]->GetKey().base_tiles == base + 720);
    fixture.DrawCovering();
  }
  // Frames 1 to 4 create two render targets each, frames 5 to 8 reuse two each.
  CHECK(cache.created == 9);
  CHECK(cache.reused.size() == 8);
}

REX_TEST_CASE("Without frame tracking no render target is reused", "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  cache.track_frames = false;
  fixture.MoveSurfaceEachFrame();
  CHECK(cache.created == 33);
  CHECK(cache.reused.empty());
}

REX_TEST_CASE("A reused render target takes the key of the new EDRAM base",
              "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  cache.frame = 1;
  TestRenderTargetCache::RenderTarget* first =
      fixture.DrawColor(16, ColorRenderTargetFormat::k_8_8_8_8, 720);
  REQUIRE(first != nullptr);
  fixture.DrawCovering();
  cache.frame = 5;
  CHECK(fixture.DrawColor(32, ColorRenderTargetFormat::k_8_8_8_8, 720) == first);
  CHECK(first->GetKey().base_tiles == 32);
  REQUIRE(cache.reused.size() == 1);
  CHECK(cache.reused[0] == std::pair<u32, u32>(16, 32));
  fixture.DrawCovering();
  cache.frame = 6;
  TestRenderTargetCache::RenderTarget* second =
      fixture.DrawColor(16, ColorRenderTargetFormat::k_8_8_8_8, 720);
  REQUIRE(second != nullptr);
  CHECK(second != first);
  CHECK(second->GetKey().base_tiles == 16);
  CHECK(cache.created == 3);
}

REX_TEST_CASE("A render target hit every frame is not reused", "[gpu][render_target]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  TestRenderTargetCache::RenderTarget* fixed = nullptr;
  for (u32 f = 0; f < 10; ++f) {
    cache.frame = f + 1;
    // Covering leaves the fixed target unbound and owning no tiles when the moved one misses.
    TestRenderTargetCache::RenderTarget* render_target =
        fixture.DrawColor(16, ColorRenderTargetFormat::k_8_8_8_8, 720);
    REQUIRE(render_target != nullptr);
    if (!f) {
      fixed = render_target;
    } else {
      CHECK(render_target == fixed);
    }
    fixture.DrawCovering();
    REQUIRE(fixture.DrawColor(736 + 16 * f, ColorRenderTargetFormat::k_8_8_8_8, 720) != nullptr);
    fixture.DrawCovering();
  }
  CHECK(fixed->GetKey().base_tiles == 16);
  CHECK(!cache.reused.empty());
  for (const std::pair<u32, u32>& reused : cache.reused) {
    CHECK(reused.first != 16);
  }
}

REX_TEST_CASE("The render target idle the longest is reused first", "[gpu][render_target]") {
  // Both creation orders, each with and without a later hit on the first, so neither the order of
  // the map nor the order of creation decides.
  constexpr std::array<std::array<u32, 2>, 2> kBases{{{16, 32}, {32, 16}}};
  for (const std::array<u32, 2>& bases : kBases) {
    for (bool hit_first : {false, true}) {
      CAPTURE(bases[0], hit_first);
      CacheFixture fixture;
      TestRenderTargetCache& cache = fixture.cache;
      for (u32 f = 0; f < (hit_first ? 3u : 2u); ++f) {
        cache.frame = f + 1;
        REQUIRE(fixture.DrawColor(bases[f & 1], ColorRenderTargetFormat::k_8_8_8_8, 720) !=
                nullptr);
        fixture.DrawCovering();
      }
      // Both are idle at frame 8.
      cache.frame = 8;
      REQUIRE(fixture.DrawColor(48, ColorRenderTargetFormat::k_8_8_8_8, 720) != nullptr);
      REQUIRE(cache.reused.size() == 1);
      CHECK(cache.reused[0] == std::pair<u32, u32>(bases[hit_first ? 1 : 0], 48));
      CHECK(cache.created == 3);
    }
  }
}

REX_TEST_CASE("Direct host resolve is off unless set", "[gpu][render_target][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.direct_host_resolve.Get());
  CHECK(settings.direct_host_resolve.GetDefaultText() == "false");
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.direct_host_resolve", "true"));
  CHECK(settings.direct_host_resolve.Get());
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.direct_host_resolve"));
  CHECK_FALSE(settings.direct_host_resolve.Get());
}

REX_TEST_CASE("Direct host resolve into the scaled layout is off unless set",
              "[gpu][render_target][settings][resolution_scale]") {
  XenosOwner settings;
  CHECK_FALSE(settings.direct_host_resolve_scaled.Get());
  CHECK(settings.direct_host_resolve_scaled.GetDefaultText() == "false");
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.direct_host_resolve_scaled", "true"));
  CHECK(settings.direct_host_resolve_scaled.Get());
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.direct_host_resolve_scaled"));
  CHECK_FALSE(settings.direct_host_resolve_scaled.Get());
}

namespace {

/** A color resolve of an 8888 surface with a 16 tile pitch. */
rex::gpu::draw_state::ResolveRequest ColorResolve(u32 base_tiles, u32 width_div_8, u32 height_div_8,
                                                  bool is_64bpp = false) {
  rex::gpu::draw_state::ResolveRequest request{};
  request.color_edram_info.pitch_tiles = 16;
  request.color_edram_info.msaa_samples = rex::xenos::MSAASamples::k1X;
  request.color_edram_info.base_tiles = base_tiles;
  request.color_edram_info.format = static_cast<u32>(
      is_64bpp ? ColorRenderTargetFormat::k_16_16_16_16 : ColorRenderTargetFormat::k_8_8_8_8);
  request.color_edram_info.format_is_64bpp = is_64bpp;
  request.coordinate_info.width_div_8 = width_div_8;
  request.height_div_8 = height_div_8;
  return request;
}

}  // namespace

REX_TEST_CASE("Direct resolve eligibility follows the render targets owning the source",
              "[gpu][render_target][direct_resolve]") {
  using rex::gpu::DirectResolveEligibility;
  using CopyShader = rex::gpu::draw_state::ResolveCopyShaderIndex;
  CacheFixture f;
  // 1280x64 pixels own the first 4 rows of 16 tiles.
  REQUIRE(f.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 64));
  std::vector<TestRenderTargetCache::ResolveCopyDumpRectangle> rectangles;

  CHECK(f.cache.GetDirectResolveEligibility(ColorResolve(0, 160, 8), CopyShader::kFast32bpp1x2xMSAA,
                                            rectangles) == DirectResolveEligibility::kEligible);
  u64 tiles = 0;
  for (const auto& rectangle : rectangles) {
    tiles += rectangle.GetTileCount(16);
  }
  CHECK(tiles == 64);

  CHECK(f.cache.GetDirectResolveEligibility(ColorResolve(0, 160, 8), CopyShader::kFull32bpp,
                                            rectangles) ==
        DirectResolveEligibility::kConvertingCopyShader);
  CHECK(rectangles.empty());
  // Rows past the drawn ones are owned by nothing.
  CHECK(f.cache.GetDirectResolveEligibility(ColorResolve(0, 160, 16),
                                            CopyShader::kFast32bpp1x2xMSAA, rectangles) ==
        DirectResolveEligibility::kPartialOwnership);
  CHECK(f.cache.GetDirectResolveEligibility(ColorResolve(1024, 160, 8),
                                            CopyShader::kFast32bpp1x2xMSAA,
                                            rectangles) == DirectResolveEligibility::kNoOwnership);
  // Reading the 32bpp render target as 64bpp needs the round trip.
  CHECK(f.cache.GetDirectResolveEligibility(ColorResolve(0, 80, 8, true),
                                            CopyShader::kFast64bpp1x2xMSAA, rectangles) ==
        DirectResolveEligibility::kSourceLayoutMismatch);
}

REX_TEST_CASE("Render targets of an earlier draw stay bound until unbound after RT0",
              "[gpu][render_target][dual_source_blend]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  SetColor(*fixture.regs, 0, 0, ColorRenderTargetFormat::k_8_8_8_8);
  SetColor(*fixture.regs, 1, 720, ColorRenderTargetFormat::k_8_8_8_8);

  // Bit 0 is depth, bit 1 RT0 and bit 2 RT1.
  REQUIRE(fixture.Draw(720, 0xFF));
  CHECK(cache.GetLastUpdateBoundRenderTargets() == 0b110);
  // RT1 is not written but stays bound, which dual-source blending does not allow.
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.GetLastUpdateBoundRenderTargets() == 0b110);
  TestRenderTargetCache::RenderTarget* rt0 = cache.GetLastUpdateAccumulatedRenderTargets()[1];

  cache.UnbindRenderTargetsAfterRT0();
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.GetLastUpdateBoundRenderTargets() == 0b10);
  CHECK(cache.GetLastUpdateAccumulatedRenderTargets()[1] == rt0);

  // With RT0 alone bound it changes nothing.
  cache.UnbindRenderTargetsAfterRT0();
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.GetLastUpdateBoundRenderTargets() == 0b10);
  CHECK(cache.GetLastUpdateAccumulatedRenderTargets()[1] == rt0);
  CHECK(cache.created == 2);
}

REX_TEST_CASE("Render target ranges start at a scissor below the top with the setting",
              "[gpu][render_target]") {
  for (bool from_scissor_top : {false, true}) {
    INFO("render_target_ranges_from_scissor_top " << from_scissor_top);
    CacheFixture fixture;
    REQUIRE(REX_SETTINGS().SetText("gpu.xenos.render_target_ranges_from_scissor_top",
                                   from_scissor_top ? "true" : "false"));
    // Rows [10, 20) of 16 tiles, drawn to a surface 160 tiles back and to another at 0.
    SetColor(*fixture.regs, 0, 1888, ColorRenderTargetFormat::k_8_8_8_8);
    SetColor(*fixture.regs, 1, 0, ColorRenderTargetFormat::k_8_8_8_8);
    REQUIRE(fixture.Draw(320, 0xFF, 160));
    CHECK(REX_SETTINGS().Reset("gpu.xenos.render_target_ranges_from_scissor_top"));
    std::vector<TestRenderTargetCache::ResolveCopyDumpRectangle> owners;
    // Tiles [0, 160) are the first surface's rows, [160, 320) the second's.
    fixture.cache.GetResolveCopyRectanglesToDump(0, 16, 10, 16, owners);
    REQUIRE(owners.size() == 1);
    CHECK(owners[0].rows == 10);
    CHECK(owners[0].render_target->GetKey().base_tiles == (from_scissor_top ? 1888 : 0));
    fixture.cache.GetResolveCopyRectanglesToDump(160, 16, 10, 16, owners);
    if (from_scissor_top) {
      REQUIRE(owners.size() == 1);
      CHECK(owners[0].rows == 10);
      CHECK(owners[0].render_target->GetKey().base_tiles == 0);
    } else {
      CHECK(owners.empty());
    }
    // Ranges from the bases claim the rows above the scissor.
    fixture.cache.GetResolveCopyRectanglesToDump(1888, 16, 10, 16, owners);
    CHECK(owners.size() == (from_scissor_top ? 0 : 1));
  }
}

REX_TEST_CASE("A draw into a render target not drawn in the 4 frames before waits for its pipeline",
              "[gpu][render_target][draw_target_frames]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  using rex::gpu::PendingPipelineWait;
  SetColor(*fixture.regs, 0, 0, ColorRenderTargetFormat::k_8_8_8_8);
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.TrackLastUpdateDrawTarget(1) == PendingPipelineWait::kNotDrawnRecently);
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.TrackLastUpdateDrawTarget(1) == PendingPipelineWait::kNotDrawnRecently);
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.TrackLastUpdateDrawTarget(2) == PendingPipelineWait::kNone);
  // Another EDRAM base is another render target.
  SetColor(*fixture.regs, 0, 720, ColorRenderTargetFormat::k_8_8_8_8);
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.TrackLastUpdateDrawTarget(2) == PendingPipelineWait::kNotDrawnRecently);
  SetColor(*fixture.regs, 0, 0, ColorRenderTargetFormat::k_8_8_8_8);
  REQUIRE(fixture.Draw(720, 0xF));
  CHECK(cache.TrackLastUpdateDrawTarget(7) == PendingPipelineWait::kNotDrawnRecently);
}

REX_TEST_CASE("A draw into a render target at most 160 pixels wide always waits for its pipeline",
              "[gpu][render_target][draw_target_frames]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  using rex::gpu::PendingPipelineWait;
  // Four 128x512 32_32_FLOAT targets, 128 tiles each, as a particle state update draws.
  for (u32 i = 0; i < 4; ++i) {
    SetColor(*fixture.regs, i, 128 * i, ColorRenderTargetFormat::k_32_32_FLOAT);
  }
  for (u64 frame = 1; frame <= 3; ++frame) {
    REQUIRE(fixture.Draw(512, 0xFFFF, 0, 128));
    CHECK(cache.TrackLastUpdateDrawTarget(frame) == PendingPipelineWait::kSmallTarget);
  }
  // 161 pixels take 3 tiles.
  REQUIRE(fixture.Draw(512, 0xFFFF, 0, 161));
  CHECK(cache.TrackLastUpdateDrawTarget(4) == PendingPipelineWait::kNotDrawnRecently);
  REQUIRE(fixture.Draw(512, 0xFFFF, 0, 161));
  CHECK(cache.TrackLastUpdateDrawTarget(5) == PendingPipelineWait::kNone);
}

REX_TEST_CASE("A draw without render targets may be skipped while its pipeline is created",
              "[gpu][render_target][draw_target_frames]") {
  CacheFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  SetColor(*fixture.regs, 0, 0, ColorRenderTargetFormat::k_8_8_8_8);
  REQUIRE(fixture.Draw(720, 0xF, 0, 128));
  REQUIRE(fixture.Draw(720, 0));
  CHECK(cache.TrackLastUpdateDrawTarget(1) == rex::gpu::PendingPipelineWait::kNone);
}
