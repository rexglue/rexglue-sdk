/**
 * @file        tests/unit/gpu/render_target_cache_test.cpp
 * @brief       Host render target creation, reuse across EDRAM bases and ownership transfers.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/render_target/cache.h"
#include "xenos/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "test_memory.h"
#include "ucode_corpus.h"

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
                        rex::IPhysicalMemory& memory, const rex::gpu::SharedMemory& shared_memory)
      : RenderTargetCache(regs, settings, memory, shared_memory, 1, 1) {
    InitializeCommon();
  }
  ~TestRenderTargetCache() override { ShutdownCommon(); }

  using RenderTargetCache::BuildTransferInvocations;
  using RenderTargetCache::ForEachTransferBarrierTarget;
  using RenderTargetCache::GetDirectResolveEligibility;
  using RenderTargetCache::GetHostDepthStoreRenderTargetIndex;
  using RenderTargetCache::GetLastUpdateAccumulatedRenderTargets;
  using RenderTargetCache::GetLastUpdateTransfers;
  using RenderTargetCache::GetRenderTargetsHostMemoryUsage;
  using RenderTargetCache::GetStencilRestoreRenderTargets;
  using RenderTargetCache::GetStencilRestoreTransfers;
  using RenderTargetCache::GetTransferRunEnd;
  using RenderTargetCache::PrepareHostRenderTargetsResolveClear;
  using RenderTargetCache::PrepareResolveCopyStencilRestores;
  using RenderTargetCache::RenderTarget;
  using RenderTargetCache::RenderTargetKey;
  using RenderTargetCache::ResolveCopyDumpRectangle;
  using RenderTargetCache::Transfer;
  using RenderTargetCache::TransferAddressConstant;
  using RenderTargetCache::TransferInvocation;
  using RenderTargetCache::TransferMode;
  using RenderTargetCache::WriteTransferRectangleVertices;

  std::unique_ptr<RenderTarget> MakeRenderTarget(RenderTargetKey key) {
    return CreateRenderTarget(key);
  }

  Path GetPath() const override { return Path::kHostRenderTargets; }

  u32 created = 0;
  u32 live = 0;
  /** Makes depth ownership track a host depth source. */
  bool host_depth_differs = false;
  /** Makes the driver transfer stencil by bit draws, which lets it be deferred. */
  bool stencil_bit_draws = false;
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
    return host_depth_differs;
  }
  bool IsStencilTransferredByBitDraws() const override { return stencil_bit_draws; }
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
  rex::test::TestSharedMemory shared{memory};
  std::unique_ptr<RegisterFile> regs = std::make_unique<RegisterFile>();
  AnalyzedShader shader{rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size()};
  TestRenderTargetCache cache{*regs, settings, memory, shared};

  /**
   * Draws to the color render targets in color_mask with a 1280 pixel pitch, 16 tiles. Clipping
   * is disabled so the extent of the draw is the scissor, height pixels tall.
   */
  bool Draw(u32 height, u32 color_mask) {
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
    return cache.Update(true, reg::RB_DEPTHCONTROL{}, color_mask, shader, nullptr);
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

REX_TEST_CASE("Direct resolve eligibility follows the render targets owning the source", "[gpu]") {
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

REX_TEST_CASE("Render targets of an earlier draw stay bound until unbound after RT0", "[gpu]") {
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

namespace {

/** The position fetched by vf0, fetch constant 95. */
std::vector<u32> PositionUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::VertexFetchPosition(1, 0),
       detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition), 1)});
}

/** A kill if r0.x is equal to itself, and a color export. */
std::vector<u32> KillPixelUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::Alu(rex::xenos::ucode::AluVectorOpcode::kKillEq, 1, false, 0b0000, {0, true},
                   {0, true}, {0, true}),
       detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 0)});
}

std::vector<u32> DepthPixelUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSDepth), 0)});
}

struct AnalyzedUcodeShader {
  AnalyzedUcodeShader(rex::xenos::ShaderType type, const std::vector<u32>& ucode)
      : shader(type, 1, ucode.data(), ucode.size(), std::endian::native) {
    rex::string::StringBuffer disasm;
    shader.AnalyzeUcode(disasm, {});
  }
  rex::gpu::Shader shader;
};

constexpr u32 kRectangleVertexBase = 0x300000;

/** Draws of 1280x720 to EDRAM base 0, as 16 tiles a row and 45 rows. */
struct OverwriteFixture : CacheFixture {
  AnalyzedUcodeShader vertex{rex::xenos::ShaderType::kVertex, PositionUcode()};
  AnalyzedUcodeShader pixel{rex::xenos::ShaderType::kPixel, rex::test::BuildTrivialPixelUcode()};
  reg::RB_DEPTHCONTROL depth_control{};
  u32 color_mask = 0xF;
  const rex::gpu::Shader* pixel_shader = &pixel.shader;

