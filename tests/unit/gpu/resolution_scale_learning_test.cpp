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
#include <cstdio>
#include <memory>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "gpu_test_double.h"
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
  using RenderTargetCache::LearnResolveFillingVolumeSlices;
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

namespace {

using rex::test::TestTextureCache;

constexpr u32 kAddress = 0x01000000;
constexpr const char* kLearnVolumesSetting = "gpu.xenos.draw_resolution_scale_learn_volumes";

/** Releases the test memory around a test, as the texture cache tests do. */
struct TestMemoryFixture {
  TestMemoryFixture() { rex::test::ReleaseTestMemory(); }
  ~TestMemoryFixture() { rex::test::ReleaseTestMemory(); }
};

/** Turns gpu.xenos.draw_resolution_scale_learn_volumes on while it lives. */
struct LearnVolumes {
  LearnVolumes() { REQUIRE(REX_SETTINGS().SetText(kLearnVolumesSetting, "true")); }
  ~LearnVolumes() {
    if (!REX_SETTINGS().Reset(kLearnVolumesSetting)) {
      std::fprintf(stderr, "draw_resolution_scale_learn_volumes reset failed\n");
    }
  }
};

/** A CacheFixture with a texture cache at its scale reading its registers. */
struct TextureFixture : CacheFixture {
  rex::test::TestSharedMemory shared{memory};
  TestTextureCache textures;

  explicit TextureFixture(u32 scale = 2)
      : CacheFixture(scale), textures(*regs, settings, shared, scale, scale) {
    textures.scaled_resolve_supported = true;
  }

  /** Sets fetch constant 0 to a texture, marks its base resolved scaled and requests it. */
  void RequestScaled(const rex::xenos::TextureFetch& fetch) {
    rex::test::SetTextureFetch(*regs, 0, fetch);
    textures.TextureFetchConstantWritten(0);
    TestTextureCache::TextureKey key;
    textures.GetTextureKeyFromFetchConstant(regs->GetTextureFetch(0), key, nullptr);
    REQUIRE(key.is_valid);
    textures.MarkRangeAsResolved(key.base_page << 12,
                                 key.GetGuestLayout().base.level_data_extent_bytes, 2);
    textures.RequestTextures(1);
    REQUIRE(textures.BoundTexture(0) != nullptr);
  }
};

rex::xenos::TextureFetch MakeTexture3D(u32 address, u32 width, u32 height, u32 depth) {
  rex::xenos::TextureFetch fetch = rex::test::MakeTextureFetch2D(address, width, height);
  fetch.dimension = rex::xenos::DataDimension::k3D;
  fetch.size_3d.width = width - 1;
  fetch.size_3d.height = height - 1;
  fetch.size_3d.depth = depth - 1;
  return fetch;
}

rex::xenos::TextureFetch MakeTextureStacked(u32 address, u32 width, u32 height, u32 depth) {
  rex::xenos::TextureFetch fetch = rex::test::MakeTextureFetch2D(address, width, height);
  fetch.stacked = 1;
  fetch.size_2d.stack_depth = depth - 1;
  return fetch;
}

/** A color resolve of width by height pixels to an address, from a 1x MSAA surface. */
rex::gpu::draw_state::ResolveRequest MakeResolve(u32 address, u32 pitch_tiles, u32 width,
                                                 u32 height, bool is_64bpp = false) {
  rex::gpu::draw_state::ResolveRequest request{};
  request.color_edram_info.pitch_tiles = pitch_tiles;
  request.color_edram_info.msaa_samples = MSAASamples::k1X;
  request.color_edram_info.format_is_64bpp = is_64bpp;
  request.coordinate_info.width_div_8 = width / 8;
  request.height_div_8 = height / 8;
  request.copy_dest_extent_start = address;
  return request;
}

}  // namespace

REX_TEST_CASE("Learning from resolves filling volume slices is off unless set",
              "[gpu][render_target][resolution_scale][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.draw_resolution_scale_learn_volumes.Get());
  CHECK(settings.draw_resolution_scale_learn_volumes.GetDefaultText() == "false");
  {
    LearnVolumes learn_volumes;
    CHECK(settings.draw_resolution_scale_learn_volumes.Get());
  }
  CHECK_FALSE(settings.draw_resolution_scale_learn_volumes.Get());
}

