/**
 * @file        tests/unit/gpu/shader_translate_fixture.h
 * @brief       SPIR-V translation of test ucode, once or prepared for timed loops.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstring>
#include <memory>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"

namespace rex::test {

struct SPIRVTranslateOptions {
  rex::xenos::ShaderType type = rex::xenos::ShaderType::kPixel;
  /** Translates for the fragment shader interlock, where 2x MSAA is emulated as 4x. */
  bool fsi = false;
  /** Used only when features is empty. */
  bool demote_to_helper_invocation = true;
  /** The default modification for the type when empty. */
  std::optional<rex::u64> modification;
  /** All features on when empty. */
  std::optional<rex::gpu::SPIRVShaderTranslator::Features> features;
  /** Changes the chosen modification when set. */
  std::function<void(rex::gpu::SPIRVShaderTranslator::Modification&)> edit_modification;
  /** Draw resolution scale on both axes. */
  rex::u32 draw_resolution_scale = 1;
  /** Texture offsets and getWeights in host texels for resolution scaled textures. */
  bool scaled_texture_offsets = true;
  /** The console's results by default, which the tests expect. */
  rex::gpu::MathAccuracy vertex_math = rex::gpu::MathAccuracy::kExact;
  rex::gpu::MathAccuracy pixel_math = rex::gpu::MathAccuracy::kExact;
  rex::gpu::MathAccuracy texture_fetch = rex::gpu::MathAccuracy::kExact;
};

/** Selects the math of the options, for a test that builds its translator. */
inline void SetMathAccuracy(rex::gpu::SPIRVShaderTranslator& translator,
                            const SPIRVTranslateOptions& options = {}) {
  translator.SetVertexMath(options.vertex_math);
  translator.SetPixelMath(options.pixel_math);
  translator.SetTextureFetch(options.texture_fetch);
}

/** A translator, an analyzed shader and its translation, built once and translated many times. */
class PreparedSPIRV {
 public:
  explicit PreparedSPIRV(std::span<const rex::u32> ucode, const SPIRVTranslateOptions& options = {})
      : translator_(MakeFeatures(options), !options.fsi, !options.fsi, options.fsi,
                    options.draw_resolution_scale, options.draw_resolution_scale),
        shader_(options.type, 1, ucode.data(), ucode.size(), std::endian::native) {
    translator_.SetScaledTextureOffsets(options.scaled_texture_offsets);
    SetMathAccuracy(translator_, options);
    rex::string::StringBuffer disassembly;
    shader_.AnalyzeUcode(disassembly, "");
    const rex::u32 register_count = shader_.GetDynamicAddressableRegisterCount(2);
    rex::gpu::SPIRVShaderTranslator::Modification modification(
        options.modification
            ? *options.modification
            : (options.type == rex::xenos::ShaderType::kVertex
                   ? translator_.GetDefaultVertexShaderModification(register_count)
                   : translator_.GetDefaultPixelShaderModification(register_count)));
    if (options.edit_modification) {
      options.edit_modification(modification);
    }
    translation_ = shader_.GetOrCreateTranslation(modification.value);
  }

  PreparedSPIRV(const PreparedSPIRV&) = delete;
  PreparedSPIRV& operator=(const PreparedSPIRV&) = delete;

  /** Translates the analyzed shader again, with no early return for a done translation. */
  bool Translate() { return translator_.TranslateAnalyzedShader(*translation_); }

  /** Translates with another translator, which MakeTranslator built with the same options. */
  bool Translate(rex::gpu::SPIRVShaderTranslator& translator) {
    return translator.TranslateAnalyzedShader(*translation_);
  }

  /** Builds a translator with the options of a PreparedSPIRV. */
  static std::unique_ptr<rex::gpu::SPIRVShaderTranslator> MakeTranslator(
      const SPIRVTranslateOptions& options) {
    auto translator = std::make_unique<rex::gpu::SPIRVShaderTranslator>(
        MakeFeatures(options), !options.fsi, !options.fsi, options.fsi,
        options.draw_resolution_scale, options.draw_resolution_scale);
    translator->SetScaledTextureOffsets(options.scaled_texture_offsets);
    SetMathAccuracy(*translator, options);
    return translator;
  }

  /** Returns the words of the last translation. */
  std::vector<rex::u32> Words() const {
    const std::vector<rex::u8>& binary = translation_->GetTranslatedBinary();
    std::vector<rex::u32> words(binary.size() / sizeof(rex::u32));
    std::memcpy(words.data(), binary.data(), words.size() * sizeof(rex::u32));
    return words;
  }

  size_t WordCount() const { return translation_->GetTranslatedBinary().size() / sizeof(rex::u32); }

  const rex::gpu::Shader::Translation& GetTranslation() const { return *translation_; }

  const rex::gpu::SPIRVShader& GetShader() const { return shader_; }

 private:
  static rex::gpu::SPIRVShaderTranslator::Features MakeFeatures(
      const SPIRVTranslateOptions& options) {
    if (options.features) {
      return *options.features;
    }
    rex::gpu::SPIRVShaderTranslator::Features features(true);
    features.demote_to_helper_invocation = options.demote_to_helper_invocation;
    return features;
  }

  rex::gpu::SPIRVShaderTranslator translator_;
  rex::gpu::SPIRVShader shader_;
  rex::gpu::Shader::Translation* translation_ = nullptr;
};

/** Translates ucode once and returns the SPIR-V words, requiring success. */
inline std::vector<rex::u32> TranslateSPIRV(std::span<const rex::u32> ucode,
                                            const SPIRVTranslateOptions& options = {}) {
  PreparedSPIRV prepared(ucode, options);
  REQUIRE(prepared.Translate());
  return prepared.Words();
}

}  // namespace rex::test
