/**
 * @file        tests/unit/gpu/line_tessellation_test.cpp
 * @brief       Isoline control shaders and line domain shaders of tessellated lines on Vulkan.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/tessellation_glsl.h"

#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using HostType = rex::gpu::Shader::HostVertexShaderType;
using rex::gpu::SPIRVShaderTranslator;
using rex::gpu::vulkan::GetTessellationControlShaderGLSL;
using rex::gpu::vulkan::GetTessellationInputControlPointCount;
using rex::gpu::vulkan::GetTessellationOutputControlPointCount;
using rex::xenos::TessellationMode;

bool Contains(const std::string& source, const std::string& text) {
  return source.find(text) != std::string::npos;
}

std::string LineControlShader(HostType type, TessellationMode mode) {
  return GetTessellationControlShaderGLSL(type, mode,
                                          GetTessellationInputControlPointCount(type, mode),
                                          GetTessellationOutputControlPointCount(type, mode));
}

/** Where a register component is first set from: an input variable component, or a constant. */
struct RegisterSource {
  /** Empty for a constant. */
  std::string variable;
  /** The component of the variable, or the bits of the constant. */
  u32 value = 0;
  bool operator==(const RegisterSource&) const = default;
};

std::string NameString(const std::vector<u32>& words, size_t first, size_t end) {
  std::string name;
  for (size_t i = first; i < end; ++i) {
    for (u32 byte = 0; byte < 4; ++byte) {
      const char c = static_cast<char>((words[i] >> (byte * 8)) & 0xFF);
      if (!c) {
        return name;
      }
      name.push_back(c);
    }
  }
  return name;
}

/** The first value stored to each component of r0, keyed by the component. */
std::map<u32, RegisterSource> GetFirstRegister0Stores(const std::vector<u32>& words) {
  std::unordered_map<u32, std::string> names;
  std::unordered_map<u32, u32> constants;
  std::unordered_map<u32, std::vector<u32>> access_chains;
  std::unordered_map<u32, u32> loads;
  std::unordered_map<u32, std::pair<u32, u32>> extracts;
  std::map<u32, RegisterSource> stores;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    const u32 count = words[i] >> 16;
    switch (op) {
      case spv::OpName:
        names[words[i + 1]] = NameString(words, i + 2, i + count);
        break;
      case spv::OpConstant:
        if (count == 4) {
          constants[words[i + 2]] = words[i + 3];
        }
        break;
      case spv::OpAccessChain:
        access_chains[words[i + 2]].assign(words.begin() + static_cast<std::ptrdiff_t>(i + 3),
                                           words.begin() + static_cast<std::ptrdiff_t>(i + count));
        break;
      case spv::OpLoad:
        loads[words[i + 2]] = words[i + 3];
        break;
      case spv::OpCompositeExtract:
        if (count == 5) {
          extracts[words[i + 2]] = {words[i + 3], words[i + 4]};
        }
        break;
      case spv::OpStore: {
        // Component stores index the registers by register and component.
        const auto chain = access_chains.find(words[i + 1]);
        if (chain == access_chains.end() || chain->second.size() != 3 ||
            names[chain->second[0]] != "xe_var_registers" ||
            !constants.contains(chain->second[1]) || constants[chain->second[1]] != 0 ||
            !constants.contains(chain->second[2])) {
          break;
        }
        RegisterSource source{"unknown", 0};
        const u32 value = words[i + 2];
        if (constants.contains(value)) {
          source = {"", constants[value]};
        } else if (const auto extract = extracts.find(value); extract != extracts.end()) {
          if (const auto load = loads.find(extract->second.first); load != loads.end()) {
            source = {names[load->second], extract->second.second};
          }
        }
        stores.emplace(constants[chain->second[2]], source);
        break;
      }
      default:
        break;
    }
  }
  return stores;
}

/** The OpExecutionMode modes of a module. */
std::vector<u32> GetExecutionModes(const std::vector<u32>& words) {
  std::vector<u32> modes;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpExecutionMode && (words[i] >> 16) >= 3) {
      modes.push_back(words[i + 2]);
    }
  }
  return modes;
}

