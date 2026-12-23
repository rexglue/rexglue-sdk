/**
 * @file        xenos/shader/texture_fetch_field.h
 * @brief       The bit positions of the fields of a Xenos texture fetch constant and the shader
 * code steps that read one, written once for the shader translators.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu::fetch {

/** The bits of one field in a dword of a texture fetch constant. */
struct TextureFetchField {
  /** The dword of the fetch constant, 0 to 5. */
  u32 word;
  /** The lowest bit of the field. */
  u32 offset;
  /** The bit count of the field, 1 to 31. */
  u32 width;
  /** True when the field is a two's complement value. */
  bool is_signed = false;
};

/** The sign mode of components x to w, before the swizzle. */
inline constexpr std::array<TextureFetchField, 4> kTextureSignFields = {
    {{0, 2, 2}, {0, 4, 2}, {0, 6, 2}, {0, 8, 2}}};
/** The clamp mode of axes x to z. */
inline constexpr std::array<TextureFetchField, 3> kTextureClampModeFields = {
    {{0, 10, 3}, {0, 13, 3}, {0, 16, 3}}};
/** The texture format number. */
inline constexpr TextureFetchField kTextureFormatField = {1, 0, 6};
/** The base address in pages of 4 KB. 0 is no base address. */
inline constexpr TextureFetchField kTextureBasePageField = {1, 12, 17};
/** True for a texture with layers. */
inline constexpr TextureFetchField kTextureStackedField = {1, 10, 1};
/** The width less 1 of a 1D texture. */
inline constexpr TextureFetchField kTextureSize1DField = {2, 0, 24};
/** The width, the height and the layer count of a 2D or stacked texture, each less 1. */
inline constexpr std::array<TextureFetchField, 3> kTextureSize2DFields = {
    {{2, 0, 13}, {2, 13, 13}, {2, 26, 6}}};
/** The width, the height and the depth of a 3D texture, each less 1. */
inline constexpr std::array<TextureFetchField, 3> kTextureSize3DFields = {
    {{2, 0, 11}, {2, 11, 11}, {2, 22, 10}}};
/** 0 for fraction results and 1 for integer results. */
inline constexpr TextureFetchField kTextureNumberModeField = {3, 0, 1};
/**
 * The selector of result components x to w. 0 to 3 pick a stored component, 4 is the constant 0
 * and 5 is the constant 1.
 */
inline constexpr std::array<TextureFetchField, 4> kTextureSwizzleFields = {
    {{3, 1, 3}, {3, 4, 3}, {3, 7, 3}, {3, 10, 3}}};
/** The exponent bias. */
inline constexpr TextureFetchField kTextureExponentBiasField = {3, 13, 6, true};
/** The magnification, the minification, the mip and the anisotropy filter. */
inline constexpr std::array<TextureFetchField, 4> kTextureFilterFields = {
    {{3, 19, 2}, {3, 21, 2}, {3, 23, 2}, {3, 25, 3}}};
/** True for a texture that holds a border of one texel on each side of every axis. */
inline constexpr TextureFetchField kTextureBorderSizeField = {3, 31, 1};
/** The magnification and the minification filter across the layers of a volume. */
inline constexpr std::array<TextureFetchField, 2> kTextureVolumeFilterFields = {
    {{4, 0, 1}, {4, 1, 1}}};
/** The lowest and the highest mip level. */
inline constexpr std::array<TextureFetchField, 2> kTextureMipLimitFields = {{{4, 2, 4}, {4, 6, 4}}};
/** The bits that turn the anisotropic taps on for the magnification and the minification filter. */
inline constexpr std::array<TextureFetchField, 2> kTextureAnisoWalkFields = {
    {{4, 10, 1}, {4, 11, 1}}};
/** The LOD bias in 32nds. */
inline constexpr TextureFetchField kTextureLODBiasField = {4, 12, 10, true};
/** The exponent bias of the horizontal and of the vertical gradient. The console ignores both. */
inline constexpr std::array<TextureFetchField, 2> kTextureGradientBiasFields = {
    {{4, 22, 5, true}, {4, 27, 5, true}}};
/** The border color, and the bit that forces the alpha of the border to 1. */
inline constexpr std::array<TextureFetchField, 2> kTextureBorderFields = {{{5, 0, 2}, {5, 2, 1}}};
/** The part of a mip level that the blend of two levels leaves out, as TextureLODCodeEmitter reads
 * it. */
inline constexpr TextureFetchField kTextureTrilinearThresholdField = {5, 3, 2};
/** The anisotropy bias in eighths of a level, read as an unsigned value. */
inline constexpr TextureFetchField kTextureAnisoBiasField = {5, 5, 4};
/** The data dimension. 0 is 1D, 1 is 2D or stacked, 2 is 3D and 3 is a cube. */
inline constexpr TextureFetchField kTextureDimensionField = {5, 9, 2};

