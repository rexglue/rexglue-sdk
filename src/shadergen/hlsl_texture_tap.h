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
 * - `rexFetch2D` fetches a 1D or a 2D texture and `rexFetch3D` a stacked texture, a 3D texture or a
 *   cube map, of any format, with the filters, the level of detail and the anisotropic taps that
 *   `rexGetTextureLevel` selects. `textureIndex` is the index of the view in the heap of the data
 *   dimension, and it is the same for every vertex or pixel of a draw. The view holds the stored
 *   bits of a texel, or of the unit that holds it, as unsigned integers. Mip level i of the view
 *   holds the texels of level i of the fetch constant, and the level count of the view limits the
 *   levels. With the border size bit of the fetch constant, texel 0 of an axis of a level is its
 *   border texel, except for the layers of a stacked texture and the faces of a cube map.
 *   `offset` is the offset of the instruction in halves of a texel. The offset, the instruction
 *   bias and the gradients are integers or float bits, as RenderTextureLODFunctions gives them.
 * - `rexGetFetchBits` holds the steps of both and returns the float32 bits of the result.
 * - `rexFetchBits` is `rexGetFetchBits` as a function that is not inlined, so the size of a shader
 *   does not grow with the count of its fetches. Its result is in `x` to `w`.
 *
 * @return The text, inside an include guard of its own. It needs the functions of
 *     RenderTextureFetchFunctions and RenderTextureLODFunctions before it.
 */
std::string RenderTextureTapFunctions();

}  // namespace rex::gpu
