#include "gpu/xenos/vulkan/tessellation_glsl.h"

#include <cstddef>
#include <format>

#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/primitive_processor.h"

namespace rex::gpu::vulkan {

#define REXGPU_TESSELLATION_STRINGIZE_IMPL(...) #__VA_ARGS__
#define REXGPU_TESSELLATION_STRINGIZE(...) REXGPU_TESSELLATION_STRINGIZE_IMPL(__VA_ARGS__)

std::string GetTessellationEndianSwapGLSL() {
  std::string source = "uint xe_endian_swap_32(uint value, uint endian) {\n  ";
  source += REXGPU_TESSELLATION_STRINGIZE(REXGPU_TESSELLATION_ENDIAN_SWAP_32_BODY);
  source += "\n}\n";
  return source;
}

std::string GetTessellationSystemConstantsBlockGLSL() {
  std::string source;
  source += std::format("layout(set = {}, binding = {}, std140) uniform XeSystemConstants {{\n",
                        static_cast<i32>(SPIRVShaderTranslator::kDescriptorSetConstants),
                        static_cast<i32>(SPIRVShaderTranslator::kConstantBufferSystem));
  source += std::format("  layout(offset = {}) uint xe_flags;\n",
                        offsetof(SPIRVShaderTranslator::SystemConstants, flags));
  source += std::format("  layout(offset = {}) uint xe_vertex_index_endian;\n",
                        offsetof(SPIRVShaderTranslator::SystemConstants, vertex_index_endian));
  source += std::format("  layout(offset = {}) int xe_vertex_base_index;\n",
                        offsetof(SPIRVShaderTranslator::SystemConstants, vertex_base_index));
  source += std::format("  layout(offset = {}) uint xe_vertex_index_min;\n",
                        offsetof(SPIRVShaderTranslator::SystemConstants, vertex_index_min));
  source += std::format("  layout(offset = {}) uint xe_vertex_index_max;\n",
                        offsetof(SPIRVShaderTranslator::SystemConstants, vertex_index_max));
  source +=
      std::format("  layout(offset = {}) float xe_tessellation_factor_range_min;\n",
                  offsetof(SPIRVShaderTranslator::SystemConstants, tessellation_factor_range_min));
  source +=
      std::format("  layout(offset = {}) float xe_tessellation_factor_range_max;\n",
                  offsetof(SPIRVShaderTranslator::SystemConstants, tessellation_factor_range_max));
  source += "} xe_system_cbuffer;\n";
  return source;
}

std::string GetTessellationIndexedVertexShaderGLSL() {
  std::string source;
  source += "#version 450\n";
  source += GetTessellationSystemConstantsBlockGLSL();
  source += GetTessellationEndianSwapGLSL();
  source += R"(
layout(location = 0) out float xe_out_value;

void main() {
  uint value = xe_endian_swap_32(uint(gl_VertexIndex),
                                 xe_system_cbuffer.xe_vertex_index_endian);
  value = uint(int(value) + xe_system_cbuffer.xe_vertex_base_index);
  value &= 0x00FFFFFFu;
  value = max(value, xe_system_cbuffer.xe_vertex_index_min);
  value = min(value, xe_system_cbuffer.xe_vertex_index_max);
  xe_out_value = float(value);
}
)";
  return source;
}

std::string GetTessellationAdaptiveVertexShaderGLSL() {
  std::string source;
  source += "#version 450\n";
  source += GetTessellationSystemConstantsBlockGLSL();
  source += GetTessellationEndianSwapGLSL();
  source += std::format(R"(
layout(location = 0) out float xe_out_value;

void main() {{
  uint value;
  if ((xe_system_cbuffer.xe_flags & {}u) != 0u) {{
    // Swapped on the CPU and shifted right to fit a 24 bit index.
    value = uint(gl_VertexIndex) << {}u;
  }} else {{
    value = xe_endian_swap_32(uint(gl_VertexIndex),
                              xe_system_cbuffer.xe_vertex_index_endian);
  }}
)",
                        static_cast<u32>(SPIRVShaderTranslator::kSysFlagTessellationFactors24Bit),
                        PrimitiveProcessor::kTessellationFactor24BitShift);
  source += R"(  // The guest stores float32 edge factors in a 32 bit index buffer.
  float tessellation_factor = uintBitsToFloat(value) + 1.0;
  // SPIR-V FMax leaves NaN undefined, Direct3D max returns the minimum here.
  if (isnan(tessellation_factor)) {
    tessellation_factor = xe_system_cbuffer.xe_tessellation_factor_range_min;
  }
  tessellation_factor = max(
      tessellation_factor, xe_system_cbuffer.xe_tessellation_factor_range_min);
  tessellation_factor = min(
      tessellation_factor, xe_system_cbuffer.xe_tessellation_factor_range_max);
  xe_out_value = tessellation_factor;
}
)";
  return source;
}

