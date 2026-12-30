/**
 * @file        tests/unit/gpu/draw_path_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <array>
#include <bit>
#include <memory>
#include <string>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "xenos/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

class AnalyzedShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

 protected:
  std::unique_ptr<Translation> CreateTranslationInstance(rex::u64 modification) override {
    return std::make_unique<Translation>(*this, modification);
  }
};

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr std::array<rex::u32, 6> kUcode{0, 0, 0, 0, 0, 0};

template <typename T>
void Write(rex::xenos::RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

/** A 1280x720 viewport with a window offset, a depth range and a D24S8 depth buffer. */
std::unique_ptr<rex::xenos::RegisterFile> MakeViewportRegisters() {
  namespace reg = rex::xenos::reg;
  using rex::xenos::Register;
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  reg::PA_CL_VTE_CNTL vte{};
  vte.vport_x_scale_ena = 1;
  vte.vport_x_offset_ena = 1;
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  vte.vport_z_scale_ena = 1;
  vte.vport_z_offset_ena = 1;
  Write(*regs, vte);
  (*regs)[Register::PA_CL_VPORT_XSCALE] = std::bit_cast<rex::u32>(640.0f);
  (*regs)[Register::PA_CL_VPORT_XOFFSET] = std::bit_cast<rex::u32>(640.0f);
  (*regs)[Register::PA_CL_VPORT_YSCALE] = std::bit_cast<rex::u32>(-360.0f);
  (*regs)[Register::PA_CL_VPORT_YOFFSET] = std::bit_cast<rex::u32>(360.0f);
  (*regs)[Register::PA_CL_VPORT_ZSCALE] = std::bit_cast<rex::u32>(0.5f);
  (*regs)[Register::PA_CL_VPORT_ZOFFSET] = std::bit_cast<rex::u32>(0.5f);
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.vtx_window_offset_enable = 1;
  Write(*regs, mode);
  reg::PA_SC_WINDOW_OFFSET window_offset{};
  window_offset.window_x_offset = 16;
  window_offset.window_y_offset = 8;
  Write(*regs, window_offset);
  reg::PA_SU_VTX_CNTL vtx{};
  vtx.pix_center = rex::xenos::PixelCenter::kD3DZero;
  Write(*regs, vtx);
  reg::PA_CL_CLIP_CNTL clip{};
  clip.dx_clip_space_def = 1;
  Write(*regs, clip);
  reg::RB_DEPTH_INFO depth_info{};
  depth_info.depth_format = rex::xenos::DepthRenderTargetFormat::kD24S8;
  Write(*regs, depth_info);
  return regs;
}

}  // namespace

REX_TEST_CASE("Choosing whether to analyze a shader that is already analyzed",
              "[gpu][shader][benchmark]") {
  XenosOwner settings;
  AnalyzedShader shader(rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size());
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm, settings.shader_dump_path.Get());
  REQUIRE(shader.IsUcodeAnalyzed());
  rex::u64 old_checks = 0;
  rex::u64 new_checks = 0;
  rex::u64 length = 0;
  BENCHMARK("baseline: an empty loop body") {
    return 0;
  };
  BENCHMARK("old: shader_dump_path.Get() then AnalyzeUcode on an analyzed shader") {
    ++old_checks;
    const std::string path = settings.shader_dump_path.Get();
    length = path.size();
    shader.AnalyzeUcode(disasm, path);
    return path.size();
  };
  BENCHMARK("new: IsUcodeAnalyzed() and return") {
    ++new_checks;
    return shader.IsUcodeAnalyzed() ? 1 : 0;
  };
  WARN("shader analyzed: " << shader.IsUcodeAnalyzed() << ", shader_dump_path length: " << length
                           << ", old calls: " << old_checks << ", new calls: " << new_checks
                           << ". This times the two operations the function chooses between, not "
                              "the pipeline cache call.");
  CHECK(old_checks > 0);
  CHECK(new_checks > 0);
}