  OverwriteFixture() {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = 1280;
    Write(*regs, surface);
    reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
    window_tl.window_offset_disable = 1;
    Write(*regs, window_tl);
    reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
    window_br.br_x = 1280;
    window_br.br_y = 720;
    Write(*regs, window_br);
    reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
    screen_br.br_x = 8192;
    screen_br.br_y = 8192;
    Write(*regs, screen_br);
    reg::PA_CL_CLIP_CNTL clip{};
    clip.clip_disable = 1;
    Write(*regs, clip);
    reg::PA_CL_VTE_CNTL vte{};
    vte.vtx_xy_fmt = 1;
    vte.vtx_z_fmt = 1;
    vte.vtx_w0_fmt = 1;
    Write(*regs, vte);
    reg::PA_SU_VTX_CNTL vtx_cntl{};
    vtx_cntl.pix_center = rex::xenos::PixelCenter::kOGLHalf;
    Write(*regs, vtx_cntl);
    reg::VGT_MAX_VTX_INDX max{};
    max.max_indx = 0xFFFFFF;
    Write(*regs, max);
    reg::VGT_DRAW_INITIATOR initiator{};
    initiator.prim_type = rex::xenos::PrimitiveType::kRectangleList;
    initiator.source_select = rex::xenos::SourceSelect::kAutoIndex;
    initiator.num_indices = 3;
    Write(*regs, initiator);
    SetCopyBlend();
    SetRectangle(1280.0f, 720.0f);
  }

  void SetCopyBlend() {
    reg::RB_BLENDCONTROL blend{};
    blend.color_srcblend = rex::xenos::BlendFactor::kOne;
    blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
    (*regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = blend.value;
  }

  /** A rectangle, from the origin unless a top left corner is given. */
  void SetRectangle(rex::f32 right, rex::f32 bottom, rex::f32 left = 0.0f, rex::f32 top = 0.0f) {
    const std::array<rex::f32, 12> vertices{left, top,  0.0f, 1.0f,   right, top,
                                            0.0f, 1.0f, left, bottom, 0.0f,  1.0f};
    std::ranges::copy(
        vertices, rex::test::GetTestMemory().TranslatePhysical<rex::f32*>(kRectangleVertexBase));
    rex::xenos::VertexFetch fetch{};
    fetch.type = rex::xenos::FetchConstantType::kVertex;
    fetch.address = kRectangleVertexBase >> 2;
    fetch.endian = rex::xenos::Endian::kNone;
    fetch.size = static_cast<u32>(vertices.size());
    const auto base = std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0);
    (*regs)[base + 95 * 2] = fetch.dword_0;
    (*regs)[base + 95 * 2 + 1] = fetch.dword_1;
  }

  bool DrawRectangle() {
    return cache.Update(true, depth_control, color_mask, vertex.shader, pixel_shader);
  }

  /** Gives the tiles to an 8888 color render target. */
  void OwnAsColor() { REQUIRE(DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720)); }

  /** The transfers of the last draw into color render target 0. */
  const std::vector<TestRenderTargetCache::Transfer>& ColorTransfers() const {
    return cache.GetLastUpdateTransfers()[1];
  }

  /** Draws the rectangle to a 2_10_10_10 target over tiles of an 8888 one. */
  size_t OverwriteColor() {
    OwnAsColor();
    SetColor(*regs, 0, 0, ColorRenderTargetFormat::k_2_10_10_10);
    REQUIRE(DrawRectangle());
    return ColorTransfers().size();
  }

  /** Draws the rectangle to the depth target over tiles of an 8888 color one. */
  size_t OverwriteDepth() {
    OwnAsColor();
    color_mask = 0;
    pixel_shader = nullptr;
    REQUIRE(DrawRectangle());
    return cache.GetLastUpdateTransfers()[0].size();
  }

  /** Depth and stencil written by every pixel, whatever their old values are. */
  void SetDepthOverwrite() {
    depth_control = {};
    depth_control.z_enable = 1;
    depth_control.z_write_enable = 1;
    depth_control.zfunc = rex::xenos::CompareFunction::kAlways;
    depth_control.stencil_enable = 1;
    depth_control.stencilfunc = rex::xenos::CompareFunction::kAlways;
    depth_control.stencilzpass = rex::xenos::StencilOp::kReplace;
    reg::RB_STENCILREFMASK stencil{};
    stencil.stencilwritemask = 0xFF;
    (*regs)[rex::xenos::Register::RB_STENCILREFMASK] = stencil.value;
  }
};

}  // namespace

REX_TEST_CASE("A draw that overwrites a whole range takes it without a transfer",
              "[gpu][render_target]") {
  OverwriteFixture fixture;
  CHECK(fixture.OverwriteColor() == 0);
  CHECK(fixture.cache.IsLastUpdateTransferSkipped());
  // The ownership moved, so the next 8888 draw copies from the 2_10_10_10 target.
  REQUIRE(fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720));
  REQUIRE(fixture.ColorTransfers().size() == 1);
  CHECK(fixture.ColorTransfers()[0].source->GetKey().resource_format ==
        static_cast<u32>(ColorRenderTargetFormat::k_2_10_10_10));
  CHECK_FALSE(fixture.cache.IsLastUpdateTransferSkipped());
}

