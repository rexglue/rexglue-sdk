/**
 * @file        tests/unit/gpu/spirv_shader_bindings_test.cpp
 * @brief       SPIR-V shader bindings are published once, before any valid translation returns.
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

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::SPIRVShader;
using rex::gpu::SPIRVShaderTranslator;

constexpr u32 kTextureFetchCount = 4;

std::unique_ptr<SPIRVShaderTranslator> MakeTranslator() {
  return std::make_unique<SPIRVShaderTranslator>(SPIRVShaderTranslator::Features(true), true, true,
                                                 false);
}

std::unique_ptr<SPIRVShader> MakeAnalyzedPixelShader(const std::vector<u32>& ucode) {
  auto shader = std::make_unique<SPIRVShader>(rex::xenos::ShaderType::kPixel, 1, ucode.data(),
                                              ucode.size(), std::endian::native);
  rex::string::StringBuffer disassembly;
  shader->AnalyzeUcode(disassembly, "");
  return shader;
}

/** The default pixel modification with distinct depth modes, so each index is a new translation. */
u64 PixelModification(const SPIRVShaderTranslator& translator, const SPIRVShader& shader,
                      u32 index) {
  SPIRVShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  modification.pixel.depth_stencil_mode =
      static_cast<SPIRVShaderTranslator::Modification::DepthStencilMode>(index & 3);
  modification.pixel.rt0_premultiply_color_by_source_alpha = (index >> 2) & 1;
  return modification.value;
}

}  // namespace

REX_TEST_CASE("SPIR-V shader bindings are published by the first valid translation",
              "[gpu][shader][spirv][publication]") {
  const std::vector<u32> ucode = rex::test::BuildPixelUcode(kTextureFetchCount, 8);
  std::unique_ptr<SPIRVShader> shader = MakeAnalyzedPixelShader(ucode);
  CHECK_FALSE(shader->AreBindingsPublished());

  std::unique_ptr<SPIRVShaderTranslator> translator = MakeTranslator();
  rex::gpu::Shader::Translation* first =
      shader->GetOrCreateTranslation(PixelModification(*translator, *shader, 0));
  REQUIRE(translator->TranslateAnalyzedShader(*first));
  REQUIRE(first->IsValid());
  CHECK(shader->AreBindingsPublished());
  const size_t texture_count = shader->GetTextureBindingsAfterTranslation().size();
  const size_t sampler_count = shader->GetSamplerBindingsAfterTranslation().size();
  CHECK(texture_count >= kTextureFetchCount);
  CHECK(sampler_count != 0);
  CHECK(shader->GetUsedTextureMaskAfterTranslation() == 0b1111);

  rex::gpu::Shader::Translation* second =
      shader->GetOrCreateTranslation(PixelModification(*translator, *shader, 1));
  REQUIRE(second != first);
  REQUIRE(translator->TranslateAnalyzedShader(*second));
  REQUIRE(second->IsValid());
  CHECK(shader->AreBindingsPublished());
  CHECK(shader->GetTextureBindingsAfterTranslation().size() == texture_count);
  CHECK(shader->GetSamplerBindingsAfterTranslation().size() == sampler_count);
  CHECK(shader->GetUsedTextureMaskAfterTranslation() == 0b1111);
}

REX_TEST_CASE("Concurrent SPIR-V translations of a shader all return with its bindings published",
              "[gpu][shader][spirv][publication]") {
  const std::vector<u32> ucode = rex::test::BuildPixelUcode(kTextureFetchCount, 8);
  constexpr u32 kThreads = 4;
  constexpr u32 kRounds = 128;
  std::array<std::unique_ptr<SPIRVShaderTranslator>, kThreads> translators;
  for (auto& translator : translators) {
    translator = MakeTranslator();
  }

  size_t texture_count = 0;
  size_t sampler_count = 0;
  {
    std::unique_ptr<SPIRVShader> reference = MakeAnalyzedPixelShader(ucode);
    rex::gpu::Shader::Translation* translation =
        reference->GetOrCreateTranslation(PixelModification(*translators[0], *reference, 0));
    REQUIRE(translators[0]->TranslateAnalyzedShader(*translation));
    texture_count = reference->GetTextureBindingsAfterTranslation().size();
    sampler_count = reference->GetSamplerBindingsAfterTranslation().size();
    REQUIRE(texture_count >= kTextureFetchCount);
    REQUIRE(sampler_count != 0);
  }

  // No claims here: the translator alone must publish the bindings before a translation returns.
  std::atomic<u32> invalid{0};
  std::atomic<u32> unpublished{0};
  for (u32 round = 0; round < kRounds; ++round) {
    std::unique_ptr<SPIRVShader> shader = MakeAnalyzedPixelShader(ucode);
    std::array<rex::gpu::Shader::Translation*, kThreads> translations;
    for (u32 i = 0; i < kThreads; ++i) {
      translations[i] =
          shader->GetOrCreateTranslation(PixelModification(*translators[i], *shader, i));
    }
    std::latch start(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (u32 i = 0; i < kThreads; ++i) {
      threads.emplace_back([&, i] {
        start.arrive_and_wait();
        if (!translators[i]->TranslateAnalyzedShader(*translations[i]) ||
            !translations[i]->IsValid()) {
          invalid.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        // Checked as soon as this translation returns, before joining the others.
        if (!shader->AreBindingsPublished() ||
            shader->GetTextureBindingsAfterTranslation().size() != texture_count ||
            shader->GetSamplerBindingsAfterTranslation().size() != sampler_count ||
            shader->GetUsedTextureMaskAfterTranslation() != 0b1111) {
          unpublished.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
  }
  CHECK(invalid.load() == 0);
  CHECK(unpublished.load() == 0);
}
