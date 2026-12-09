/**
 * @file        tests/unit/gpu/translation_claims_test.cpp
 * @brief       Shader translation claims and the deferral of translation to creation threads.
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
#include <chrono>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline/shader/translation_claims.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::ShaderTranslationClaims;
using rex::gpu::ShouldDeferShaderTranslation;

/** Stands in for a translation: data is written before the release store, as MarkTranslated. */
struct FakeTranslation {
  std::atomic<bool> translated{false};
  std::atomic<u32> runs{0};
  u32 data = 0;
  bool valid = false;

  bool IsTranslated() const { return translated.load(std::memory_order_acquire); }
  void Translate(u32 value, bool make_valid) {
    runs.fetch_add(1, std::memory_order_relaxed);
    data = value;
    valid = make_valid;
    translated.store(true, std::memory_order_release);
  }
};

/** Spins until flag is set or 5 seconds pass. */
bool WaitFor(const std::atomic<bool>& flag) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!flag.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

constexpr u32 kTextureFetchCount = 4;

std::unique_ptr<rex::gpu::SPIRVShaderTranslator> MakeTranslator() {
  return std::make_unique<rex::gpu::SPIRVShaderTranslator>(
      rex::gpu::SPIRVShaderTranslator::Features(true), true, true, false);
}

/** Translates and publishes as the Vulkan pipeline cache does, MarkTranslated on every path. */
void TranslateAndPublish(rex::gpu::SPIRVShaderTranslator& translator,
                         rex::gpu::Shader::Translation& translation) {
  translator.TranslateAnalyzedShader(translation);
  translation.MarkTranslated();
}

std::unique_ptr<rex::gpu::SPIRVShader> MakeAnalyzedPixelShader(const std::vector<u32>& ucode) {
  auto shader = std::make_unique<rex::gpu::SPIRVShader>(
      rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer disassembly;
  shader->AnalyzeUcode(disassembly, "");
  return shader;
}

/** The default pixel modification with distinct depth modes, so each index is a new translation. */
u64 PixelModification(const rex::gpu::SPIRVShaderTranslator& translator,
                      const rex::gpu::SPIRVShader& shader, u32 index) {
  rex::gpu::SPIRVShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  modification.pixel.depth_stencil_mode =
      static_cast<rex::gpu::SPIRVShaderTranslator::Modification::DepthStencilMode>(index & 3);
  modification.pixel.rt0_premultiply_color_by_source_alpha = (index >> 2) & 1;
  return modification.value;
}

}  // namespace

