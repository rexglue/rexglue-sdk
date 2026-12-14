/**
 * @file        tests/unit/gpu/resolution_scale_threshold_test.cpp
 * @brief       Render targets kept at 1x by the draw resolution scale threshold.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "shader_translate_fixture.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::CompareFunction;
using rex::xenos::DepthRenderTargetFormat;
using rex::xenos::MSAASamples;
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

/** Host render target cache with device-free render targets, at a scale with a threshold. */
class TestRenderTargetCache final : public rex::gpu::RenderTargetCache {
 public:
  TestRenderTargetCache(const RegisterFile& regs, const rex::gpu::XenosSettings& settings,
                        rex::IPhysicalMemory& memory, u32 scale, u32 threshold)
      : RenderTargetCache(regs, settings, memory, scale, scale) {
    SetDrawResolutionScaleThreshold(threshold);
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::GetKeyScaleX;
  using RenderTargetCache::GetKeyScaleY;
  using RenderTargetCache::GetLastUpdateAccumulatedRenderTargets;
  using RenderTargetCache::GetLastUpdateTransfers;
  using RenderTargetCache::IsResolveSourceNativeOnly;
  using RenderTargetCache::PrepareHostRenderTargetsResolveClear;
  using RenderTargetCache::RenderTarget;
  using RenderTargetCache::RenderTargetKey;
  using RenderTargetCache::Transfer;

  Path GetPath() const override { return path; }

  Path path = Path::kHostRenderTargets;
  bool host_depth_encoding_different = false;
  u32 created = 0;

 protected:
  bool IsGammaFormatHostStorageSeparate() const override { return false; }
  u32 GetMaxRenderTargetWidth() const override { return 16384; }
  u32 GetMaxRenderTargetHeight() const override { return 16384; }
  std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) override {
    ++created;
    return std::make_unique<TestRenderTarget>(key);
  }
  bool IsHostDepthEncodingDifferent(DepthRenderTargetFormat) const override {
    return host_depth_encoding_different;
  }
  bool IsDepthFloat24ConversionSupported() const override { return true; }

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
  TestRenderTargetCache cache;

  explicit CacheFixture(u32 scale = 2, u32 threshold = 640)
      : cache(*regs, settings, memory, scale, threshold) {}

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
    REQUIRE(cache.Update(true, reg::RB_DEPTHCONTROL{}, 0xF, shader));
    return cache.GetLastUpdateAccumulatedRenderTargets()[1];
  }

  /** Draws a depth render target at EDRAM base 0 and returns it. */
  TestRenderTargetCache::RenderTarget* DrawDepth(
      u32 pitch, u32 height, CompareFunction zfunc = CompareFunction::kLess, bool z_write = true,
      DepthRenderTargetFormat format = DepthRenderTargetFormat::kD24S8) {
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_format = format;
    Write(*regs, depth_info);
    SetSurface(pitch, height);
    reg::RB_DEPTHCONTROL depth_control{};
    depth_control.z_enable = 1;
    depth_control.z_write_enable = z_write;
    depth_control.zfunc = zfunc;
    REQUIRE(cache.Update(true, depth_control, 0, shader));
    return cache.GetLastUpdateAccumulatedRenderTargets()[0];
  }
};

}  // namespace

REX_TEST_CASE("The resolution scale threshold compares the pitch aligned to EDRAM tiles",
              "[gpu][render_target][resolution_scale]") {
  {
    CacheFixture f(2, 640);
    // 80 pixels per tile, 40 with 4x MSAA, which has 2 samples across.
    CHECK(f.cache.IsScaleNativeForPitch(8, MSAASamples::k1X));
    CHECK_FALSE(f.cache.IsScaleNativeForPitch(9, MSAASamples::k1X));
    CHECK(f.cache.IsScaleNativeForPitch(8, MSAASamples::k2X));
    CHECK_FALSE(f.cache.IsScaleNativeForPitch(9, MSAASamples::k2X));
    CHECK(f.cache.IsScaleNativeForPitch(16, MSAASamples::k4X));
    CHECK_FALSE(f.cache.IsScaleNativeForPitch(17, MSAASamples::k4X));
    CHECK(f.cache.IsScaleNativeForPitch(1, MSAASamples::k1X));
    CHECK_FALSE(f.cache.IsScaleNativeForPitch(0, MSAASamples::k1X));
    // Only with host render targets.
    f.cache.path = TestRenderTargetCache::Path::kPixelShaderInterlock;
    CHECK_FALSE(f.cache.IsScaleNativeForPitch(1, MSAASamples::k1X));
  }
  // Only with a threshold and resolution scaling.
  {
    CacheFixture off(2, 0);
    CHECK_FALSE(off.cache.IsScaleNativeForPitch(1, MSAASamples::k1X));
  }
  {
    CacheFixture unscaled(1, 640);
    CHECK_FALSE(unscaled.cache.IsScaleNativeForPitch(1, MSAASamples::k1X));
  }
}

