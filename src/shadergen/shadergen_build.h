/**
 * @file        shadergen/shadergen_build.h
 * @brief       Compiles translated shaders with DXC or Apple's Metal compiler for the targets of a
 * build
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

#include "shadergen/shader_binding_layout.h"
#include "xenos/shader/shader_container.h"

namespace rexglue::cli {

/** What a build compiles shaders for. */
enum class ShaderTarget : rex::u8 {
  kDXIL,
  kSPIRV,
  kMetal,
};

/** The name of a target as the command line and the manifest write it. */
[[nodiscard]] const char* GetShaderTargetName(ShaderTarget target);

/**
 * Reads target names.
 *
 * @param names The names, dxil, spirv or metal. An empty list means dxil and spirv.
 * @return The targets in the order dxil, spirv, metal without repeats, or an error naming the names
 * allowed.
 */
[[nodiscard]] rex::Result<std::vector<ShaderTarget>> ParseShaderTargets(
    const std::vector<std::string>& names);

/**
 * Builds the compiler arguments of one shader. For DXC they are the entry point, the profile, the
 * include directories, for SPIR-V the -spirv argument, then the arguments of the layout for the
 * target and the stage. For the Metal compiler they are the language standard, the minimum OS, the
 * arguments that keep float operations as written, the include directories, then the arguments of
 * the layout for all shaders and for the stage. A geometry shader has the profile gs_6_0 and no
 * arguments of a stage.
 */
[[nodiscard]] std::vector<std::string> MakeCompileArguments(
    const rex::xenos::ShaderBindingLayout& layout, ShaderTarget target,
    rex::xenos::ShaderContainerType type,
    const std::vector<std::filesystem::path>& include_directories, bool is_geometry_shader = false);

/** A translated shader waiting to be compiled. */
struct BuildShader {
  rex::u64 hash = 0;
  /** The hash as the tool prints it. */
  std::string name;
  rex::xenos::ShaderContainerType type = rex::xenos::ShaderContainerType::kVertex;
  /** The translated HLSL. */
  std::string text;
  /** The vertex inputs the shader reads from their buffers, bit n for location n. */
  rex::u32 vertex_buffer_inputs = 0;
  /** True for a geometry shader, which compiles with the profile gs_6_0. The type is unused then.
   */
  bool is_geometry_shader = false;
  /** True for a pixel shader that is compiled with the alpha test and again without it. */
  bool alpha_test_variants = false;
  /** The texture slots the shader reads by the fetch constant method, bit n for slot n. */
  rex::u32 fetch_constant_textures = 0;
  /** The texture slots the shader reads as a cube through a sampler, bit n for slot n. */
  rex::u32 cube_textures = 0;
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

/**
 * The objects of one shader. A target that was not built has empty objects. A shader with the alpha
 * test variants has an object without the alpha test beside the other one for each target.
 */
struct CompiledShader {
  rex::u64 hash = 0;
  rex::xenos::ShaderContainerType type = rex::xenos::ShaderContainerType::kVertex;
  std::vector<rex::u8> dxil;
  std::vector<rex::u8> spirv;
  /** The DXIL object without the alpha test, empty for a shader with one object. */
  std::vector<rex::u8> dxil_no_alpha_test;
  /** The SPIR-V object without the alpha test, empty for a shader with one object. */
  std::vector<rex::u8> spirv_no_alpha_test;
  /** The Metal library. */
  std::vector<rex::u8> metal;
  /** The Metal library without the alpha test, empty for a shader with one object. */
  std::vector<rex::u8> metal_no_alpha_test;
  /** The vertex inputs the shader reads from their buffers, bit n for location n. */
  rex::u32 vertex_buffer_inputs = 0;
  /** True for a geometry shader. The type is unused then. */
  bool is_geometry_shader = false;
  /** The texture slots the shader reads by the fetch constant method, bit n for slot n. */
  rex::u32 fetch_constant_textures = 0;
  /** The texture slots the shader reads as a cube through a sampler, bit n for slot n. */
  rex::u32 cube_textures = 0;
};

/** What a build produced. */
struct BuildOutput {
  /** The text that `dxc --version` printed, empty when no target needed dxc. */
  std::string dxc_version;
  /** The dxc executable the build ran. */
  std::filesystem::path dxc_path;
  /** The version of the Metal compiler, empty when the Metal target was not built. */
  std::string metal_version;
  /** The Metal compiler the build ran. */
  std::filesystem::path metal_path;
  /** The shaders that compiled for every target, sorted by hash. */
  std::vector<CompiledShader> shaders;
  /** One message for each object that failed, sorted by hash. */
  std::vector<std::string> failures;
  /** The files the compilers read through #include. */
  std::set<std::filesystem::path> includes;
};

/**
 * Compiles every shader for every target, two processes for each object, in parallel across the
 * objects. The DXIL and SPIR-V targets run dxc and the Metal target runs Apple's Metal compiler and
 * then metallib, with the texture types of the Metal library precompiled once for each list of
 * arguments. A tool that no target needs is not searched for. A shader with the alpha test
 * variants has two objects for each target, the second compiled with REX_NO_ALPHA_TEST defined.
 * The count of processes at one time is the count of hardware threads.
 *
 * @param input What to compile.
 * @param output Receives the objects, the failures and the files included.
 * @return An error when a compiler a target needs is not found or the temporary files cannot be
 *         written. Shaders that fail to compile are in `output.failures`.
 */
[[nodiscard]] rex::Result<void> CompileShaders(const BuildInput& input, BuildOutput& output);

/**
 * Finds the input files that hold a shader of the same hash. A folder can keep one shader in
 * several files, and the shader must be translated, compiled and cached once.
 */
class ShaderInputs {
 public:
  /**
   * Stores the shader of one input file.
   *
   * @param hash The hash of the shader.
   * @param file The name of the input file, for the error message.
   * @param text What the shader translates to, or the reason it is refused.
   * @return True for the first file of a hash, false for a repeat with the same text, or an error
   *         that names both files when the same hash has a different text.
   */
  [[nodiscard]] rex::Result<bool> Add(rex::u64 hash, const std::string& file,
                                      const std::string& text);

 private:
  struct Entry {
    std::string file;
    /** The length and the XXH3 hash of the text, which stand for it in the comparison. */
    size_t text_size = 0;
    rex::u64 text_hash = 0;
  };
  std::map<rex::u64, Entry> entries_;
};

/** Reports whether a path is inside a folder, comparing the paths as written. */
[[nodiscard]] bool IsInside(const std::filesystem::path& path, const std::filesystem::path& folder);

}  // namespace rexglue::cli
