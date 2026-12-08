/**
 * @file        tests/unit/gpu/translation_threads_test.cpp
 * @brief       Shader translation groups run on several threads.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <bit>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline/shader/translation_threads.h"
#include "ucode_corpus.h"

using rex::u32;
using rex::u64;
using rex::gpu::RunTranslationGroups;

namespace {

struct Empty {};

/** The translator and disassembly buffer of one thread. */
struct TranslatorState {
  rex::gpu::SPIRVShaderTranslator translator{rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false};
  rex::string::StringBuffer disassembly;
};

/** Translates every corpus shader on thread_count threads and returns the words of each. */
std::vector<std::vector<u32>> TranslateCorpus(const std::vector<rex::test::CorpusShader>& corpus,
                                              size_t thread_count) {
  std::vector<std::vector<u32>> words(corpus.size());
  std::atomic<u32> failed{0};
  RunTranslationGroups(
      corpus.size(), thread_count, [] { return std::make_unique<TranslatorState>(); },
      [&](TranslatorState& state, size_t group) {
        const rex::test::CorpusShader& source = corpus[group];
        rex::gpu::SPIRVShader shader(source.type, 1, source.ucode.data(), source.ucode.size(),
                                     std::endian::native);
        shader.AnalyzeUcode(state.disassembly, "");
        const u32 register_count = shader.GetDynamicAddressableRegisterCount(2);
        const u64 modification =
            source.type == rex::xenos::ShaderType::kVertex
                ? state.translator.GetDefaultVertexShaderModification(register_count)
                : state.translator.GetDefaultPixelShaderModification(register_count);
        rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(modification);
        if (!state.translator.TranslateAnalyzedShader(*translation)) {
          failed.fetch_add(1);
          return;
        }
        const std::vector<rex::u8>& binary = translation->GetTranslatedBinary();
        words[group].resize(binary.size() / sizeof(u32));
        std::memcpy(words[group].data(), binary.data(), words[group].size() * sizeof(u32));
      });
  CHECK(failed.load() == 0);
  return words;
}

}  // namespace

REX_TEST_CASE("Every translation group runs exactly once", "[gpu][shader]") {
  constexpr size_t kGroups = 200;
  constexpr size_t kThreads = 8;
  std::vector<std::atomic<u32>> runs(kGroups);
  std::atomic<u32> states{0};
  RunTranslationGroups(
      kGroups, kThreads,
      [&] {
        states.fetch_add(1);
        return std::make_unique<Empty>();
      },
      [&](Empty&, size_t group) { runs[group].fetch_add(1); });
  for (size_t group = 0; group < kGroups; ++group) {
    INFO("group " << group);
    CHECK(runs[group].load() == 1);
  }
  CHECK(states.load() >= 1);
  CHECK(states.load() <= kThreads);
}

REX_TEST_CASE("One thread runs the groups in order on the caller", "[gpu][shader]") {
  constexpr size_t kGroups = 32;
  const std::thread::id caller = std::this_thread::get_id();
  std::vector<size_t> order;
  std::vector<std::thread::id> threads;
  RunTranslationGroups(
      kGroups, 1, [] { return std::make_unique<Empty>(); },
      [&](Empty&, size_t group) {
        order.push_back(group);
        threads.push_back(std::this_thread::get_id());
      });
  REQUIRE(order.size() == kGroups);
  for (size_t i = 0; i < kGroups; ++i) {
    CHECK(order[i] == i);
    CHECK(threads[i] == caller);
  }
}

REX_TEST_CASE("The corpus translates to the same SPIR-V on 1 and 8 threads",
              "[gpu][shader][spirv]") {
  const std::vector<rex::test::CorpusShader> corpus = rex::test::MakeCorpus(64, 1);
  const std::vector<std::vector<u32>> serial = TranslateCorpus(corpus, 1);
  const std::vector<std::vector<u32>> parallel = TranslateCorpus(corpus, 8);
  REQUIRE(serial.size() == corpus.size());
  REQUIRE(parallel.size() == corpus.size());
  for (size_t i = 0; i < corpus.size(); ++i) {
    INFO("corpus shader " << i);
    CHECK_FALSE(serial[i].empty());
    CHECK(serial[i] == parallel[i]);
  }
}
