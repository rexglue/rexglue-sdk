/**
 * @file        tests/unit/gpu/resolution_scale_learning_test.cpp
 * @brief       Render target pitch classes learned to stay at 1x with resolution scaling.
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
using rex::xenos::MSAASamples;
using rex::xenos::RegisterFile;
using Reason = rex::gpu::RenderTargetCache::NativePitchClassReason;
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

constexpr std::array<u32, 6> kUcode{0, 0, 0, 0, 0, 0};

/** Host render target cache with device-free render targets, learning for both reasons. */
class TestRenderTargetCache final : public rex::gpu::RenderTargetCache {
 public:
  TestRenderTargetCache(const RegisterFile& regs, const rex::gpu::XenosSettings& settings,
                        rex::IPhysicalMemory& memory, u32 scale)
      : RenderTargetCache(regs, settings, memory, scale, scale) {
    SetNativePitchClassLearning(true, true);
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::GetLastUpdateAccumulatedRenderTargets;
  using RenderTargetCache::GetLastUpdateTransfers;
  using RenderTargetCache::RenderTarget;
  using RenderTargetCache::SetDrawResolutionScaleThreshold;
  using RenderTargetCache::SetNativePitchClassLearning;
  using RenderTargetCache::Transfer;

  Path GetPath() const override { return path; }

  Path path = Path::kHostRenderTargets;
  u32 created = 0;

 protected:
  bool IsGammaFormatHostStorageSeparate() const override { return false; }
  u32 GetMaxRenderTargetWidth() const override { return 16384; }
  u32 GetMaxRenderTargetHeight() const override { return 16384; }
  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override {
    ++created;
    return std::make_unique<TestRenderTarget>(key);
  }
  bool IsHostDepthEncodingDifferent(rex::xenos::DepthRenderTargetFormat) const override {
    return false;
  }

 private:
  class TestRenderTarget final : public RenderTarget {
   public:
    explicit TestRenderTarget(RenderTargetKey key) : RenderTarget(key) {}
  };
};

/** Owns the registers, settings and memory a TestRenderTargetCache reads. */
struct CacheFixture {
  XenosOwner settings;
  rex::test::FakeTitleContext memory{rex::test::GetTestMemory()};
  std::unique_ptr<RegisterFile> regs = std::make_unique<RegisterFile>();
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  TestRenderTargetCache render_targets;

  explicit CacheFixture(u32 scale = 2) : render_targets(*regs, settings, memory, scale) {}

  /** Sets the surface, with clipping disabled so the extent of a draw is the scissor. */
  void SetSurface(u32 pitch, u32 height, MSAASamples msaa_samples = MSAASamples::k1X) const {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = pitch;
    surface.msaa_samples = msaa_samples;
    Write(*regs, surface);
    reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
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
  }

  /** Draws an 8888 color render target at an EDRAM base and returns it. */
  TestRenderTargetCache::RenderTarget* DrawColor(u32 base_tiles, u32 pitch, u32 height,
                                                 MSAASamples msaa_samples = MSAASamples::k1X) {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_base = base_tiles;
    color_info.color_format = ColorRenderTargetFormat::k_8_8_8_8;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = color_info.value;
    SetSurface(pitch, height, msaa_samples);
    REQUIRE(render_targets.Update(true, reg::RB_DEPTHCONTROL{}, 0xF, shader));
    return render_targets.GetLastUpdateAccumulatedRenderTargets()[1];
  }
};

}  // namespace

