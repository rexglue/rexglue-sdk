/**
 * @file        tests/unit/gpu/depth_float24_guest_precision_test.cpp
 * @brief       Tracking of float24 depth with only the guest's precision in the render target
 * cache.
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

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::u64;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::CompareFunction;
using rex::xenos::DepthRenderTargetFormat;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

constexpr const char* kSetting = "gpu.xenos.depth_float24_guest_precision";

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
  ~XenosOwner() {
    CHECK(REX_SETTINGS().Reset(kSetting));
    REX_SETTINGS().Unregister(*this);
  }
};

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

constexpr std::array<u32, 6> kUcode{0, 0, 0, 0, 0, 0};

/** Host render target cache with device-free render targets and float24 depth conversion. */
class TestRenderTargetCache final : public rex::gpu::RenderTargetCache {
 public:
  TestRenderTargetCache(const RegisterFile& regs, const rex::gpu::XenosSettings& settings,
                        rex::IPhysicalMemory& memory)
      : RenderTargetCache(regs, settings, memory, 1, 1) {
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::GetLastUpdateAccumulatedRenderTargets;
  using RenderTargetCache::GetLastUpdateTransfers;
  using RenderTargetCache::PrepareHostRenderTargetsResolveClear;
  using RenderTargetCache::RenderTarget;
  using RenderTargetCache::Transfer;

  Path GetPath() const override { return Path::kHostRenderTargets; }

  bool float24_encoding_different = true;
  bool conversion_supported = true;
  bool rounded = false;

 protected:
  bool IsGammaFormatHostStorageSeparate() const override { return false; }
  u32 GetMaxRenderTargetWidth() const override { return 16384; }
  u32 GetMaxRenderTargetHeight() const override { return 16384; }
  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override {
    return std::make_unique<TestRenderTarget>(key);
  }
  bool IsHostDepthEncodingDifferent(DepthRenderTargetFormat format) const override {
    return format == DepthRenderTargetFormat::kD24FS8 && float24_encoding_different;
  }
  bool IsDepthFloat24ConversionSupported() const override { return conversion_supported; }
  bool IsDepthFloat24ConversionRounded() const override { return rounded; }

 private:
  class TestRenderTarget final : public RenderTarget {
   public:
    explicit TestRenderTarget(RenderTargetKey key) : RenderTarget(key) {}
  };
};

reg::RB_DEPTHCONTROL DepthControl(CompareFunction zfunc, bool z_write) {
  reg::RB_DEPTHCONTROL depth_control{};
  depth_control.z_enable = 1;
  depth_control.z_write_enable = z_write;
  depth_control.zfunc = zfunc;
  return depth_control;
}

/** Owns the registers, settings and memory a TestRenderTargetCache reads. */
struct CacheFixture {
  XenosOwner settings;
  rex::test::FakeTitleContext memory{rex::test::GetTestMemory()};
  std::unique_ptr<RegisterFile> regs = std::make_unique<RegisterFile>();
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  TestRenderTargetCache cache{*regs, settings, memory};

  explicit CacheFixture(bool enabled = true) {
    REQUIRE(REX_SETTINGS().SetText(kSetting, enabled ? "true" : "false"));
  }

  /**
   * Updates for a draw from EDRAM base 0, height pixels tall with a pitch in pixels, 16 tiles for
   * 1280 pixels at 1x MSAA. Clipping is disabled so the extent of the draw is the scissor.
   */
  bool Update(u32 height, reg::RB_DEPTHCONTROL depth_control, u32 color_mask, u32 pitch = 1280) {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = pitch;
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
    return cache.Update(true, depth_control, color_mask, shader);
  }

  /** Draws an 8888 color render target at EDRAM base 0. */
  TestRenderTargetCache::RenderTarget* DrawColor(u32 height) {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = ColorRenderTargetFormat::k_8_8_8_8;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[0]] = color_info.value;
    REQUIRE(Update(height, reg::RB_DEPTHCONTROL{}, 0xF));
    return cache.GetLastUpdateAccumulatedRenderTargets()[1];
  }

  /** Draws a depth render target at EDRAM base 0 and returns it. */
  TestRenderTargetCache::RenderTarget* DrawDepth(
      u32 height, CompareFunction zfunc, bool z_write,
      DepthRenderTargetFormat format = DepthRenderTargetFormat::kD24FS8, u32 pitch = 1280) {
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_format = format;
    Write(*regs, depth_info);
    REQUIRE(Update(height, DepthControl(zfunc, z_write), 0, pitch));
    return cache.GetLastUpdateAccumulatedRenderTargets()[0];
  }

