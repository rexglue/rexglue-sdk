/**
 * @file        shadergen/dxc_tool.h
 * @brief       Finds the dxc executable and compiles HLSL files by running it
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

namespace rexglue::cli {

/** The dxc executable a build uses. */
struct DxcTool {
  /** The executable. */
  std::filesystem::path executable;
  /** The text `dxc --version` prints, without the line break. */
  std::string version;
};

/**
 * Finds the dxc executable and asks it for its version.
 *
 * The places are searched in this order. The folder given comes first, then the Vulkan SDK that
 * `VULKAN_SDK` names (`Bin` on Windows, `bin` elsewhere), and then the folders of the path.
 *
 * @param directory The folder searched first, or empty.
 * @return The tool, or an error that lists every place searched.
 */
[[nodiscard]] rex::Result<DxcTool> FindDxc(const std::filesystem::path& directory);

/** One run of dxc on one HLSL file. */
struct DxcRequest {
  /** The HLSL file. */
  std::filesystem::path source;
  /** The arguments between the source file and the output files, such as -E, -T and -I. */
  std::vector<std::string> arguments;
  /** The object file dxc writes (-Fo). */
  std::filesystem::path object;
  /** The file dxc writes the included files to (-MF). */
  std::filesystem::path dependencies;
};

/** What one run of dxc produced. */
struct DxcOutput {
  bool ok = false;
  /** The object, when `ok`. */
  std::vector<rex::u8> object;
  /** What dxc printed, or why the process failed. */
  std::string diagnostics;
  /** The files dxc read through #include, from the dependency file. */
  std::vector<std::filesystem::path> includes;
};

/**
 * Runs dxc on one file.
 *
 * A process that crashes, times out or exits with a status other than 0 fails the compile, and the
 * diagnostics name which.
 *
 * @param tool The dxc executable.
 * @param request The file, the arguments and the output files.
 * @param timeout The longest the process may run.
 * @return The object and the included files, or the diagnostics.
 */
[[nodiscard]] DxcOutput RunDxc(const DxcTool& tool, const DxcRequest& request,
                               std::chrono::milliseconds timeout);

/**
 * Reads the files named by a dependency file in Make syntax. The syntax holds the target, a colon,
 * then the files separated by spaces, with a backslash before a space inside a name and a backslash
 * at the end of a line to continue it. The target is not returned.
 */
[[nodiscard]] std::vector<std::filesystem::path> ParseDependencies(std::string_view text);

}  // namespace rexglue::cli
