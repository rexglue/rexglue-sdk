/**
 * @file        shadergen/hlsl_texture_class.h
 * @brief       The HLSL functions that fetch the textures of one class, generated from the steps of
 * the texture rules
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <span>
#include <string>

#include <rex/types.h>

namespace rex::gpu {

/** The parts of a 2D tfetch instruction that the text of a class function depends on. */
struct TextureFetchForm {
  bool is_unnormalized = false;
  /** True when the function takes the offset of the instruction, false for an offset of 0. */
  bool has_offset = false;
  /**
   * The magnification, the minification, the mip and the anisotropy filter. 3, 3, 3 and 7 select
   * the fields of the fetch constant.
   */
  std::array<u32, 4> filters = {3, 3, 3, 7};
  bool has_computed_lod = true;
  /** True for a computed LOD of the gradients that the shader set, false for the ones of the quad.
   */
  bool has_register_gradients = false;
  bool has_register_lod = false;
  /** The LOD bias in 16ths, in two's complement. */
  u32 lod_bias = 0;
  /** The components of the result that the shader reads, bit 0 for x to bit 3 for w. */
  u32 result_mask = 0b1111;

  bool operator==(const TextureFetchForm&) const = default;
};

/**
 * True when the LOD of a fetch selects its mip levels alone. The filters and the taps of the fetch
 * are then the same under every LOD.
 *
 * @param words The dwords of the fetch constant.
 * @param filters TextureFetchForm::filters of the instruction.
 * @param volume_filters The magnification and the minification filter of the instruction between
 *     layers, where 3 selects the field of the fetch constant.
 */
bool IsLODForMipLevels(const std::array<u32, 6>& words, const std::array<u32, 4>& filters,
                       const std::array<u32, 2>& volume_filters);

/**
 * True when RenderTextureClassFunction writes a function for a class and an instruction, which is
 * a 2D 8_8_8_8 texture without layers, a linear magnification and minification filter and no
 * anisotropy filter.
 *
 * @param words A fetch constant of the class.
 * @param form The instruction.
 */
bool HasTextureClassFunction(const std::array<u32, 6>& words, const TextureFetchForm& form);

/**
 * Writes the HLSL function `rexFetchClass<index>`, which gives the bits of `rexFetch2D` for the
 * textures of one class.
 *
 * Its parameters are scalars in this order:
 * - `uint textureIndex`
 * - `uint word1` to `uint word5`, dwords of the fetch constant, which are read for their data bits
 * - `uint texCoordX` and `uint texCoordY`, the float32 bits of the coordinates
 * - with an offset `uint offsetX` and `uint offsetY`, in halves of a texel in two's complement
 * - for a computed LOD `float pixelX` and `float pixelY`, the pixel position, or with register
 *   gradients `uint gradientHX`, `uint gradientHY`, `uint gradientVX` and `uint gradientVY`, their
 *   float32 bits
 * - for a register LOD `uint registerLOD`, the float32 bits of the value of setTexLOD
 * - `out uint x` to `out uint w`, the float32 bits of the components in the result mask
 *
 * The call of a function with a pixel position is in control flow that is the same for the whole
 * quad.
 *
 * @param index The number of the function in the shader.
 * @param words A fetch constant of the class. The bits outside kTextureClassMasks are not read.
 * @param form The instruction. HasTextureClassFunction is true for it and the class.
 * @return The text. It needs the functions of the reference header before it.
 */
std::string RenderTextureClassFunction(u32 index, const std::array<u32, 6>& words,
                                       const TextureFetchForm& form);

/** A class of textures and an instruction that fetches them. */
struct TextureClassFunction {
  /** A fetch constant of the class. */
  std::array<u32, 6> words = {};
  TextureFetchForm form;

  bool operator==(const TextureClassFunction&) const = default;
};

/**
 * Writes the HLSL function `rexFetchByClass`, the one function of a shader that its fetches with
 * texture classes call. It takes `uint classNumber` and then the parameters of `rexFetchAnyClass`.
 * With the number i + 1 it runs `rexFetchClass<i>` of RenderTextureClassFunction, which writes the
 * components in the result mask of its instruction. The other components are not results. With
 * every other number it runs `rexFetchAnyClass`.
 *
 * The function is not inlined. Its first line reads the level count of the texture, which creates
 * the texture handle in the entry block of the function. The software Direct3D 12 renderer removes
 * the device when the handle is created inside a condition and the call is under a predicate.
 * SPIR-V needs a scalar variable for each `out` argument, and a component of a vector is invalid.
 *
 * @param functions The functions 0, 1 and the following ones of the shader.
 */
std::string RenderTextureClassSwitch(std::span<const TextureClassFunction> functions);

}  // namespace rex::gpu
