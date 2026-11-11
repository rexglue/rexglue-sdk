/**
 * @file        rexglue/command/shadergen_layout.h
 * @brief       Reads the shader binding layout file of the shadergen command
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string_view>

#include <rex/result.h>

#include "xenos/shader/shader_binding_layout.h"

namespace rexglue::cli {

/**
 * Parses the text of a layout file. The result starts from the reference layout and each key in the
 * file replaces the field it names. A `vertex_input` or `interpolator` array replaces the whole
 * table of the reference layout, and each `vertex_input_override` adds an override.
 *
 * @param text The TOML text.
 * @return The layout, or an error that names the key that is wrong.
 */
[[nodiscard]] rex::Result<rex::xenos::ShaderBindingLayout> ParseShaderBindingLayout(
    std::string_view text);

/**
 * Reads and parses a layout file.
 *
 * @param path The path of the TOML file.
 * @return The layout, or an error that names the file and the key that is wrong.
 */
[[nodiscard]] rex::Result<rex::xenos::ShaderBindingLayout> LoadShaderBindingLayout(
    const std::filesystem::path& path);

}  // namespace rexglue::cli