REX_TEST_CASE("A draw that overwrites part of a range transfers the rest", "[gpu][render_target]") {
  OverwriteFixture fixture;
  fixture.SetRectangle(1280.0f, 712.0f);
  REQUIRE(fixture.OverwriteColor() == 1);
  CHECK(fixture.cache.IsLastUpdateTransferSkipped());
  std::array<TestRenderTargetCache::Transfer::Rectangle,
             TestRenderTargetCache::Transfer::kMaxRectanglesWithCutout>
      rectangles{};
  REQUIRE(fixture.ColorTransfers()[0].GetRectangles(0, 16, rex::xenos::MSAASamples::k1X, false,
                                                    rectangles.data()) == 1);
  CHECK(rectangles[0].y_pixels == 712);
  CHECK(rectangles[0].width_pixels == 1280);
  CHECK(rectangles[0].height_pixels == 8);
}

REX_TEST_CASE("Color that depends on the old contents is transferred", "[gpu][render_target]") {
  OverwriteFixture fixture;
  SECTION("A component is kept") {
    fixture.color_mask = 0x7;
  }
  SECTION("Blending reads the destination") {
    reg::RB_BLENDCONTROL blend{};
    blend.color_srcblend = rex::xenos::BlendFactor::kOne;
    blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
    blend.color_destblend = rex::xenos::BlendFactor::kOne;
    (*fixture.regs)[reg::RB_BLENDCONTROL::kRTRegisterIndices[0]] = blend.value;
  }
  SECTION("Alpha test") {
    reg::RB_COLORCONTROL color_control{};
    color_control.alpha_test_enable = 1;
    color_control.alpha_func = rex::xenos::CompareFunction::kGreater;
    Write(*fixture.regs, color_control);
  }
  SECTION("Alpha to mask") {
    reg::RB_COLORCONTROL color_control{};
    color_control.alpha_to_mask_enable = 1;
    Write(*fixture.regs, color_control);
  }
  SECTION("Depth test that can fail") {
    fixture.depth_control.z_enable = 1;
    fixture.depth_control.zfunc = rex::xenos::CompareFunction::kLess;
  }
  SECTION("Stencil test that can fail") {
    fixture.depth_control.stencil_enable = 1;
    fixture.depth_control.stencilfunc = rex::xenos::CompareFunction::kEqual;
  }
  SECTION("A draw skipped by a viz query") {
    reg::PA_SC_VIZ_QUERY viz_query{};
    viz_query.viz_query_ena = 1;
    viz_query.kill_pix_post_hi_z = 1;
    Write(*fixture.regs, viz_query);
  }
  CHECK(fixture.OverwriteColor() == 1);
}

REX_TEST_CASE("A pixel shader that kills or writes depth keeps the transfers",
              "[gpu][render_target]") {
  OverwriteFixture fixture;
  AnalyzedUcodeShader kill(rex::xenos::ShaderType::kPixel, KillPixelUcode());
  AnalyzedUcodeShader depth(rex::xenos::ShaderType::kPixel, DepthPixelUcode());
  REQUIRE(kill.shader.DoesKillPixels());
  REQUIRE(depth.shader.IsDepthWritten());
  SECTION("Kill") {
    fixture.pixel_shader = &kill.shader;
  }
  SECTION("Depth export") {
    fixture.pixel_shader = &depth.shader;
  }
  CHECK(fixture.OverwriteColor() == 1);
}

REX_TEST_CASE("Depth is transferred unless depth and stencil are both written",
              "[gpu][render_target]") {
  OverwriteFixture fixture;
  fixture.SetDepthOverwrite();
  size_t expected = 1;
  SECTION("Both written") {
    expected = 0;
  }
  SECTION("Stencil set to zero") {
    fixture.depth_control.stencilzpass = rex::xenos::StencilOp::kZero;
    expected = 0;
  }
  SECTION("No depth write") {
    fixture.depth_control.z_write_enable = 0;
  }
  SECTION("Depth test that can fail") {
    fixture.depth_control.zfunc = rex::xenos::CompareFunction::kLessEqual;
  }
  SECTION("Stencil kept") {
    fixture.depth_control.stencil_enable = 0;
  }
  SECTION("Stencil operation on the old value") {
    fixture.depth_control.stencilzpass = rex::xenos::StencilOp::kInvert;
  }
  SECTION("Stencil partly masked") {
    reg::RB_STENCILREFMASK stencil{};
    stencil.stencilwritemask = 0x7F;
    (*fixture.regs)[rex::xenos::Register::RB_STENCILREFMASK] = stencil.value;
  }
  CHECK(fixture.OverwriteDepth() == expected);
}

