/**
 * @file        tests/unit/gpu/aliased_depth_read_only_test.cpp
 * @brief       Depth kept bound read-only under color render targets at its EDRAM base.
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
using rex::xenos::CompareFunction;
using rex::xenos::DepthRenderTargetFormat;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

constexpr const char* kFloat24Setting = "gpu.xenos.depth_float24_guest_precision";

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
    CHECK(REX_SETTINGS().Reset(kFloat24Setting));
    REX_SETTINGS().Unregister(*this);
  }
};

template <typename T>
void Write(RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

constexpr std::array<u32, 6> kUcode{0, 0, 0, 0, 0, 0};

/** Host render target cache with device-free render targets, counting the ones created. */
class TestRenderTargetCache final : public rex::gpu::RenderTargetCache {
 public:
  TestRenderTargetCache(const RegisterFile& regs, const rex::gpu::XenosSettings& settings,
                        rex::IPhysicalMemory& memory, bool aliased_depth_read_only)
      : RenderTargetCache(regs, settings, memory, 1, 1) {
    SetAliasedDepthReadOnly(aliased_depth_read_only);
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::GetLastUpdateAccumulatedRenderTargets;
  using RenderTargetCache::GetLastUpdateTransfers;
  using RenderTargetCache::PrepareHostRenderTargetsResolveClear;
  using RenderTargetCache::RenderTarget;
  using RenderTargetCache::ResetAccumulatedRenderTargets;
  using RenderTargetCache::Transfer;

  Path GetPath() const override { return Path::kHostRenderTargets; }

  u32 created_count = 0;

 protected:
  bool IsGammaFormatHostStorageSeparate() const override { return false; }
  u32 GetMaxRenderTargetWidth() const override { return 16384; }
  u32 GetMaxRenderTargetHeight() const override { return 16384; }
  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override {
    ++created_count;
    return std::make_unique<TestRenderTarget>(key);
  }
  bool IsHostDepthEncodingDifferent(DepthRenderTargetFormat format) const override {
    return format == DepthRenderTargetFormat::kD24FS8;
  }
  bool IsDepthFloat24ConversionSupported() const override { return true; }

 private:
  class TestRenderTarget final : public RenderTarget {
   public:
    explicit TestRenderTarget(RenderTargetKey key) : RenderTarget(key) {}
  };
};

using RenderTarget = TestRenderTargetCache::RenderTarget;

reg::RB_DEPTHCONTROL DepthControl(CompareFunction zfunc, bool z_write) {
  reg::RB_DEPTHCONTROL depth_control{};
  depth_control.z_enable = 1;
  depth_control.z_write_enable = z_write;
  depth_control.zfunc = zfunc;
  return depth_control;
}

/** The depth test of the aliased draws, without writes. */
// NOLINTNEXTLINE(bugprone-throwing-static-initialization): test data
const reg::RB_DEPTHCONTROL kDepthTest = DepthControl(CompareFunction::kLessEqual, false);

/** A 1x surface 1280 pixels (16 tiles) wide, depth and color at EDRAM base 0. */
struct CacheFixture {
  XenosOwner settings;
  rex::test::FakeTitleContext memory{rex::test::GetTestMemory()};
  std::unique_ptr<RegisterFile> regs = std::make_unique<RegisterFile>();
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  TestRenderTargetCache cache;

  explicit CacheFixture(bool enabled = true,
                        DepthRenderTargetFormat depth_format = DepthRenderTargetFormat::kD24S8)
      : cache(*regs, settings, memory, enabled) {
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_format = depth_format;
    Write(*regs, depth_info);
    SetColor(0, ColorRenderTargetFormat::k_8_8_8_8);
  }

  void SetColor(u32 index, ColorRenderTargetFormat format, u32 base = 0) const {
    reg::RB_COLOR_INFO color_info{};
    color_info.color_format = format;
    color_info.color_base = base;
    (*regs)[reg::RB_COLOR_INFO::kRTRegisterIndices[index]] = color_info.value;
  }