REX_TEST_CASE("Draws to surfaces up to the threshold wide get render targets at 1x",
              "[gpu][render_target][resolution_scale]") {
  struct Expectation {
    u32 pitch;
    MSAASamples msaa_samples;
    bool native;
  };
  // 600 pixels take 8 tiles, 640 pixels, and 650 take 9, 720 pixels. At 4x MSAA, 640 pixels take
  // 16 tiles of 40 pixels.
  constexpr std::array<Expectation, 5> kExpectations{{
      {600, MSAASamples::k1X, true},
      {640, MSAASamples::k1X, true},
      {650, MSAASamples::k1X, false},
      {640, MSAASamples::k4X, true},
      {650, MSAASamples::k4X, false},
  }};
  for (const Expectation& expectation : kExpectations) {
    u32 msaa = static_cast<u32>(expectation.msaa_samples);
    CAPTURE(expectation.pitch, msaa);
    CacheFixture f(3, 640);
    TestRenderTargetCache::RenderTarget* render_target =
        f.DrawColor(0, expectation.pitch, 64, expectation.msaa_samples);
    REQUIRE(render_target != nullptr);
    TestRenderTargetCache::RenderTargetKey key = render_target->GetKey();
    CHECK(key.scale_native == static_cast<u32>(expectation.native));
    u32 scale = expectation.native ? 1 : 3;
    CHECK(f.cache.GetKeyScaleX(key) == scale);
    CHECK(f.cache.GetKeyScaleY(key) == scale);
    CHECK(f.cache.IsDrawScaleNative() == expectation.native);
    CHECK(f.cache.GetDrawScaleX() == scale);
    CHECK(f.cache.GetDrawScaleY() == scale);
  }
}

REX_TEST_CASE("A native and a scaled render target at one base transfer between each other",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f;
  // 64 rows are 4 rows of tiles: 32 tiles at a 640 pixel pitch, 64 at 1280.
  TestRenderTargetCache::RenderTarget* native = f.DrawColor(0, 640, 64);
  REQUIRE(native != nullptr);
  CHECK(native->GetKey().scale_native == 1);
  TestRenderTargetCache::RenderTarget* scaled = f.DrawColor(0, 1280, 64);
  REQUIRE(scaled != nullptr);
  CHECK(scaled->GetKey().scale_native == 0);
  CHECK(scaled != native);
  CHECK(f.cache.created == 2);
  const std::vector<TestRenderTargetCache::Transfer>& to_scaled =
      f.cache.GetLastUpdateTransfers()[1];
  REQUIRE(to_scaled.size() == 1);
  CHECK(to_scaled[0].source == native);
  CHECK(to_scaled[0].start_tiles == 0);
  CHECK(to_scaled[0].end_tiles == 32);

  REQUIRE(f.DrawColor(0, 640, 64) == native);
  const std::vector<TestRenderTargetCache::Transfer>& to_native =
      f.cache.GetLastUpdateTransfers()[1];
  REQUIRE(to_native.size() == 1);
  CHECK(to_native[0].source == scaled);
  CHECK(to_native[0].start_tiles == 0);
  CHECK(to_native[0].end_tiles == 32);
  CHECK(f.cache.created == 2);
}

REX_TEST_CASE("Resolves copy at 1x only from spans that native render targets own",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f;
  // Tiles [0, 32) native, rows of 8 tiles.
  REQUIRE(f.DrawColor(0, 640, 64) != nullptr);
  CHECK(f.cache.IsResolveSourceNativeOnly(0, 8, 4, 8));
  CHECK(f.cache.IsResolveSourceNativeOnly(8, 4, 2, 8));
  // Nothing owns these tiles.
  CHECK_FALSE(f.cache.IsResolveSourceNativeOnly(1024, 8, 4, 8));

  // Tiles [32, 96) scaled, rows of 16 tiles.
  REQUIRE(f.DrawColor(32, 1280, 64) != nullptr);
  CHECK(f.cache.IsResolveSourceNativeOnly(0, 8, 4, 8));
  CHECK_FALSE(f.cache.IsResolveSourceNativeOnly(0, 8, 8, 8));
  CHECK_FALSE(f.cache.IsResolveSourceNativeOnly(32, 16, 4, 16));
}

