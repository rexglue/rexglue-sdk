/**
 * @file        gpu/xenos/d3d12/tessellation.h
 * @brief       Host vertex shaders, hull shaders and patch topologies of tessellated draws.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <d3d12.h>

#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/shader.h"

namespace rex::gpu::d3d12 {

/** Returns the vertex shader passing the guest indices or edge factors to the hull shader. */
D3D12_SHADER_BYTECODE GetTessellationVertexShader(xenos::TessellationMode tessellation_mode);

/**
 * Returns the hull shader of a domain.
 *
 * @return Null bytecode when the domain is not drawn with the mode.
 */
D3D12_SHADER_BYTECODE GetTessellationHullShader(
    xenos::TessellationMode tessellation_mode,
    Shader::HostVertexShaderType host_vertex_shader_type);

/**
 * Returns the topology with the control points read from the guest indices: the vertices of a
 * primitive, the index of a patch, or the edge factors of an adaptive patch.
 *
 * @return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED when the primitive type is not tessellated.
 */
D3D_PRIMITIVE_TOPOLOGY GetTessellationPatchTopology(xenos::PrimitiveType host_primitive_type,
                                                    xenos::TessellationMode tessellation_mode);

}  // namespace rex::gpu::d3d12
