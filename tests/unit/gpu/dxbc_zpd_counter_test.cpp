/**
 * @file        tests/unit/gpu/dxbc_zpd_counter_test.cpp
 * @brief       Occlusion samples that translated ROV pixel shaders count, on the software device.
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
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/xenos/zpd_interlock_counter.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPDraw;
using rex::test::WARPEDRAM;
using rex::test::WARPOcclusionQuery;
using rex::xenos::CompareFunction;
using rex::xenos::MSAASamples;
using Opcode = rex::gpu::dxbc::Opcode;
using Translator = rex::gpu::DXBCShaderTranslator;
using Vector = rex::xenos::ucode::AluVectorOpcode;
using rex::xenos::ucode::ExportRegister;
namespace corpus = rex::test::ucode_corpus_detail;
namespace counter = rex::gpu::zpd_interlock_counter;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr u32 kColor0 = std::to_underlying(ExportRegister::kPSColor0);
constexpr u32 kDepth = std::to_underlying(ExportRegister::kPSDepth);
constexpr u32 kParamGenRegister = 2;

/** The pixels drawn, which all MSAA sample counts fit in one EDRAM tile. */
constexpr u32 kSize = 8;
constexpr u32 kTileDwords =
    rex::xenos::kEDRAMTileWidthSamples * rex::xenos::kEDRAMTileHeightSamples;
constexpr u32 kColorFill = 0xDEADBEEF;

/** Depth 0.5 in the 24-bit format, and depths on each side of it. */
constexpr f32 kDrawDepth = 0.5f;
constexpr u32 kNearDepth = 0x300000;
constexpr u32 kFarDepth = 0xC00000;

constexpr MSAASamples kSampleCounts[] = {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X};

constexpr u32 SampleCount(MSAASamples samples) {
  return u32{1} << std::to_underlying(samples);
}

/** The dword of a sample from the base of the only tile of a 32bpp color or depth target. */
constexpr u32 SampleDword(MSAASamples samples, u32 x, u32 y, u32 sample, bool depth) {
  const u32 sample_x = (x << u32{samples >= MSAASamples::k4X}) + (sample >> 1);
  const u32 sample_y = (y << u32{samples >= MSAASamples::k2X}) + (sample & 1);
  // The halves of a depth tile are swapped.
  return sample_y * rex::xenos::kEDRAMTileWidthSamples + sample_x +
         (depth ? rex::xenos::kEDRAMTileWidthSamples / 2 : 0);
}