REX_TEST_CASE_METHOD(
    TestMemoryFixture,
    "A scaled resolve filling two slices of a 3D texture learns its source's class",
    "[gpu][render_target][texture_cache][resolution_scale]") {
  TextureFixture f;
  LearnVolumes learn_volumes;
  f.RequestScaled(MakeTexture3D(kAddress, 32, 32, 4));
  // At its base, at most as wide as a slice and at least two slices tall.
  CHECK(f.textures.IsResolveFillingVolumeSlices(kAddress, 32, 64));
  CHECK(f.textures.IsResolveFillingVolumeSlices(kAddress, 8, 128));
  CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddress, 32, 56));
  CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddress, 40, 64));
  CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddress + 4096, 32, 64));

  // A resolve into one slice is a screen image.
  f.render_targets.LearnResolveFillingVolumeSlices(MakeResolve(kAddress, 4, 32, 32), f.textures);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  TestRenderTargetCache::RenderTarget* scaled = f.DrawColor(0, 320, 64);
  REQUIRE(scaled != nullptr);
  CHECK(scaled->GetKey().scale_native == 0);

  f.render_targets.LearnResolveFillingVolumeSlices(MakeResolve(kAddress, 4, 32, 64), f.textures);
  CHECK(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(8, MSAASamples::k1X));
  TestRenderTargetCache::RenderTarget* native = f.DrawColor(0, 320, 64);
  REQUIRE(native != nullptr);
  CHECK(native->GetKey().scale_native == 1);
}

REX_TEST_CASE_METHOD(
    TestMemoryFixture,
    "Resolves filling volume slices learn the class of their 64bpp or depth source",
    "[gpu][render_target][texture_cache][resolution_scale]") {
  TextureFixture f;
  LearnVolumes learn_volumes;
  f.RequestScaled(MakeTexture3D(kAddress, 32, 32, 4));
  // 64bpp pitches are in 64bpp tiles, twice the 32bpp ones.
  f.render_targets.LearnResolveFillingVolumeSlices(MakeResolve(kAddress, 8, 32, 64, true),
                                                   f.textures);
  CHECK(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(8, MSAASamples::k1X));

  rex::gpu::draw_state::ResolveRequest depth = MakeResolve(kAddress, 0, 32, 64);
  depth.rb_copy_control.copy_src_select = rex::xenos::kMaxColorRenderTargets;
  depth.depth_edram_info.pitch_tiles = 6;
  depth.depth_edram_info.msaa_samples = MSAASamples::k2X;
  f.render_targets.LearnResolveFillingVolumeSlices(depth, f.textures);
  CHECK(f.render_targets.IsScaleNativeForPitch(6, MSAASamples::k2X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(6, MSAASamples::k1X));
}

REX_TEST_CASE_METHOD(TestMemoryFixture,
                     "Stacked textures of two or more slices over scaled resolves are volumes",
                     "[gpu][texture_cache][resolution_scale]") {
  TextureFixture f;
  LearnVolumes learn_volumes;
  constexpr u32 kAddress2D = kAddress + 0x100000;
  f.RequestScaled(MakeTextureStacked(kAddress, 64, 64, 4));
  f.RequestScaled(rex::test::MakeTextureFetch2D(kAddress2D, 64, 64));
  CHECK(f.textures.IsResolveFillingVolumeSlices(kAddress, 64, 128));
  CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddress, 64, 120));
  CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddress2D, 64, 128));
  // Not over scaled resolve data.
  constexpr u32 kAddressUnscaled = kAddress + 0x200000;
  rex::test::SetTextureFetch(*f.regs, 0, MakeTexture3D(kAddressUnscaled, 32, 32, 4));
  f.textures.TextureFetchConstantWritten(0);
  f.textures.RequestTextures(1);
  REQUIRE(f.textures.BoundTexture(0) != nullptr);
  CHECK(f.textures.BoundTexture(0)->GetKey().scaled_resolve == 0);
  CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddressUnscaled, 32, 64));
}