REX_TEST_CASE("A learned pitch class keeps the render targets of its surfaces at 1x",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f;
  CHECK(f.render_targets.IsDrawScaleNativePossible());
  // 320 pixels are 4 tiles, 64 rows 4 rows of tiles.
  TestRenderTargetCache::RenderTarget* scaled = f.DrawColor(0, 320, 64);
  REQUIRE(scaled != nullptr);
  CHECK(scaled->GetKey().scale_native == 0);
  CHECK_FALSE(f.render_targets.IsDrawScaleNative());

  f.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kDownsample);
  CHECK(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  // Only that pitch and sample count.
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(3, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(5, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k2X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k4X));
  CHECK(f.render_targets.IsDrawScaleNative());
  CHECK(f.render_targets.GetDrawScaleX() == 1);
  CHECK(f.render_targets.GetDrawScaleY() == 1);

  // The next draw takes a render target at 1x, with the tiles of the scaled one transferred.
  TestRenderTargetCache::RenderTarget* native = f.DrawColor(0, 320, 64);
  REQUIRE(native != nullptr);
  CHECK(native != scaled);
  CHECK(native->GetKey().scale_native == 1);
  const std::vector<TestRenderTargetCache::Transfer>& transfers =
      f.render_targets.GetLastUpdateTransfers()[1];
  REQUIRE(transfers.size() == 1);
  CHECK(transfers[0].source == scaled);
  CHECK(transfers[0].start_tiles == 0);
  CHECK(transfers[0].end_tiles == 16);
  CHECK(f.render_targets.created == 2);

  // Learning it again changes nothing.
  f.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kVolumeSlices);
  REQUIRE(f.DrawColor(0, 320, 64) == native);
  CHECK(f.render_targets.GetLastUpdateTransfers()[1].empty());
  CHECK(f.render_targets.created == 2);
}

REX_TEST_CASE("Pitch classes are learned only for the enabled reasons",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f;
  f.render_targets.SetNativePitchClassLearning(true, false);
  CHECK(f.render_targets.IsLearningNativePitchClasses(Reason::kVolumeSlices));
  CHECK_FALSE(f.render_targets.IsLearningNativePitchClasses(Reason::kDownsample));
  f.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kDownsample);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  f.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kVolumeSlices);
  CHECK(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));

  f.render_targets.SetNativePitchClassLearning(false, true);
  CHECK_FALSE(f.render_targets.IsLearningNativePitchClasses(Reason::kVolumeSlices));
  CHECK(f.render_targets.IsLearningNativePitchClasses(Reason::kDownsample));
  f.render_targets.LearnNativePitchClass(8, MSAASamples::k4X, Reason::kVolumeSlices);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(8, MSAASamples::k4X));
  f.render_targets.LearnNativePitchClass(8, MSAASamples::k4X, Reason::kDownsample);
  CHECK(f.render_targets.IsScaleNativeForPitch(8, MSAASamples::k4X));
  // A surface 0 pixels wide has no class.
  f.render_targets.LearnNativePitchClass(0, MSAASamples::k1X, Reason::kDownsample);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(0, MSAASamples::k1X));
}

REX_TEST_CASE("Nothing is learned without learning, resolution scaling or host render targets",
              "[gpu][render_target][resolution_scale]") {
  {
    CacheFixture off;
    off.render_targets.SetNativePitchClassLearning(false, false);
    CHECK_FALSE(off.render_targets.IsDrawScaleNativePossible());
    off.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kVolumeSlices);
    off.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kDownsample);
    CHECK_FALSE(off.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
    TestRenderTargetCache::RenderTarget* render_target = off.DrawColor(0, 320, 64);
    REQUIRE(render_target != nullptr);
    CHECK(render_target->GetKey().scale_native == 0);
  }
  {
    CacheFixture unscaled(1);
    CHECK_FALSE(unscaled.render_targets.IsDrawScaleNativePossible());
    CHECK_FALSE(unscaled.render_targets.IsLearningNativePitchClasses(Reason::kDownsample));
    unscaled.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kDownsample);
    CHECK_FALSE(unscaled.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  }
  {
    CacheFixture interlock;
    interlock.render_targets.path = TestRenderTargetCache::Path::kPixelShaderInterlock;
    CHECK_FALSE(interlock.render_targets.IsDrawScaleNativePossible());
    CHECK_FALSE(interlock.render_targets.IsLearningNativePitchClasses(Reason::kDownsample));
    interlock.render_targets.LearnNativePitchClass(4, MSAASamples::k1X, Reason::kDownsample);
    CHECK_FALSE(interlock.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  }
}

REX_TEST_CASE("Learned pitch classes and the threshold both keep render targets at 1x",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f;
  // Up to 2 tiles.
  f.render_targets.SetDrawResolutionScaleThreshold(160);
  f.render_targets.LearnNativePitchClass(16, MSAASamples::k1X, Reason::kVolumeSlices);
  CHECK(f.render_targets.IsScaleNativeForPitch(2, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(3, MSAASamples::k1X));
  CHECK(f.render_targets.IsScaleNativeForPitch(16, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(17, MSAASamples::k1X));
}
