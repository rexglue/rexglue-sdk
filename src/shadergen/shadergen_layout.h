/**
 * @file        shadergen/shadergen_layout.h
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
#include <string>
#include <string_view>
#include <vector>

#include <rex/result.h>

#include "shadergen/shader_binding_layout.h"

namespace rexglue::cli {

/**
 * Parses the text of a layout file. The result starts from the layout the `base` key names, the
 * reference layout by default, and each key in the file replaces the field it names. An
 * `interpolator` array replaces the whole table, and each `vertex_input_override` adds an override.
 * With the reference layout a `vertex_input` or `shared_constant` array replaces the whole table.
 * With the XD3D layout a `shared_constant` array adds to the table and cannot repeat a name of it,
 * and a `vertex_input` entry replaces the one at its location.
 *
 * @param text The TOML text.
 * @param has_xd3d_driver True when the program lists rexgpu-xd3d. The XD3D layout is then the
 *        default, and the `base` key cannot name the reference layout.
 * @return The layout, or an error that names the key that is wrong.
 */
[[nodiscard]] rex::Result<rex::xenos::ShaderBindingLayout> ParseShaderBindingLayout(
    std::string_view text, bool has_xd3d_driver = false);

/**
 * Reads and parses a layout file.
 *
 * @param path The path of the TOML file.
 * @param has_xd3d_driver As in ParseShaderBindingLayout.
 * @return The layout, or an error that names the file and the key that is wrong.
 */
[[nodiscard]] rex::Result<rex::xenos::ShaderBindingLayout> LoadShaderBindingLayout(
    const std::filesystem::path& path, bool has_xd3d_driver = false);

/**
 * Returns the names of the keys at the top level of the layout file, in the order the template
 * writes them. The parser and the template read the same table of keys.
 */
[[nodiscard]] std::vector<std::string> GetShaderBindingLayoutKeyNames();

/**
 * Returns a layout file that holds every key at its reference value, each with a one line comment
 * on what it does and which placeholders its expression takes. The `[[vertex_input]]` table of the
 * reference layout and the tables that are empty in the reference layout are examples in comments.
 */
[[nodiscard]] std::string MakeShaderBindingLayoutTemplate();

/**
 * Writes the template to a file.
 *
 * @param path The file to write.
 * @param force Overwrites a file that exists. Without it an existing file is an error.
 * @return Nothing, or an error that names the file.
 */
[[nodiscard]] rex::Result<void> WriteShaderBindingLayoutTemplate(const std::filesystem::path& path,
                                                                 bool force);

}  // namespace rexglue::cli
