/**
 * @file        shadergen/shadergen_run.h
 * @brief       Runs the shadergen verbs over a file or folder of compiled shaders
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/result.h>

#include "shadergen/manifest_shaders.h"

namespace rexglue::cli {

/** What a run does with the shaders it reads. */
enum class ShaderRunMode : rex::u8 {
  /** Prints the tables of each container and what its microcode uses. */
  kInfo,
  /** Prints or writes the microcode disassembly of each shader. */
  kDisasm,
  /** Translates each shader to HLSL. */
  kHLSL,
  /** Translates each shader to HLSL, compiles it for each target and writes the shader cache. */
  kBuild,
};

/** The paths and settings of one run. The paths are UTF-8. */
struct ShaderRunOptions {
  /** A file that holds shaders, or a folder searched recursively for such files. */
  std::string path;
  /** The disassembly target for kDisasm, the HLSL folder for kHLSL, the cache folder for kBuild. */
  std::string output;
  /** The layout file, or empty for the default layout. */
  std::string layout;
  /** True when the program lists rexgpu-xd3d, which makes the XD3D layout the default. */
  bool has_xd3d_driver = false;
  std::vector<std::string> include_directories;
  /** The targets to compile for, or empty for every target. */
  std::vector<std::string> targets;
  /** Builds no Metal libraries when the targets hold metal. */
  bool skip_metal = false;
  std::string dxc_directory;
  /** The folder that keeps the translated HLSL during kBuild, or empty to keep none. */
  std::string emit_hlsl;
};

/** Receives each block of text a run prints. */
using ShaderRunPrinter = std::function<void(std::string_view text)>;

/**
 * Runs one shadergen verb over the shaders at `options.path`.
 *
 * @param mode What the run does.
 * @param options The paths and settings of the run.
 * @param print Receives the text the run prints.
 * @param build_report Receives the versions of the compilers and the files they included during
 * kBuild. May be null.
 * @return An error when a file fails, a file at `options.path` holds no shader, a rule of the
 * layout fails its check, a shader fails to compile, or a file cannot be written. A shader that the
 * translator refuses is a warning.
 */
[[nodiscard]] rex::Result<void> RunShadergen(ShaderRunMode mode, const ShaderRunOptions& options,
                                             const ShaderRunPrinter& print,
                                             ShaderBuildReport* build_report = nullptr);

}  // namespace rexglue::cli