REX_TEST_CASE("A claimed translation runs once however many threads ask for it",
              "[gpu][shader][claims]") {
  constexpr u32 kThreads = 8;
  constexpr u32 kRounds = 64;
  ShaderTranslationClaims claims;
  std::atomic<u32> unpublished{0};
  std::atomic<u32> ran{0};
  for (u32 round = 0; round < kRounds; ++round) {
    int shader = 0;
    FakeTranslation translation;
    std::latch start(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (u32 i = 0; i < kThreads; ++i) {
      threads.emplace_back([&] {
        start.arrive_and_wait();
        if (claims.TranslateOnce(&shader, translation,
                                 [&] { translation.Translate(round + 1, true); })) {
          ran.fetch_add(1, std::memory_order_relaxed);
        }
        // Every caller returns with the translation's data readable.
        if (!translation.IsTranslated() || translation.data != round + 1) {
          unpublished.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    CHECK(translation.runs.load() == 1);
    CHECK_FALSE(claims.IsClaimed(&shader));
  }
  CHECK(ran.load() == kRounds);
  CHECK(unpublished.load() == 0);
}

REX_TEST_CASE("Translations of one shader never run at the same time", "[gpu][shader][claims]") {
  constexpr u32 kThreads = 4;
  constexpr u32 kTranslations = 64;
  ShaderTranslationClaims claims;
  int shader = 0;
  std::array<FakeTranslation, kTranslations> translations;
  std::atomic<u32> active{0};
  std::atomic<u32> overlaps{0};
  std::latch start(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (u32 i = 0; i < kThreads; ++i) {
    threads.emplace_back([&, i] {
      start.arrive_and_wait();
      // Each thread walks the translations from a different start, so they collide.
      for (u32 j = 0; j < kTranslations; ++j) {
        FakeTranslation& translation = translations[(j + i * 16) % kTranslations];
        claims.TranslateOnce(&shader, translation, [&] {
          if (active.fetch_add(1, std::memory_order_acq_rel) != 0) {
            overlaps.fetch_add(1, std::memory_order_relaxed);
          }
          std::this_thread::yield();
          translation.Translate(j, true);
          active.fetch_sub(1, std::memory_order_acq_rel);
        });
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(overlaps.load() == 0);
  for (const FakeTranslation& translation : translations) {
    CHECK(translation.IsTranslated());
    CHECK(translation.runs.load() == 1);
  }
}

REX_TEST_CASE("Translations of different shaders run at the same time", "[gpu][shader][claims]") {
  ShaderTranslationClaims claims;
  int shader_a = 0;
  int shader_b = 0;
  FakeTranslation translation_a;
  FakeTranslation translation_b;
  std::atomic<bool> a_entered{false};
  std::atomic<bool> b_entered{false};
  std::atomic<bool> a_saw_b{false};
  std::atomic<bool> b_saw_a{false};
  std::thread thread_a([&] {
    claims.TranslateOnce(&shader_a, translation_a, [&] {
      a_entered.store(true, std::memory_order_release);
      a_saw_b.store(WaitFor(b_entered));
      translation_a.Translate(1, true);
    });
  });
  std::thread thread_b([&] {
    claims.TranslateOnce(&shader_b, translation_b, [&] {
      b_entered.store(true, std::memory_order_release);
      b_saw_a.store(WaitFor(a_entered));
      translation_b.Translate(2, true);
    });
  });
  thread_a.join();
  thread_b.join();
  CHECK(a_saw_b.load());
  CHECK(b_saw_a.load());
}

REX_TEST_CASE("A waiter takes a failed translation as done", "[gpu][shader][claims]") {
  ShaderTranslationClaims claims;
  int shader = 0;
  FakeTranslation translation;
  std::atomic<bool> first_entered{false};
  std::atomic<bool> release_first{false};
  std::thread first([&] {
    claims.TranslateOnce(&shader, translation, [&] {
      first_entered.store(true, std::memory_order_release);
      WaitFor(release_first);
      translation.Translate(7, false);
    });
  });
  REQUIRE(WaitFor(first_entered));
  CHECK(claims.IsClaimed(&shader));
  std::atomic<bool> second_ran{false};
  std::thread second([&] {
    second_ran.store(
        claims.TranslateOnce(&shader, translation, [&] { translation.Translate(8, true); }));
  });
  release_first.store(true, std::memory_order_release);
  first.join();
  second.join();
  CHECK_FALSE(second_ran.load());
  CHECK(translation.runs.load() == 1);
  CHECK(translation.data == 7);
  CHECK_FALSE(translation.valid);
  CHECK_FALSE(claims.IsClaimed(&shader));
}

REX_TEST_CASE("An already translated translation is not claimed", "[gpu][shader][claims]") {
  ShaderTranslationClaims claims;
  int shader = 0;
  FakeTranslation translation;
  translation.Translate(3, true);
  bool called = false;
  CHECK_FALSE(claims.TranslateOnce(&shader, translation, [&] { called = true; }));
  CHECK_FALSE(called);
  CHECK(translation.runs.load() == 1);
}

REX_TEST_CASE("Only an async draw with untranslated shaders defers translation",
              "[gpu][shader][claims]") {
  // The setting, async compilation, creation threads and a pixel shader are all required.
  CHECK(ShouldDeferShaderTranslation(true, true, true, true, false, false));
  CHECK(ShouldDeferShaderTranslation(true, true, true, true, true, false));
  CHECK(ShouldDeferShaderTranslation(true, true, true, true, false, true));
  CHECK_FALSE(ShouldDeferShaderTranslation(false, true, true, true, false, false));
  CHECK_FALSE(ShouldDeferShaderTranslation(true, false, true, true, false, false));
  CHECK_FALSE(ShouldDeferShaderTranslation(true, true, false, true, false, false));
  CHECK_FALSE(ShouldDeferShaderTranslation(true, true, true, false, false, true));
  // Nothing to defer once both are translated.
  CHECK_FALSE(ShouldDeferShaderTranslation(true, true, true, true, true, true));
}

REX_TEST_CASE("Claimed SPIR-V translations of a shader all return with its bindings published",
              "[gpu][shader][claims]") {
  const std::vector<u32> ucode = rex::test::BuildPixelUcode(kTextureFetchCount, 8);
  constexpr u32 kThreads = 4;
  constexpr u32 kRounds = 64;
  std::vector<std::unique_ptr<rex::gpu::SPIRVShaderTranslator>> translators;
  translators.reserve(kThreads);
  for (u32 i = 0; i < kThreads; ++i) {
    translators.push_back(MakeTranslator());
  }

  size_t texture_count = 0;
  size_t sampler_count = 0;
  u32 used_texture_mask = 0;
  {
    std::unique_ptr<rex::gpu::SPIRVShader> reference = MakeAnalyzedPixelShader(ucode);
    rex::gpu::Shader::Translation* translation =
        reference->GetOrCreateTranslation(PixelModification(*translators[0], *reference, 0));
    TranslateAndPublish(*translators[0], *translation);
    REQUIRE(translation->IsValid());
    texture_count = reference->GetTextureBindingsAfterTranslation().size();
    sampler_count = reference->GetSamplerBindingsAfterTranslation().size();
    used_texture_mask = reference->GetUsedTextureMaskAfterTranslation();
    REQUIRE(texture_count >= kTextureFetchCount);
    REQUIRE(sampler_count != 0);
    REQUIRE(used_texture_mask == 0b1111);
  }

  ShaderTranslationClaims claims;
  std::atomic<u32> invalid{0};
  std::atomic<u32> unpublished{0};
  for (u32 round = 0; round < kRounds; ++round) {
    std::unique_ptr<rex::gpu::SPIRVShader> shader = MakeAnalyzedPixelShader(ucode);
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
        claims.TranslateOnce(shader.get(), *translations[i],
                             [&] { TranslateAndPublish(*translators[i], *translations[i]); });
        if (!translations[i]->IsTranslated() || !translations[i]->IsValid()) {
          invalid.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        // Read as soon as this translation returns, while the others may still be translating.
        if (shader->GetTextureBindingsAfterTranslation().size() != texture_count ||
            shader->GetSamplerBindingsAfterTranslation().size() != sampler_count ||
            shader->GetUsedTextureMaskAfterTranslation() != used_texture_mask) {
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
