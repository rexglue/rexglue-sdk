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

#include <array>
#include <string>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/texture_fetch_code.h"
#include "xenos/shader/texture_fetch_field.h"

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
 *   `rexGetTextureLODBias`, `rexGetTextureGradientBias`, `rexGetTextureBorder`,
 *   `rexGetTextureBasePage` and
 *   `rexGetTextureDimension` return one field each. A function with an `index` parameter returns
 *   the field that the index selects.
 *
 * @return The text, inside an include guard of its own.
 */
std::string RenderTextureFetchFunctions();

/** The dwords of the `rexTextureFetch` parameter `fetch` of a function. */
inline constexpr std::array<HLSLShaderTranslator::ALUCodeEmitter::Value, 6> kHLSLFetchWords = {
    "fetch.words[0]", "fetch.words[1]", "fetch.words[2]",
    "fetch.words[3]", "fetch.words[4]", "fetch.words[5]"};

/** kHLSLFetchWords for the steps of texture_fetch_code.h. */
inline constexpr fetch::TextureFetchWords<HLSLShaderTranslator::ALUCodeEmitter::Value>
    kHLSLTextureFetch = {kHLSLFetchWords, kHLSLFetchWords};

/**
 * Writes the read of one field of the `rexTextureFetch` parameter `fetch`.
 *
 * @param e The emitter of the function.
 * @param field The bits of the field.
 * @return The field, as fetch::EmitTextureFetchField gives it.
 */
HLSLShaderTranslator::ALUCodeEmitter::Value EmitHLSLFetchField(
    HLSLShaderTranslator::ALUCodeEmitter& e, const fetch::TextureFetchField& field);

/**
 * Writes the read of the texel count of one axis from the `rexTextureFetch` parameter `fetch`.
 *
 * @param e The emitter of the function.
 * @param field The bits of the size.
 * @return The texel count, 1 or more.
 */
HLSLShaderTranslator::ALUCodeEmitter::Value EmitHLSLFetchSize(
    HLSLShaderTranslator::ALUCodeEmitter& e, const fetch::TextureFetchField& field);

}  // namespace rex::gpu