std::vector<u32> TranslateLineDomainShader(HostType type, TessellationMode mode) {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [&](SPIRVShaderTranslator::Modification& modification) {
    modification.vertex.host_vertex_shader_type = type;
    modification.vertex.tessellation_mode = static_cast<u32>(mode);
  };
  return rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(4, 1), options);
}

}  // namespace

REX_TEST_CASE("a tessellated line takes its two vertices and a line patch its index",
              "[gpu][tessellation]") {
  for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<u32>(mode));
    CHECK(GetTessellationInputControlPointCount(HostType::kLineDomainCPIndexed, mode) == 2);
    CHECK(GetTessellationOutputControlPointCount(HostType::kLineDomainCPIndexed, mode) == 2);
    CHECK(GetTessellationInputControlPointCount(HostType::kLineDomainPatchIndexed, mode) == 1);
    CHECK(GetTessellationOutputControlPointCount(HostType::kLineDomainPatchIndexed, mode) == 1);
  }
  // An adaptive line patch reads one factor, for its only edge.
  CHECK(GetTessellationInputControlPointCount(HostType::kLineDomainPatchIndexed,
                                              TessellationMode::kAdaptive) == 1);
  CHECK(GetTessellationOutputControlPointCount(HostType::kLineDomainPatchIndexed,
                                               TessellationMode::kAdaptive) == 1);
  CHECK(GetTessellationInputControlPointCount(HostType::kLineDomainCPIndexed,
                                              TessellationMode::kAdaptive) == 0);
  CHECK(GetTessellationOutputControlPointCount(HostType::kLineDomainCPIndexed,
                                               TessellationMode::kAdaptive) == 0);
}

REX_TEST_CASE("the line control shaders draw one isoline of the tessellation factor",
              "[gpu][tessellation]") {
  constexpr const char* kOneIsolineOfTheFactor =
      "  gl_TessLevelOuter[0] = 1.0;\n"
      "  gl_TessLevelOuter[1] = tessellation_factor;\n"
      "\n"
      "  xe_out_patch_control_point_indices = patch_control_point_indices;\n";
  for (const TessellationMode mode : {TessellationMode::kDiscrete, TessellationMode::kContinuous}) {
    CAPTURE(static_cast<u32>(mode));
    const std::string line = LineControlShader(HostType::kLineDomainCPIndexed, mode);
    CHECK(Contains(line, "layout(vertices = 2) out;\n"));
    CHECK(Contains(line,
                   "  patch_control_point_indices.x = xe_input_value[0];\n"
                   "  patch_control_point_indices.y = xe_input_value[1];\n"
                   "\n"
                   "  float tessellation_factor = "
                   "xe_system_cbuffer.xe_tessellation_factor_range_max;\n"));
    CHECK(Contains(line, kOneIsolineOfTheFactor));
    CHECK_FALSE(Contains(line, "patch_control_point_indices.z"));
    CHECK_FALSE(Contains(line, "gl_TessLevelInner"));

    const std::string patch = LineControlShader(HostType::kLineDomainPatchIndexed, mode);
    CHECK(Contains(patch, "layout(vertices = 1) out;\n"));
    CHECK(Contains(patch,
                   "  patch_control_point_indices.x = xe_input_value[0];\n"
                   "\n"
                   "  float tessellation_factor = "
                   "xe_system_cbuffer.xe_tessellation_factor_range_max;\n"));
    CHECK(Contains(patch, kOneIsolineOfTheFactor));
    CHECK_FALSE(Contains(patch, "patch_control_point_indices.y"));
    CHECK_FALSE(Contains(patch, "gl_TessLevelInner"));
  }

  // The adaptive patch index comes from the primitive, its factor from the index buffer.
  const std::string adaptive =
      LineControlShader(HostType::kLineDomainPatchIndexed, TessellationMode::kAdaptive);
  CHECK(Contains(adaptive, "layout(vertices = 1) out;\n"));
  CHECK(Contains(adaptive, "  patch_control_point_indices.x = float(patch_index);\n"));
  CHECK(Contains(adaptive,
                 "  gl_TessLevelOuter[0] = 1.0;\n"
                 "  gl_TessLevelOuter[1] = xe_input_value[0];\n"
                 "\n"
                 "  xe_out_patch_control_point_indices = patch_control_point_indices;\n"));
  CHECK_FALSE(Contains(adaptive, "xe_input_value[1]"));
  CHECK_FALSE(Contains(adaptive, "gl_TessLevelInner"));
}