namespace detail {

/** The bits of the fields of a group in each dword of a texture fetch constant. */
constexpr std::array<u32, 6> GetFieldMasks(
    std::span<const std::span<const TextureFetchField>> groups) {
  std::array<u32, 6> masks = {};
  for (const std::span<const TextureFetchField> fields : groups) {
    for (const TextureFetchField& field : fields) {
      masks[field.word] |= ((u32{1} << field.width) - 1) << field.offset;
    }
  }
  return masks;
}

inline constexpr std::array<std::span<const TextureFetchField>, 13> kTextureClassFields = {{
    kTextureSignFields,
    kTextureClampModeFields,
    {&kTextureFormatField, 1},
    {&kTextureStackedField, 1},
    {&kTextureNumberModeField, 1},
    kTextureSwizzleFields,
    kTextureFilterFields,
    {&kTextureBorderSizeField, 1},
    kTextureVolumeFilterFields,
    kTextureAnisoWalkFields,
    {&kTextureTrilinearThresholdField, 1},
    {&kTextureAnisoBiasField, 1},
    {&kTextureDimensionField, 1},
}};

inline constexpr std::array<std::span<const TextureFetchField>, 9> kTextureDataFields = {{
    {&kTextureBasePageField, 1},
    {&kTextureSize1DField, 1},
    kTextureSize2DFields,
    kTextureSize3DFields,
    {&kTextureExponentBiasField, 1},
    kTextureMipLimitFields,
    {&kTextureLODBiasField, 1},
    kTextureGradientBiasFields,
    kTextureBorderFields,
}};

}  // namespace detail

/**
 * The bits of each dword of a texture fetch constant that make up its class. The class selects the
 * steps of a fetch, and textures of one class differ in their data bits alone.
 */
inline constexpr std::array<u32, 6> kTextureClassMasks =
    detail::GetFieldMasks(detail::kTextureClassFields);
/** The bits of each dword that a fetch reads as data, which are in no class. */
inline constexpr std::array<u32, 6> kTextureDataMasks =
    detail::GetFieldMasks(detail::kTextureDataFields);

static_assert(
    [] {
      for (size_t word = 0; word < kTextureClassMasks.size(); ++word) {
        if ((kTextureClassMasks[word] & kTextureDataMasks[word]) != 0) {
          return false;
        }
      }
      return true;
    }(),
    "a field is in the class or in the data");

/** True when a field is a part of the class of a texture. */
constexpr bool IsTextureClassField(const TextureFetchField& field) {
  return ((kTextureClassMasks[field.word] >> field.offset) & 1) != 0;
}

/**
 * Returns the bits of dword 0 of a texture fetch constant of which at least one is set when a clamp
 * mode of the axes changes the coordinates before the sample: kClampToHalfway,
 * kMirrorClampToHalfway and kMirrorClampToBorder.
 *
 * @param axis_count The count of axes from x, 1 to 3.
 * @return The highest bit of the clamp mode field of each axis.
 */
constexpr u32 GetTextureCoordinateClampBits(u32 axis_count) {
  u32 bits = 0;
  for (u32 i = 0; i < axis_count; ++i) {
    bits |= static_cast<u32>(std::to_underlying(xenos::ClampMode::kClampToHalfway))
            << kTextureClampModeFields[i].offset;
  }
  return bits;
}

/**
 * Emits the read of one field of a texture fetch constant.
 *
 * The emitter provides `Value Constant(u32)` and `Value Int(alu::IntOp, Value, Value)`. The steps
 * use alu::IntOp kAnd, kShiftLeft, kShiftRight and kSignedShiftRight with constant counts below
 * 32.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param word The dword of the fetch constant that holds the field.
 * @param field The bits of the field.
 * @return The field in the low bits, with the sign in every higher bit for a signed field.
 */
template <typename Emitter>
Emitter::Value EmitTextureFetchField(Emitter& e, typename Emitter::Value word,
                                     const TextureFetchField& field) {
  using Value = Emitter::Value;
  using alu::IntOp;
  if (field.is_signed) {
    const Value left_count = e.Constant(32 - field.offset - field.width);
    const Value at_top = e.Int(IntOp::kShiftLeft, word, left_count);
    const Value right_count = e.Constant(32 - field.width);
    return e.Int(IntOp::kSignedShiftRight, at_top, right_count);
  }
  const Value mask = e.Constant((u32{1} << field.width) - 1);
  if (field.offset == 0) {
    return e.Int(IntOp::kAnd, word, mask);
  }
  const Value count = e.Constant(field.offset);
  const Value shifted = e.Int(IntOp::kShiftRight, word, count);
  return e.Int(IntOp::kAnd, shifted, mask);
}

/**
 * Emits the read of the size of one axis of a texture, which a fetch constant holds less 1.
 *
 * The emitter provides what EmitTextureFetchField takes, and the steps add alu::IntOp kAdd.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param word Dword 2 of the fetch constant.
 * @param field A field of kTextureSize1DField, kTextureSize2DFields or kTextureSize3DFields.
 * @return The texel count of the axis, 1 or more.
 */
template <typename Emitter>
Emitter::Value EmitTextureFetchSize(Emitter& e, typename Emitter::Value word,
                                    const TextureFetchField& field) {
  using Value = Emitter::Value;
  const Value size_less_one = EmitTextureFetchField(e, word, field);
  const Value one = e.Constant(1);
  return e.Int(alu::IntOp::kAdd, size_less_one, one);
}

}  // namespace rex::gpu::fetch
