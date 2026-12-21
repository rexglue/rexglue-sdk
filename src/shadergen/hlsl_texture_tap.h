/**
 * @file        shadergen/hlsl_texture_tap.h
 * @brief       The HLSL functions that fetch a texture by its taps, generated from the shader code
 * steps of the texture rules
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
 * Writes the HLSL functions that fetch a texture with `Load` and integer arithmetic, with no host
 * sampler. Every statement of arithmetic comes from the steps of texture_fetch_field.h,
 * texture_coordinate_code.h, texture_border_code.h, texture_tap_code.h, texture_blend_code.h and
 * texture_decode_code.h.
 * - `rexGetBilinearTaps` and `rexGetBilinearTapsUnnormalized` take the float bits of the
 *   coordinate of one axis, the texel count and the clamp mode of the axis, and return the texel,
 *   the border mark and the weight in 64ths of each of the two taps.
 * - `rexBlendBilinear8888` takes the stored words of the four taps of an 8_8_8_8 texture, their
 *   border marks and weights and the border fields, and returns the float bits of the result.
 * - `rexFetchBilinear2D8888` fetches mip level 0 of a 2D 8_8_8_8 texture with unsigned fraction
 *   channels. The texture view holds one 32 bit word for each texel in its x component, with x of
 *   the texel in bits 0 to 7.
 *
 * @return The text, inside an include guard of its own. It needs the functions of
 *     RenderTextureFetchFunctions before it.
 */
std::string RenderTextureTapFunctions();

}  // namespace rex::gpu