/** Sets the swizzle of a source to its x. */
void SplatX(corpus::Instruction& instruction, u32 source) {
  instruction.words[1] |= u32{0b01'10'11'00} << (8 * (3 - source));
}

/** Kills the pixels right of c0.x, then exports c1 or the pixel's x, and c0.y to the depth. */
std::vector<u32> PixelUcode(bool export_x, bool export_depth) {
  corpus::Instruction color =
      export_x ? corpus::Alu(Vector::kMax, 0, false, 0b1111, {kParamGenRegister, true},
                             {kParamGenRegister, true}, {0, true})
               : corpus::Alu(Vector::kMax, 0, false, 0b1111, {1, false}, {1, false}, {0, true});
  if (export_x) {
    SplatX(color, 1);
    SplatX(color, 2);
  }
  corpus::Instruction kill = corpus::Alu(Vector::kKillGt, 1, false, 0b1111,
                                         {kParamGenRegister, true}, {0, false}, {0, true});
  SplatX(kill, 1);
  SplatX(kill, 2);
  std::vector<corpus::Instruction> instructions = {color, kill, corpus::Export(kColor0, 0)};
  if (export_depth) {
    corpus::Instruction depth =
        corpus::Alu(Vector::kMax, kDepth, true, 0b0001, {0, false}, {0, false}, {0, true});
    // The y of both sources.
    depth.words[1] |= (u32{1} << 16) | (u32{1} << 8);
    instructions.push_back(depth);
  }
  return corpus::AssembleExecs(instructions);
}

/** The ROV state of a draw. */
struct ROVDraw {
  /** Pass bits of the depth test, or none without depth and stencil. */
  std::optional<CompareFunction> depth_function = std::nullopt;
  bool depth_write = false;
  /** Keeps the samples whose stencil is 1, and inverts the stencil of the other ones. */
  bool stencil = false;
  /** Kills the pixels with a greater x. */
  f32 kill_x = std::numeric_limits<f32>::max();
  CompareFunction alpha_function = CompareFunction::kAlways;
  f32 alpha_reference = 0.0f;
  bool alpha_to_mask = false;
  f32 alpha = 1.0f;
  bool color_write = true;
  std::optional<D3D12_RECT> scissor = std::nullopt;
  WARPOcclusionQuery query = {};
};

struct ShaderOptions {
  bool export_x = false;
  bool export_depth = false;
  /** The built-in pixel shader of draws without a guest one. */
  bool depth_only = false;
  bool bindless = true;
  bool counter = true;
  /** Whether the sample count is fixed at translation. */
  bool fixed_samples = true;
  bool depth_stencil_disabled = false;
};

/** A translated ROV pixel shader. */
struct ROVShader {
  ROVShader(const ShaderOptions& options, MSAASamples samples)
      : ucode(PixelUcode(options.export_x, options.export_depth)),
        shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(), std::endian::native) {
    rex::gpu::DXBCOptions dxbc_options;
    dxbc_options.interlock_zpd_counter = options.counter;
    Translator translator(settings, dxbc_options, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                          options.bindless, true);
    rex::string::StringBuffer disassembly;
    shader.AnalyzeUcode(disassembly, "");
    Translator::Modification modification(
        translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
    modification.pixel.interpolator_mask = 0;
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = kParamGenRegister;
    modification.pixel.rov_depth_stencil_disabled = options.depth_stencil_disabled;
    // The software device takes long to compile the blending and the run-time formats.
    modification.pixel.rov_no_blend = 1;
    modification.SetROVColorFormat(0, rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
    if (options.fixed_samples) {
      modification.SetROVMSAASamples(samples);
    }
    rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
    REQUIRE(translator.TranslateAnalyzedShader(*translation));
    REQUIRE(translation->IsValid());
    bytes = options.depth_only ? translator.CreateDepthOnlyPixelShader()
                               : translation->GetTranslatedBinary();
  }

  XenosOwner settings;
  std::vector<u32> ucode;
  rex::gpu::DXBCShader shader;
  std::vector<u8> bytes;
};

/** The occlusion draws of one shader and sample count, over a tile of depth and one per draw. */
class ROVScene {
 public:
  explicit ROVScene(MSAASamples samples) : samples_(samples) {
    // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
    std::mt19937 random(5);
    depth_.resize(kTileDwords);
    for (u32& depth : depth_) {
      depth = ((random() & 1 ? kNearDepth : kFarDepth) << 8) | (random() & 1);
    }
  }

  void Draw(WARPDevice& device, const ROVShader& shader, std::span<const ROVDraw> draws) {
    edram = {};
    edram.shared = true;
    edram.host_samples = samples_ == MSAASamples::k1X ? 1 : 4;
    edram.dwords = depth_;
    edram.dwords.resize(kTileDwords * (1 + draws.size()), kColorFill);
    std::vector<WARPDraw> warp_draws(draws.size());
    for (size_t i = 0; i < draws.size(); ++i) {
      warp_draws[i].constants[0] = {draws[i].kill_x, kDrawDepth};
      warp_draws[i].constants[1] = {1.0f, 0.5f, 0.25f, draws[i].alpha};
      warp_draws[i].scissor = draws[i].scissor;
      edram.queries.push_back(draws[i].query);
    }
    edram.set = [&](Translator::SystemConstants& system, size_t draw) {
      SetConstants(system, draws[draw], static_cast<u32>(draw));
    };
    device.Run(shader.bytes, shader.shader, warp_draws, kSize, kSize, nullptr, VertexShader(),
               &edram);
  }

  /** The samples of the pixel of a draw that its tests keep. */
  bool IsSampleKept(const ROVDraw& draw, u32 x, u32 y, u32 sample) const {
    if (draw.scissor &&
        (x < static_cast<u32>(draw.scissor->left) || x >= static_cast<u32>(draw.scissor->right) ||
         y < static_cast<u32>(draw.scissor->top) || y >= static_cast<u32>(draw.scissor->bottom))) {
      return false;
    }
    const u32 depth_stencil = depth_[SampleDword(samples_, x, y, sample, true)];
    if (draw.depth_function) {
      const u32 order = std::to_underlying(
          (depth_stencil >> 8) == kFarDepth ? CompareFunction::kLess : CompareFunction::kGreater);
      if (!(std::to_underlying(*draw.depth_function) & order)) {
        return false;
      }
    }
    return !draw.stencil || (depth_stencil & 0xFF) == 1;
  }

  /** The samples the tests keep of the pixels that a predicate keeps. */
  u64 CountKept(const ROVDraw& draw,
                const std::function<bool(u32 x, u32 sample)>& keep = {}) const {
    u64 count = 0;
    ForEachSample([&](u32 x, u32 y, u32 sample) {
      count += IsSampleKept(draw, x, y, sample) && (!keep || keep(x, sample));
    });
    return count;
  }

  /** The samples a draw wrote a color to. */
  u64 CountColors(size_t draw) const {
    u64 count = 0;
    ForEachSample([&](u32 x, u32 y, u32 sample) {
      count +=
          edram.dwords[kTileDwords * (1 + draw) + SampleDword(samples_, x, y, sample, false)] !=
          kColorFill;
    });
    return count;
  }

  /** The samples with another depth and stencil than before the draws. */
  u64 CountDepthStencilChanges() const {
    u64 count = 0;
    for (u32 i = 0; i < kTileDwords; ++i) {
      count += edram.dwords[i] != depth_[i];
    }
    return count;
  }

  WARPEDRAM edram;

 private:
  template <typename Function>
  void ForEachSample(Function&& function) const {
    for (u32 y = 0; y < kSize; ++y) {
      for (u32 x = 0; x < kSize; ++x) {
        for (u32 sample = 0; sample < SampleCount(samples_); ++sample) {
          function(x, y, sample);
        }
      }
    }
  }

  /** Of a clockwise triangle over the target, at kDrawDepth. */
  static std::span<const u8> VertexShader() {
    static const std::vector<u8> shader = WARPDevice::CompileVertexShader(R"(
        float4 main(uint id : SV_VertexID) : SV_Position {
          const float2 corner = float2((id << 1) & 2, id & 2);
          return float4(corner * float2(2, -2) + float2(-1, 1), 0.5, 1);
        })");
    REQUIRE(!shader.empty());
    return shader;
  }

  void SetConstants(Translator::SystemConstants& system, const ROVDraw& draw, u32 index) const {
    constexpr f32 kInf = std::numeric_limits<f32>::infinity();
    const auto pass_flags = [](CompareFunction function, u32 less_shift) {
      return u32{std::to_underlying(function)} << less_shift;
    };
    system.flags =
        Translator::kSysFlagWNotReciprocal |
        pass_flags(draw.alpha_function, Translator::kSysFlagAlphaPassIfLessShift) |
        (draw.depth_function || draw.stencil ? u32{Translator::kSysFlagROVDepthStencil} : 0) |
        pass_flags(draw.depth_function.value_or(CompareFunction::kAlways),
                   Translator::kSysFlagROVDepthPassIfLessShift) |
        (draw.depth_write ? u32{Translator::kSysFlagROVDepthWrite} : 0) |
        (draw.stencil ? u32{Translator::kSysFlagROVStencilTest} : 0);
    system.sample_count_log2[0] = samples_ >= MSAASamples::k4X;
    system.sample_count_log2[1] = samples_ >= MSAASamples::k2X;
    system.alpha_test_reference = draw.alpha_reference;
    system.alpha_to_mask = draw.alpha_to_mask ? 1 << 8 : 0;
    system.edram_32bpp_tile_pitch_dwords_scaled = kTileDwords;
    system.edram_depth_base_dwords_scaled = 0;
    for (auto& face : system.edram_stencil) {
      face[0] = 1;
      face[1] = face[2] = 0xFF;
      face[3] = std::to_underlying(CompareFunction::kEqual) |
                (std::to_underlying(rex::xenos::StencilOp::kInvert) << 3);
    }
    system.edram_rt_base_dwords_scaled[0] = kTileDwords * (1 + index);
    system.edram_rt_format_flags[0] = rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(
        rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
    system.edram_rt_clamp[0][0] = system.edram_rt_clamp[0][1] = -kInf;
    system.edram_rt_clamp[0][2] = system.edram_rt_clamp[0][3] = kInf;
    system.edram_rt_keep_mask[0][0] = system.edram_rt_keep_mask[0][1] =
        draw.color_write ? 0 : UINT32_MAX;
    system.edram_rt_blend_factors_ops[0] = rex::gpu::draw_state::kBlendControlNoBlend;
  }

  MSAASamples samples_;
  /** The depth and stencil before the draws. */
  std::vector<u32> depth_;
};

/** Depth and stencil tests of draws that shade every pixel, each with its own query. */
std::vector<ROVDraw> DepthStencilDraws() {
  std::vector<ROVDraw> draws;
  draws.push_back({.depth_function = CompareFunction::kAlways});
  draws.push_back({.depth_function = CompareFunction::kNever});
  draws.push_back({.depth_function = CompareFunction::kLess});
  draws.push_back({.depth_function = CompareFunction::kGreaterEqual});
  draws.push_back({.depth_function = CompareFunction::kLess, .scissor = D3D12_RECT{1, 2, 6, 5}});
  draws.push_back({.depth_function = std::nullopt});
  for (u32 i = 0; i < draws.size(); ++i) {
    draws[i].query.slot = i;
  }
  return draws;
}

}  // namespace

REX_TEST_CASE("ROV shaders count the samples that pass the depth test",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  const std::vector<ROVDraw> draws = DepthStencilDraws();
  for (const MSAASamples samples : kSampleCounts) {
    for (const bool fixed_samples : {false, true}) {
      // The test before the guest shader, the one after it, and the one without a guest shader.
      for (u32 kind = 0; kind < 3; ++kind) {
        CAPTURE(SampleCount(samples), fixed_samples, kind);
        const ROVShader shader(
            {.export_depth = kind == 1, .depth_only = kind == 2, .fixed_samples = fixed_samples},
            samples);
        ROVScene scene(samples);
        scene.Draw(device, shader, draws);
        const u64 all = u64{kSize} * kSize * SampleCount(samples);
        CHECK(scene.edram.GetSamples(0) == all);
        CHECK(scene.edram.GetSamples(1) == 0);
        CHECK(scene.edram.GetSamples(2) > 0);
        CHECK(scene.edram.GetSamples(2) + scene.edram.GetSamples(3) == all);
        for (u32 i = 0; i < draws.size(); ++i) {
          CAPTURE(i);
          const u64 kept = scene.CountKept(draws[i]);
          CHECK(scene.edram.GetSamples(i) == kept);
          CHECK(scene.CountColors(i) == (kind == 2 ? 0 : kept));
        }
        CHECK(scene.CountDepthStencilChanges() == 0);
      }
    }
  }
}

REX_TEST_CASE("ROV shaders count samples without depth and stencil code or a color write",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  for (const MSAASamples samples : kSampleCounts) {
    CAPTURE(SampleCount(samples));
    std::vector<ROVDraw> draws(2);
    draws[0] = {.scissor = D3D12_RECT{0, 0, 3, 8}};
    draws[0].query.slot = 0;
    draws[1] = {.color_write = false, .scissor = D3D12_RECT{0, 0, 3, 7}};
    draws[1].query.slot = 1;
    ROVScene scene(samples);
    scene.Draw(device, ROVShader({.depth_stencil_disabled = true}, samples), draws);
    CHECK(scene.edram.GetSamples(0) == 24 * SampleCount(samples));
    CHECK(scene.CountColors(0) == 24 * SampleCount(samples));
    CHECK(scene.edram.GetSamples(1) == 21 * SampleCount(samples));
    CHECK(scene.CountColors(1) == 0);

    // With the depth written, the second draw of the same depth fails.
    draws[0] = {.depth_function = CompareFunction::kLess, .depth_write = true};
    draws[0].query.slot = 0;
    draws[1] = draws[0];
    draws[1].query.slot = 1;
    for (const bool depth_only : {false, true}) {
      CAPTURE(depth_only);
      scene.Draw(device, ROVShader({.depth_only = depth_only}, samples), draws);
      CHECK(scene.edram.GetSamples(0) == scene.CountKept(draws[0]));
      CHECK(scene.edram.GetSamples(0) == scene.CountDepthStencilChanges());
      CHECK(scene.edram.GetSamples(1) == 0);
    }
  }
}

REX_TEST_CASE("ROV shaders count no sample failing the stencil test that it writes",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  ROVDraw draw{.depth_function = CompareFunction::kLess, .stencil = true};
  draw.query.slot = 0;
  ROVDraw stencil_fail = draw;
  stencil_fail.depth_function = CompareFunction::kAlways;
  for (const MSAASamples samples : kSampleCounts) {
    for (u32 kind = 0; kind < 3; ++kind) {
      CAPTURE(SampleCount(samples), kind);
      const ROVShader shader({.export_depth = kind == 1, .depth_only = kind == 2}, samples);
      ROVScene scene(samples);
      scene.Draw(device, shader, {&draw, 1});
      const u64 kept = scene.CountKept(draw);
      CHECK(kept > 0);
      CHECK(scene.edram.GetSamples(0) == kept);
      CHECK(scene.CountColors(0) == (kind == 2 ? 0 : kept));
      // The stencil of every sample with another one is inverted.
      CHECK(scene.CountDepthStencilChanges() ==
            u64{kSize} * kSize * SampleCount(samples) - scene.CountKept(stencil_fail));
    }
  }
}

REX_TEST_CASE("ROV shaders count no sample of killed and alpha tested pixels",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // The columns from 4 are killed, and the alpha test keeps the ones from 2 to 7.
  std::vector<ROVDraw> draws;
  for (const std::optional<CompareFunction> depth_function :
       {std::optional<CompareFunction>(), std::optional(CompareFunction::kLess)}) {
    for (u32 tests = 0; tests < 4; ++tests) {
      ROVDraw draw{.depth_function = depth_function};
      if (tests & 1) {
        draw.kill_x = 3.5f;
      }
      if (tests & 2) {
        draw.alpha_function = CompareFunction::kGreater;
        draw.alpha_reference = 1.5f;
      }
      draw.query.slot = static_cast<u32>(draws.size());
      draws.push_back(draw);
    }
  }
  for (const MSAASamples samples : kSampleCounts) {
    for (const bool fixed_samples : {false, true}) {
      for (const bool export_depth : {false, true}) {
        CAPTURE(SampleCount(samples), fixed_samples, export_depth);
        ROVScene scene(samples);
        scene.Draw(
            device,
            ROVShader(
                {.export_x = true, .export_depth = export_depth, .fixed_samples = fixed_samples},
                samples),
            draws);
        const u64 column = u64{kSize} * SampleCount(samples);
        CHECK(scene.edram.GetSamples(0) == 8 * column);
        CHECK(scene.edram.GetSamples(1) == 4 * column);
        CHECK(scene.edram.GetSamples(2) == 6 * column);
        CHECK(scene.edram.GetSamples(3) == 2 * column);
        for (u32 i = 0; i < draws.size(); ++i) {
          CAPTURE(i);
          const u64 kept = scene.CountKept(
              draws[i], [&](u32 x, u32) { return (!(i & 1) || x < 4) && (!(i & 2) || x >= 2); });
          CHECK(scene.edram.GetSamples(i) == kept);
          CHECK(scene.CountColors(i) == kept);
        }
      }
    }
  }
}

REX_TEST_CASE("ROV shaders count the samples that alpha to coverage keeps",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  std::vector<ROVDraw> draws;
  for (const std::optional<CompareFunction> depth_function :
       {std::optional<CompareFunction>(), std::optional(CompareFunction::kLess)}) {
    for (const f32 alpha : {0.0f, 0.5f, 0.75f, 1.0f}) {
      ROVDraw draw{.depth_function = depth_function, .alpha_to_mask = true, .alpha = alpha};
      draw.query.slot = static_cast<u32>(draws.size());
      draws.push_back(draw);
    }
  }
  for (const MSAASamples samples : kSampleCounts) {
    CAPTURE(SampleCount(samples));
    ROVScene scene(samples);
    scene.Draw(device, ROVShader({}, samples), draws);
    for (u32 i = 0; i < draws.size(); ++i) {
      CAPTURE(i);
      // The thresholds rise evenly to 1 in sample order.
      const u64 kept = scene.CountKept(draws[i], [&](u32, u32 sample) {
        return draws[i].alpha >=
               static_cast<f32>(sample + 1) / static_cast<f32>(SampleCount(samples));
      });
      CHECK(scene.edram.GetSamples(i) == kept);
      CHECK(scene.CountColors(i) == kept);
    }
  }
}

REX_TEST_CASE("ROV pixels add to the counter copy of their place in a 4x4 tile of the slot",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  // Bindful shaders have the counter at the same register.
  for (const bool bindless : {true, false}) {
    for (const MSAASamples samples : kSampleCounts) {
      CAPTURE(bindless, SampleCount(samples));
      std::vector<ROVDraw> draws(3);
      // Cleared and read back, with the draw adding elsewhere.
      draws[0].query.slot = 3;
      draws[1] = {.scissor = D3D12_RECT{1, 2, 4, 7}};
      draws[1].query.slot = 1;
      draws[2].query.slot = counter::kNoSlot;
      ROVScene scene(samples);
      scene.Draw(device, ROVShader({.bindless = bindless}, samples), draws);
      std::array<u32, counter::kCopies> full = {};
      std::array<u32, counter::kCopies> partial = {};
      for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
          full[counter::GetCopyIndex(x, y)] += SampleCount(samples);
          if (x >= 1 && x < 4 && y >= 2 && y < 7) {
            partial[counter::GetCopyIndex(x, y)] += SampleCount(samples);
          }
        }
      }
      const std::span<const u32> readback(scene.edram.query_readback);
      REQUIRE(readback.size() == 4 * counter::kCopies);
      CHECK(std::ranges::equal(readback.subspan(3 * counter::kCopies, counter::kCopies), full));
      CHECK(std::ranges::equal(readback.subspan(counter::kCopies, counter::kCopies), partial));
      // The draw outside queries is drawn.
      CHECK(scene.CountColors(2) == u64{kSize} * kSize * SampleCount(samples));
    }
  }
}

