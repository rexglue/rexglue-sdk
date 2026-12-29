/**
 * @file        shadergen/shadergen_shared.h
 * @brief       Writes the HLSL include and the C++ header of the shared constant block
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/result.h>

#include "shadergen/shader_binding_layout.h"

namespace rexglue::cli {

/** The name of the C++ header that holds the shared constant struct, beside the shader cache. */
inline constexpr const char* kSharedConstantsHeaderFileName = "shared_constants.h";

/**
 * Renders the HLSL include of the shared constant table. For Vulkan it holds one define for each
 * entry that loads the value through the push constant address, and for Direct3D 12 a macro that
 * lists the members of the constant buffer. It also holds the defines that select the vertex
 * formats of the layout.
 *
 * @param layout The layout that holds the table and the vertex formats.
 * @return The text, or an error when the table is not valid.
 */
[[nodiscard]] rex::Result<std::string> RenderSharedConstantsShader(
    const rex::xenos::ShaderBindingLayout& layout);

/**
 * Renders the C++ header of the shared constant table. It holds a struct with each value at its
 * declared offset, and for each vertex input its location and the DXGI_FORMAT and the VkFormat
 * value of the host attribute it reads.
 *
 * @param layout The layout that holds the table and the vertex inputs.
 * @return The text, or an error when the table is not valid.
 */
[[nodiscard]] rex::Result<std::string> RenderSharedConstantsHeader(
    const rex::xenos::ShaderBindingLayout& layout);

}  // namespace rexglue::cli