REX_TEST_CASE("A depth overwrite without a transfer becomes the host depth source",
              "[gpu][render_target]") {
  OverwriteFixture fixture;
  fixture.cache.host_depth_differs = true;
  fixture.OwnAsColor();
  fixture.color_mask = 0;
  fixture.pixel_shader = nullptr;
  fixture.SetDepthOverwrite();
  reg::RB_DEPTH_INFO depth_info{};
  depth_info.depth_format = rex::xenos::DepthRenderTargetFormat::kD24FS8;
  Write(*fixture.regs, depth_info);
  REQUIRE(fixture.DrawRectangle());
  CHECK(fixture.cache.GetLastUpdateTransfers()[0].empty());
  auto* depth_target = fixture.cache.GetLastUpdateAccumulatedRenderTargets()[0];

  // Color takes the tiles, then a 2X depth target takes them back.
  fixture.color_mask = 0xF;
  fixture.depth_control = {};
  REQUIRE(fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720));
  reg::RB_SURFACE_INFO surface{};
  surface.surface_pitch = 1280;
  surface.msaa_samples = rex::xenos::MSAASamples::k2X;
  Write(*fixture.regs, surface);
  fixture.color_mask = 0;
  fixture.depth_control.z_enable = 1;
  REQUIRE(fixture.DrawRectangle());
  const auto& transfers = fixture.cache.GetLastUpdateTransfers()[0];
  REQUIRE(!transfers.empty());
  CHECK(transfers[0].host_depth_source == depth_target);
}

REX_TEST_CASE("The area cut from a transfer shrinks to whole 8x8 pixel blocks",
              "[gpu][render_target]") {
  OverwriteFixture fixture;
  fixture.cache.host_depth_differs = true;
  fixture.OwnAsColor();
  fixture.color_mask = 0;
  fixture.pixel_shader = nullptr;
  fixture.SetDepthOverwrite();
  REQUIRE(fixture.DrawRectangle());
  auto* depth_target = fixture.cache.GetLastUpdateAccumulatedRenderTargets()[0];

  // Color takes the tiles, and the depth target takes them back as its own host depth source.
  fixture.color_mask = 0xF;
  fixture.depth_control = {};
  REQUIRE(fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720));
  fixture.color_mask = 0;
  fixture.SetDepthOverwrite();
  fixture.SetRectangle(1279.0f, 719.0f, 1.0f, 1.0f);
  REQUIRE(fixture.DrawRectangle());
  const auto& transfers = fixture.cache.GetLastUpdateTransfers()[0];
  REQUIRE(transfers.size() == 1);
  CHECK(transfers[0].host_depth_source == depth_target);
  CHECK(transfers[0].cutout.x_pixels == 8);
  CHECK(transfers[0].cutout.y_pixels == 8);
  CHECK(transfers[0].cutout.width_pixels == 1264);
  CHECK(transfers[0].cutout.height_pixels == 704);
}

namespace {

/**
 * Draws of 1280 pixel wide depth and color surfaces to EDRAM base 0 with a driver that transfers
 * stencil by bit draws. A 4x depth target and a 1x one share the base.
 */
struct StencilFixture : OverwriteFixture {
  using Transfer = TestRenderTargetCache::Transfer;
  using RenderTarget = TestRenderTargetCache::RenderTarget;

  StencilFixture() {
    cache.stencil_bit_draws = true;
    color_mask = 0;
    pixel_shader = nullptr;
  }

  void SetSamples(rex::xenos::MSAASamples samples) {
    reg::RB_SURFACE_INFO surface{};
    surface.surface_pitch = 1280;
    surface.msaa_samples = samples;
    Write(*regs, surface);
  }

  /** Writes depth with every test passing and stencil off, as a depth clear does. */
  RenderTarget* ClearDepth(rex::xenos::MSAASamples samples, rex::f32 right = 1280.0f) {
    SetSamples(samples);
    SetRectangle(right, 720.0f);
    color_mask = 0;
    pixel_shader = nullptr;
    depth_control = {};
    depth_control.z_enable = 1;
    depth_control.z_write_enable = 1;
    depth_control.zfunc = rex::xenos::CompareFunction::kAlways;
    REQUIRE(DrawRectangle());
    return cache.GetLastUpdateAccumulatedRenderTargets()[0];
  }

  /** Draws depth with a test, so nothing is overwritten. */
  RenderTarget* DrawDepth(rex::xenos::MSAASamples samples, bool stencil) {
    SetSamples(samples);
    SetRectangle(1280.0f, 720.0f);
    color_mask = 0;
    pixel_shader = nullptr;
    depth_control = {};
    depth_control.z_enable = 1;
    depth_control.zfunc = rex::xenos::CompareFunction::kLessEqual;
    depth_control.stencil_enable = stencil;
    depth_control.stencilfunc = rex::xenos::CompareFunction::kEqual;
    REQUIRE(DrawRectangle());
    return cache.GetLastUpdateAccumulatedRenderTargets()[0];
  }

