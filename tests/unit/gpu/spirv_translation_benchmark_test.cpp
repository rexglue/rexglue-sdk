/**
 * @file        tests/unit/gpu/spirv_translation_benchmark_test.cpp
 * @brief       SPIR-V translation benchmarks of synthetic shaders, host render targets and FSI.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/platform/thread.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

#include "benchmark_pool.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::test::PreparedSPIRV;
using rex::test::SPIRVTranslateOptions;

/** The calls of one row and how many translations failed in them. */
struct Row {
  rex::u64 calls = 0;
  rex::u64 failed = 0;
  size_t words = 0;
};

/** Times translating the prepared shaders as one row, and reports their word count. */
Row TimeRow(std::string_view name, std::span<const std::unique_ptr<PreparedSPIRV>> shaders) {
  Row row;
  BENCHMARK(std::string(name)) {
    ++row.calls;
    bool ok = true;
    for (const std::unique_ptr<PreparedSPIRV>& shader : shaders) {
      ok &= shader->Translate();
    }
    row.failed += ok ? 0 : 1;
    return ok;
  };
  size_t words = 0;
  for (const std::unique_ptr<PreparedSPIRV>& shader : shaders) {
    words += shader->WordCount();
  }
  WARN(name << ": " << words << " words, " << row.calls << " calls");
  row.words = words;
  return row;
}

/** Prepares one shader and translates it once, requiring success and a SPIR-V module. */
std::vector<std::unique_ptr<PreparedSPIRV>> Prepare(std::span<const rex::u32> ucode,
                                                    const SPIRVTranslateOptions& options) {
  std::vector<std::unique_ptr<PreparedSPIRV>> shaders;
  shaders.push_back(std::make_unique<PreparedSPIRV>(ucode, options));
  REQUIRE(shaders.back()->Translate());
  REQUIRE(shaders.back()->WordCount() > 0);
  return shaders;
}

SPIRVTranslateOptions Options(rex::xenos::ShaderType type, bool fsi) {
  SPIRVTranslateOptions options;
  options.type = type;
  options.fsi = fsi;
  return options;
}

/** FSI pixel shader options with the modification changed by edit. */
SPIRVTranslateOptions InterlockOptions(
    std::function<void(rex::gpu::SPIRVShaderTranslator::Modification&)> edit) {
  SPIRVTranslateOptions options = Options(rex::xenos::ShaderType::kPixel, true);
  options.edit_modification = std::move(edit);
  return options;
}

}  // namespace

