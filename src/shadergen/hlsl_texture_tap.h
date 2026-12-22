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
 * texture_coordinate_code.h, texture_border_code.h, texture_tap_code.h, texture_blend_code.h,
 * texture_decode_code.h, texture_lod_code.h and texture_anisotropy_code.h.
 * - `rexGetBilinearTaps` and `rexGetBilinearTapsUnnormalized` take the float bits of the
 *   coordinate of one axis, the texel count and the clamp mode of the axis, and return the texel,
 *   the border mark and the weight in 64ths of each of the two taps.
 * - `rexGetPointTap` and `rexGetPointTapUnnormalized` do the same for the one tap of a point
 *   fetch.
 * - `rexFetchPoint2D` and `rexFetchBilinear2D` fetch mip level 0 of a 2D texture of any format. The
 *   texture view holds the stored bits of a texel, or of the unit that holds it, as unsigned
 *   integers. A point fetch takes the steps of a bilinear fetch for one tap.
 * - `rexFetch2D` fetches the mip levels of a 2D texture of any format, with the filters, the level
 *   of detail and the anisotropic taps that `rexGetTextureLevel2D` selects. Mip level i of the view
 *   holds the texels of level i of the fetch constant, and the level count of the view limits the
 *   levels. `offset` is the offset of the instruction in halves of a texel. The offset, the
 *   instruction bias and the gradients are integers or float bits, as RenderTextureLODFunctions
 *   gives them.
 *
 * @return The text, inside an include guard of its own. It needs the functions of
 *     RenderTextureFetchFunctions and RenderTextureLODFunctions before it.
 */
std::string RenderTextureTapFunctions();

}  // namespace rex::gpu