  /** Draws 1x depth at depth_base beside color 0 at base 1024, over height rows. */
  void DrawBesideColor(u32 depth_base, u32 height, bool stencil) {
    SetSamples(rex::xenos::MSAASamples::k1X);
    SetRectangle(1280.0f, 720.0f);
    reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
    window_br.br_x = 1280;
    window_br.br_y = height;
    Write(*regs, window_br);
    reg::RB_DEPTH_INFO depth_info{};
    depth_info.depth_base = depth_base;
    Write(*regs, depth_info);
    SetColor(*regs, 0, 1024, ColorRenderTargetFormat::k_8_8_8_8);
    color_mask = 0xF;
    pixel_shader = nullptr;
    depth_control = {};
    depth_control.z_enable = 1;
    depth_control.zfunc = rex::xenos::CompareFunction::kLessEqual;
    depth_control.stencil_enable = stencil;
    depth_control.stencilfunc = rex::xenos::CompareFunction::kEqual;
    REQUIRE(DrawRectangle());
  }

  const std::vector<Transfer>& DepthTransfers() const { return cache.GetLastUpdateTransfers()[0]; }

  bool HasStencilPart() const {
    return std::ranges::any_of(DepthTransfers(),
                               [](const Transfer& transfer) { return transfer.has_stencil; });
  }

  /** The source of the stencil-only restore into dest, null when there is none. */
  RenderTarget* RestoreSource(const RenderTarget* dest) const {
    for (size_t i = 0; i < cache.GetStencilRestoreTransfers().size(); ++i) {
      if (cache.GetStencilRestoreRenderTargets()[i] == dest) {
        const Transfer& transfer = cache.GetStencilRestoreTransfers()[i].front();
        CHECK(transfer.has_stencil);
        CHECK_FALSE(transfer.has_depth_or_color);
        return transfer.source;
      }
    }
    return nullptr;
  }

  /** Makes color the first owner, then clears 4x and draws 1x depth without stencil. */
  std::pair<RenderTarget*, RenderTarget*> Defer() {
    OwnAsColor();
    RenderTarget* holder = ClearDepth(rex::xenos::MSAASamples::k4X);
    RenderTarget* owner = DrawDepth(rex::xenos::MSAASamples::k1X, false);
    REQUIRE(holder != owner);
    REQUIRE(!HasStencilPart());
    return {holder, owner};
  }
};

}  // namespace

REX_TEST_CASE("Depth passed between two targets without stencil leaves the stencil where it is",
              "[gpu][render_target]") {
  StencilFixture fixture;
  fixture.OwnAsColor();
  auto* holder = fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  // The first draw takes depth and stencil from color.
  REQUIRE(!fixture.DepthTransfers().empty());
  CHECK(fixture.HasStencilPart());
  for (u32 cycle = 0; cycle < 2; ++cycle) {
    fixture.DrawDepth(rex::xenos::MSAASamples::k1X, false);
    REQUIRE(!fixture.DepthTransfers().empty());
    CHECK_FALSE(fixture.HasStencilPart());
    fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
    CHECK_FALSE(fixture.HasStencilPart());
  }
  // The 1x target gets the stencil from the holder.
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true);
  REQUIRE(fixture.HasStencilPart());
  for (const auto& transfer : fixture.DepthTransfers()) {
    if (transfer.has_stencil) {
      CHECK(transfer.source == holder);
    }
  }
}

REX_TEST_CASE("Turning stencil on transfers the deferred stencil alone", "[gpu][render_target]") {
  StencilFixture fixture;
  const auto [holder, owner] = fixture.Defer();
  CHECK(fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true) == owner);
  REQUIRE(fixture.DepthTransfers().size() == 1);
  CHECK(fixture.DepthTransfers()[0].source == holder);
  CHECK(fixture.DepthTransfers()[0].has_stencil);
  CHECK_FALSE(fixture.DepthTransfers()[0].has_depth_or_color);
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true);
  CHECK(fixture.DepthTransfers().empty());
}

REX_TEST_CASE("Stencil used by the taking draw moves with the depth or from the holder",
              "[gpu][render_target]") {
  StencilFixture fixture;
  fixture.OwnAsColor();
  auto* four = fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  auto* one = fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true);
  // The drawn target holds the stencil of the first 720 tiles from here on.
  fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  CHECK_FALSE(fixture.HasStencilPart());
  CHECK(fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true) == one);
  REQUIRE(!fixture.DepthTransfers().empty());
  CHECK_FALSE(fixture.HasStencilPart());
  fixture.ClearDepth(rex::xenos::MSAASamples::k4X);

  // A 2x target takes 1440 tiles, the first 720 with the stencil held apart.
  fixture.DrawDepth(rex::xenos::MSAASamples::k2X, true);
  REQUIRE(fixture.DepthTransfers().size() == 3);
  for (const auto& transfer : fixture.DepthTransfers()) {
    if (!transfer.has_depth_or_color) {
      CHECK(transfer.source == one);
      CHECK(transfer.end_tiles == 720);
    } else {
      CHECK(transfer.source == four);
      CHECK(transfer.has_stencil == (transfer.start_tiles == 720));
    }
  }
}

