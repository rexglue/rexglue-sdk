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
  /** Converts memexport data with the console model. */
  bool memexport_console_conversion = false;
  /** Takes the console's anisotropic taps for 2D fetches with register gradients. */
  bool register_gradient_aniso = false;
  /** Draw resolution scale on both axes. */
  rex::u32 draw_resolution_scale = 1;
  /** Gives pixel shaders rounding the PsParamGen position the guest pixel's position. */
  bool resolution_scale_param_gen_guest_pixel = false;
  /** Keeps texel fractions added to the PsParamGen position within the host texel. */
  bool resolution_scale_param_gen_texel_fraction = false;
  /** Takes interpolants reaching a vertex fetch address at the guest pixel center. */
  bool resolution_scale_vertex_fetch_guest_center = false;
  /** Lets pixel shaders take the positions of draws at 1x in guest pixels. */
  bool resolution_scale_native_draws = false;
  /** Host render targets: writes float16 bits to the targets the system constants select. */
  bool float16_render_target_bits = false;
  /** 16-bit fixed render target components with 10 fraction bits. */
  bool fixed16_s5_10 = false;
  /** Host render targets: the alpha takes its own exponent bias scale. */
  bool fixed16_remap_per_channel = false;
  /** Decides predicated control flow for the whole subgroup where the features allow. */
  bool subgroup_vote_control_flow = false;
  /** Adds the window offset in the EDRAM bases to the PsParamGen position. */
  bool window_offset_in_edram_base = false;
  /** Blends the fixed point formats in 10-bit integers on the interlock path. */
  bool interlock_fixed_point_blend = false;
  /** Counts the occlusion samples in the interlock counter buffer. */
  bool interlock_zpd_counter = false;
  /** Converts fixed point host render target colors to their unorm value. */
  bool host_render_target_exact_unorm = false;
  /** Binds 3D textures for 2D fetches, fetched as 3D in modifications with fetch_2d_as_3d. */
  bool fetch_2d_as_3d = false;
  /** Converts fixed-point fetches to the console's values. */
  bool texture_fixed_guest_values = false;
  /** Fetches point sampled normalized 2D textures at texel centers. */
  bool texture_point_snap = false;
  /** Applies the trilinear threshold of tri_clamp. */
  bool texture_tri_clamp = false;
  /** Texture offsets and getWeights in host texels for resolution scaled textures. */
  bool scaled_texture_offsets = true;
};

/** A translator, an analyzed shader and its translation, built once and translated many times. */
class PreparedSPIRV {
 public:
  explicit PreparedSPIRV(std::span<const rex::u32> ucode, const SPIRVTranslateOptions& options = {})
      : translator_(MakeFeatures(options), !options.fsi, !options.fsi, options.fsi,
                    options.draw_resolution_scale, options.draw_resolution_scale),
        shader_(options.type, 1, ucode.data(), ucode.size(), std::endian::native) {
    Configure(translator_, options);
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
    Configure(*translator, options);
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
  static void Configure(rex::gpu::SPIRVShaderTranslator& translator,
                        const SPIRVTranslateOptions& options) {
    translator.SetMemExportConsoleConversion(options.memexport_console_conversion);
    translator.SetRegisterGradientAniso(options.register_gradient_aniso);
    translator.SetResolutionScaleParamGenGuestPixel(options.resolution_scale_param_gen_guest_pixel);
    translator.SetResolutionScaleParamGenTexelFraction(
        options.resolution_scale_param_gen_texel_fraction);
    translator.SetResolutionScaleVertexFetchGuestCenter(
        options.resolution_scale_vertex_fetch_guest_center);
    translator.SetResolutionScaleNativeDraws(options.resolution_scale_native_draws);
    translator.SetFloat16RenderTargetBits(options.float16_render_target_bits);
    translator.SetFixed16S5Point10(options.fixed16_s5_10);
    translator.SetFixed16RemapPerChannel(options.fixed16_remap_per_channel);
    translator.SetSubgroupVoteControlFlow(options.subgroup_vote_control_flow);
    translator.SetWindowOffsetInEDRAMBase(options.window_offset_in_edram_base);
    translator.SetInterlockFixedPointBlend(options.interlock_fixed_point_blend);
    translator.SetInterlockZpdCounter(options.interlock_zpd_counter);
    translator.SetHostRenderTargetExactUnorm(options.host_render_target_exact_unorm);
    translator.SetFetch2DAs3D(options.fetch_2d_as_3d);
    translator.SetTextureFixedGuestValues(options.texture_fixed_guest_values);
    translator.SetTexturePointSnap(options.texture_point_snap);
    translator.SetTextureTriClamp(options.texture_tri_clamp);
    translator.SetScaledTextureOffsets(options.scaled_texture_offsets);
  }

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
