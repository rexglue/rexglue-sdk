/**
 * @file        rexglue/command/shadergen_build.h
 * @brief       Compiles translated shaders with DXC for the targets of a build
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

#include "xenos/shader/shader_binding_layout.h"
#include "xenos/shader/shader_container.h"

namespace rexglue::cli {

/** What a build compiles shaders for. */
enum class ShaderTarget : rex::u8 {
  kDXIL,
  kSPIRV,
};

/** The name of a target as the command line and the manifest write it. */
[[nodiscard]] const char* GetShaderTargetName(ShaderTarget target);

/** The file extension of an object of a target, without the dot. */
[[nodiscard]] const char* GetShaderTargetExtension(ShaderTarget target);

/**
 * Reads target names.
 *
 * @param names The names, dxil or spirv. An empty list means both.
 * @return The targets in the order dxil, spirv without repeats, or an error naming the names
 * allowed.
 */
[[nodiscard]] rex::Result<std::vector<ShaderTarget>> ParseShaderTargets(
    const std::vector<std::string>& names);

/**
 * Builds the DXC arguments of one shader: the entry point, the profile, the include directories,
 * for SPIR-V the -spirv argument, then the arguments of the layout for the target and the stage. A
 * DXIL shader with a specialization mask that is not zero gets the `variant_profile` of the layout
 * when it is set, and no entry point, because a library profile has none.
 */
[[nodiscard]] std::vector<std::string> MakeCompileArguments(
    const rex::xenos::ShaderBindingLayout& layout, ShaderTarget target,
    rex::xenos::ShaderContainerType type, rex::u32 spec_mask,
    const std::vector<std::filesystem::path>& include_directories);

/** A translated shader waiting to be compiled. */
struct BuildShader {
  rex::u64 hash = 0;
  /** The hash as the tool prints it. */
  std::string name;
  rex::xenos::ShaderContainerType type = rex::xenos::ShaderContainerType::kVertex;
  /** The specialization mask bits the shader reads. */
  rex::u32 spec_mask = 0;
  /** The translated HLSL. */
  std::string text;
};

/** What a build compiles. */
struct BuildInput {
  std::vector<BuildShader> shaders;
  rex::xenos::ShaderBindingLayout layout;
  std::vector<std::filesystem::path> include_directories;
  std::vector<ShaderTarget> targets;
  /** The folder searched first for the dxc executable, or empty. */
  std::filesystem::path dxc_directory;
  /**
   * The folder that holds the temporary files of the build, such as the output folder. The build
   * makes a folder in it and removes the folder at the end.
   */
  std::filesystem::path work_directory;
};

/** The objects of one shader. A target that was not built has an empty object. */
struct CompiledShader {
  rex::u64 hash = 0;
  rex::xenos::ShaderContainerType type = rex::xenos::ShaderContainerType::kVertex;
  std::vector<rex::u8> dxil;
  std::vector<rex::u8> spirv;
};

/** What a build produced. */
struct BuildOutput {
  /** The text that `dxc --version` printed. */
  std::string dxc_version;
  /** The dxc executable the build ran. */
  std::filesystem::path dxc_path;
  /** The shaders that compiled for every target, sorted by hash. */
  std::vector<CompiledShader> shaders;
  /** One message for each shader and target that failed, sorted by hash. */
  std::vector<std::string> failures;
  /** The files dxc read through #include. */
  std::set<std::filesystem::path> includes;
};

/**
 * Compiles every shader for every target by running dxc, two processes for each shader and target,
 * in parallel across the shaders. The count of processes at one time is the count of hardware
 * threads.
 *
 * @param input What to compile.
 * @param output Receives the objects, the failures and the files included.
 * @return An error when the dxc executable is not found or the temporary files cannot be written.
 *         Shaders that fail to compile are in `output.failures`.
 */
[[nodiscard]] rex::Result<void> CompileShaders(const BuildInput& input, BuildOutput& output);

}  // namespace rexglue::cli
