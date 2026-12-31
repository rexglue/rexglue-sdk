/**
 * @file        shadergen/manifest_shaders.h
 * @brief       Builds the shaders of the `[shaders]` manifest section during codegen
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <rex/result.h>

#include "codegen/manifest.h"

namespace rexglue::cli {

/** The file in the output folder that names what the shader cache was built from. */
inline constexpr const char* kShaderCacheStampFileName = "shader_cache.stamp";

/** The file in the entrypoint output folder that tells CMake which source holds the cache. */
inline constexpr const char* kShadersCMakeFileName = "shaders.cmake";

/** One build of the shader cache, with every path resolved against the manifest. */
struct ShaderBuildJob {
  std::filesystem::path input;
  std::filesystem::path output;
  /** The layout file, or empty for the default layout. */
  std::filesystem::path layout;
  /** True when the program lists rexgpu-xd3d, which makes the XD3D layout the default. */
  bool has_xd3d_driver = false;
  std::vector<std::filesystem::path> include_directories;
  std::vector<std::string> targets;
  /** True when the targets hold metal and the system cannot build it. */
  bool skip_metal = false;
  std::filesystem::path dxc_directory;
};

/** What a build found out. */
struct ShaderBuildReport {
  /** The version of DXC, empty when no target needed it. */
  std::string dxc_version;
  /** The version of the Metal compiler, empty when the Metal target was not built. */
  std::string metal_version;
  /** The files the compilers read through `#include`. */
  std::set<std::filesystem::path> includes;
};

/** The things the step needs from the shader tool, which tests replace. */
struct ShaderBuildHooks {
  /**
   * Returns the version of the dxc executable that a build would use. The step calls it when the
   * targets hold dxil or spirv.
   */
  std::function<rex::Result<std::string>(const std::filesystem::path& dxc_directory)>
      get_dxc_version;
  /**
   * Returns the version of the Metal compiler that a build would use. The step calls it when the
   * targets hold metal.
   */
  std::function<rex::Result<std::string>(const ShaderBuildJob& job)> get_metal_version;
  /** False on a system without the Metal compiler, where the step skips the metal target. */
#ifdef __APPLE__
  bool has_metal = true;
#else
  bool has_metal = false;
#endif
  /** Translates and compiles the shaders and writes the cache file into `job.output`. */
  std::function<rex::Result<void>(const ShaderBuildJob& job, ShaderBuildReport& report)> build;
};

/** What the step did. */
struct ManifestShadersResult {
  /** False when the stamp showed that nothing changed. */
  bool built = false;
  /**
   * Every file the cache depends on and the shader folder with every folder under it, for the
   * depfile of codegen. A file added to a folder changes its timestamp.
   */
  std::vector<std::filesystem::path> inputs;
  /** The generated C++ file that holds the cache. */
  std::filesystem::path cache_source;
};

/**
 * Builds the shader cache of a manifest unless nothing changed.
 *
 * The step skips the build when the stamp in the output folder matches the contents of the shader
 * files, the layout, every file a compiler included in the last build, the targets, the include
 * folders, the version of the tool, the format of the cache files, the revision of the translator
 * and the version of each compiler the targets need, and the files of the cache exist. A build
 * writes no stamp when a shader file or the layout changes while it runs.
 *
 * @param config The `[shaders]` section. Its paths are relative to `manifest_dir`.
 * @param manifest_dir The folder of the manifest.
 * @param tool_version The version of the tool. It is part of the stamp.
 * @param cache_format The format number of the cache files. It is part of the stamp.
 * @param translator_revision The revision of the translator output. It is part of the stamp.
 * @param hooks The compiler version queries and the build.
 * @param force Builds even when the stamp matches.
 * @param has_xd3d_driver True when the program lists rexgpu-xd3d. It is part of the stamp.
 * @return What the step did, or the error of the build, a version query or a target name.
 */
[[nodiscard]] rex::Result<ManifestShadersResult> BuildManifestShaders(
    const rex::codegen::ShadersConfig& config, const std::filesystem::path& manifest_dir,
    const std::string& tool_version, rex::u32 cache_format, rex::u32 translator_revision,
    const ShaderBuildHooks& hooks, bool force, bool has_xd3d_driver = false);

/**
 * Renders `shaders.cmake`, which sets `REXGLUE_SHADER_CACHE_SOURCE` to the cache file and the list
 * of the other files of the cache to the files the step writes beside it, or both to nothing.
 *
 * @param cache_source The cache file relative to the folder of `shaders.cmake`, or none.
 */
[[nodiscard]] std::string RenderShadersCMake(
    const std::optional<std::filesystem::path>& cache_source);

}  // namespace rexglue::cli
