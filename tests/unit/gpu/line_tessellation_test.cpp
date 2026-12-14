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

#include <string>

#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/vulkan/tessellation_glsl.h"

namespace {

using HostType = rex::gpu::Shader::HostVertexShaderType;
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
