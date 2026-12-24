/**
 * @file        shadergen/hlsl_texture_lod.h
 * @brief       The HLSL functions of the level of detail of a texture fetch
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
 * Writes the HLSL functions that give the level of detail of a texture fetch in integers, with no
 * host sampler. Every statement of arithmetic comes from the steps of texture_fetch_field.h,
 * texture_lod_code.h, texture_coordinate_code.h and texture_anisotropy_code.h. A gradient is the
 * float bits of the change of the normalized coordinate for each pixel.
 * - `rexGetGradients` takes the float bits of the coordinates of three pixels of a quad and returns
 *   the result bits of getGradients, the horizontal and the vertical gradient of x in `xy` and of y
 *   in `zw`.
 * - `rexReadQuad` takes the float bits of the coordinate of a pixel and the pixel position, and
 *   gives the bits that three pixels of the quad hold. A pixel shader calls it outside of control
 *   flow that differs between the pixels of a quad, and so does `rexGetQuadGradients`.
 * - `rexGetQuadGradients` returns the gradients of the coordinate of a pixel as a `rexGradients`,
 *   which `rexMakeGradients` builds from two gradients. `rexMakeTexelGradients` marks gradients
 *   that count texels beside a coordinate that does not.
 * - `rexGetComputedLOD2D` and `rexGetComputedLOD3D` return the result of getCompTexLOD. A cube map
 *   takes the 2D function with the gradients of its face coordinates.
 * - `rexGetTextureLevel` returns the mip levels, the filter and the taps of a fetch as a
 *   `rexTextureLevel`. The data dimension of the fetch constant selects the axes. `filters` holds
 * the magnification, the minification, the mip and the anisotropy filter of the instruction, where
 * 3, 3, 3 and 7 select the fields of the fetch constant. `volumeFilters` holds the magnification
 * and the minification filter between layers, where 3 selects the field of the fetch constant.
 * `registerLOD` is the float bits of the value of setTexLOD. `instructionBias` is the LOD bias of
 * the instruction in 16ths, in two's complement.
 * - `rexGetWeights2D`, `rexGetWeights3D` and `rexGetWeightsCube` return the result of getWeights.
 *   `offset` is the offset of the instruction
 *   in halves of a texel, in two's complement.
 *
 * @return The text, inside an include guard of its own. It needs the functions of
 *     RenderTextureFetchFunctions before it.
 */
std::string RenderTextureLODFunctions();

}  // namespace rex::gpu