REX_TEST_CASE("the line domain shaders are isolines spaced by the tessellation mode",
              "[gpu][tessellation]") {
  constexpr u32 kSpacingEqual = 1;
  constexpr u32 kSpacingFractionalEven = 2;
  constexpr u32 kSpacingFractionalOdd = 3;
  constexpr u32 kTriangles = 22;
  constexpr u32 kQuads = 24;
  constexpr u32 kIsolines = 25;
  struct Case {
    HostType type;
    TessellationMode mode;
    u32 spacing;
  };
  for (const Case& c :
       {Case{HostType::kLineDomainCPIndexed, TessellationMode::kDiscrete, kSpacingEqual},
        Case{HostType::kLineDomainCPIndexed, TessellationMode::kContinuous, kSpacingFractionalEven},
        Case{HostType::kLineDomainPatchIndexed, TessellationMode::kDiscrete, kSpacingEqual},
        Case{HostType::kLineDomainPatchIndexed, TessellationMode::kContinuous,
             kSpacingFractionalEven},
        Case{HostType::kLineDomainPatchIndexed, TessellationMode::kAdaptive,
             kSpacingFractionalEven}}) {
    CAPTURE(static_cast<u32>(c.type), static_cast<u32>(c.mode));
    const std::vector<u32> modes = GetExecutionModes(TranslateLineDomainShader(c.type, c.mode));
    CHECK(std::ranges::count(modes, kIsolines) == 1);
    CHECK(std::ranges::count(modes, c.spacing) == 1);
    for (const u32 other :
         {kTriangles, kQuads, kSpacingEqual, kSpacingFractionalEven, kSpacingFractionalOdd}) {
      if (other != c.spacing) {
        CHECK(std::ranges::count(modes, other) == 0);
      }
    }
  }
}

REX_TEST_CASE("the line domain shaders start with u and the line or patch indices in r0",
              "[gpu][tessellation]") {
  const RegisterSource u{"gl_TessCoord", 0};
  const auto index = [](u32 component) {
    return RegisterSource{"xe_in_patch_control_point_indices", component};
  };
  // r0 is (u, i0, i1) for lines, and (u, q, i0) for line patches, with q 0 for the vertex order.
  CHECK(GetFirstRegister0Stores(TranslateLineDomainShader(HostType::kLineDomainCPIndexed,
                                                          TessellationMode::kDiscrete)) ==
        std::map<u32, RegisterSource>{{0, u}, {1, index(0)}, {2, index(1)}});
  CHECK(GetFirstRegister0Stores(TranslateLineDomainShader(HostType::kLineDomainPatchIndexed,
                                                          TessellationMode::kAdaptive)) ==
        std::map<u32, RegisterSource>{{0, u}, {1, RegisterSource{"", 0}}, {2, index(0)}});
  // In continuous mode, u is the place from the nearer end and the vertices are in its order.
  const auto line = GetFirstRegister0Stores(
      TranslateLineDomainShader(HostType::kLineDomainCPIndexed, TessellationMode::kContinuous));
  const RegisterSource computed{"unknown", 0};
  CHECK(line == std::map<u32, RegisterSource>{{0, computed}, {1, computed}, {2, computed}});
  const auto patch = GetFirstRegister0Stores(
      TranslateLineDomainShader(HostType::kLineDomainPatchIndexed, TessellationMode::kContinuous));
  CHECK(patch == std::map<u32, RegisterSource>{{0, computed}, {1, computed}, {2, index(0)}});
}
