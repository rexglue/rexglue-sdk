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
#include <memory>
#include <string>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>

#include "gpu/xenos/pipeline/shader/shader.h"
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

}  // namespace

REX_TEST_CASE("Choosing whether to analyze a shader that is already analyzed",
              "[gpu][shader][benchmark]") {
  XenosOwner settings;
  AnalyzedShader shader(rex::xenos::ShaderType::kVertex, 1, kUcode.data(), kUcode.size());
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm, settings.dump_shaders.Get());
  REQUIRE(shader.IsUcodeAnalyzed());
  rex::u64 old_checks = 0;
  rex::u64 new_checks = 0;
  rex::u64 length = 0;
  BENCHMARK("baseline: an empty loop body") {
    return 0;
  };
  BENCHMARK("old: dump_shaders.Get() then AnalyzeUcode on an analyzed shader") {
    ++old_checks;
    const std::string path = settings.dump_shaders.Get();
    length = path.size();
    shader.AnalyzeUcode(disasm, path);
    return path.size();
  };
  BENCHMARK("new: IsUcodeAnalyzed() and return") {
    ++new_checks;
    return shader.IsUcodeAnalyzed() ? 1 : 0;
  };
  WARN("shader analyzed: " << shader.IsUcodeAnalyzed() << ", dump_shaders length: " << length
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
  const std::string path = settings.dump_shaders.Get();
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
                               << ", dump_shaders length: " << path.size());
  REQUIRE(!last_sets.empty());
  for (const auto& shader : last_sets.back()) {
    CHECK(shader->IsUcodeAnalyzed());
  }
}
