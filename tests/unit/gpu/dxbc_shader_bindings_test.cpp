/**
 * @file        tests/unit/gpu/dxbc_shader_bindings_test.cpp
 * @brief       DXBC shader bindings are published once, before any valid translation returns.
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
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::DXBCShader;
using rex::gpu::DXBCShaderTranslator;
using Modification = DXBCShaderTranslator::Modification;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr u32 kTextureFetchCount = 4;

std::unique_ptr<DXBCShaderTranslator> MakeTranslator(const rex::gpu::XenosSettings& settings) {
  return std::make_unique<DXBCShaderTranslator>(settings, rex::gpu::DXBCOptions{},
                                                rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                                                false, false);
}

std::unique_ptr<DXBCShader> MakeAnalyzedPixelShader(const std::vector<u32>& ucode) {
  auto shader = std::make_unique<DXBCShader>(rex::xenos::ShaderType::kPixel, 1, ucode.data(),
                                             ucode.size(), std::endian::native);
  rex::string::StringBuffer disassembly;
  shader->AnalyzeUcode(disassembly, "");
  return shader;
}

/** The default pixel modification with distinct depth modes, so each index is a new translation. */
u64 PixelModification(const DXBCShaderTranslator& translator, const DXBCShader& shader, u32 index) {
  Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  modification.pixel.depth_stencil_mode = static_cast<Modification::DepthStencilMode>(index & 3);
  modification.pixel.rt0_premultiply_color_by_source_alpha = (index >> 2) & 1;
  return modification.value;
}

}  // namespace

REX_TEST_CASE("DXBC shader bindings are published by the first valid translation",
              "[gpu][shader][dxbc]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildPixelUcode(kTextureFetchCount, 8);
  std::unique_ptr<DXBCShader> shader = MakeAnalyzedPixelShader(ucode);
  CHECK_FALSE(shader->AreBindingsPublished());
  CHECK(shader->GetPublishedTextureBindingCount() == 0);
  CHECK(shader->GetPublishedSamplerBindingCount() == 0);

  std::unique_ptr<DXBCShaderTranslator> translator = MakeTranslator(settings);
  rex::gpu::Shader::Translation* first =
      shader->GetOrCreateTranslation(PixelModification(*translator, *shader, 0));
  REQUIRE(translator->TranslateAnalyzedShader(*first));
  REQUIRE(first->IsValid());
  CHECK(shader->AreBindingsPublished());
  CHECK(shader->GetPublishedTextureBindingCount() >= kTextureFetchCount);
  CHECK(shader->GetPublishedTextureBindingCount() ==
        shader->GetTextureBindingsAfterTranslation().size());
  CHECK(shader->GetPublishedSamplerBindingCount() != 0);
  CHECK(shader->GetPublishedSamplerBindingCount() ==
        shader->GetSamplerBindingsAfterTranslation().size());
  const u32 texture_count = shader->GetPublishedTextureBindingCount();
  const u32 sampler_count = shader->GetPublishedSamplerBindingCount();

  rex::gpu::Shader::Translation* second =
      shader->GetOrCreateTranslation(PixelModification(*translator, *shader, 1));
  REQUIRE(second != first);
  REQUIRE(translator->TranslateAnalyzedShader(*second));
  REQUIRE(second->IsValid());
  CHECK(shader->AreBindingsPublished());
  CHECK(shader->GetPublishedTextureBindingCount() == texture_count);
  CHECK(shader->GetPublishedSamplerBindingCount() == sampler_count);
}

REX_TEST_CASE("Concurrent DXBC translations of a shader all return with its bindings published",
              "[gpu][shader][dxbc]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildPixelUcode(kTextureFetchCount, 8);
  constexpr u32 kThreads = 4;
  constexpr u32 kRounds = 128;
  std::array<std::unique_ptr<DXBCShaderTranslator>, kThreads> translators;
  for (auto& translator : translators) {
    translator = MakeTranslator(settings);
  }

  u32 texture_count = 0;
  u32 sampler_count = 0;
  {
    std::unique_ptr<DXBCShader> reference = MakeAnalyzedPixelShader(ucode);
    rex::gpu::Shader::Translation* translation =
        reference->GetOrCreateTranslation(PixelModification(*translators[0], *reference, 0));
    REQUIRE(translators[0]->TranslateAnalyzedShader(*translation));
    texture_count = reference->GetPublishedTextureBindingCount();
    sampler_count = reference->GetPublishedSamplerBindingCount();
    REQUIRE(texture_count >= kTextureFetchCount);
    REQUIRE(sampler_count != 0);
  }

  std::atomic<u32> invalid{0};
  std::atomic<u32> unpublished{0};
  for (u32 round = 0; round < kRounds; ++round) {
    std::unique_ptr<DXBCShader> shader = MakeAnalyzedPixelShader(ucode);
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
        if (shader->GetPublishedTextureBindingCount() != texture_count ||
            shader->GetPublishedSamplerBindingCount() != sampler_count) {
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
