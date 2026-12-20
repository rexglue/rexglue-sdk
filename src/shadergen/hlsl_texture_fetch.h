/**
 * @file        shadergen/hlsl_texture_fetch.h
 * @brief       The HLSL functions that read the fields of a texture fetch constant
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
 * Writes the HLSL that reads a texture fetch constant, generated from the bit positions of
 * `xenos::TextureFetch`.
 * - `rexTextureFetch` holds the six dwords of one fetch constant.
 * - `REX_TEXTURE_FETCH(slot)` builds it from `REX_TEXTURE_FETCH_WORD` of the shared constants, at
 *   the place of the call.
 * - `rexGetTextureSign`, `rexGetTextureClampMode`, `rexGetTextureFormat`, `rexGetTextureSize`,
 *   `rexGetTextureNumberMode`, `rexGetTextureSwizzle`, `rexGetTextureExponentBias`,
 *   `rexGetTextureFilter`, `rexGetTextureVolumeFilter`, `rexGetTextureMipLimit`,
 *   `rexGetTextureLODBias`, `rexGetTextureGradientBias`, `rexGetTextureBorder` and
 *   `rexGetTextureDimension` return one field each. A function with an `index` parameter returns
 *   the field that the index selects.
 *
 * @return The text, inside an include guard of its own.
 */
std::string RenderTextureFetchFunctions();

}  // namespace rex::gpu
