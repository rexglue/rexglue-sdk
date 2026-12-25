/**
 * @file        shadergen/hlsl_texture_host.h
 * @brief       The HLSL functions of the steps of a texture fetch that a host sampler reads
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

namespace rex::gpu {

/**
 * Writes the HLSL functions of the steps that a host sampler read takes, generated from
 * texture_host_coordinate_code.h, texture_host_value_code.h and the shared steps of the fetch
 * constant. The names start with `rexHost`. They need the text of RenderTextureLODFunctions before
 * them.
 *
 * @return The text, inside an include guard of its own.
 */
std::string RenderTextureHostFunctions();

}  // namespace rex::gpu