  /** Clears float24 depth from EDRAM base 0 in a resolve, width and height in pixels. */
  void ClearDepth(u32 width, u32 height) {
    rex::gpu::draw_state::ResolveRequest request{};
    request.rb_copy_control.depth_clear_enable = 1;
    request.depth_edram_info.pitch_tiles = 16;
    request.depth_edram_info.msaa_samples = rex::xenos::MSAASamples::k1X;
    request.depth_edram_info.is_depth = 1;
    request.depth_edram_info.format = static_cast<u32>(DepthRenderTargetFormat::kD24FS8);
    request.coordinate_info.width_div_8 = width / 8;
    request.height_div_8 = height / 8;
    TestRenderTargetCache::Transfer::Rectangle clear_rectangle;
    TestRenderTargetCache::RenderTarget* depth_render_target;
    TestRenderTargetCache::RenderTarget* color_render_target;
    std::vector<TestRenderTargetCache::Transfer> depth_transfers;
    std::vector<TestRenderTargetCache::Transfer> color_transfers;
    REQUIRE(cache.PrepareHostRenderTargetsResolveClear(request, clear_rectangle,
                                                       depth_render_target, depth_transfers,
                                                       color_render_target, color_transfers));
    REQUIRE(depth_render_target != nullptr);
  }

  const std::vector<TestRenderTargetCache::Transfer>& DepthTransfers() const {
    return cache.GetLastUpdateTransfers()[0];
  }

  /**
   * Draws float24 depth, then color over its first 64 rows, then an equal test of the depth over
   * those rows, which loads the color as depth with the first depth as the host depth source.
   * Returns the depth render target.
   */
  TestRenderTargetCache::RenderTarget* LoadDepthFromColor() {
    TestRenderTargetCache::RenderTarget* depth = DrawDepth(64, CompareFunction::kLess, true);
    REQUIRE(depth != nullptr);
    REQUIRE(DrawColor(64) != nullptr);
    REQUIRE(DrawDepth(64, CompareFunction::kEqual, false) == depth);
    return depth;
  }
};

}  // namespace

REX_TEST_CASE("Float24 depth guest precision tracking is off unless set",
              "[gpu][render_target][depth_float24]") {
  XenosOwner settings;
  CHECK_FALSE(settings.depth_float24_guest_precision.Get());
  CHECK(settings.depth_float24_guest_precision.GetDefaultText() == "false");
}

REX_TEST_CASE("Depth loaded from color converts the draws testing it to float24",
              "[gpu][render_target][depth_float24]") {
  CacheFixture f;
  TestRenderTargetCache::RenderTarget* depth = f.LoadDepthFromColor();
  CHECK(f.cache.IsDrawDepthFloat24Converted());
  // 64 rows of 16 tiles, all loaded from the color with the guest's precision only.
  REQUIRE(f.DepthTransfers().size() == 1);
  const TestRenderTargetCache::Transfer& transfer = f.DepthTransfers()[0];
  CHECK(transfer.start_tiles == 0);
  CHECK(transfer.end_tiles == 64);
  CHECK(transfer.source != depth);
  CHECK(transfer.host_depth_source == nullptr);

  // The depth keeps the guest's precision while nothing else owns it.
  REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
  CHECK(f.cache.IsDrawDepthFloat24Converted());
  CHECK(f.DepthTransfers().empty());
  REQUIRE(f.DrawDepth(32, CompareFunction::kLessEqual, true) == depth);
  CHECK(f.cache.IsDrawDepthFloat24Converted());
}

REX_TEST_CASE("Float24 depth tests independent of the truncation are not converted",
              "[gpu][render_target][depth_float24]") {
  struct Expectation {
    CompareFunction zfunc;
    bool converted_truncating;
  };
  // Truncation gives the float24 value at or below the depth, so only kLess and kGreaterEqual
  // against float24 depth pass for the same samples without the conversion.
  constexpr std::array<Expectation, 7> kExpectations{{
      {CompareFunction::kNever, true},
      {CompareFunction::kLess, false},
      {CompareFunction::kEqual, true},
      {CompareFunction::kLessEqual, true},
      {CompareFunction::kGreater, true},
      {CompareFunction::kNotEqual, true},
      {CompareFunction::kGreaterEqual, false},
  }};
  for (bool rounded : {false, true}) {
    for (const Expectation& expectation : kExpectations) {
      u32 zfunc = static_cast<u32>(expectation.zfunc);
      CAPTURE(rounded, zfunc);
      CacheFixture f;
      f.cache.rounded = rounded;
      TestRenderTargetCache::RenderTarget* depth = f.DrawDepth(64, CompareFunction::kLess, true);
      REQUIRE(depth != nullptr);
      REQUIRE(f.DrawColor(64) != nullptr);
      REQUIRE(f.DrawDepth(64, expectation.zfunc, true) == depth);
      CHECK(f.cache.IsDrawDepthFloat24Converted() == (rounded || expectation.converted_truncating));
      // The guest's depth is loaded either way, and stays tracked for the next draws.
      REQUIRE(f.DepthTransfers().size() == 1);
      CHECK(f.DepthTransfers()[0].host_depth_source == nullptr);
      REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
      CHECK(f.cache.IsDrawDepthFloat24Converted());
    }
  }
}

REX_TEST_CASE("A draw overwriting the depth goes back to the host precision",
              "[gpu][render_target][depth_float24]") {
  CacheFixture f;
  TestRenderTargetCache::RenderTarget* depth = f.LoadDepthFromColor();
  REQUIRE(f.cache.IsDrawDepthFloat24Converted());
  REQUIRE(f.DrawDepth(64, CompareFunction::kAlways, true) == depth);
  CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
  CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
}

