/**
 * @file        rexglue/command/shadergen_command.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/result.h>

#include "../cli_context.h"
#include "shadergen/manifest_shaders.h"

namespace CLI {
class App;
}

namespace rexglue::cli {

/**
 * Registers the shadergen command, which reads compiled shaders, prints what they hold and the
 * microcode disassembly, and translates them to HLSL.
 *
 * @param parent The application the command joins.
 * @param ctx The context shared by the commands.
 * @param pending Receives the action when the command is chosen.
 */
void RegisterShadergen(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending);

/**
 * Builds the shader cache of a manifest as `shadergen build` does, with the same summary.
 *
 * @param job The input, the output folder, the layout and the DXC settings.
 * @param report Receives the version of DXC and the files it included.
 * @return An error when a file or a shader fails or the cache cannot be written. A shader that the
 * translator refuses is a warning and is not in the cache.
 */
[[nodiscard]] rex::Result<void> BuildShaderCache(const ShaderBuildJob& job,
                                                 ShaderBuildReport& report);

}  // namespace rexglue::cli
