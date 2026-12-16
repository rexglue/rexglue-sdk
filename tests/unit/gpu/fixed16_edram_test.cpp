/**
 * @file        tests/unit/gpu/fixed16_edram_test.cpp
 * @brief       16-bit fixed EDRAM components with 10 fraction bits on Vulkan.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/ucode.h>

#include <SPIRV/GLSL.std.450.h>

#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/resolve_fixed16_unpack.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

#include "gpu/xenos/shaders/vulkan_spirv/resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_fast_64bpp_4xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_128bpp_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_128bpp_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_16bpp_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_16bpp_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_32bpp_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_32bpp_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_64bpp_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_64bpp_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_8bpp_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/resolve_full_8bpp_scaled_cs.h"

namespace {

using rex::f32;
using rex::i16;
using rex::i32;
using rex::u16;
using rex::u32;
using rex::xenos::ColorRenderTargetFormat;
namespace fixed16 = rex::gpu::fixed16;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;

REX_TEST_CASE("16-bit fixed EDRAM packs with 10 fraction bits rounded half up",
              "[gpu][fixed16_edram]") {
  const auto check = [](f32 value, u16 expected) {
    INFO("value " << value);
    CHECK(fixed16::PackS5Point10(value) == expected);
  };
  check(0.0f, 0x0000);
  check(1.0f, 0x0400);
  check(-1.0f, 0xFC00);
  check(1.0f / 1024.0f, 0x0001);
  // Halves round up, also below 0.
  check(0.5f / 1024.0f, 0x0001);
  check(-0.5f / 1024.0f, 0x0000);
  check(1.5f / 1024.0f, 0x0002);
  check(-1.5f / 1024.0f, 0xFFFF);
  check(31.0f, 0x7C00);
  check(32767.0f / 1024.0f, 0x7FFF);
  check(32.0f, 0x7FFF);
  check(-32.0f, 0x8000);
  check(-100.0f, 0x8000);
  check(std::numeric_limits<f32>::infinity(), 0x7FFF);
  check(-std::numeric_limits<f32>::infinity(), 0x8000);
  check(std::numeric_limits<f32>::quiet_NaN(), 0x0000);
  CHECK(fixed16::UnpackS5Point10(0x8000) == -32.0f);
  CHECK(fixed16::UnpackS5Point10(0x7FFF) == fixed16::kS5Point10Max);
  CHECK(fixed16::UnpackS5Point10(0xFC00) == -1.0f);
  u32 mismatches = 0;
  for (u32 bits = 0; bits <= 0xFFFF; ++bits) {
    mismatches += fixed16::PackS5Point10(fixed16::UnpackS5Point10(static_cast<u16>(bits))) != bits;
  }
  CHECK(mismatches == 0);
}

/** The 16-bit SNORM value a host render target stores for a shader output, rounding to nearest. */
i16 HostSnorm16(f32 output) {
  return static_cast<i16>(std::nearbyint(std::clamp(output, -1.0f, 1.0f) * 32767.0f));
}

REX_TEST_CASE("The s5.10 host remap stores the EDRAM bits in 16-bit SNORM render targets",
              "[gpu][fixed16_edram]") {
  u32 s5_10_mismatches = 0;
  u32 divided_mismatches = 0;
  for (u32 bits = 0; bits <= 0xFFFF; ++bits) {
    // SNORM folds -32 into -32767.
    if (bits == 0x8000) {
      continue;
    }
    const f32 value = fixed16::UnpackS5Point10(static_cast<u16>(bits));
    s5_10_mismatches += HostSnorm16(value * fixed16::GetHostRemap(true)) != static_cast<i16>(bits);
    divided_mismatches +=
        HostSnorm16(value * fixed16::GetHostRemap(false)) != static_cast<i16>(bits);
  }
  CHECK(s5_10_mismatches == 0);
  // Dividing by 32 scales the bits by 32767/32768, more than half a step off for most beyond 16.
  CHECK(divided_mismatches == 32750);
  CHECK(HostSnorm16(-32.0f * fixed16::GetHostRemap(true)) == -32767);
  CHECK(fixed16::GetHostRemap(false) * fixed16::GetHostRemapUndo(false) == 1.0f);
  CHECK(fixed16::GetHostRemapUndo(true) == 32767.0f / 1024.0f);
}

