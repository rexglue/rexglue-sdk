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

/** The names of the files that hold the DXIL and the SPIR-V objects, beside the cache source. */
inline constexpr const char* kShaderCacheDXILFileName = "shader_cache_dxil.bin";
inline constexpr const char* kShaderCacheSPIRVFileName = "shader_cache_spirv.bin";

/** The files of a shader cache: the C++ source and the objects of each target it embeds. */
struct ShaderCacheFiles {
  /** The text of `shader_cache.cpp`. */
  std::string source;
  /** The bytes of `shader_cache_dxil.bin`, empty when no DXIL was built. */
  std::vector<rex::u8> dxil;
  /** The bytes of `shader_cache_spirv.bin`, empty when no SPIR-V was built. */
  std::vector<rex::u8> spirv;
};

/**
 * Renders the shader cache of `rex/xenos/shader_cache.h`: a C++ source with the entries, which
 * pulls the objects of each target in from a binary file beside it with `#embed`. The objects
 * stay out of the text, so the source of a large cache compiles in moments.
 *
 * The entries are sorted by hash, and the objects follow each other in that order, each at an
 * offset that is a multiple of 4. The same shaders always give the same files.
 *
 * @param shaders The compiled shaders.
 * @param targets The targets the shaders were built for. A target that was not built gets no bytes.
 * @return The source and the bytes of each object file.
 */
[[nodiscard]] ShaderCacheFiles RenderShaderCache(const std::vector<CompiledShader>& shaders,
                                                 const std::vector<ShaderTarget>& targets);

}  // namespace rexglue::cli