REX_TEST_CASE("Resolves never copy at 1x without the threshold",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f(2, 0);
  REQUIRE(f.DrawColor(0, 640, 64) != nullptr);
  CHECK_FALSE(f.cache.IsResolveSourceNativeOnly(0, 8, 4, 8));
}

REX_TEST_CASE("Resolve clears of narrow surfaces clear render targets at 1x",
              "[gpu][render_target][resolution_scale]") {
  for (u32 pitch_tiles : {8u, 16u}) {
    CAPTURE(pitch_tiles);
    CacheFixture f;
    rex::gpu::draw_state::ResolveRequest request{};
    request.rb_copy_control.color_clear_enable = 1;
    request.color_edram_info.pitch_tiles = pitch_tiles;
    request.color_edram_info.msaa_samples = MSAASamples::k1X;
    request.color_edram_info.format = static_cast<u32>(ColorRenderTargetFormat::k_8_8_8_8);
    request.coordinate_info.width_div_8 = pitch_tiles * 10;
    request.height_div_8 = 8;
    TestRenderTargetCache::Transfer::Rectangle clear_rectangle;
    TestRenderTargetCache::RenderTarget* depth_render_target;
    TestRenderTargetCache::RenderTarget* color_render_target;
    std::vector<TestRenderTargetCache::Transfer> depth_transfers;
    std::vector<TestRenderTargetCache::Transfer> color_transfers;
    REQUIRE(f.cache.PrepareHostRenderTargetsResolveClear(request, clear_rectangle,
                                                         depth_render_target, depth_transfers,
                                                         color_render_target, color_transfers));
    CHECK(depth_render_target == nullptr);
    REQUIRE(color_render_target != nullptr);
    CHECK(color_render_target->GetKey().scale_native == (pitch_tiles == 8 ? 1u : 0u));
    // The clear rectangle stays in guest pixels.
    CHECK(clear_rectangle.width_pixels == pitch_tiles * 80);
    CHECK(clear_rectangle.height_pixels == 64);
    // A draw of the same surface uses the cleared render target.
    CHECK(f.DrawColor(0, pitch_tiles * 80, 64) == color_render_target);
  }
}

REX_TEST_CASE("Native depth render targets leave the host depth to the scaled ones",
              "[gpu][render_target][resolution_scale]") {
  CacheFixture f;
  f.cache.host_depth_encoding_different = true;
  // Tiles [0, 64) at a 1280 pixel pitch, then [0, 32) at 640 pixels.
  TestRenderTargetCache::RenderTarget* scaled = f.DrawDepth(1280, 64);
  REQUIRE(scaled != nullptr);
  TestRenderTargetCache::RenderTarget* native = f.DrawDepth(640, 64);
  REQUIRE(native != nullptr);
  CHECK(native->GetKey().scale_native == 1);
  const std::vector<TestRenderTargetCache::Transfer>& to_native =
      f.cache.GetLastUpdateTransfers()[0];
  REQUIRE(to_native.size() == 1);
  CHECK(to_native[0].source == scaled);
  CHECK(to_native[0].host_depth_source == nullptr);

  // The scaled render target is still the host depth of the tiles the native one drew.
  REQUIRE(f.DrawDepth(1280, 64) == scaled);
  const std::vector<TestRenderTargetCache::Transfer>& to_scaled =
      f.cache.GetLastUpdateTransfers()[0];
  REQUIRE(to_scaled.size() == 1);
  CHECK(to_scaled[0].source == native);
  CHECK(to_scaled[0].start_tiles == 0);
  CHECK(to_scaled[0].end_tiles == 32);
  CHECK(to_scaled[0].host_depth_source == scaled);
}