REX_TEST_CASE("Analyzing the ucode of fresh corpus shaders", "[gpu][shader][benchmark]") {
  const auto corpus = rex::test::MakeCorpus(64, 0x5EED);
  XenosOwner settings;
  rex::string::StringBuffer disasm;
  const std::string path = settings.shader_dump_path.Get();
  const auto make_set = [&corpus] {
    std::vector<std::unique_ptr<rex::gpu::Shader>> set;
    set.reserve(corpus.size());
    for (size_t i = 0; i < corpus.size(); ++i) {
      set.push_back(std::make_unique<AnalyzedShader>(corpus[i].type, i, corpus[i].ucode.data(),
                                                     corpus[i].ucode.size(), std::endian::native));
    }
    return set;
  };
  {
    AnalyzedShader pixel(corpus[1].type, 1, corpus[1].ucode.data(), corpus[1].ucode.size(),
                         std::endian::native);
    pixel.AnalyzeUcode(disasm, path);
    REQUIRE(!pixel.GetTextureBindings().empty());
  }
  std::vector<std::vector<std::unique_ptr<rex::gpu::Shader>>> last_sets;
  BENCHMARK("baseline: an empty call") {
    return 0;
  };
  BENCHMARK_ADVANCED("AnalyzeUcode on 64 fresh shaders")(Catch::Benchmark::Chronometer meter) {
    std::vector<std::vector<std::unique_ptr<rex::gpu::Shader>>> sets(meter.runs());
    for (auto& set : sets) {
      set = make_set();
    }
    meter.measure([&](int run) {
      for (auto& shader : sets[run]) {
        shader->AnalyzeUcode(disasm, path);
      }
      return sets[run].size();
    });
    last_sets = std::move(sets);
  };
  BENCHMARK_ADVANCED("AnalyzeUcode on 64 fresh shaders with the disassembly")
  (Catch::Benchmark::Chronometer meter) {
    std::vector<std::vector<std::unique_ptr<rex::gpu::Shader>>> sets(meter.runs());
    for (auto& set : sets) {
      set = make_set();
    }
    meter.measure([&](int run) {
      for (auto& shader : sets[run]) {
        shader->AnalyzeUcode(disasm, path, true);
      }
      return sets[run].size();
    });
  };
  WARN("gpu dev log enabled: " << rex::log::gpu.IsEnabled(rex::log::Level::kDev)
                               << ", shader_dump_path length: " << path.size());
  REQUIRE(!last_sets.empty());
  for (const auto& shader : last_sets.back()) {
    CHECK(shader->IsUcodeAnalyzed());
  }
}

REX_TEST_CASE("Computing the host viewport of a draw", "[gpu][draw_state][benchmark]") {
  namespace draw_state = rex::gpu::draw_state;
  XenosOwner settings;
  const auto regs = MakeViewportRegisters();
  rex::xenos::reg::RB_DEPTHCONTROL depth_control{};
  depth_control.z_enable = 1;
  draw_state::HostViewport viewport{};
  rex::u64 computes = 0;
  BENCHMARK("baseline: an empty loop body") {
    return 0;
  };
  // The arguments of the Vulkan driver with host render targets.
  BENCHMARK("GetHostViewport on every draw") {
    ++computes;
    draw_state::GetHostViewport(settings, *regs, 1, 1, false, 16384, 16384, true, depth_control,
                                false, true, false, viewport);
    return viewport.xy_extent[0];
  };
  draw_state::HostViewportCache unchanged_cache;
  rex::u64 unchanged_calls = 0;
  rex::u64 unchanged_recomputes = 0;
  BENCHMARK("HostViewportCache::Get with an unchanged key") {
    ++unchanged_calls;
    unchanged_recomputes += unchanged_cache.Get(settings, *regs, 1, 1, false, 16384, 16384, true,
                                                depth_control, false, true, false, viewport)
                                ? 1
                                : 0;
    return viewport.xy_extent[0];
  };
  // Two draws with other window offsets take turns: every call misses.
  auto other_regs = std::make_unique<rex::xenos::RegisterFile>(*regs);
  rex::xenos::reg::PA_SC_WINDOW_OFFSET other_window_offset{};
  other_window_offset.window_x_offset = 32;
  Write(*other_regs, other_window_offset);
  draw_state::HostViewportCache alternating_cache;
  rex::u64 alternating_calls = 0;
  rex::u64 alternating_recomputes = 0;
  BENCHMARK("HostViewportCache::Get with alternating keys") {
    const rex::xenos::RegisterFile& draw_regs = (++alternating_calls & 1) ? *other_regs : *regs;
    alternating_recomputes +=
        alternating_cache.Get(settings, draw_regs, 1, 1, false, 16384, 16384, true, depth_control,
                              false, true, false, viewport)
            ? 1
            : 0;
    return viewport.xy_extent[0];
  };
  WARN("viewport extent: " << viewport.xy_extent[0] << "x" << viewport.xy_extent[1]
                           << ", computes: " << computes << ", unchanged key: "
                           << unchanged_recomputes << " recomputes in " << unchanged_calls
                           << " calls, alternating keys: " << alternating_recomputes
                           << " recomputes in " << alternating_calls << " calls");
  CHECK(viewport.xy_extent[0] != 0);
  CHECK(viewport.xy_extent[1] != 0);
  CHECK(unchanged_recomputes == 1);
  CHECK(alternating_recomputes == alternating_calls);
}
