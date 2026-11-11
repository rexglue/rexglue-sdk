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

#include "../cli_context.h"

namespace CLI {
class App;
}

namespace rexglue::cli {

/**
 * Registers the shadergen command, which reads compiled shader files, prints what they hold and
 * the microcode disassembly, and translates them to HLSL.
 *
 * @param parent The application the command joins.
 * @param ctx The context shared by the commands.
 * @param pending Receives the action when the command is chosen.
 */
void RegisterShadergen(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending);

}  // namespace rexglue::cli