REX_TEST_CASE("Native float24 depth is not converted for the guest precision",
              "[gpu][render_target][resolution_scale][depth_float24]") {
  for (u32 pitch : {640u, 1280u}) {
    CAPTURE(pitch);
    CacheFixture f;
    f.cache.host_depth_encoding_different = true;
    REQUIRE(REX_SETTINGS().SetText(kFloat24Setting, "true"));
    TestRenderTargetCache::RenderTarget* depth =
        f.DrawDepth(pitch, 64, CompareFunction::kLess, true, DepthRenderTargetFormat::kD24FS8);
    REQUIRE(depth != nullptr);
    REQUIRE(f.DrawColor(0, pitch, 64) != nullptr);
    // Depth loaded from color has only the guest's precision, tracked at the draw scale only.
    REQUIRE(f.DrawDepth(pitch, 64, CompareFunction::kEqual, false,
                        DepthRenderTargetFormat::kD24FS8) == depth);
    CHECK(f.cache.IsDrawDepthFloat24Converted() == (pitch == 1280));
  }
}

namespace {

using rex::gpu::BuildEDRAMDumpShaderSPIRV;
using rex::gpu::EDRAMDumpShaderKey;
using rex::gpu::EDRAMDumpShaderOptions;

EDRAMDumpShaderKey DumpKey(u32 format, MSAASamples msaa_samples, bool is_depth = false) {
  EDRAMDumpShaderKey key;
  key.msaa_samples = msaa_samples;
  key.resource_format = format;
  key.is_depth = is_depth;
  return key;
}

/** Unsigned integer divisions of the module by each constant divisor. */
std::multiset<u32> UDivConstants(const std::vector<u32>& words) {
  std::unordered_map<u32, u32> constants;
  std::multiset<u32> divisors;
  REQUIRE(words.size() > 5);
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    spv::Op op = static_cast<spv::Op>(words[i] & 0xFFFF);
    u32 word_count = words[i] >> 16;
    if (op == spv::OpConstant && word_count == 4) {
      constants[words[i + 2]] = words[i + 3];
    } else if (op == spv::OpUDiv) {
      auto divisor = constants.find(words[i + 4]);
      if (divisor != constants.end()) {
        divisors.insert(divisor->second);
      }
    }
  }
  return divisors;
}

constexpr std::array<std::pair<u32, bool>, 4> kDumpFormats{{
    {static_cast<u32>(ColorRenderTargetFormat::k_8_8_8_8), false},
    {static_cast<u32>(ColorRenderTargetFormat::k_16_16_16_16), false},
    {static_cast<u32>(ColorRenderTargetFormat::k_32_32_FLOAT), false},
    {static_cast<u32>(DepthRenderTargetFormat::kD24FS8), true},
}};

}  // namespace

REX_TEST_CASE("Native render targets dumped in the scaled layout fill each guest pixel",
              "[gpu][edram_dump][resolution_scale]") {
  EDRAMDumpShaderOptions scaled;
  scaled.resolution_scale_x = 3;
  scaled.resolution_scale_y = 2;
  for (MSAASamples msaa : {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X}) {
    for (const auto& [format, is_depth] : kDumpFormats) {
      CAPTURE(format, is_depth, static_cast<u32>(msaa));
      EDRAMDumpShaderKey key = DumpKey(format, msaa, is_depth);
      std::multiset<u32> scaled_divisors = UDivConstants(BuildEDRAMDumpShaderSPIRV(key, scaled));
      key.source_scale_native = 1;
      std::multiset<u32> native_divisors = UDivConstants(BuildEDRAMDumpShaderSPIRV(key, scaled));
      // The source pixel divided by the scale on each axis, after the tiles.
      CHECK(native_divisors.count(3) == scaled_divisors.count(3) + 1);
      CHECK(native_divisors.count(2) == scaled_divisors.count(2) + 1);
      CHECK(native_divisors.size() == scaled_divisors.size() + 2);
      // Nothing to divide at 1x.
      CHECK(BuildEDRAMDumpShaderSPIRV(key, EDRAMDumpShaderOptions()) ==
            BuildEDRAMDumpShaderSPIRV(DumpKey(format, msaa, is_depth), EDRAMDumpShaderOptions()));
    }
  }
}