REX_TEST_CASE_METHOD(TestMemoryFixture, "Nothing is learned from volume resolves unless set",
                     "[gpu][render_target][texture_cache][resolution_scale]") {
  {
    TextureFixture f;
    f.RequestScaled(MakeTexture3D(kAddress, 32, 32, 4));
    CHECK_FALSE(f.textures.IsResolveFillingVolumeSlices(kAddress, 32, 64));
    f.render_targets.LearnResolveFillingVolumeSlices(MakeResolve(kAddress, 4, 32, 64), f.textures);
    CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  }
  // The texture cache tracks the volume, but the render target cache doesn't learn from it.
  {
    TextureFixture f;
    LearnVolumes learn_volumes;
    f.render_targets.SetNativePitchClassLearning(false, true);
    f.RequestScaled(MakeTexture3D(kAddress, 32, 32, 4));
    REQUIRE(f.textures.IsResolveFillingVolumeSlices(kAddress, 32, 64));
    f.render_targets.LearnResolveFillingVolumeSlices(MakeResolve(kAddress, 4, 32, 64), f.textures);
    CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  }
}

REX_TEST_CASE_METHOD(TestMemoryFixture,
                     "Draws find the scaled color textures at least 1.5 times their size",
                     "[gpu][texture_cache][resolution_scale]") {
  TextureFixture f;
  f.RequestScaled(rex::test::MakeTextureFetch2D(kAddress, 1280, 720));
  CHECK(f.textures.IsActiveScaledColorTextureLargerThan(1, 640, 360));
  // 1280 * 2 >= 853 * 3 and 720 * 2 >= 480 * 3.
  CHECK(f.textures.IsActiveScaledColorTextureLargerThan(1, 853, 480));
  CHECK_FALSE(f.textures.IsActiveScaledColorTextureLargerThan(1, 854, 480));
  CHECK_FALSE(f.textures.IsActiveScaledColorTextureLargerThan(1, 853, 481));
  // Only the textures in the mask.
  CHECK_FALSE(f.textures.IsActiveScaledColorTextureLargerThan(0b10, 640, 360));
  CHECK(f.textures.IsActiveScaledColorTextureLargerThan(0b11, 640, 360));
  CHECK_FALSE(f.textures.IsActiveScaledColorTextureLargerThan(0, 640, 360));
}

REX_TEST_CASE_METHOD(TestMemoryFixture,
                     "Draws downsample neither depth textures nor textures loaded at 1x",
                     "[gpu][texture_cache][resolution_scale]") {
  TextureFixture f;
  for (rex::xenos::TextureFormat format :
       {rex::xenos::TextureFormat::k_24_8, rex::xenos::TextureFormat::k_24_8_FLOAT}) {
    CAPTURE(static_cast<u32>(format));
    rex::xenos::TextureFetch depth = rex::test::MakeTextureFetch2D(kAddress, 1280, 720);
    depth.format = format;
    f.RequestScaled(depth);
    REQUIRE(f.textures.BoundTexture(0)->GetKey().scaled_resolve == 1);
    CHECK_FALSE(f.textures.IsActiveScaledColorTextureLargerThan(1, 640, 360));
  }
  constexpr u32 kAddressUnscaled = kAddress + 0x400000;
  rex::test::SetTextureFetch(*f.regs, 0,
                             rex::test::MakeTextureFetch2D(kAddressUnscaled, 1280, 720));
  f.textures.TextureFetchConstantWritten(0);
  f.textures.RequestTextures(1);
  REQUIRE(f.textures.BoundTexture(0) != nullptr);
  REQUIRE(f.textures.BoundTexture(0)->GetKey().scaled_resolve == 0);
  CHECK_FALSE(f.textures.IsActiveScaledColorTextureLargerThan(1, 640, 360));
}

namespace {

constexpr const char* kLearnDownsamplesSetting =
    "gpu.xenos.draw_resolution_scale_learn_downsamples";

}  // namespace

REX_TEST_CASE("Learning from downsampling draws is off unless set",
              "[gpu][render_target][resolution_scale][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.draw_resolution_scale_learn_downsamples.Get());
  CHECK(settings.draw_resolution_scale_learn_downsamples.GetDefaultText() == "false");
  REQUIRE(REX_SETTINGS().SetText(kLearnDownsamplesSetting, "true"));
  CHECK(settings.draw_resolution_scale_learn_downsamples.Get());
  REQUIRE(REX_SETTINGS().Reset(kLearnDownsamplesSetting));
  CHECK_FALSE(settings.draw_resolution_scale_learn_downsamples.Get());
}

