/**
 * @file        shadergen/shadergen_cache.h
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

#include <rex/result.h>
#include <rex/xenos/shader_cache.h>

#include "shadergen/shader_binding_layout.h"
#include "shadergen_build.h"

namespace rexglue::cli {

/** The name of the file that holds the shader cache. */
inline constexpr const char* kShaderCacheFileName = "shader_cache.cpp";

/**
 * The names of the files that hold the compressed DXIL objects, SPIR-V objects and Metal libraries,
 * beside the source.
 */
inline constexpr const char* kShaderCacheDXILFileName = "shader_cache_dxil.bin";
inline constexpr const char* kShaderCacheSPIRVFileName = "shader_cache_spirv.bin";
inline constexpr const char* kShaderCacheMetalFileName = "shader_cache_metal.bin";

/** The files of a shader cache, with the entries and decoded sizes that the source states. */
struct ShaderCacheFiles {
  /** The text of `shader_cache.cpp`. */
  std::string source;
  /** The bytes of `shader_cache_dxil.bin`, one zstd frame, empty when no DXIL was built. */
  std::vector<rex::u8> dxil;
  /** The bytes of `shader_cache_spirv.bin`, one zstd frame, empty when no SPIR-V was built. */
  std::vector<rex::u8> spirv;
  /** The bytes of `shader_cache_metal.bin`, one zstd frame, empty when no Metal was built. */
  std::vector<rex::u8> metal;
  /** The entries sorted by hash, with the offset and size of each decoded object. */
  std::vector<rex::xenos::ShaderCacheEntry> entries;
  /** The size of the decoded DXIL objects of all entries. */
  rex::u32 dxil_size = 0;
  /** The size of the decoded SPIR-V objects of all entries. */
  rex::u32 spirv_size = 0;
  /** The size of the decoded Metal libraries of all entries. */
  rex::u32 metal_size = 0;
};

/**
 * Renders the shader cache of `rex/xenos/shader_cache.h`. The C++ source holds the entries and
 * pulls the file of each target in from beside it with `#embed`.
 *
 * The entries are sorted by hash, and the decoded objects of a target follow each other in that
 * order, each at an offset that is a multiple of 4. The object of a shader without the alpha test
 * follows its other object. The file of a target is one zstd frame that holds a checksum and the
 * decoded size.
 * - The DXIL frame holds the objects at their offsets.
 * - The SPIR-V frame holds two modules for each entry in order, the second without the alpha test.
 *   Each is the size of its smol-v encoding as 4 little endian bytes, then the encoding, padded
 *   with zeros to a multiple of 4 bytes. A module the entry does not have is the size 0 and no
 *   encoding.
 * - The Metal frame holds the libraries at their offsets.
 *
 * The DXIL file is empty when no shader has a DXIL object, and the Metal file when no shader has a
 * Metal library. The SPIR-V file is empty when the target has no shaders. When every shader of a
 * built SPIR-V target lacks a module, the SPIR-V file holds their sizes of 0 and the decoded size
 * is 0. The same shaders always give the same files.
 *
 * @param shaders The compiled shaders.
 * @param targets The targets the shaders were built for. A target that was not built gets no bytes.
 * @param layout The layout the shaders were built for, which the source then holds, or null.
 * @return The source, the bytes of each file, the entries and the decoded sizes, or an error when
 *         the decoded objects of a target pass 4 GiB, when the smol-v encoding of a module does not
 *         decode to the module again, or when zstd fails.
 */
[[nodiscard]] rex::Result<ShaderCacheFiles> RenderShaderCache(
    const std::vector<CompiledShader>& shaders, const std::vector<ShaderTarget>& targets,
    const rex::xenos::ShaderBindingLayout* layout = nullptr);

}  // namespace rexglue::cli