REX_TEST_CASE("An occlusion counter slot sums the draws of its query and starts from 0 again",
              "[gpu][shader][dxbc][warp]") {
  REQUIRE_WARP(device);
  const MSAASamples samples = MSAASamples::k2X;
  std::vector<ROVDraw> draws(6);
  for (u32 i = 0; i < draws.size(); ++i) {
    draws[i].scissor = D3D12_RECT{0, 0, static_cast<LONG>(1 + i), 1};
  }
  // A query of 3 draws with a draw outside it between them.
  draws[0].query = {.slot = 0, .begin = true, .end = false};
  draws[1].query = {.slot = 0, .begin = false, .end = false};
  draws[2].query = {.slot = counter::kNoSlot};
  draws[3].query = {.slot = 0, .begin = false, .end = true};
  // 2 queries of one slot, the second read back over the first one.
  draws[4].query = {.slot = 1, .begin = true, .end = true};
  draws[5].query = {.slot = 1, .begin = true, .end = true};
  ROVScene scene(samples);
  scene.Draw(device, ROVShader({}, samples), draws);
  CHECK(scene.edram.GetSamples(0) == (1 + 2 + 4) * 2);
  CHECK(scene.edram.GetSamples(1) == 6 * 2);
}

REX_TEST_CASE("Only ROV pixel shaders with the occlusion counter setting have its code",
              "[gpu][shader][dxbc]") {
  XenosOwner settings;
  const std::vector<u32> pixel = rex::test::BuildTrivialPixelUcode();
  const std::vector<u32> vertex = rex::test::BuildVertexUcode(8, 2);
  const auto translate = [&](const std::vector<u32>& ucode, rex::xenos::ShaderType type, bool rov,
                             bool zpd_counter) {
    rex::gpu::DXBCOptions options;
    options.interlock_zpd_counter = zpd_counter;
    rex::test::PreparedDXBC prepared(ucode, type, rov, settings,
                                     rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, {}, 1,
                                     options);
    REQUIRE(prepared.Translate());
    return prepared.Bytes();
  };
  using rex::xenos::ShaderType;
  CHECK(translate(pixel, ShaderType::kPixel, false, true) ==
        translate(pixel, ShaderType::kPixel, false, false));
  CHECK(translate(vertex, ShaderType::kVertex, true, true) ==
        translate(vertex, ShaderType::kVertex, true, false));

  const std::vector<u8> off_bytes = translate(pixel, ShaderType::kPixel, true, false);
  const std::vector<u8> on_bytes = translate(pixel, ShaderType::kPixel, true, true);
  const rex::test::DXBCShaderStats off = rex::test::WalkDXBCShader(off_bytes);
  const rex::test::DXBCShaderStats on = rex::test::WalkDXBCShader(on_bytes);
  REQUIRE(off.found);
  REQUIRE(on.found);
  CHECK(off.walked_dwords == off.length_dwords);
  CHECK(on.walked_dwords == on.length_dwords);
  CHECK(rex::test::CountOpcode(off, Opcode::kAtomicIAdd) == 0);
  CHECK(rex::test::CountOpcode(off, Opcode::kDclUnorderedAccessViewRaw) == 0);
  CHECK(rex::test::CountOpcode(on, Opcode::kAtomicIAdd) == 1);
  CHECK(rex::test::CountOpcode(on, Opcode::kDclUnorderedAccessViewRaw) == 1);
  CHECK(rex::test::CountOpcodeWithImmediate(on, Opcode::kINE, counter::kNoSlot) == 1);
  // The counter is added to after the last EDRAM access, which ends the ordered section.
  CHECK(rex::test::FirstIndexOf(on, {Opcode::kAtomicIAdd}) >
        rex::test::LastIndexOf(on, {Opcode::kLdUAVTyped, Opcode::kStoreUAVTyped}));
  const auto contains = [](const std::vector<u8>& bytes, std::string_view name) {
    return !std::ranges::search(bytes, name).empty();
  };
  for (const std::string_view name : {"xe_zpd_counter", "xe_zpd_counter_index"}) {
    CHECK(contains(on_bytes, name));
    CHECK_FALSE(contains(off_bytes, name));
  }
}
