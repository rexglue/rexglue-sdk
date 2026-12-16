/**
 * @file        tests/unit/gpu/tessellation_glsl_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <format>
#include <string>
#include <vector>

#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/tessellation_glsl.h"
#include <rex/xenos/format.h>

#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

using rex::gpu::Shader;
using rex::gpu::SPIRVShaderTranslator;
using namespace rex::gpu::vulkan;

namespace {
std::string ConstantsLayout() {
  return std::format("layout(set = {}, binding = {}, std140) uniform XeSystemConstants",
                     static_cast<i32>(SPIRVShaderTranslator::kDescriptorSetConstants),
                     static_cast<i32>(SPIRVShaderTranslator::kConstantBufferSystem));
}
}  // namespace

REX_TEST_CASE("the tessellation system constants block binds the constants descriptor set",
              "[gpu][tessellation]") {
  CHECK(GetTessellationSystemConstantsBlockGLSL().find(ConstantsLayout()) != std::string::npos);
}

REX_TEST_CASE("every tessellation helper shader declares the system constants block",
              "[gpu][tessellation]") {
  const std::string block = GetTessellationSystemConstantsBlockGLSL();
  CHECK(GetTessellationIndexedVertexShaderGLSL().find(block) != std::string::npos);
  CHECK(GetTessellationAdaptiveVertexShaderGLSL().find(block) != std::string::npos);
  CHECK(GetTessellationControlShaderGLSL(Shader::HostVertexShaderType::kTriangleDomainCPIndexed,
                                         rex::xenos::TessellationMode::kAdaptive, 3, 3)
            .find(block) != std::string::npos);
}

REX_TEST_CASE("the tessellation endian swap matches the guest swap modes", "[gpu][tessellation]") {
  const u32 values[] = {0x00000000u, 0x11223344u, 0x40800000u,
                        0x3F800000u, 0xFFFFFFFFu, 0x00FF00FFu};
  const rex::xenos::Endian modes[] = {rex::xenos::Endian::kNone, rex::xenos::Endian::k8in16,
                                      rex::xenos::Endian::k8in32, rex::xenos::Endian::k16in32};
  for (u32 value : values) {
    for (rex::xenos::Endian mode : modes) {
      CHECK(TessellationEndianSwap32(value, static_cast<u32>(mode)) ==
            rex::xenos::GPUSwap(value, mode));
    }
  }
}

REX_TEST_CASE("the tessellation endian swap mode 3 swaps the 16 bit halves only",
              "[gpu][tessellation]") {
  CHECK(TessellationEndianSwap32(0x11223344u, 3) == 0x33441122u);
  CHECK(TessellationEndianSwap32(0x11223344u, 2) == 0x44332211u);
  CHECK(TessellationEndianSwap32(0x11223344u, 1) == 0x22114433u);
  CHECK(TessellationEndianSwap32(0x11223344u, 0) == 0x11223344u);
}

REX_TEST_CASE("a guest float edge factor survives the tessellation endian swap as float bits",
              "[gpu][tessellation]") {
  const float factor = 7.5f;
  const u32 bits = std::bit_cast<u32>(factor);
  // 8-in-32 stores the factor big endian, 16-in-32 swaps its halves.
  CHECK(std::bit_cast<float>(TessellationEndianSwap32(
            rex::xenos::GPUSwap(bits, rex::xenos::Endian::k8in32), 2)) == factor);
  CHECK(std::bit_cast<float>(TessellationEndianSwap32(
            rex::xenos::GPUSwap(bits, rex::xenos::Endian::k16in32), 3)) == factor);
  // An integer conversion of the same bits is not the factor.
  CHECK(static_cast<float>(bits) != factor);
}

REX_TEST_CASE("the tessellation endian swap glsl applies 8-in-16 only for modes 1 and 2",
              "[gpu][tessellation]") {
  const std::string swap = GetTessellationEndianSwapGLSL();
  CHECK(swap.starts_with("uint xe_endian_swap_32(uint value, uint endian) {"));
  CHECK(swap.find("if (endian == 1u || endian == 2u) { value = ((value << 8u) & 0xFF00FF00u)") !=
        std::string::npos);
  CHECK(
      swap.find("if (endian == 2u || endian == 3u) { value = (value << 16u) | (value >> 16u); }") !=
      std::string::npos);
  CHECK(swap.find("endian == 1u || endian == 2u || endian == 3u") == std::string::npos);
  CHECK(swap.find("return value;") != std::string::npos);
}

REX_TEST_CASE("both tessellation vertex shaders swap the index through the shared helper",
              "[gpu][tessellation]") {
  const std::string swap = GetTessellationEndianSwapGLSL();
  for (const std::string& source :
       {GetTessellationIndexedVertexShaderGLSL(), GetTessellationAdaptiveVertexShaderGLSL()}) {
    CHECK(source.find(swap) != std::string::npos);
    CHECK(source.find("xe_endian_swap_32(uint(gl_VertexIndex),") != std::string::npos);
    CHECK(source.find("endian == 1u || endian == 2u || endian == 3u") == std::string::npos);
  }
}

REX_TEST_CASE("the adaptive tessellation vertex shader reads the edge factor as float bits",
              "[gpu][tessellation]") {
  const std::string adaptive = GetTessellationAdaptiveVertexShaderGLSL();
  CHECK(adaptive.find("uintBitsToFloat(value) + 1.0") != std::string::npos);
  CHECK(adaptive.find("float(value)") == std::string::npos);
  // NaN clamps to the minimum before max and min, as on Direct3D 12.
  const size_t nan_check = adaptive.find(
      "if (isnan(tessellation_factor)) {\n"
      "    tessellation_factor = xe_system_cbuffer.xe_tessellation_factor_range_min;");
  CHECK(nan_check != std::string::npos);
  CHECK(nan_check < adaptive.find("tessellation_factor = max("));
  // The indexed shader still converts an integer control point index.
  CHECK(GetTessellationIndexedVertexShaderGLSL().find("xe_out_value = float(value);") !=
        std::string::npos);
}

REX_TEST_CASE("the adaptive tessellation vertex shader decodes 24 bit factors behind a system flag",
              "[gpu][tessellation]") {
  CHECK(GetTessellationSystemConstantsBlockGLSL().find("layout(offset = 0) uint xe_flags;") !=
        std::string::npos);
  const std::string adaptive = GetTessellationAdaptiveVertexShaderGLSL();
  CHECK(adaptive.find(std::format(
            "if ((xe_system_cbuffer.xe_flags & {}u) != 0u) {{",
            static_cast<u32>(SPIRVShaderTranslator::kSysFlagTessellationFactors24Bit))) !=
        std::string::npos);
  CHECK(adaptive.find("value = uint(gl_VertexIndex) << 8u;") != std::string::npos);
  // The flag must not overlap the flags the translated shaders use.
  CHECK(SPIRVShaderTranslator::kSysFlagTessellationFactors24Bit ==
        (1u << (SPIRVShaderTranslator::kSysFlagCount - 1)));
}

namespace {

// The spacing execution modes (SpacingEqual 1 to SpacingFractionalOdd 3) of a SPIR-V module.
std::vector<u32> GetSpirvSpacingModes(const std::vector<u32>& words) {
  std::vector<u32> modes;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    // OpExecutionMode.
    if ((words[i] & 0xFFFFu) == 16 && word_count >= 3 && words[i + 2] >= 1 && words[i + 2] <= 3) {
      modes.push_back(words[i + 2]);
    }
    i += word_count;
  }
  return modes;
}

std::vector<u32> TranslateDomainShaderSpacing(Shader::HostVertexShaderType host_vertex_shader_type,
                                              rex::xenos::TessellationMode tessellation_mode) {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [&](SPIRVShaderTranslator::Modification& modification) {
    modification.vertex.host_vertex_shader_type = host_vertex_shader_type;
    modification.vertex.tessellation_mode = static_cast<u32>(tessellation_mode);
  };
  return GetSpirvSpacingModes(
      rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(4, 1), options));
}

}  // namespace

REX_TEST_CASE("the vulkan domain shader spacing follows the guest tessellation mode",
              "[gpu][tessellation]") {
  using HostType = Shader::HostVertexShaderType;
  using rex::xenos::TessellationMode;
  constexpr u32 kSpacingEqual = 1;
  constexpr u32 kSpacingFractionalEven = 2;
  for (HostType type : {HostType::kTriangleDomainCPIndexed, HostType::kTriangleDomainPatchIndexed,
                        HostType::kQuadDomainCPIndexed, HostType::kQuadDomainPatchIndexed}) {
    CAPTURE(static_cast<int>(type));
    // Discrete is integer spacing of a whole factor, continuous adds segments in even pairs.
    CHECK(TranslateDomainShaderSpacing(type, TessellationMode::kDiscrete) ==
          std::vector<u32>{kSpacingEqual});
    CHECK(TranslateDomainShaderSpacing(type, TessellationMode::kContinuous) ==
          std::vector<u32>{kSpacingFractionalEven});
  }
  for (HostType type : {HostType::kTriangleDomainPatchIndexed, HostType::kQuadDomainPatchIndexed}) {
    CAPTURE(static_cast<int>(type));
    CHECK(TranslateDomainShaderSpacing(type, TessellationMode::kAdaptive) ==
          std::vector<u32>{kSpacingFractionalEven});
  }
}

REX_TEST_CASE("the discrete and continuous control shaders use the factor range maximum",
              "[gpu][tessellation]") {
  using rex::xenos::TessellationMode;
  for (TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<int>(mode));
    const std::string triangle = GetTessellationControlShaderGLSL(
        Shader::HostVertexShaderType::kTriangleDomainCPIndexed, mode, 3, 3);
    CHECK(triangle.find("float tessellation_factor = "
                        "xe_system_cbuffer.xe_tessellation_factor_range_max;") !=
          std::string::npos);
    CHECK(triangle.find("gl_TessLevelInner[0] = tessellation_factor;") != std::string::npos);
    // The host tessellates a quad for the even grid of a triangle.
    CHECK((triangle.find("gl_TessLevelInner[1] = tessellation_factor_along_rows;") !=
           std::string::npos) == (mode == TessellationMode::kDiscrete));
    const std::string quad = GetTessellationControlShaderGLSL(
        Shader::HostVertexShaderType::kQuadDomainCPIndexed, mode, 4, 4);
    CHECK(quad.find("gl_TessLevelOuter[3] = tessellation_factor;") != std::string::npos);
    CHECK(quad.find("gl_TessLevelInner[1] = tessellation_factor;") != std::string::npos);
    // Spacing is declared by the domain shader only.
    CHECK(triangle.find("equal_spacing") == std::string::npos);
    CHECK(triangle.find("fractional_even_spacing") == std::string::npos);
  }
}

REX_TEST_CASE("tessellation patches take the control points the guest indices hold",
              "[gpu][tessellation]") {
  using HostType = Shader::HostVertexShaderType;
  using rex::xenos::TessellationMode;
  for (TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<int>(mode));
    CHECK(GetTessellationInputControlPointCount(HostType::kTriangleDomainCPIndexed, mode) == 3);
    CHECK(GetTessellationOutputControlPointCount(HostType::kTriangleDomainCPIndexed, mode) == 3);
    CHECK(GetTessellationInputControlPointCount(HostType::kQuadDomainCPIndexed, mode) == 4);
    CHECK(GetTessellationOutputControlPointCount(HostType::kQuadDomainCPIndexed, mode) == 4);
    // A patch is drawn from its index alone.
    for (HostType type :
         {HostType::kTriangleDomainPatchIndexed, HostType::kQuadDomainPatchIndexed}) {
      CAPTURE(static_cast<int>(type));
      CHECK(GetTessellationInputControlPointCount(type, mode) == 1);
      CHECK(GetTessellationOutputControlPointCount(type, mode) == 1);
    }
  }
  // An adaptive patch reads the factor of each edge.
  CHECK(GetTessellationInputControlPointCount(HostType::kTriangleDomainPatchIndexed,
                                              TessellationMode::kAdaptive) == 3);
  CHECK(GetTessellationOutputControlPointCount(HostType::kTriangleDomainPatchIndexed,
                                               TessellationMode::kAdaptive) == 1);
  CHECK(GetTessellationInputControlPointCount(HostType::kQuadDomainPatchIndexed,
                                              TessellationMode::kAdaptive) == 4);
  CHECK(GetTessellationOutputControlPointCount(HostType::kQuadDomainPatchIndexed,
                                               TessellationMode::kAdaptive) == 1);
  for (HostType type :
       {HostType::kTriangleDomainCPIndexed, HostType::kQuadDomainCPIndexed, HostType::kVertex}) {
    CAPTURE(static_cast<int>(type));
    CHECK(GetTessellationInputControlPointCount(type, TessellationMode::kAdaptive) == 0);
    CHECK(GetTessellationOutputControlPointCount(type, TessellationMode::kAdaptive) == 0);
  }
  CHECK(GetTessellationInputControlPointCount(HostType::kVertex, TessellationMode::kDiscrete) == 0);
  CHECK(GetTessellationOutputControlPointCount(HostType::kVertex, TessellationMode::kDiscrete) ==
        0);
}
