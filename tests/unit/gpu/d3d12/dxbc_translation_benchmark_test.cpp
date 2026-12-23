/**
 * @file        tests/unit/gpu/d3d12/dxbc_translation_benchmark_test.cpp
 * @brief       DXBC translation benchmarks of synthetic shaders, RTV and ROV.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/ucode_corpus.h"

namespace {

using rex::test::PreparedDXBC;

constexpr auto kNvidia = rex::gpu::GraphicsProvider::GPUVendorID::kNvidia;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** The calls of one row and how many translations failed in them. */
struct Row {
  rex::u64 calls = 0;
  rex::u64 failed = 0;
};

/** Times translating the prepared shader as one row, and reports its size and instructions. */
Row TimeRow(std::string_view name, PreparedDXBC& shader) {
  Row row;
  BENCHMARK(std::string(name)) {
    ++row.calls;
    const bool ok = shader.Translate();
    row.failed += ok ? 0 : 1;
    return ok;
  };
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(shader.Bytes());
  WARN(name << ": " << shader.Bytes().size() << " bytes, " << stats.instruction_count
            << " instructions, " << row.calls << " calls");
  return row;
}

/** Translates the prepared shader once, requiring a valid translation with a walkable SHEX. */
void RequireTranslates(PreparedDXBC& shader) {
  REQUIRE(shader.Translate());
  REQUIRE(shader.IsValid());
  REQUIRE_FALSE(shader.Bytes().empty());
  REQUIRE(rex::test::WalkDXBCShader(shader.Bytes()).found);
}

}  // namespace

REX_TEST_CASE("DXBC translation of the synthetic corpus", "[gpu][benchmark]") {
  using rex::xenos::ShaderType;
  XenosOwner settings;
  const std::vector<rex::u32> vertex = rex::test::BuildVertexUcode(16, 4);
  const std::vector<rex::u32> pixel = rex::test::BuildPixelUcode(4, 32);
  const std::vector<rex::u32> loop = rex::test::BuildLoopPixelUcode();
  PreparedDXBC vertex_shader(vertex, ShaderType::kVertex, false, settings, kNvidia);
  PreparedDXBC pixel_rtv(pixel, ShaderType::kPixel, false, settings, kNvidia);
  PreparedDXBC pixel_rov(pixel, ShaderType::kPixel, true, settings, kNvidia);
  PreparedDXBC loop_rov(loop, ShaderType::kPixel, true, settings, kNvidia);
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  PreparedDXBC pixel_rov_specialized(
      pixel, ShaderType::kPixel, true, settings, kNvidia, [](Modification& modification) {
        modification.pixel.rov_depth_stencil_disabled = 1;
        modification.SetROVMSAASamples(rex::xenos::MSAASamples::k1X);
        modification.SetROVColorFormat(0, rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
        modification.pixel.rov_no_blend = 1;
      });
  PreparedDXBC pixel_rov_blend_specialized(
      pixel, ShaderType::kPixel, true, settings, kNvidia, [](Modification& modification) {
        modification.SetROVMSAASamples(rex::xenos::MSAASamples::k4X);
        modification.SetROVColorFormat(0, rex::xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT);
      });
  PreparedDXBC* const shaders[] = {&vertex_shader,
                                   &pixel_rtv,
                                   &pixel_rov,
                                   &loop_rov,
                                   &pixel_rov_specialized,
                                   &pixel_rov_blend_specialized};
  for (PreparedDXBC* shader : shaders) {
    RequireTranslates(*shader);
  }

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };
  const Row rows[] = {
      TimeRow("VS, 16 ALU, vfetch and 4 interpolators, vendor NVIDIA", vertex_shader),
      TimeRow("PS RTV, 4 tfetch and 32 ALU, vendor NVIDIA", pixel_rtv),
      TimeRow("PS ROV, 4 tfetch and 32 ALU, vendor NVIDIA", pixel_rov),
      TimeRow("loop PS ROV, vendor NVIDIA", loop_rov),
      TimeRow("PS ROV no depth, 1x, 8_8_8_8, no blend, vendor NVIDIA", pixel_rov_specialized),
      TimeRow("PS ROV depth, 4x, 16_16_16_16_FLOAT, blend, vendor NVIDIA",
              pixel_rov_blend_specialized),
  };
  for (const Row& row : rows) {
    CHECK(row.calls > 0);
    CHECK(row.failed == 0);
  }
  for (const PreparedDXBC* shader : shaders) {
    CHECK(shader->IsValid());
    CHECK_FALSE(shader->Bytes().empty());
  }
}