REX_TEST_CASE("Interlock 16-bit fixed render targets clamp to 32767/1024 with s5.10",
              "[gpu][fixed16_edram]") {
  const auto clamps = [](ColorRenderTargetFormat format, bool s5_10) {
    f32 rgb_low, alpha_low, rgb_high, alpha_high;
    u32 keep_low, keep_high;
    rex::gpu::RenderTargetCache::GetPSIColorClampsAndKeepMasks(
        format, 0b1111, rgb_low, alpha_low, rgb_high, alpha_high, keep_low, keep_high, s5_10);
    return std::vector<f32>{rgb_low, alpha_low, rgb_high, alpha_high};
  };
  for (ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_16_16, ColorRenderTargetFormat::k_16_16_16_16}) {
    CAPTURE(format);
    CHECK(clamps(format, false) == std::vector<f32>{-32.0f, -32.0f, 32.0f, 32.0f});
    CHECK(clamps(format, true) ==
          std::vector<f32>{-32.0f, -32.0f, 32767.0f / 1024.0f, 32767.0f / 1024.0f});
  }
  CHECK(clamps(ColorRenderTargetFormat::k_8_8_8_8, true) ==
        std::vector<f32>{0.0f, 0.0f, 1.0f, 1.0f});
}

constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

std::vector<u32> ColorPixelUcode() {
  return corpus::AssembleExecs(
      {corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {1, true}, {1, true}, {0, true})});
}

template <typename F>
void ForEachInstruction(std::span<const u32> words, F&& f) {
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    f(static_cast<spv::Op>(words[i] & 0xFFFF), i);
  }
}

u32 CountConstants(std::span<const u32> words, u32 value) {
  u32 count = 0;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    count +=
        static_cast<u32>(op == spv::OpConstant && (words[i] >> 16) == 4 && words[i + 3] == value);
  });
  return count;
}

u32 CountExtInst(std::span<const u32> words, u32 instruction) {
  u32 count = 0;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    count += static_cast<u32>(op == spv::OpExtInst && (words[i] >> 16) >= 5 &&
                              words[i + 4] == instruction);
  });
  return count;
}

std::vector<u32> TranslateFixed16(
    bool fsi, bool s5_10, void (*edit)(rex::gpu::SPIRVShaderTranslator::Modification&) = nullptr) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = fsi;
  options.fixed16_s5_10 = s5_10;
  if (edit) {
    options.edit_modification = edit;
  }
  return rex::test::TranslateSPIRV(ColorPixelUcode(), options);
}

constexpr u32 Bits(f32 value) {
  return std::bit_cast<u32>(value);
}

REX_TEST_CASE("SPIR-V interlock 16-bit fixed packs and unpacks with 10 fraction bits with s5.10",
              "[gpu][shader][fixed16_edram]") {
  const std::vector<u32> off = TranslateFixed16(true, false);
  const std::vector<u32> on = TranslateFixed16(true, true);
  CHECK(CountConstants(off, Bits(32767.0f / 32.0f)) == 1);
  CHECK(CountConstants(off, Bits(32.0f / 32767.0f)) == 1);
  CHECK(CountConstants(on, Bits(32767.0f / 32.0f)) == 0);
  CHECK(CountConstants(on, Bits(32.0f / 32767.0f)) == 0);
  CHECK(CountConstants(on, Bits(1024.0f)) == 1);
  CHECK(CountConstants(on, Bits(1.0f / 1024.0f)) == 1);
  CHECK(CountConstants(on, Bits(32767.0f / 1024.0f)) == 1);
  // Each pack rounds with a floor, and the unpack of neither clamps at -1.
  CHECK(CountExtInst(on, GLSLstd450Floor) > CountExtInst(off, GLSLstd450Floor));
  CHECK(CountConstants(off, Bits(-1.0f)) == 0);
  CHECK(CountConstants(on, Bits(-1.0f)) == 0);
}

void DualSourceAndPremultiply(rex::gpu::SPIRVShaderTranslator::Modification& modification) {
  modification.pixel.rt0_dual_source_blend = 1;
  modification.pixel.premultiply_color_by_source_alpha = 0b1;
  modification.pixel.premultiply_source_alpha_fixed16_scaled = 0b1;
}

