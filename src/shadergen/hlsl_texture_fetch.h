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
 *   `rexGetTextureLODBias`, `rexGetTextureGradientBias`, `rexGetTextureBorder` and
 *   `rexGetTextureDimension` return one field each. A function with an `index` parameter returns
 *   the field that the index selects.
 *
 * @return The text, inside an include guard of its own.
 */
std::string RenderTextureFetchFunctions();

/** The fields that a fetch reads for its texels and its result. */
struct HLSLTexelFields {
  using Value = HLSLShaderTranslator::ALUCodeEmitter::Value;

  /** The result of EmitHLSLFetchSizes. */
  std::array<Value, 3> sizes;
  std::array<Value, 3> clamp_modes;
  Value format;
  std::array<Value, 4> signs;
  Value number_mode;
  std::array<Value, 4> swizzle;
  Value exponent_bias;
  Value border_color;
  Value force_alpha;
  /** 1 for a texture that holds a border of one texel, else 0. */
  Value border_size;
};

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

/**
 * Writes the reads of the texel counts of a texture from the `rexTextureFetch` parameter `fetch`.
 *
 * @param e The emitter of the function.
 * @return The width and the height of mip level 0, and the depth of a 3D texture or the layer count
 *     of a stacked texture. The height of a 1D texture is 1, and so is the third count of a 1D, a
 *     2D and a cube texture.
 */
std::array<HLSLShaderTranslator::ALUCodeEmitter::Value, 3> EmitHLSLFetchSizes(
    HLSLShaderTranslator::ALUCodeEmitter& e);

/**
 * Writes the reads of the fields that a fetch takes from the `rexTextureFetch` parameter `fetch`.
 *
 * @param e The emitter of the function.
 * @return The fields.
 */
HLSLTexelFields EmitHLSLTexelFields(HLSLShaderTranslator::ALUCodeEmitter& e);

}  // namespace rex::gpu
