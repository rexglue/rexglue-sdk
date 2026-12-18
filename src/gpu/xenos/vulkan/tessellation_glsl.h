/**
 * @file        gpu/xenos/vulkan/tessellation_glsl.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include "gpu/xenos/pipeline/shader/shader.h"
#include <rex/xenos/state.h>

namespace rex::gpu::vulkan {

constexpr bool IsLineDomainHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainCPIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainPatchIndexed;
}

constexpr bool IsTriangleDomainHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainCPIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed;
}

constexpr bool IsQuadDomainHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kQuadDomainCPIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kQuadDomainPatchIndexed;
}

constexpr bool IsPatchIndexedHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainPatchIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kQuadDomainPatchIndexed;
}

/**
 * Returns the control points of a host patch, read from the guest indices: the vertices of a
 * primitive, the index of a patch, or the edge factors of an adaptive patch.
 *
 * @return 0 when the domain is not drawn with the mode.
 */
constexpr u32 GetTessellationInputControlPointCount(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  switch (tessellation_mode) {
    case xenos::TessellationMode::kDiscrete:
    case xenos::TessellationMode::kContinuous:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainCPIndexed:
          return 2;
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kTriangleDomainCPIndexed:
          return 3;
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
          return 4;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 1;
        default:
          return 0;
      }
    case xenos::TessellationMode::kAdaptive:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 3;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 4;
        default:
          return 0;
      }
    default:
      return 0;
  }
}

/**
 * Returns the control points the tessellation control shader writes per patch.
 *
 * @return 0 when the domain is not drawn with the mode.
 */
constexpr u32 GetTessellationOutputControlPointCount(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  u32 input_control_points =
      GetTessellationInputControlPointCount(host_vertex_shader_type, tessellation_mode);
  if (!input_control_points) {
    return 0;
  }
  if (tessellation_mode == xenos::TessellationMode::kAdaptive ||
      IsPatchIndexedHostVertexShaderType(host_vertex_shader_type)) {
    return 1;
  }
  return input_control_points;
}

// Guest index endian swap, shared by the GLSL helper (stringized) and the C++ reference below.
// 8-in-16 for 8-in-16 and 8-in-32, 16-in-32 for 8-in-32 and 16-in-32.
#define REXGPU_TESSELLATION_ENDIAN_SWAP_32_BODY                            \
  if (endian == 1u || endian == 2u) {                                      \
    value = ((value << 8u) & 0xFF00FF00u) | ((value >> 8u) & 0x00FF00FFu); \
  }                                                                        \
  if (endian == 2u || endian == 3u) {                                      \
    value = (value << 16u) | (value >> 16u);                               \
  }                                                                        \
  return value;

/**
 * C++ form of the swap the tessellation vertex shaders apply to the raw guest index.
 */
// clang-format off
constexpr u32 TessellationEndianSwap32(u32 value, u32 endian) {
  REXGPU_TESSELLATION_ENDIAN_SWAP_32_BODY
}
// clang-format on

/**
 * Returns the GLSL function uint xe_endian_swap_32(uint value, uint endian).
 */
std::string GetTessellationEndianSwapGLSL();

/**
 * @return The GLSL source.
 */
std::string GetTessellationSystemConstantsBlockGLSL();

/**
 * Returns the vertex shader that passes the endian swapped, biased and clamped control point index.
 */
std::string GetTessellationIndexedVertexShaderGLSL();

/**
 * Returns the vertex shader that passes the endian swapped float edge factor plus 1, clamped.
 */
std::string GetTessellationAdaptiveVertexShaderGLSL();

/**
 * @param input_control_points Control points the shader reads per patch.
 * @param output_control_points Control points the shader writes per patch.
 * @return The GLSL source.
 */
std::string GetTessellationControlShaderGLSL(Shader::HostVertexShaderType host_vertex_shader_type,
                                             xenos::TessellationMode tessellation_mode,
                                             u32 input_control_points, u32 output_control_points);

}  // namespace rex::gpu::vulkan