REX_TEST_CASE("Color taking a range with deferred stencil restores it first",
              "[gpu][render_target]") {
  StencilFixture fixture;
  const auto [holder, owner] = fixture.Defer();
  fixture.SetSamples(rex::xenos::MSAASamples::k1X);
  REQUIRE(fixture.DrawColor(0, ColorRenderTargetFormat::k_8_8_8_8, 720));
  CHECK(fixture.RestoreSource(owner) == holder);
  REQUIRE(!fixture.ColorTransfers().empty());
  CHECK(fixture.ColorTransfers()[0].source == owner);
}

REX_TEST_CASE("A resolve copy of a range with deferred stencil restores it",
              "[gpu][render_target]") {
  StencilFixture fixture;
  const auto [holder, owner] = fixture.Defer();
  fixture.cache.PrepareResolveCopyStencilRestores(0, 16, 45, 16);
  CHECK(fixture.RestoreSource(owner) == holder);
  fixture.cache.PrepareResolveCopyStencilRestores(0, 16, 45, 16);
  CHECK(fixture.cache.GetStencilRestoreTransfers().empty());
}

REX_TEST_CASE("A depth target bound at a base shared with color gets its stencil restored",
              "[gpu][render_target]") {
  StencilFixture fixture;
  const auto [holder, owner] = fixture.Defer();
  fixture.DrawBesideColor(0, 720, false);
  fixture.DrawBesideColor(1024, 720, true);
  CHECK(fixture.cache.GetLastUpdateAccumulatedRenderTargets()[0] == owner);
  CHECK(fixture.RestoreSource(owner) == holder);
}

REX_TEST_CASE("Stencil held by a depth target bound at a shared base moves to the owner first",
              "[gpu][render_target]") {
  StencilFixture fixture;
  fixture.OwnAsColor();
  auto* bound = fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true);
  auto* owner = fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  // Only the first 16 rows go back to the 1x target. It holds the stencil of the others.
  fixture.DrawBesideColor(0, 16, false);
  fixture.DrawBesideColor(1024, 720, true);
  CHECK(fixture.cache.GetLastUpdateAccumulatedRenderTargets()[0] == bound);
  CHECK(fixture.RestoreSource(owner) == bound);
  CHECK(fixture.RestoreSource(bound) == nullptr);
  fixture.DrawBesideColor(1024, 720, true);
  CHECK(fixture.cache.GetStencilRestoreTransfers().empty());
}

REX_TEST_CASE("A resolve clear moves the stencil outside the cleared area",
              "[gpu][render_target]") {
  StencilFixture fixture;
  const auto [holder, owner] = fixture.Defer();
  rex::gpu::draw_state::ResolveRequest request{};
  request.depth_edram_info.pitch_tiles = 16;
  request.depth_edram_info.msaa_samples = rex::xenos::MSAASamples::k1X;
  request.depth_edram_info.format = static_cast<u32>(rex::xenos::DepthRenderTargetFormat::kD24S8);
  request.coordinate_info.width_div_8 = 80;
  request.height_div_8 = 90;
  request.depth_original_base = 0;
  request.rb_copy_control.depth_clear_enable = 1;
  TestRenderTargetCache::Transfer::Rectangle clear_rectangle;
  TestRenderTargetCache::RenderTarget* depth = nullptr;
  TestRenderTargetCache::RenderTarget* color = nullptr;
  std::vector<TestRenderTargetCache::Transfer> depth_transfers;
  std::vector<TestRenderTargetCache::Transfer> color_transfers;
  REQUIRE(fixture.cache.PrepareHostRenderTargetsResolveClear(
      request, clear_rectangle, depth, depth_transfers, color, color_transfers));
  CHECK(depth == owner);
  REQUIRE(depth_transfers.size() == 1);
  CHECK(depth_transfers[0].source == holder);
  CHECK_FALSE(depth_transfers[0].has_depth_or_color);
  CHECK(depth_transfers[0].stencil_cutout.width_pixels == 640);
}

REX_TEST_CASE("A color resolve clear restores the deferred stencil first", "[gpu][render_target]") {
  StencilFixture fixture;
  const auto [holder, owner] = fixture.Defer();
  rex::gpu::draw_state::ResolveRequest request{};
  request.color_edram_info.pitch_tiles = 16;
  request.color_edram_info.msaa_samples = rex::xenos::MSAASamples::k1X;
  request.color_edram_info.format = static_cast<u32>(ColorRenderTargetFormat::k_8_8_8_8);
  request.coordinate_info.width_div_8 = 80;
  request.height_div_8 = 90;
  request.color_original_base = 0;
  request.rb_copy_control.color_clear_enable = 1;
  TestRenderTargetCache::Transfer::Rectangle clear_rectangle;
  TestRenderTargetCache::RenderTarget* depth = nullptr;
  TestRenderTargetCache::RenderTarget* color = nullptr;
  std::vector<TestRenderTargetCache::Transfer> depth_transfers;
  std::vector<TestRenderTargetCache::Transfer> color_transfers;
  REQUIRE(fixture.cache.PrepareHostRenderTargetsResolveClear(
      request, clear_rectangle, depth, depth_transfers, color, color_transfers));
  CHECK(depth == nullptr);
  CHECK(fixture.RestoreSource(owner) == holder);
  REQUIRE(fixture.cache.GetStencilRestoreTransfers().size() == 1);
  REQUIRE(fixture.cache.GetStencilRestoreTransfers()[0].size() == 1);
  // The clear reaches tile 7 of the last of 45 rows.
  CHECK(fixture.cache.GetStencilRestoreTransfers()[0][0].end_tiles == 712);
  REQUIRE(color_transfers.size() == 1);
  CHECK(color_transfers[0].source == owner);
  CHECK(color_transfers[0].cutout.width_pixels == 640);
}