REX_TEST_CASE("Stencil only draws keep the guest precision without converting",
              "[gpu][render_target][depth_float24]") {
  CacheFixture f;
  TestRenderTargetCache::RenderTarget* depth = f.DrawDepth(64, CompareFunction::kLess, true);
  REQUIRE(depth != nullptr);
  REQUIRE(f.DrawColor(64) != nullptr);
  reg::RB_DEPTHCONTROL stencil_only{};
  stencil_only.stencil_enable = 1;
  REQUIRE(f.Update(64, stencil_only, 0));
  REQUIRE(f.cache.GetLastUpdateAccumulatedRenderTargets()[0] == depth);
  CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  REQUIRE(f.DepthTransfers().size() == 1);
  CHECK(f.DepthTransfers()[0].host_depth_source == nullptr);
  REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
  CHECK(f.cache.IsDrawDepthFloat24Converted());
}

REX_TEST_CASE("Draws testing more than the guest precision depth keep the host precision",
              "[gpu][render_target][depth_float24]") {
  CacheFixture f;
  TestRenderTargetCache::RenderTarget* depth = f.DrawDepth(128, CompareFunction::kLess, true);
  REQUIRE(depth != nullptr);
  REQUIRE(f.DrawColor(64) != nullptr);
  // Rows 64 to 127 still have the host precision, and the host depth is kept where it matches.
  REQUIRE(f.DrawDepth(128, CompareFunction::kEqual, false) == depth);
  CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  REQUIRE(f.DepthTransfers().size() == 1);
  CHECK(f.DepthTransfers()[0].end_tiles == 64);
  CHECK(f.DepthTransfers()[0].host_depth_source == depth);
  // The rows loaded from color went back to the host precision.
  REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
  CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
}

REX_TEST_CASE("Depth clears go back to the host precision where they cover whole ranges",
              "[gpu][render_target][depth_float24]") {
  {
    CacheFixture f;
    TestRenderTargetCache::RenderTarget* depth = f.LoadDepthFromColor();
    f.ClearDepth(1280, 64);
    REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  }
  {
    // Half of each row is not cleared, so the range spanning the rows keeps the guest precision.
    CacheFixture f;
    TestRenderTargetCache::RenderTarget* depth = f.LoadDepthFromColor();
    f.ClearDepth(640, 64);
    REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
    CHECK(f.cache.IsDrawDepthFloat24Converted());
  }
  {
    // The first 32 rows go back to the host precision, so a draw over all 64 does too.
    CacheFixture f;
    TestRenderTargetCache::RenderTarget* depth = f.LoadDepthFromColor();
    f.ClearDepth(1280, 32);
    REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  }
}

REX_TEST_CASE("Only depth loaded from other than float24 depth has the guest precision",
              "[gpu][render_target][depth_float24]") {
  {
    // Unorm24 depth converted to float24.
    CacheFixture f;
    REQUIRE(f.DrawDepth(64, CompareFunction::kLess, true, DepthRenderTargetFormat::kD24S8) !=
            nullptr);
    REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) != nullptr);
    CHECK(f.cache.IsDrawDepthFloat24Converted());
  }
  {
    // Float24 depth of another pitch, copied with the host precision.
    CacheFixture f;
    TestRenderTargetCache::RenderTarget* narrow =
        f.DrawDepth(64, CompareFunction::kLess, true, DepthRenderTargetFormat::kD24FS8, 640);
    REQUIRE(narrow != nullptr);
    TestRenderTargetCache::RenderTarget* wide = f.DrawDepth(32, CompareFunction::kEqual, false);
    REQUIRE(wide != nullptr);
    REQUIRE(wide != narrow);
    REQUIRE_FALSE(f.DepthTransfers().empty());
    CHECK(f.DepthTransfers()[0].source == narrow);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  }
  {
    // Unorm24 depth is never converted.
    CacheFixture f;
    REQUIRE(f.DrawColor(64) != nullptr);
    REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false, DepthRenderTargetFormat::kD24S8) !=
            nullptr);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  }
}

REX_TEST_CASE("Without the setting or the host support float24 depth keeps the host precision",
              "[gpu][render_target][depth_float24]") {
  for (u32 variant = 0; variant < 3; ++variant) {
    CAPTURE(variant);
    CacheFixture f(variant != 0);
    // Without the conversion, and with depth stored as float24 on the host, as on D3D12 and with
    // depth_float24_convert_in_pixel_shader.
    f.cache.conversion_supported = variant != 1;
    f.cache.float24_encoding_different = variant != 2;
    TestRenderTargetCache::RenderTarget* depth = f.LoadDepthFromColor();
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
    REQUIRE(f.DepthTransfers().size() == 1);
    CHECK(f.DepthTransfers()[0].host_depth_source == (variant == 2 ? nullptr : depth));
    REQUIRE(f.DrawDepth(64, CompareFunction::kEqual, false) == depth);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  }
}