REX_TEST_CASE_METHOD(
    TestMemoryFixture,
    "A draw downsampling a scaled color texture learns its class at the next update",
    "[gpu][render_target][texture_cache][resolution_scale]") {
  TextureFixture f;
  // The widest surface drawn with color, 720 tiles.
  REQUIRE(f.DrawColor(0, 1280, 720) != nullptr);
  f.RequestScaled(rex::test::MakeTextureFetch2D(kAddress, 1280, 720));
  // A quarter of it, 320 pixels in 4 tiles.
  TestRenderTargetCache::RenderTarget* scaled = f.DrawColor(1024, 320, 180);
  REQUIRE(scaled != nullptr);
  CHECK(scaled->GetKey().scale_native == 0);
  f.render_targets.LearnDownsamplingDraw(f.textures, 1);
  // The draw stays scaled.
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsDrawScaleNative());

  TestRenderTargetCache::RenderTarget* native = f.DrawColor(1024, 320, 180);
  REQUIRE(native != nullptr);
  CHECK(native->GetKey().scale_native == 1);
  CHECK(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k2X));
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(16, MSAASamples::k1X));
  REQUIRE(f.DrawColor(0, 1280, 720) != nullptr);
  CHECK_FALSE(f.render_targets.IsDrawScaleNative());
}

REX_TEST_CASE_METHOD(TestMemoryFixture,
                     "Surfaces at least half as wide as the widest drawn with color keep scaling",
                     "[gpu][render_target][texture_cache][resolution_scale]") {
  TextureFixture f;
  REQUIRE(f.DrawColor(0, 1280, 720) != nullptr);
  // A wider draw without color writes doesn't count.
  f.SetSurface(2560, 64);
  REQUIRE(f.render_targets.Update(true, reg::RB_DEPTHCONTROL{}, 0, f.shader));
  f.RequestScaled(rex::test::MakeTextureFetch2D(kAddress, 1280, 720));

  REQUIRE(f.DrawColor(1024, 640, 360) != nullptr);
  f.render_targets.LearnDownsamplingDraw(f.textures, 1);
  TestRenderTargetCache::RenderTarget* half = f.DrawColor(1024, 640, 360);
  REQUIRE(half != nullptr);
  CHECK(half->GetKey().scale_native == 0);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(8, MSAASamples::k1X));

  // Narrower, in the same 8 tiles.
  REQUIRE(f.DrawColor(1024, 639, 360) != nullptr);
  f.render_targets.LearnDownsamplingDraw(f.textures, 1);
  TestRenderTargetCache::RenderTarget* narrower = f.DrawColor(1024, 639, 360);
  REQUIRE(narrower != nullptr);
  CHECK(narrower->GetKey().scale_native == 1);
  CHECK(f.render_targets.IsScaleNativeForPitch(8, MSAASamples::k1X));
}

REX_TEST_CASE_METHOD(TestMemoryFixture,
                     "Draws learn nothing from smaller or unfetched textures or with learning off",
                     "[gpu][render_target][texture_cache][resolution_scale]") {
  TextureFixture f;
  REQUIRE(f.DrawColor(0, 1280, 720) != nullptr);
  // 400 * 2 < 320 * 3.
  f.RequestScaled(rex::test::MakeTextureFetch2D(kAddress, 400, 300));
  REQUIRE(f.DrawColor(1024, 320, 180) != nullptr);
  f.render_targets.LearnDownsamplingDraw(f.textures, 1);
  REQUIRE(f.DrawColor(1024, 320, 180) != nullptr);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));

  f.RequestScaled(rex::test::MakeTextureFetch2D(kAddress, 1280, 720));
  REQUIRE(f.DrawColor(1024, 320, 180) != nullptr);
  f.render_targets.LearnDownsamplingDraw(f.textures, 0b10);
  REQUIRE(f.DrawColor(1024, 320, 180) != nullptr);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));

  f.render_targets.SetNativePitchClassLearning(true, false);
  f.render_targets.LearnDownsamplingDraw(f.textures, 1);
  REQUIRE(f.DrawColor(1024, 320, 180) != nullptr);
  CHECK_FALSE(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));

  f.render_targets.SetNativePitchClassLearning(true, true);
  f.render_targets.LearnDownsamplingDraw(f.textures, 1);
  REQUIRE(f.DrawColor(1024, 320, 180) != nullptr);
  CHECK(f.render_targets.IsScaleNativeForPitch(4, MSAASamples::k1X));
}
