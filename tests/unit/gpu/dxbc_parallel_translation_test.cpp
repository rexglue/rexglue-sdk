/**
 * @file        tests/unit/gpu/dxbc_parallel_translation_test.cpp
 * @brief       DXBC translation of many shaders on threads with their own translators.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <atomic>
#include <bit>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/pipeline/shader/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/translation_claims.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::u8;
using rex::gpu::DXBCShader;
using rex::gpu::DXBCShaderTranslator;
using Modification = DXBCShaderTranslator::Modification;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr u32 kShaderCount = 16;
constexpr u32 kThreads = 4;

std::unique_ptr<DXBCShaderTranslator> MakeTranslator(const rex::gpu::XenosSettings& settings) {
  return std::make_unique<DXBCShaderTranslator>(settings, rex::gpu::DXBCOptions{},
                                                rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                                                false, false);
}

/** The shaders of a corpus, analyzed, with two modifications of each pixel shader. */
struct ShaderSet {
  std::vector<std::unique_ptr<DXBCShader>> shaders;
  std::vector<rex::gpu::Shader::Translation*> translations;

  ShaderSet(const std::vector<rex::test::CorpusShader>& corpus,
            const DXBCShaderTranslator& translator) {
    for (const rex::test::CorpusShader& source : corpus) {
      auto shader =
          std::make_unique<DXBCShader>(source.type, shaders.size() + 1, source.ucode.data(),
                                       source.ucode.size(), std::endian::native);
      rex::string::StringBuffer disassembly;
      shader->AnalyzeUcode(disassembly, "");
      const u32 register_count = shader->GetDynamicAddressableRegisterCount(2);
      if (source.type == rex::xenos::ShaderType::kVertex) {
        translations.push_back(shader->GetOrCreateTranslation(
            translator.GetDefaultVertexShaderModification(register_count)));
      } else {
        for (u32 i = 0; i < 2; ++i) {
          Modification modification(translator.GetDefaultPixelShaderModification(register_count));
          modification.pixel.depth_stencil_mode = static_cast<Modification::DepthStencilMode>(i);
          translations.push_back(shader->GetOrCreateTranslation(modification.value));
        }
      }
      shaders.push_back(std::move(shader));
    }
  }
};

}  // namespace

REX_TEST_CASE("DXBC translations on threads with their own translators match one translator",
              "[gpu][shader][dxbc][claims]") {
  XenosOwner settings;
  const std::vector<rex::test::CorpusShader> corpus = rex::test::MakeCorpus(kShaderCount, 7);

  std::vector<std::vector<u8>> reference;
  {
    std::unique_ptr<DXBCShaderTranslator> translator = MakeTranslator(settings);
    ShaderSet set(corpus, *translator);
    for (rex::gpu::Shader::Translation* translation : set.translations) {
      REQUIRE(translator->TranslateAnalyzedShader(*translation));
      REQUIRE(translation->IsValid());
      reference.push_back(translation->GetTranslatedBinary());
    }
  }

  std::array<std::unique_ptr<DXBCShaderTranslator>, kThreads> translators;
  for (auto& translator : translators) {
    translator = MakeTranslator(settings);
  }
  ShaderSet set(corpus, *translators[0]);
  REQUIRE(set.translations.size() == reference.size());
  const size_t translation_count = set.translations.size();
  std::vector<std::atomic<u32>> runs(translation_count);
  rex::gpu::ShaderTranslationClaims claims;
  std::latch start(kThreads);
  std::vector<std::thread> threads;
  for (u32 t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      start.arrive_and_wait();
      // Each thread starts at a different shader, so threads meet on every claim.
      for (size_t i = 0; i < translation_count; ++i) {
        const size_t index = (i + t * translation_count / kThreads) % translation_count;
        rex::gpu::Shader::Translation& translation = *set.translations[index];
        claims.TranslateOnce(&translation.GetShader(), translation, [&] {
          runs[index].fetch_add(1, std::memory_order_relaxed);
          translators[t]->TranslateAnalyzedShader(translation);
          // As the pipeline cache does, on every path.
          translation.MarkTranslated();
        });
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }

  for (size_t i = 0; i < translation_count; ++i) {
    INFO("translation " << i);
    CHECK(runs[i].load() == 1);
    CHECK(set.translations[i]->IsTranslated());
    CHECK(set.translations[i]->IsValid());
    CHECK(set.translations[i]->GetTranslatedBinary() == reference[i]);
  }
  for (const std::unique_ptr<DXBCShader>& shader : set.shaders) {
    CHECK(shader->AreBindingsPublished());
  }
}

REX_TEST_CASE("A DXBC translator gives the same code after translating other shaders",
              "[gpu][shader][dxbc]") {
  XenosOwner settings;
  const std::vector<rex::test::CorpusShader> corpus = rex::test::MakeCorpus(kShaderCount, 11);
  std::unique_ptr<DXBCShaderTranslator> fresh_translator = MakeTranslator(settings);
  std::unique_ptr<DXBCShaderTranslator> reused_translator = MakeTranslator(settings);
  ShaderSet warm_up(corpus, *reused_translator);
  for (rex::gpu::Shader::Translation* translation : warm_up.translations) {
    REQUIRE(reused_translator->TranslateAnalyzedShader(*translation));
  }

  // A creation thread keeps one translator for every shader it translates.
  ShaderSet fresh(corpus, *fresh_translator);
  ShaderSet reused(corpus, *reused_translator);
  for (size_t i = fresh.translations.size(); i-- > 0;) {
    std::unique_ptr<DXBCShaderTranslator> translator = MakeTranslator(settings);
    REQUIRE(translator->TranslateAnalyzedShader(*fresh.translations[i]));
    REQUIRE(reused_translator->TranslateAnalyzedShader(*reused.translations[i]));
    INFO("translation " << i);
    CHECK(reused.translations[i]->GetTranslatedBinary() ==
          fresh.translations[i]->GetTranslatedBinary());
  }
}