REX_TEST_CASE("Ranges with different stencil holders keep their own", "[gpu][render_target]") {
  StencilFixture fixture;
  fixture.OwnAsColor();
  auto* first = fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  auto* owner = fixture.DrawDepth(rex::xenos::MSAASamples::k1X, false);
  // Stencil over the upper half only, so the lower half keeps the first holder.
  reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
  window_br.br_x = 1280;
  window_br.br_y = 360;
  Write(*fixture.regs, window_br);
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true);
  window_br.br_y = 720;
  Write(*fixture.regs, window_br);
  CHECK(fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true) == owner);
  REQUIRE(fixture.DepthTransfers().size() == 1);
  CHECK(fixture.DepthTransfers()[0].source == first);
  CHECK(fixture.DepthTransfers()[0].start_tiles > 0);
}

REX_TEST_CASE("A render target holding stencil is not reused or destroyed",
              "[gpu][render_target]") {
  StencilFixture fixture;
  TestRenderTargetCache& cache = fixture.cache;
  fixture.OwnAsColor();
  // The 4x target takes 704 tiles, all of which the 1x one takes over.
  reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
  window_br.br_x = 1280;
  window_br.br_y = 176;
  Write(*fixture.regs, window_br);
  auto* holder = fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  window_br.br_y = 720;
  Write(*fixture.regs, window_br);
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, false);
  const u32 live = cache.live;
  cache.ClearCache();
  // The color target owns nothing.
  CHECK(cache.live == live - 1);

  // A 4x depth target at another base finds the holder idle and unbound.
  cache.frame = 20;
  reg::RB_DEPTH_INFO depth_info{};
  depth_info.depth_base = 1024;
  Write(*fixture.regs, depth_info);
  window_br.br_y = 176;
  Write(*fixture.regs, window_br);
  CHECK(fixture.ClearDepth(rex::xenos::MSAASamples::k4X) != holder);
  CHECK(cache.reused.empty());
  window_br.br_y = 720;
  Write(*fixture.regs, window_br);

  depth_info.depth_base = 0;
  Write(*fixture.regs, depth_info);
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, true);
  REQUIRE(fixture.DepthTransfers().size() == 1);
  CHECK(fixture.DepthTransfers()[0].source == holder);
}

REX_TEST_CASE("A driver with stencil reference output does not defer stencil",
              "[gpu][render_target]") {
  StencilFixture fixture;
  fixture.cache.stencil_bit_draws = false;
  fixture.OwnAsColor();
  fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, false);
  REQUIRE(!fixture.DepthTransfers().empty());
  for (const auto& transfer : fixture.DepthTransfers()) {
    CHECK(transfer.has_stencil);
  }
  // A clear without stencil overwrites depth alone, which the draw cannot use.
  fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  REQUIRE(!fixture.DepthTransfers().empty());
  CHECK_FALSE(fixture.cache.IsLastUpdateTransferSkipped());
}

REX_TEST_CASE("A partly covering depth clear cuts the depth and keeps the strip",
              "[gpu][render_target]") {
  StencilFixture fixture;
  fixture.OwnAsColor();
  fixture.ClearDepth(rex::xenos::MSAASamples::k4X);
  fixture.DrawDepth(rex::xenos::MSAASamples::k1X, false);
  CHECK_FALSE(fixture.cache.IsLastUpdateTransferSkipped());
  fixture.ClearDepth(rex::xenos::MSAASamples::k4X, 1200.0f);
  CHECK(fixture.cache.IsLastUpdateTransferSkipped());
  REQUIRE(fixture.DepthTransfers().size() == 1);
  CHECK(fixture.DepthTransfers()[0].has_depth_or_color);
  CHECK_FALSE(fixture.DepthTransfers()[0].has_stencil);
  CHECK(fixture.DepthTransfers()[0].cutout.width_pixels == 1200);
  CHECK(fixture.DepthTransfers()[0].cutout.height_pixels == 720);
}