  /** Updates for a draw height rows tall, its extent the scissor as clipping is disabled. */
  bool Update(u32 height, reg::RB_DEPTHCONTROL depth_control, u32 color_mask) {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = 1280;
    Write(*regs, surface);
    reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
    window_tl.window_offset_disable = 1;
    Write(*regs, window_tl);
    reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
    window_br.br_x = 1280;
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

  /** Draws the depth alone, 64 rows, and returns it. */
  RenderTarget* DrawDepth(CompareFunction zfunc = CompareFunction::kLess, bool z_write = true) {
    REQUIRE(Update(64, DepthControl(zfunc, z_write), 0));
    return Bound(0);
  }

  /** Draws color render target 0 alone, 64 rows, and returns it. */
  RenderTarget* DrawColor(u32 color_mask) {
    REQUIRE(Update(64, reg::RB_DEPTHCONTROL{}, color_mask));
    return Bound(1);
  }

  /** Draws 64 rows testing the depth under the color, with only the draw's targets bound. */
  void DrawAliased(u32 color_mask, reg::RB_DEPTHCONTROL depth_control = kDepthTest) {
    cache.ResetAccumulatedRenderTargets();
    REQUIRE(Update(64, depth_control, color_mask));
  }

  RenderTarget* Bound(u32 index) const {
    return cache.GetLastUpdateAccumulatedRenderTargets()[index];
  }
  const std::vector<TestRenderTargetCache::Transfer>& Transfers(u32 index) const {
    return cache.GetLastUpdateTransfers()[index];
  }
};

}  // namespace

REX_TEST_CASE("Aliased depth read-only is off unless set", "[gpu][render_target][aliased_depth]") {
  XenosOwner settings;
  CHECK_FALSE(settings.aliased_depth_read_only.Get());
  CHECK(settings.aliased_depth_read_only.GetDefaultText() == "false");
}

REX_TEST_CASE("Depth tested under color writing only its stencil byte stays bound read-only",
              "[gpu][render_target][aliased_depth]") {
  CacheFixture f;
  RenderTarget* depth = f.DrawDepth();
  REQUIRE(depth != nullptr);

  f.DrawAliased(0b0001);
  CHECK(f.Bound(0) == depth);
  RenderTarget* color = f.Bound(1);
  REQUIRE(color != nullptr);
  CHECK(color != depth);
  // The color owns the 64 rows of 16 tiles, loaded from the depth, which takes nothing.
  CHECK(f.Transfers(0).empty());
  REQUIRE(f.Transfers(1).size() == 1);
  CHECK(f.Transfers(1)[0].source == depth);
  CHECK(f.Transfers(1)[0].start_tiles == 0);
  CHECK(f.Transfers(1)[0].end_tiles == 64);

  f.DrawAliased(0b0001);
  CHECK(f.Bound(0) == depth);
  CHECK(f.Bound(1) == color);
  CHECK(f.Transfers(0).empty());
  CHECK(f.Transfers(1).empty());

  // Writing the depth takes the range back from the color.
  REQUIRE(f.DrawDepth() == depth);
  REQUIRE(f.Transfers(0).size() == 1);
  CHECK(f.Transfers(0)[0].source == color);
  CHECK(f.Transfers(0)[0].end_tiles == 64);
}

REX_TEST_CASE("Without the setting color at the depth base unbinds the depth",
              "[gpu][render_target][aliased_depth]") {
  CacheFixture f(false);
  RenderTarget* depth = f.DrawDepth();
  REQUIRE(depth != nullptr);
  f.DrawAliased(0b0001);
  CHECK(f.Bound(0) == nullptr);
  REQUIRE(f.Bound(1) != nullptr);
  REQUIRE(f.Transfers(1).size() == 1);
  CHECK(f.Transfers(1)[0].source == depth);
}

REX_TEST_CASE("The interlock shaders keep testing depth under color writing only its stencil byte",
              "[gpu][render_target][aliased_depth]") {
  const auto is_disabled = [](const CacheFixture& f, ColorRenderTargetFormat format, u32 color_mask,
                              reg::RB_DEPTHCONTROL depth_control) {
    f32 clamps[4];
    u32 keep_mask_low, keep_mask_high;
    rex::gpu::RenderTargetCache::GetPSIColorClampsAndKeepMasks(format, color_mask, clamps[0],
                                                               clamps[1], clamps[2], clamps[3],
                                                               keep_mask_low, keep_mask_high);
    return f.cache.IsPSIDepthStencilDisabledByColor(depth_control, format, keep_mask_low,
                                                    keep_mask_high);
  };
  {
    CacheFixture off(false);
    for (u32 color_mask = 0; color_mask < 16; ++color_mask) {
      CAPTURE(color_mask);
      CHECK(is_disabled(off, ColorRenderTargetFormat::k_8_8_8_8, color_mask, kDepthTest) ==
            (color_mask != 0));
    }
  }
  CacheFixture on;
  for (u32 color_mask = 0; color_mask < 16; ++color_mask) {
    CAPTURE(color_mask);
    CHECK(is_disabled(on, ColorRenderTargetFormat::k_8_8_8_8, color_mask, kDepthTest) ==
          (color_mask > 1));
    // The red of 10 bits and of 64bpp reaches the depth bits of the same or other samples.
    for (ColorRenderTargetFormat format :
         {ColorRenderTargetFormat::k_2_10_10_10, ColorRenderTargetFormat::k_16_16_16_16}) {
      CHECK(is_disabled(on, format, color_mask, kDepthTest) == (color_mask != 0));
    }
  }
  reg::RB_DEPTHCONTROL stencil = kDepthTest;
  stencil.stencil_enable = 1;
  for (const reg::RB_DEPTHCONTROL& depth_control :
       {DepthControl(CompareFunction::kLess, true), stencil}) {
    CHECK(is_disabled(on, ColorRenderTargetFormat::k_8_8_8_8, 0b0001, depth_control));
    CHECK_FALSE(is_disabled(on, ColorRenderTargetFormat::k_8_8_8_8, 0, depth_control));
  }
}

REX_TEST_CASE("Draws that may change the depth bits unbind the aliased depth",
              "[gpu][render_target][aliased_depth]") {
  struct Expectation {
    ColorRenderTargetFormat format;
    u32 color_mask;
    reg::RB_DEPTHCONTROL depth_control;
    bool kept;
  };
  reg::RB_DEPTHCONTROL stencil_test = kDepthTest;
  stencil_test.stencil_enable = 1;
  const std::array<Expectation, 12> expectations{{
      {ColorRenderTargetFormat::k_8_8_8_8, 0b0001, kDepthTest, true},
      {ColorRenderTargetFormat::k_8_8_8_8_GAMMA, 0b0001, kDepthTest, true},
      {ColorRenderTargetFormat::k_8_8_8_8, 0b0011, kDepthTest, false},
      {ColorRenderTargetFormat::k_8_8_8_8, 0b1000, kDepthTest, false},
      {ColorRenderTargetFormat::k_8_8_8_8, 0b1111, kDepthTest, false},
      // Red is bits 0 to 9, alpha 30 and 31.
      {ColorRenderTargetFormat::k_2_10_10_10, 0b0001, kDepthTest, false},
      {ColorRenderTargetFormat::k_2_10_10_10, 0b1000, kDepthTest, false},
      {ColorRenderTargetFormat::k_16_16, 0b0001, kDepthTest, false},
      {ColorRenderTargetFormat::k_32_FLOAT, 0b0001, kDepthTest, false},
      // 64bpp samples span two depth samples.
      {ColorRenderTargetFormat::k_16_16_16_16, 0b0001, kDepthTest, false},
      {ColorRenderTargetFormat::k_8_8_8_8, 0b0001, DepthControl(CompareFunction::kLess, true),
       false},
      {ColorRenderTargetFormat::k_8_8_8_8, 0b0001, stencil_test, false},
  }};
  for (u32 i = 0; i < expectations.size(); ++i) {
    const Expectation& expectation = expectations[i];
    CAPTURE(i);
    CacheFixture f;
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    f.SetColor(0, expectation.format);
    f.DrawAliased(expectation.color_mask, expectation.depth_control);
    CHECK(f.Bound(0) == (expectation.kept ? depth : nullptr));
    CHECK(f.Bound(1) != nullptr);
  }
}

REX_TEST_CASE("Every color at the depth base must keep its bits",
              "[gpu][render_target][aliased_depth]") {
  {
    CacheFixture f;
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    f.SetColor(1, ColorRenderTargetFormat::k_8_8_8_8);
    f.DrawAliased(0b0001'0001);
    CHECK(f.Bound(0) == depth);
    f.DrawAliased(0b0011'0001);
    CHECK(f.Bound(0) == nullptr);
  }
  {
    // Color at another base doesn't alias the depth.
    CacheFixture f;
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    f.SetColor(1, ColorRenderTargetFormat::k_8_8_8_8, 1024);
    f.DrawAliased(0b1111'0001);
    CHECK(f.Bound(0) == depth);
    CHECK(f.Bound(2) != nullptr);
  }
}

REX_TEST_CASE("Color writing none of the depth bits leaves them with the depth",
              "[gpu][render_target][aliased_depth]") {
  CacheFixture f;
  RenderTarget* depth = f.DrawDepth();
  REQUIRE(depth != nullptr);
  RenderTarget* color = f.DrawColor(0b0001);
  REQUIRE(color != nullptr);
  REQUIRE(f.Transfers(1).size() == 1);
  CHECK(f.Transfers(1)[0].source == depth);
  f.DrawAliased(0b0001);
  CHECK(f.Bound(0) == depth);
  CHECK(f.Bound(1) == color);
  CHECK(f.Transfers(1).empty());
}

REX_TEST_CASE("Color writing the depth bits takes them from the depth",
              "[gpu][render_target][aliased_depth]") {
  {
    CacheFixture f;
    REQUIRE(f.DrawDepth() != nullptr);
    REQUIRE(f.DrawColor(0b1111) != nullptr);
    f.DrawAliased(0b0001);
    CHECK(f.Bound(0) == nullptr);
  }
  {
    // Even when the color already owns the range.
    CacheFixture f;
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    f.DrawAliased(0b0001);
    REQUIRE(f.Bound(0) == depth);
    REQUIRE(f.DrawColor(0b0010) != nullptr);
    CHECK(f.Transfers(1).empty());
    f.DrawAliased(0b0001);
    CHECK(f.Bound(0) == nullptr);
  }
  {
    // Depth written by the draw under the color goes to the color's range.
    CacheFixture f;
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    f.DrawAliased(0b0001, DepthControl(CompareFunction::kLess, true));
    REQUIRE(f.Bound(0) == nullptr);
    f.DrawAliased(0b0001);
    CHECK(f.Bound(0) == nullptr);
    // Until the depth takes it back.
    REQUIRE(f.DrawDepth() == depth);
    f.DrawAliased(0b0001);
    CHECK(f.Bound(0) == depth);
  }
  {
    // A color clear writes all bits.
    CacheFixture f;
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    rex::gpu::draw_state::ResolveRequest request{};
    request.rb_copy_control.color_clear_enable = 1;
    request.color_edram_info.pitch_tiles = 16;
    request.color_edram_info.msaa_samples = rex::xenos::MSAASamples::k1X;
    request.color_edram_info.format = static_cast<u32>(ColorRenderTargetFormat::k_8_8_8_8);
    request.coordinate_info.width_div_8 = 1280 / 8;
    request.height_div_8 = 64 / 8;
    TestRenderTargetCache::Transfer::Rectangle clear_rectangle;
    RenderTarget* depth_render_target;
    RenderTarget* color_render_target;
    std::vector<TestRenderTargetCache::Transfer> depth_transfers;
    std::vector<TestRenderTargetCache::Transfer> color_transfers;
    REQUIRE(f.cache.PrepareHostRenderTargetsResolveClear(request, clear_rectangle,
                                                         depth_render_target, depth_transfers,
                                                         color_render_target, color_transfers));
    REQUIRE(color_render_target != nullptr);
    f.DrawAliased(0b0001);
    CHECK(f.Bound(0) == nullptr);
  }
}

REX_TEST_CASE("Depth with stale bits is unbound even when bound by earlier draws",
              "[gpu][render_target][aliased_depth]") {
  CacheFixture f;
  RenderTarget* depth = f.DrawDepth();
  REQUIRE(depth != nullptr);
  f.DrawAliased(0b0001);
  RenderTarget* color = f.Bound(1);
  REQUIRE(f.Bound(0) == depth);
  REQUIRE(color != nullptr);
  // The depth stays bound from the last draw.
  REQUIRE(f.DrawColor(0b1111) == color);
  REQUIRE(f.Bound(0) == depth);
  REQUIRE(f.Update(64, kDepthTest, 0b0001));
  CHECK(f.Bound(0) == nullptr);
  CHECK(f.Bound(1) == color);
}

REX_TEST_CASE("A depth render target holding only depth bits is kept by ClearCache",
              "[gpu][render_target][aliased_depth]") {
  CacheFixture f;
  RenderTarget* depth = f.DrawDepth();
  REQUIRE(depth != nullptr);
  f.DrawAliased(0b0001);
  REQUIRE(f.Bound(0) == depth);
  REQUIRE(f.cache.created_count == 2);
  f.cache.ResetAccumulatedRenderTargets();
  f.cache.ClearCache();
  f.DrawAliased(0b0001);
  CHECK(f.Bound(0) != nullptr);
  CHECK(f.cache.created_count == 2);
}

REX_TEST_CASE("Float24 depth under the color keeps the host precision",
              "[gpu][render_target][aliased_depth]") {
  {
    CacheFixture f(true, DepthRenderTargetFormat::kD24FS8);
    REQUIRE(REX_SETTINGS().SetText(kFloat24Setting, "true"));
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    f.DrawAliased(0b0001);
    REQUIRE(f.Bound(0) == depth);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
    // The color holds the depth's own bits, so the host depth stays where it matches.
    REQUIRE(f.DrawDepth(CompareFunction::kEqual, false) == depth);
    REQUIRE(f.Transfers(0).size() == 1);
    CHECK(f.Transfers(0)[0].host_depth_source == depth);
    CHECK_FALSE(f.cache.IsDrawDepthFloat24Converted());
  }
  {
    // Depth loaded from color, of only the guest's precision, isn't kept.
    CacheFixture f(true, DepthRenderTargetFormat::kD24FS8);
    REQUIRE(REX_SETTINGS().SetText(kFloat24Setting, "true"));
    RenderTarget* depth = f.DrawDepth();
    REQUIRE(depth != nullptr);
    REQUIRE(f.DrawColor(0b1111) != nullptr);
    REQUIRE(f.DrawDepth(CompareFunction::kEqual, false) == depth);
    REQUIRE(f.cache.IsDrawDepthFloat24Converted());
    f.DrawAliased(0b0001);
    CHECK(f.Bound(0) == nullptr);
  }
}
