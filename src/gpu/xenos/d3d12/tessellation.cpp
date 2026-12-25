/**
 * @file        gpu/xenos/d3d12/tessellation.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xenos/d3d12/tessellation.h"

namespace rex::gpu::d3d12 {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/adaptive_line_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/adaptive_quad_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/adaptive_triangle_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_line_1cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_line_2cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_quad_1cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_quad_4cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_triangle_1cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_triangle_3cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_line_1cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_line_2cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_quad_1cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_quad_4cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_triangle_1cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_triangle_3cp_hs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/tessellation_adaptive_vs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/tessellation_indexed_vs.h"
}  // namespace shaders

namespace {

template <size_t Size>
D3D12_SHADER_BYTECODE Bytecode(const BYTE (&shader)[Size]) {
  return {shader, Size};
}

}  // namespace

D3D12_SHADER_BYTECODE GetTessellationVertexShader(xenos::TessellationMode tessellation_mode) {
  return tessellation_mode == xenos::TessellationMode::kAdaptive
             ? Bytecode(shaders::kTessellationAdaptiveVS)
             : Bytecode(shaders::kTessellationIndexedVS);
}

D3D12_SHADER_BYTECODE GetTessellationHullShader(
    xenos::TessellationMode tessellation_mode,
    Shader::HostVertexShaderType host_vertex_shader_type) {
  switch (tessellation_mode) {
    case xenos::TessellationMode::kDiscrete:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainCPIndexed:
          return Bytecode(shaders::kDiscreteLine2CPHS);
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return Bytecode(shaders::kDiscreteLine1CPHS);
        case Shader::HostVertexShaderType::kTriangleDomainCPIndexed:
          return Bytecode(shaders::kDiscreteTriangle3CPHS);
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return Bytecode(shaders::kDiscreteTriangle1CPHS);
        case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
          return Bytecode(shaders::kDiscreteQuad4CPHS);
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return Bytecode(shaders::kDiscreteQuad1CPHS);
        default:
          return {};
      }
    case xenos::TessellationMode::kContinuous:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainCPIndexed:
          return Bytecode(shaders::kContinuousLine2CPHS);
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return Bytecode(shaders::kContinuousLine1CPHS);
        case Shader::HostVertexShaderType::kTriangleDomainCPIndexed:
          return Bytecode(shaders::kContinuousTriangle3CPHS);
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return Bytecode(shaders::kContinuousTriangle1CPHS);
        case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
          return Bytecode(shaders::kContinuousQuad4CPHS);
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return Bytecode(shaders::kContinuousQuad1CPHS);
        default:
          return {};
      }
    case xenos::TessellationMode::kAdaptive:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
          return Bytecode(shaders::kAdaptiveLineHS);
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return Bytecode(shaders::kAdaptiveTriangleHS);
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return Bytecode(shaders::kAdaptiveQuadHS);
        default:
          return {};
      }
    default:
      return {};
  }
}

D3D_PRIMITIVE_TOPOLOGY GetTessellationPatchTopology(xenos::PrimitiveType host_primitive_type,
                                                    xenos::TessellationMode tessellation_mode) {
  const bool adaptive = tessellation_mode == xenos::TessellationMode::kAdaptive;
  switch (host_primitive_type) {
    case xenos::PrimitiveType::kLineList:
      return D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST;
    case xenos::PrimitiveType::kTriangleList:
      return D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
    case xenos::PrimitiveType::kQuadList:
      return D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST;
    case xenos::PrimitiveType::kLinePatch:
      return D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
    case xenos::PrimitiveType::kTrianglePatch:
      return adaptive ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
                      : D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
    case xenos::PrimitiveType::kQuadPatch:
      return adaptive ? D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST
                      : D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
    default:
      return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  }
}

}  // namespace rex::gpu::d3d12
