/**
 * @file        rexglue/command/shadergen_cache.h
 * @brief       Writes the C++ source that holds the compiled shaders of a project
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <vector>

#include "shadergen_build.h"

namespace rexglue::cli {

/** The name of the file that holds the shader cache. */
inline constexpr const char* kShaderCacheFileName = "shader_cache.cpp";

/**
 * Renders the C++ source that defines the shader cache of `rex/xenos/shader_cache.h`.
 *
 * The entries are sorted by hash, and the objects follow each other in that order, each at an
 * offset that is a multiple of 4. The same shaders always give the same text.
 *
 * @param shaders The compiled shaders.
 * @param targets The targets the shaders were built for. A target that was not built gets no bytes.
 * @return The text of the file.
 */
[[nodiscard]] std::string RenderShaderCache(const std::vector<CompiledShader>& shaders,
                                            const std::vector<ShaderTarget>& targets);

}  // namespace rexglue::cli