std::string GetTessellationControlShaderGLSL(Shader::HostVertexShaderType host_vertex_shader_type,
                                             xenos::TessellationMode tessellation_mode,
                                             u32 input_control_points, u32 output_control_points) {
  std::string source;
  source += "#version 450\n";
  source += GetTessellationSystemConstantsBlockGLSL();
  source += "layout(location = 0) in float xe_input_value[];\n";
  source += "layout(location = 0) patch out vec4 xe_out_patch_control_point_indices;\n";
  source += std::format("layout(vertices = {}) out;\n", output_control_points);

  source += R"(
void main() {
  gl_out[gl_InvocationID].gl_Position = vec4(0.0);
  if (gl_InvocationID != 0u) {
    return;
  }

  vec4 patch_control_point_indices = vec4(0.0);
)";
  if (tessellation_mode == xenos::TessellationMode::kAdaptive) {
    source += R"(
  uint patch_index = uint(int(gl_PrimitiveID) + xe_system_cbuffer.xe_vertex_base_index);
  patch_index &= 0x00FFFFFFu;
  patch_index = max(patch_index, xe_system_cbuffer.xe_vertex_index_min);
  patch_index = min(patch_index, xe_system_cbuffer.xe_vertex_index_max);
  patch_control_point_indices.x = float(patch_index);
)";
    // A line is one isoline, split by the factor of its only edge.
    if (IsLineDomainHostVertexShaderType(host_vertex_shader_type)) {
      source += R"(
  gl_TessLevelOuter[0] = 1.0;
  gl_TessLevelOuter[1] = xe_input_value[0];
)";
    } else if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type)) {
      source += R"(
  gl_TessLevelOuter[0] = xe_input_value[1];
  gl_TessLevelOuter[1] = xe_input_value[2];
  gl_TessLevelOuter[2] = xe_input_value[0];
  gl_TessLevelInner[0] = min(min(xe_input_value[2], xe_input_value[1]),
                             xe_input_value[0]);
)";
    } else {
      source += R"(
  gl_TessLevelOuter[0] = xe_input_value[3];
  gl_TessLevelOuter[1] = xe_input_value[0];
  gl_TessLevelOuter[2] = xe_input_value[1];
  gl_TessLevelOuter[3] = xe_input_value[2];
  gl_TessLevelInner[0] = min(xe_input_value[2], xe_input_value[0]);
  gl_TessLevelInner[1] = min(xe_input_value[1], xe_input_value[3]);
)";
    }
  } else {
    if (IsPatchIndexedHostVertexShaderType(host_vertex_shader_type)) {
      source += "  patch_control_point_indices.x = xe_input_value[0];\n";
    } else {
      source += "  patch_control_point_indices.x = xe_input_value[0];\n";
      if (input_control_points >= 2) {
        source += "  patch_control_point_indices.y = xe_input_value[1];\n";
      }
      if (input_control_points >= 3) {
        source += "  patch_control_point_indices.z = xe_input_value[2];\n";
      }
      if (input_control_points >= 4) {
        source += "  patch_control_point_indices.w = xe_input_value[3];\n";
      }
    }
    source += R"(
  float tessellation_factor = xe_system_cbuffer.xe_tessellation_factor_range_max;
)";
    if (IsLineDomainHostVertexShaderType(host_vertex_shader_type)) {
      source += R"(
  gl_TessLevelOuter[0] = 1.0;
  gl_TessLevelOuter[1] = tessellation_factor;
)";
    } else if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type) &&
               tessellation_mode == xenos::TessellationMode::kDiscrete) {
      // A quad that the evaluation shader folds into rows of triangles.
      source += R"(
  float tessellation_factor_along_rows = tessellation_factor * 2.0 - 1.0;
  gl_TessLevelOuter[0] = tessellation_factor_along_rows;
  gl_TessLevelOuter[1] = tessellation_factor;
  gl_TessLevelOuter[2] = tessellation_factor_along_rows;
  gl_TessLevelOuter[3] = tessellation_factor;
  gl_TessLevelInner[0] = tessellation_factor;
  gl_TessLevelInner[1] = tessellation_factor_along_rows;
)";
    } else if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type)) {
      source += R"(
  gl_TessLevelOuter[0] = tessellation_factor;
  gl_TessLevelOuter[1] = tessellation_factor;
  gl_TessLevelOuter[2] = tessellation_factor;
  gl_TessLevelInner[0] = tessellation_factor;
)";
    } else {
      source += R"(
  gl_TessLevelOuter[0] = tessellation_factor;
  gl_TessLevelOuter[1] = tessellation_factor;
  gl_TessLevelOuter[2] = tessellation_factor;
  gl_TessLevelOuter[3] = tessellation_factor;
  gl_TessLevelInner[0] = tessellation_factor;
  gl_TessLevelInner[1] = tessellation_factor;
)";
    }
  }
  source += R"(
  xe_out_patch_control_point_indices = patch_control_point_indices;
}
)";
  return source;
}

}  // namespace rex::gpu::vulkan