REX_TEST_CASE("Native render targets dumped in the 1x layout dump as without scaling",
              "[gpu][edram_dump][resolution_scale]") {
  EDRAMDumpShaderOptions scaled;
  scaled.resolution_scale_x = 3;
  scaled.resolution_scale_y = 2;
  for (MSAASamples msaa : {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X}) {
    for (const auto& [format, is_depth] : kDumpFormats) {
      CAPTURE(format, is_depth, static_cast<u32>(msaa));
      EDRAMDumpShaderKey key = DumpKey(format, msaa, is_depth);
      key.source_scale_native = 1;
      key.native_layout = 1;
      CHECK(BuildEDRAMDumpShaderSPIRV(key, scaled) ==
            BuildEDRAMDumpShaderSPIRV(DumpKey(format, msaa, is_depth), EDRAMDumpShaderOptions()));
    }
  }
}

REX_TEST_CASE("Only native render target dumps take the 1x layout, and no direct resolve does",
              "[gpu][edram_dump][resolution_scale]") {
  EDRAMDumpShaderOptions scaled;
  scaled.resolution_scale_x = 2;
  scaled.resolution_scale_y = 2;
  EDRAMDumpShaderKey key =
      DumpKey(static_cast<u32>(ColorRenderTargetFormat::k_8_8_8_8), MSAASamples::k1X);
  key.native_layout = 1;
  CHECK(BuildEDRAMDumpShaderSPIRV(key, scaled).empty());
  key.source_scale_native = 1;
  CHECK_FALSE(BuildEDRAMDumpShaderSPIRV(key, scaled).empty());
  key.direct_resolve = 1;
  CHECK(BuildEDRAMDumpShaderSPIRV(key, scaled).empty());
  key.native_layout = 0;
  CHECK(BuildEDRAMDumpShaderSPIRV(key, scaled).empty());
  key.source_scale_native = 0;
  CHECK_FALSE(BuildEDRAMDumpShaderSPIRV(key, scaled).empty());
}

namespace {

/**
 * Translates a memory exporting pixel shader with PsParamGen in r1, at a resolution scale on both
 * axes, with or without SetResolutionScaleNativeDraws.
 */
std::vector<u32> TranslateParamGenMemExport(u32 scale, bool native_draws, bool fsi = false) {
  rex::test::SPIRVTranslateOptions options;
  options.draw_resolution_scale = scale;
  options.fsi = fsi;
  options.resolution_scale_native_draws = native_draws;
  options.edit_modification = [](rex::gpu::SPIRVShaderTranslator::Modification& m) {
    m.pixel.interpolator_mask = 0b11;
    m.pixel.param_gen_enable = 1;
    m.pixel.param_gen_interpolator = 1;
  };
  return rex::test::TranslateSPIRV(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant, true),
      options);
}

/** Instructions taking the draw_resolution_scale_native system constant as a bool, by opcode. */
std::map<spv::Op, u32> NativeDrawUses(const std::vector<u32>& words) {
  // The member index, the constants, the access chains to the member, the loads and the bools.
  u32 member = UINT32_MAX;
  std::unordered_map<u32, u32> constants;
  std::set<u32> pointers, loads, bools;
  std::map<spv::Op, u32> uses;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    spv::Op op = static_cast<spv::Op>(words[i] & 0xFFFF);
    u32 word_count = words[i] >> 16;
    if (op == spv::OpMemberName && std::string_view(reinterpret_cast<const char*>(&words[i + 3])) ==
                                       "draw_resolution_scale_native") {
      member = words[i + 2];
    } else if (op == spv::OpConstant && word_count == 4) {
      constants[words[i + 2]] = words[i + 3];
    } else if (op == spv::OpAccessChain && word_count == 5) {
      auto index = constants.find(words[i + 4]);
      if (index != constants.end() && index->second == member) {
        pointers.insert(words[i + 2]);
      }
    } else if (op == spv::OpLoad && pointers.contains(words[i + 3])) {
      loads.insert(words[i + 2]);
    } else if (op == spv::OpINotEqual && loads.contains(words[i + 3])) {
      bools.insert(words[i + 2]);
    } else if ((op == spv::OpSelect && bools.contains(words[i + 3])) ||
               (op == spv::OpLogicalOr &&
                (bools.contains(words[i + 3]) || bools.contains(words[i + 4])))) {
      ++uses[op];
    }
  }
  return uses;
}

}  // namespace

