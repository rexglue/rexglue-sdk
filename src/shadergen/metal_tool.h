/**
 * @file        shadergen/metal_tool.h
 * @brief       Finds Apple's Metal compiler and compiles shader files to Metal libraries with it
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

namespace rexglue::cli {

/** The Metal compiler a build uses. */
struct MetalTool {
  /** The SDK that xcrun selects, such as macosx. */
  std::string sdk;
  /** The folder of the SDK, which `xcrun --show-sdk-path` names. */
  std::filesystem::path sdk_path;
  /** The compiler that `xcrun --find metal` names. */
  std::filesystem::path compiler;
  /** The library tool that `xcrun --find metallib` names. */
  std::filesystem::path linker;
  /**
   * The first line that `xcrun metal --version` prints, then the arguments of
   * GetMetalFixedArguments in brackets.
   */
  std::string version;
};

/** The arguments every Metal compile gets, which keep float operations as the source writes them.
 */
[[nodiscard]] const std::vector<std::string>& GetMetalFixedArguments();

/**
 * Finds the Metal compiler, metallib and the SDK through xcrun and asks the compiler for its
 * version.
 *
 * @param sdk The SDK that xcrun selects.
 * @return The tool, or an error that says what xcrun printed. On a host other than macOS it is an
 *         error that says the target needs macOS.
 */
[[nodiscard]] rex::Result<MetalTool> FindMetal(const std::string& sdk);

/** One compile of one shader file to a Metal library. */
struct MetalRequest {
  /** The shader file. */
  std::filesystem::path source;
  /** The arguments before the source file, such as -std and -I. */
  std::vector<std::string> arguments;
  /** The AIR file the compiler writes. */
  std::filesystem::path object;
  /** The Metal library that metallib writes from the AIR file. */
  std::filesystem::path library;
  /** The file the compiler writes the included files to (-MF). */
  std::filesystem::path dependencies;
  /**
   * A file of PrecompileMetalTypes that the compiler loads before the shader file, or empty. Its
   * arguments are the ones of this request.
   */
  std::filesystem::path precompiled;
};

/** What one compile produced. */
struct MetalOutput {
  bool ok = false;
  /** The bytes of the Metal library, when `ok`. */
  std::vector<rex::u8> library;
  /** What the compiler and metallib printed, or why a process failed. */
  std::string diagnostics;
  /** The files the compiler read through #include, without the files of the compiler itself. */
  std::vector<std::filesystem::path> includes;
};

/**
 * Precompiles a header that holds the texture types of the Metal library, the largest share of the
 * time a shader file of the reference header takes to compile. A compile that loads the file gives
 * the same library as one without it.
 *
 * The header is written next to the output with the extension .h.
 *
 * @param tool The compiler.
 * @param arguments The arguments of the compiles that load the file. A compile with other
 *        arguments cannot load it.
 * @param output The precompiled file to write.
 * @param timeout The longest the compiler may run.
 * @return True when the file was written.
 */
[[nodiscard]] bool PrecompileMetalTypes(const MetalTool& tool,
                                        const std::vector<std::string>& arguments,
                                        const std::filesystem::path& output,
                                        std::chrono::milliseconds timeout);

/**
 * Compiles one file to AIR and puts the AIR file in a Metal library, one process each. The compiler
 * and metallib are started by their paths, without xcrun.
 *
 * The folder of the source file is replaced in the names the compiler stores, so the same source
 * gives the same library in any folder. A process that crashes, times out or exits with a status
 * other than 0 fails the compile, and the diagnostics name which. A compile that fails with a
 * precompiled file runs again without it.
 *
 * @param tool The compiler.
 * @param request The file, the arguments and the output files.
 * @param timeout The longest each process may run.
 * @return The library and the included files, or the diagnostics.
 */
[[nodiscard]] MetalOutput RunMetal(const MetalTool& tool, const MetalRequest& request,
                                   std::chrono::milliseconds timeout);

}  // namespace rexglue::cli