REX_TEST_CASE("SPIR-V translation of the synthetic corpus", "[gpu][benchmark]") {
  using rex::xenos::ShaderType;
  const std::vector<rex::u32> vertex = rex::test::BuildVertexUcode(16, 4);
  const std::vector<rex::u32> pixel = rex::test::BuildPixelUcode(4, 32);
  const std::vector<rex::u32> loop = rex::test::BuildLoopPixelUcode();
  const auto vertex_shader = Prepare(vertex, Options(ShaderType::kVertex, false));
  const auto pixel_host_rt = Prepare(pixel, Options(ShaderType::kPixel, false));
  const auto pixel_fsi = Prepare(pixel, Options(ShaderType::kPixel, true));
  const auto loop_fsi = Prepare(loop, Options(ShaderType::kPixel, true));
  const std::vector<rex::test::CorpusShader> corpus = rex::test::MakeCorpus(64, 1);
  std::vector<std::unique_ptr<PreparedSPIRV>> corpus_host_rt;
  for (const rex::test::CorpusShader& shader : corpus) {
    corpus_host_rt.push_back(
        std::make_unique<PreparedSPIRV>(shader.ucode, Options(shader.type, false)));
    REQUIRE(corpus_host_rt.back()->Translate());
    REQUIRE(corpus_host_rt.back()->WordCount() > 0);
  }

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };
  const Row rows[] = {
      TimeRow("VS, 16 ALU, vfetch and 4 interpolators", vertex_shader),
      TimeRow("PS host RT, 4 tfetch and 32 ALU", pixel_host_rt),
      TimeRow("PS FSI, 4 tfetch and 32 ALU", pixel_fsi),
      TimeRow("loop PS FSI", loop_fsi),
      TimeRow("corpus of 64 shaders, host RT, 1 thread", corpus_host_rt),
  };
  for (const Row& row : rows) {
    CHECK(row.calls > 0);
    CHECK(row.failed == 0);
  }

  // As the storage load does, each thread has its own translator and takes the next shader from a
  // shared index. The threads start before the timing.
  const int threads =
      static_cast<int>(std::max<rex::u32>(rex::platform::GetLogicalProcessorCount(), 2) - 1);
  std::vector<std::unique_ptr<rex::gpu::SPIRVShaderTranslator>> translators;
  translators.reserve(static_cast<size_t>(threads));
  for (int i = 0; i < threads; ++i) {
    translators.push_back(PreparedSPIRV::MakeTranslator(Options(ShaderType::kPixel, false)));
  }
  std::atomic<size_t> next_shader{0};
  std::atomic<rex::u64> failed{0};
  rex::test::ThreadPool idle(threads, [](int, rex::test::Caller*) {});
  rex::test::ThreadPool pool(threads, [&](int index, rex::test::Caller*) {
    rex::gpu::SPIRVShaderTranslator& translator = *translators[static_cast<size_t>(index)];
    for (size_t j = next_shader.fetch_add(1, std::memory_order_relaxed); j < corpus_host_rt.size();
         j = next_shader.fetch_add(1, std::memory_order_relaxed)) {
      if (!corpus_host_rt[j]->Translate(translator)) {
        failed.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  BENCHMARK("baseline: N threads released and joined, no shaders") {
    idle.Run();
    return 0;
  };
  rex::u64 calls = 0;
  BENCHMARK("corpus of 64 shaders, host RT, N threads") {
    ++calls;
    next_shader.store(0, std::memory_order_relaxed);
    pool.Run();
    return 0;
  };
  WARN("N = " << threads << " threads, rounds overlapped for " << pool.GetOverlap() * 100.0
              << " percent");
  CHECK(calls > 0);
  CHECK(failed.load() == 0);
}

REX_TEST_CASE("SPIR-V translation of specialized FSI pixel shaders",
              "[gpu][shader][spirv][benchmark]") {
  using Modification = rex::gpu::SPIRVShaderTranslator::Modification;
  const std::vector<rex::u32> pixel = rex::test::BuildPixelUcode(4, 32);
  const auto generic = Prepare(pixel, Options(rex::xenos::ShaderType::kPixel, true));
  const auto depth_stencil_off = Prepare(pixel, InterlockOptions([](Modification& modification) {
                                           modification.pixel_interlock.depth_stencil_off = 1;
                                         }));
  auto depth_stencil_off_msaa = [&](rex::xenos::MSAASamples msaa_samples) {
    return Prepare(pixel, InterlockOptions([msaa_samples](Modification& modification) {
                     modification.pixel_interlock.depth_stencil_off = 1;
                     modification.pixel_interlock.msaa_samples =
                         rex::gpu::SPIRVShaderTranslator::EncodeInterlockMSAASamples(msaa_samples);
                   }));
  };
  const auto msaa_1x = depth_stencil_off_msaa(rex::xenos::MSAASamples::k1X);
  const auto msaa_4x = depth_stencil_off_msaa(rex::xenos::MSAASamples::k4X);
  const auto rt0_8888 = Prepare(pixel, InterlockOptions([](Modification& modification) {
                                  modification.pixel_interlock.depth_stencil_off = 1;
                                  modification.pixel_interlock.msaa_samples =
                                      rex::gpu::SPIRVShaderTranslator::EncodeInterlockMSAASamples(
                                          rex::xenos::MSAASamples::k1X);
                                  modification.pixel_interlock.rt_formats_baked = 1;
                                  modification.pixel_interlock.rt0_format = std::to_underlying(
                                      rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
                                }));
  const auto no_blending =
      Prepare(pixel, InterlockOptions([](Modification& modification) {
                modification.pixel_interlock.depth_stencil_off = 1;
                modification.pixel_interlock.msaa_samples =
                    rex::gpu::SPIRVShaderTranslator::EncodeInterlockMSAASamples(
                        rex::xenos::MSAASamples::k1X);
                modification.pixel_interlock.no_rt_blending = 1;
                modification.pixel_interlock.rt_formats_baked = 1;
                modification.pixel_interlock.rt0_format =
                    std::to_underlying(rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
              }));

  rex::u64 baseline_calls = 0;
  BENCHMARK("baseline: an empty call") {
    return ++baseline_calls;
  };
  const Row old_row = TimeRow("old: PS FSI generic, 4 tfetch and 32 ALU", generic);
  const Row new_rows[] = {
      TimeRow("new: PS FSI, depth and stencil off", depth_stencil_off),
      TimeRow("new: PS FSI, depth and stencil off, 1x MSAA", msaa_1x),
      TimeRow("new: PS FSI, depth and stencil off, 4x MSAA", msaa_4x),
      TimeRow("new: PS FSI, depth off, 1x, RT0 8_8_8_8", rt0_8888),
      TimeRow("new: PS FSI, depth off, 1x, RT0 8_8_8_8, no blending", no_blending),
  };
  CHECK(old_row.calls > 0);
  CHECK(old_row.failed == 0);
  for (const Row& row : new_rows) {
    CHECK(row.calls > 0);
    CHECK(row.failed == 0);
    CHECK(row.words < old_row.words);
  }
}