REX_TEST_CASE("Pixel shaders of draws at 1x take positions in guest pixels",
              "[gpu][shader][resolution_scale]") {
  for (u32 scale : {2u, 3u}) {
    CAPTURE(scale);
    CHECK(NativeDrawUses(TranslateParamGenMemExport(scale, false)).empty());
    // PsParamGen X and Y and the alpha to coverage dither X and Y take the 1x positions, and every
    // pixel exports memory.
    CHECK(NativeDrawUses(TranslateParamGenMemExport(scale, true)) ==
          std::map<spv::Op, u32>{{spv::OpSelect, 4}, {spv::OpLogicalOr, 1}});
  }
  // Nothing to take without resolution scaling, or on the interlock path.
  CHECK(TranslateParamGenMemExport(1, true) == TranslateParamGenMemExport(1, false));
  CHECK(TranslateParamGenMemExport(2, true, true) == TranslateParamGenMemExport(2, false, true));
}

namespace {

/** Releases the test memory around a test, as the texture cache tests do. */
struct TestMemoryFixture {
  TestMemoryFixture() { rex::test::ReleaseTestMemory(); }
  ~TestMemoryFixture() { rex::test::ReleaseTestMemory(); }
};

}  // namespace

REX_TEST_CASE_METHOD(TestMemoryFixture, "A resolve at 1x unmarks its range as scaled",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& test_memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(test_memory);
  rex::test::TestSharedMemory shared(title);
  RegisterFile registers;
  constexpr u32 kAddress = 0x01000000;
  rex::test::SetTextureFetch(registers, 0, rex::test::MakeTextureFetch2D(kAddress, 128, 128));
  rex::test::TestTextureCache cache(registers, settings, shared, 2, 2);
  cache.scaled_resolve_supported = true;
  rex::test::TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(registers.GetTextureFetch(0), key, nullptr);
  REQUIRE(key.is_valid);
  const u32 texture_bytes = key.GetGuestLayout().base.level_data_extent_bytes;
  REQUIRE(texture_bytes > 2 * 4096);

  cache.MarkRangeAsResolved(kAddress, texture_bytes);
  cache.RequestTextures(1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(0)->GetKey().scaled_resolve == 1);

  // Only the pages of the resolve at 1x.
  cache.MarkRangeAsResolved(kAddress, 4096, 2, false);
  CHECK_FALSE(cache.IsRangeScaledResolved(kAddress, 4096));
  CHECK(cache.IsRangeScaledResolved(kAddress + 4096, texture_bytes - 4096));

  cache.MarkRangeAsResolved(kAddress, texture_bytes, 2, false);
  CHECK_FALSE(cache.IsRangeScaledResolved(kAddress, texture_bytes));
  cache.RequestTextures(1);
  REQUIRE(cache.BoundTexture(0) != nullptr);
  CHECK(cache.BoundTexture(0)->GetKey().scaled_resolve == 0);
}

REX_TEST_CASE_METHOD(TestMemoryFixture,
                     "A resolve at 1x unmarks the mirrored scaled resolve it is in",
                     "[gpu][texture_cache][resolution_scale]") {
  XenosOwner settings;
  auto& test_memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(test_memory);
  rex::test::TestSharedMemory shared(title);
  RegisterFile registers;
  rex::test::TestTextureCache cache(registers, settings, shared, 2, 2);
  constexpr u32 kAddress = 0x01000000;
  cache.MarkRangeAsResolved(kAddress, 4 * 4096);
  cache.MarkScaledResolveMirrored(kAddress, 4 * 4096);
  cache.MarkRangeAsResolved(kAddress + 8 * 4096, 4096);

  cache.MarkRangeAsResolved(kAddress + 4096, 4096, 2, false);
  // Shared memory holds the rest of the mirrored resolve, scaled down.
  CHECK_FALSE(cache.IsRangeScaledResolved(kAddress, 4 * 4096));
  CHECK(cache.IsRangeScaledResolved(kAddress + 8 * 4096, 4096));
}

REX_TEST_CASE("The draw resolution scale threshold is 0 unless set",
              "[gpu][render_target][resolution_scale][settings]") {
  XenosOwner settings;
  CHECK(settings.draw_resolution_scale_threshold.Get() == 0);
  CHECK(settings.draw_resolution_scale_threshold.GetDefaultText() == "0");
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.draw_resolution_scale_threshold", "640"));
  CHECK(settings.draw_resolution_scale_threshold.Get() == 640);
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.draw_resolution_scale_threshold"));
  CHECK(settings.draw_resolution_scale_threshold.Get() == 0);
}