REX_TEST_CASE("SPIR-V host 16-bit fixed blend inputs undo the s5.10 remap with s5.10",
              "[gpu][shader][fixed16_edram]") {
  const std::vector<u32> off = TranslateFixed16(false, false, DualSourceAndPremultiply);
  const std::vector<u32> on = TranslateFixed16(false, true, DualSourceAndPremultiply);
  CHECK(CountConstants(off, Bits(32.0f)) == 1);
  CHECK(CountConstants(off, Bits(32767.0f / 1024.0f)) == 0);
  CHECK(CountConstants(on, Bits(32.0f)) == 0);
  CHECK(CountConstants(on, Bits(32767.0f / 1024.0f)) == 1);
  // Nothing changes without the blend inputs.
  CHECK(TranslateFixed16(false, true) == TranslateFixed16(false, false));
}

struct ResolveShader {
  const char* name;
  std::span<const u32> words;
  bool full;
};

#define REX_RESOLVE_SHADER(name, full) {#name, std::span<const u32>(name), full}
const ResolveShader kResolveShaders[] = {
    REX_RESOLVE_SHADER(kResolveFull8BPPCS, true),
    REX_RESOLVE_SHADER(kResolveFull8BPPScaledCS, true),
    REX_RESOLVE_SHADER(kResolveFull16BPPCS, true),
    REX_RESOLVE_SHADER(kResolveFull16BPPScaledCS, true),
    REX_RESOLVE_SHADER(kResolveFull32BPPCS, true),
    REX_RESOLVE_SHADER(kResolveFull32BPPScaledCS, true),
    REX_RESOLVE_SHADER(kResolveFull64BPPCS, true),
    REX_RESOLVE_SHADER(kResolveFull64BPPScaledCS, true),
    REX_RESOLVE_SHADER(kResolveFull128BPPCS, true),
    REX_RESOLVE_SHADER(kResolveFull128BPPScaledCS, true),
    REX_RESOLVE_SHADER(kResolveFast32BPP1x2xMSAACS, false),
    REX_RESOLVE_SHADER(kResolveFast64BPP4xMSAAScaledCS, false),
};
#undef REX_RESOLVE_SHADER

REX_TEST_CASE("The full resolve shaders take the s5.10 unpack scale from one constant",
              "[gpu][vulkan][fixed16_edram]") {
  using rex::gpu::vulkan::kResolveFixed16UnpackScale;
  using rex::gpu::vulkan::kResolveFixed16UnpackScaleS5Point10;
  using rex::gpu::vulkan::PatchResolveFixed16UnpackScale;
  for (const ResolveShader& shader : kResolveShaders) {
    CAPTURE(shader.name);
    std::vector<u32> words(shader.words.begin(), shader.words.end());
    REQUIRE(CountConstants(words, Bits(kResolveFixed16UnpackScale)) == (shader.full ? 1 : 0));
    const u32 old_s5_10_count = CountConstants(words, Bits(kResolveFixed16UnpackScaleS5Point10));
    CHECK(PatchResolveFixed16UnpackScale(words) == (shader.full ? 1 : 0));
    CHECK(CountConstants(words, Bits(kResolveFixed16UnpackScale)) == 0);
    CHECK(CountConstants(words, Bits(kResolveFixed16UnpackScaleS5Point10)) ==
          old_s5_10_count + (shader.full ? 1 : 0));
    // Only that word changes.
    u32 changed_words = 0;
    for (size_t i = 0; i < words.size(); ++i) {
      changed_words += words[i] != shader.words[i];
    }
    CHECK(changed_words == (shader.full ? 1 : 0));
  }
}

REX_TEST_CASE("The resolve patch replaces only 32-bit float constants",
              "[gpu][vulkan][fixed16_edram]") {
  // A header, a 32-bit uint type and constant, and a 32-bit float type and constant.
  const u32 scale_bits = Bits(rex::gpu::vulkan::kResolveFixed16UnpackScale);
  std::vector<u32> words = {
      0x07230203,
      0x00010000,
      0,
      10,
      0,
      (4 << 16) | spv::OpTypeInt,
      1,
      32,
      0,
      (4 << 16) | spv::OpConstant,
      1,
      2,
      scale_bits,
      (3 << 16) | spv::OpTypeFloat,
      3,
      32,
      (4 << 16) | spv::OpConstant,
      3,
      4,
      scale_bits,
  };
  CHECK(rex::gpu::vulkan::PatchResolveFixed16UnpackScale(words) == 1);
  CHECK(words[12] == scale_bits);
  CHECK(words[19] == Bits(rex::gpu::vulkan::kResolveFixed16UnpackScaleS5Point10));
}

}  // namespace