REX_TEST_CASE("Transfers into a depth target become sorted draws", "[gpu][render_target]") {
  using Cache = TestRenderTargetCache;
  StencilFixture fixture;
  Cache::RenderTargetKey dest_key;
  dest_key.pitch_tiles_at_32bpp = 16;
  dest_key.is_depth = 1;
  Cache::RenderTargetKey source_key;
  source_key.base_tiles = 32;
  source_key.pitch_tiles_at_32bpp = 16;
  auto dest = fixture.cache.MakeRenderTarget(dest_key);
  auto source = fixture.cache.MakeRenderTarget(source_key);
  std::vector<Cache::Transfer> transfers{{0, 4, source.get(), dest.get()},
                                         {4, 8, source.get(), nullptr}};
  transfers[1].has_stencil = true;

  std::vector<Cache::TransferInvocation> invocations;
  CHECK(fixture.cache.BuildTransferInvocations(dest_key, dest.get(), transfers, true,
                                               invocations) == 1);

  REQUIRE(invocations.size() == 3);
  CHECK(Cache::TransferMode{invocations[0].shader_key.mode} == Cache::TransferMode::kColorToDepth);
  CHECK(Cache::TransferMode{invocations[1].shader_key.mode} ==
        Cache::TransferMode::kColorToStencilBit);
  CHECK(Cache::TransferMode{invocations[2].shader_key.mode} ==
        Cache::TransferMode::kColorAndHostDepthToDepth);
  CHECK(u32{invocations[0].shader_key.host_depth_source_is_copy} == 0);
  CHECK(u32{invocations[2].shader_key.host_depth_source_is_copy} == 1);
  CHECK(invocations[1].transfer.host_depth_source == nullptr);
  CHECK_FALSE(invocations[0].CanBeMergedIntoOneDraw(invocations[1]));

  const Cache::TransferAddressConstant address(dest_key, source_key);
  CHECK(u32{address.dest_pitch} == 16);
  CHECK(u32{address.source_pitch} == 16);
  CHECK(rex::i32{address.source_to_dest} == -32);

  u32 rectangle_count = 0;
  CHECK(Cache::GetTransferRunEnd(invocations, 0, dest_key, rectangle_count) == 1);
  CHECK(rectangle_count == 1);

  const Cache::Transfer::Rectangle rectangle{1, 2, 3, 4};
  std::array<rex::f32, 12> down{};
  CHECK(Cache::WriteTransferRectangleVertices(rectangle, -1.0f, 0.25f, 0.125f, down.data()) ==
        down.data() + down.size());
  CHECK(down[0] == -0.75f);
  CHECK(down[1] == -0.75f);
  CHECK(down[2] == 0.0f);
  CHECK(down[5] == -0.25f);
  std::array<rex::f32, 12> up{};
  Cache::WriteTransferRectangleVertices(rectangle, 1.0f, 0.25f, -0.125f, up.data());
  CHECK(up[1] == 0.75f);
  CHECK(up[5] == 0.25f);
}

REX_TEST_CASE("Transfer barriers keep the first use of a render target", "[gpu][render_target]") {
  using Cache = TestRenderTargetCache;
  StencilFixture fixture;
  Cache::RenderTargetKey depth_key;
  depth_key.pitch_tiles_at_32bpp = 16;
  depth_key.is_depth = 1;
  Cache::RenderTargetKey color_key;
  color_key.base_tiles = 32;
  color_key.pitch_tiles_at_32bpp = 16;
  auto depth = fixture.cache.MakeRenderTarget(depth_key);
  auto color = fixture.cache.MakeRenderTarget(color_key);
  color_key.base_tiles = 64;
  auto other = fixture.cache.MakeRenderTarget(color_key);
  std::array<Cache::RenderTarget*, 3> render_targets{depth.get(), color.get(), other.get()};
  std::array<std::vector<Cache::Transfer>, 3> transfers;
  transfers[0].push_back({0, 4, color.get(), depth.get()});
  transfers[1].push_back({32, 36, depth.get(), nullptr});

  CHECK(Cache::GetHostDepthStoreRenderTargetIndex(render_targets, transfers) == 0);
  std::vector<Cache::RenderTarget*> sources, destinations;
  auto use_source = [&](Cache::RenderTarget& target) { sources.push_back(&target); };
  auto use_destination = [&](Cache::RenderTarget& target) { destinations.push_back(&target); };
  Cache::ForEachTransferBarrierTarget(render_targets, transfers, false, use_source,
                                      use_destination);
  CHECK(sources == std::vector<Cache::RenderTarget*>{color.get()});
  CHECK(destinations == std::vector<Cache::RenderTarget*>{depth.get()});

  // A resolve clear also transitions a destination without transfers.
  sources.clear();
  destinations.clear();
  Cache::ForEachTransferBarrierTarget(render_targets, transfers, true, use_source, use_destination);
  CHECK(destinations == std::vector<Cache::RenderTarget*>{depth.get(), other.get()});

  transfers[0][0].host_depth_source = nullptr;
  CHECK(Cache::GetHostDepthStoreRenderTargetIndex(render_targets, transfers) == UINT32_MAX);
}
