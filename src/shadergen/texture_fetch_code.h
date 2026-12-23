/**
 * @file        shadergen/texture_fetch_code.h
 * @brief       The shader code steps that join the rules of a Xenos texture fetch, written once for
 * the function of every texture and for the functions of the texture classes.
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

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "shadergen/texture_anisotropy_code.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_block_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_lod_code.h"

/**
 * The emitter of every function here provides what TapBlendCodeEmitter, TextureLODCodeEmitter,
 * TexelCoordinateCodeEmitter and TapIndexCodeEmitter take, and
 * `Value Call(std::string_view function, std::span<const Value> arguments)`, the call of a function
 * of the reference header.
 */
namespace rex::gpu::fetch {

/** The dwords of a texture fetch constant. */
template <typename Value>
struct TextureFetchWords {
  /** The dwords that hold the fields of the class. */
  std::array<Value, 6> class_words;
  /** The dwords that hold the other fields. */
  std::array<Value, 6> data_words;

  const Value& GetWord(const TextureFetchField& field) const {
    return IsTextureClassField(field) ? class_words[field.word] : data_words[field.word];
  }
};

/** Emits the read of one field of a fetch constant, as EmitTextureFetchField gives it. */
template <typename Emitter>
Emitter::Value EmitField(Emitter& e, const TextureFetchWords<typename Emitter::Value>& words,
                         const TextureFetchField& field) {
  return EmitTextureFetchField(e, words.GetWord(field), field);
}

/**
 * Emits the reads of the texel counts of a texture.
 *
 * @return The width, the height and the depth or the layer count, 1 for an axis the texture doesn't
 *     have.
 */
template <typename Emitter>
std::array<typename Emitter::Value, 3> EmitTextureSizes(
    Emitter& e, const TextureFetchWords<typename Emitter::Value>& words) {
  using Value = Emitter::Value;
  const Value dimension = EmitField(e, words, kTextureDimensionField);
  const auto is_dimension = [&e, &dimension](xenos::DataDimension expected) {
    const Value expected_value = e.Constant(static_cast<u32>(expected));
    return e.Compare(alu::IntCompare::kEqual, dimension, expected_value);
  };
  const Value is_1d = is_dimension(xenos::DataDimension::k1D);
  const Value is_2d = is_dimension(xenos::DataDimension::k2DOrStacked);
  const Value is_3d = is_dimension(xenos::DataDimension::k3D);
  const Value stacked = EmitField(e, words, kTextureStackedField);
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value has_layers = e.Compare(alu::IntCompare::kNotEqual, stacked, zero);
  const Value is_stack = e.Logical(alu::BoolOp::kAnd, is_2d, has_layers);
  const auto get_size = [&e, &words](const TextureFetchField& field) {
    return EmitTextureFetchSize(e, words.GetWord(field), field);
  };
  const Value width_1d = get_size(kTextureSize1DField);
  std::array<Value, 3> sizes;
  for (size_t axis = 0; axis < 3; ++axis) {
    const Value size_2d = get_size(kTextureSize2DFields[axis]);
    const Value size_3d = get_size(kTextureSize3DFields[axis]);
    const Value flat_size = axis < 2 ? e.Select(is_1d, axis ? one : width_1d, size_2d)
                                     : e.Select(is_stack, size_2d, one);
    sizes[axis] = e.Select(is_3d, size_3d, flat_size);
  }
  return sizes;
}

/** The fields that a fetch reads for its texels and its result. */
template <typename Value>
struct TexelFields {
  /** The result of EmitTextureSizes. */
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

/** Emits the reads of the fields that a fetch takes for its texels and its result. */
template <typename Emitter>
TexelFields<typename Emitter::Value> EmitTexelFields(
    Emitter& e, const TextureFetchWords<typename Emitter::Value>& words) {
  // One step for each statement, so every compiler emits the steps in the same order.
  TexelFields<typename Emitter::Value> fields;
  fields.sizes = EmitTextureSizes(e, words);
  for (size_t axis = 0; axis < 3; ++axis) {
    fields.clamp_modes[axis] = EmitField(e, words, kTextureClampModeFields[axis]);
  }
  fields.format = EmitField(e, words, kTextureFormatField);
  for (size_t component = 0; component < 4; ++component) {
    fields.signs[component] = EmitField(e, words, kTextureSignFields[component]);
  }
  fields.number_mode = EmitField(e, words, kTextureNumberModeField);
  for (size_t component = 0; component < 4; ++component) {
    fields.swizzle[component] = EmitField(e, words, kTextureSwizzleFields[component]);
  }
  fields.exponent_bias = EmitField(e, words, kTextureExponentBiasField);
  fields.border_color = EmitField(e, words, kTextureBorderFields[0]);
  fields.force_alpha = EmitField(e, words, kTextureBorderFields[1]);
  fields.border_size = EmitField(e, words, kTextureBorderSizeField);
  return fields;
}

/** What the level of a fetch takes from the fetch constant and from the instruction. */
template <typename Value>
struct LevelFields {
  /** The magnification, the minification, the mip and the anisotropy filter. */
  std::array<Value, 4> filters;
  /** The magnification and the minification filter between layers. */
  std::array<Value, 2> volume_filters;
  /** The texel counts, with a depth of 0 for a texture that is not a 3D one. */
  std::array<Value, 3> sizes;
  /** The logarithms that the logarithms of a gradient add to, for each axis. */
  std::array<Value, 3> size_logs;
  /** A bool, true for a 3D texture. */
  Value is_3d;
};

/** Emits a filter of the instruction, or the field that the highest filter number selects. */
template <typename Emitter>
Emitter::Value EmitFilter(Emitter& e, const TextureFetchWords<typename Emitter::Value>& words,
                          const TextureFetchField& field, typename Emitter::Value filter,
                          u32 field_number) {
  using Value = Emitter::Value;
  const Value constant_filter = EmitField(e, words, field);
  const Value use_field = e.Constant(field_number);
  const Value is_field = e.Compare(alu::IntCompare::kEqual, filter, use_field);
  return e.Select(is_field, constant_filter, filter);
}

/**
 * Emits the reads of the fields that select the level of a fetch.
 *
 * @param filters The magnification, the minification, the mip and the anisotropy filter of the
 *     instruction.
 * @param volume_filters The magnification and the minification filter of the instruction between
 *     layers.
 * @param is_unnormalized A bool, true for unnormalized coordinates.
 */
template <typename Emitter>
LevelFields<typename Emitter::Value> EmitLevelFields(
    Emitter& e, const TextureFetchWords<typename Emitter::Value>& words,
    std::span<const typename Emitter::Value, 4> filters,
    std::span<const typename Emitter::Value, 2> volume_filters,
    typename Emitter::Value is_unnormalized) {
  using Value = Emitter::Value;
  LevelFields<Value> fields;
  for (size_t i = 0; i < 4; ++i) {
    fields.filters[i] = EmitFilter(e, words, kTextureFilterFields[i], filters[i], i < 3 ? 3 : 7);
  }
  for (size_t i = 0; i < 2; ++i) {
    fields.volume_filters[i] =
        EmitFilter(e, words, kTextureVolumeFilterFields[i], volume_filters[i], 3);
  }
  const std::array<Value, 3> sizes = EmitTextureSizes(e, words);
  const Value zero = e.Constant(0);
  const Value dimension = EmitField(e, words, kTextureDimensionField);
  const Value dimension_3d = e.Constant(static_cast<u32>(xenos::DataDimension::k3D));
  fields.is_3d = e.Compare(alu::IntCompare::kEqual, dimension, dimension_3d);
  // The layers of a stacked texture have no part in the level.
  const Value depth = e.Select(fields.is_3d, sizes[2], zero);
  fields.sizes = {sizes[0], sizes[1], depth};
  for (size_t axis = 0; axis < 3; ++axis) {
    // The gradient of a coordinate that counts texels counts them too.
    const Value clamp_mode = EmitField(e, words, kTextureClampModeFields[axis]);
    const Value counts_texels = TexelCoordinateCodeEmitter<Emitter>(e).CountsTexels(clamp_mode);
    const Value is_texels = e.Logical(alu::BoolOp::kAnd, is_unnormalized, counts_texels);
    const std::array<Value, 1> arguments = {fields.sizes[axis]};
    const Value size_log = e.Call("rexGetWholeLog", arguments);
    fields.size_logs[axis] = e.Select(is_texels, zero, size_log);
  }
  return fields;
}

/** Emits the logarithm of the length of a gradient in texels, one component for each axis. */
template <typename Emitter>
Emitter::Value EmitGradientLength(Emitter& e, std::span<const typename Emitter::Value> gradient,
                                  std::span<const typename Emitter::Value> size_logs) {
  using Value = Emitter::Value;
  std::array<Value, 3> logs;
  for (size_t axis = 0; axis < gradient.size(); ++axis) {
    const std::array<Value, 1> arguments = {gradient[axis]};
    const Value log = e.Call("rexGetGradientLog", arguments);
    logs[axis] = e.Int(alu::IntOp::kAdd, log, size_logs[axis]);
  }
  return TextureLODCodeEmitter<Emitter>(e).Length(
      std::span<const Value>(logs).first(gradient.size()));
}

/** Emits the level of two gradients, without a bias and a limit. */
template <typename Emitter>
TextureLODCodeEmitter<Emitter>::GradientLevel EmitGradientLevel(
    Emitter& e, std::span<const typename Emitter::Value> gradient_h,
    std::span<const typename Emitter::Value> gradient_v,
    std::span<const typename Emitter::Value> size_logs) {
  using Value = Emitter::Value;
  const Value horizontal = EmitGradientLength(e, gradient_h, size_logs);
  const Value vertical = EmitGradientLength(e, gradient_v, size_logs);
  return TextureLODCodeEmitter<Emitter>(e).ComputedLevel(horizontal, vertical);
}

/**
 * Emits the sum of a level and the level of setTexLOD.
 *
 * @param level The level of the gradients.
 * @param bits The float32 bits of the value of setTexLOD.
 */
template <typename Emitter>
Emitter::Value EmitRegisterSum(Emitter& e, typename Emitter::Value level,
                               typename Emitter::Value bits) {
  using Value = Emitter::Value;
  const Value register_level = TextureLODCodeEmitter<Emitter>(e).RegisterLevel(bits);
  return e.Int(alu::IntOp::kAdd, level, register_level);
}

/** The mip levels, the filter and the taps of a fetch. */
template <typename Value>
struct SelectedLevel {
  /** The first mip level. */
  Value first;
  /** The weight of the mip level after it in 64ths, 0 for a fetch of one level. */
  Value second_weight;
  /** A bool, true for a linear filter along x and y. */
  Value is_linear;
  /** A bool, true for a linear filter between layers. */
  Value is_layer_linear;
  /** The anisotropic taps, 1 for none. */
  Value tap_count;
};

/**
 * Emits the mip levels, the filter and the taps that a level selects.
 *
 * @param fields The result of EmitLevelFields.
 * @param level The level of the gradients and of setTexLOD, without a bias and a limit.
 * @param ratio The result of TextureLODCodeEmitter::Ratio, 0 for none.
 * @param instruction_bias The LOD bias of the instruction in 16ths, in two's complement.
 * @param level_count The mip levels of the host view.
 */
template <typename Emitter>
SelectedLevel<typename Emitter::Value> EmitSelectedLevel(
    Emitter& e, const TextureFetchWords<typename Emitter::Value>& words,
    const LevelFields<typename Emitter::Value>& fields, typename Emitter::Value level,
    typename Emitter::Value ratio, typename Emitter::Value instruction_bias,
    typename Emitter::Value level_count) {
  using Value = Emitter::Value;
  TextureLODCodeEmitter<Emitter> lod(e);
  const Value constant_bias = EmitField(e, words, kTextureLODBiasField);
  const Value biased = lod.BiasedLevel(level, constant_bias, instruction_bias);
  const Value is_minified = lod.IsMinified(biased);
  const Value lowest = EmitField(e, words, kTextureMipLimitFields[0]);
  const Value highest = EmitField(e, words, kTextureMipLimitFields[1]);
  const Value base_page = EmitField(e, words, kTextureBasePageField);
  const Value zero = e.Constant(0);
  const Value has_base = e.Compare(alu::IntCompare::kNotEqual, base_page, zero);
  const Value limited =
      lod.LimitedLevel(biased, lowest, highest, fields.sizes, level_count, has_base);
  const Value threshold = EmitField(e, words, kTextureTrilinearThresholdField);
  const auto levels = lod.MipLevels(limited, fields.filters[2], threshold);
  const Value filter = e.Select(is_minified, fields.filters[1], fields.filters[0]);
  const Value linear = e.Constant(1);
  const Value is_linear = e.Compare(alu::IntCompare::kEqual, filter, linear);
  const Value volume_filter =
      e.Select(is_minified, fields.volume_filters[1], fields.volume_filters[0]);
  const Value is_layer_linear = e.Compare(alu::IntCompare::kEqual, volume_filter, linear);
  const Value magnified_walk = EmitField(e, words, kTextureAnisoWalkFields[0]);
  const Value minified_walk = EmitField(e, words, kTextureAnisoWalkFields[1]);
  const Value walk = e.Select(is_minified, minified_walk, magnified_walk);
  const Value tap_count =
      AnisotropicTapCodeEmitter<Emitter>(e).Count(ratio, fields.filters[3], walk);
  return {levels.first, levels.second_weight, is_linear, is_layer_linear, tap_count};
}

/** The coordinate of one axis before a mip level is known. */
template <typename Emitter>
struct AxisCoordinate {
  /** The normalized coordinate, 0 for a coordinate that counts texels. */
  TexelCoordinateCodeEmitter<Emitter>::NormalizedCoordinate normalized;
  /** The texels of a coordinate that counts them in 64ths, else 0. */
  Emitter::Value texels;
};

/**
 * Emits the read of the coordinate of one axis.
 *
 * @param bits The float32 bits of the coordinate.
 * @param clamp_mode The clamp mode of the axis.
 * @param is_unnormalized A bool, true for unnormalized coordinates.
 */
template <typename Emitter>
AxisCoordinate<Emitter> EmitAxisCoordinate(Emitter& e, typename Emitter::Value bits,
                                           typename Emitter::Value clamp_mode,
                                           typename Emitter::Value is_unnormalized) {
  using Value = Emitter::Value;
  TexelCoordinateCodeEmitter<Emitter> coordinates(e);
  const Value counts_texels = coordinates.CountsTexels(clamp_mode);
  const Value is_texels = e.Logical(alu::BoolOp::kAnd, is_unnormalized, counts_texels);
  const auto normalized = coordinates.Normalized(bits);
  const Value any_texels = coordinates.TexelCount(bits);
  const Value zero = e.Constant(0);
  const Value whole = e.Select(is_texels, zero, normalized.whole);
  const Value fraction = e.Select(is_texels, zero, normalized.fraction);
  const Value texels = e.Select(is_texels, any_texels, zero);
  return {{whole, fraction}, texels};
}

/**
 * Emits the texel coordinate of one axis of a mip level.
 *
 * @param coordinate The result of EmitAxisCoordinate.
 * @param offset The offset of the instruction in halves of a texel, in two's complement.
 * @param size The texel count of the axis at the level.
 * @param clamp_mode The clamp mode of the axis.
 */
template <typename Emitter>
TexelCoordinateCodeEmitter<Emitter>::TexelCoordinate EmitLevelCoordinate(
    Emitter& e, const AxisCoordinate<Emitter>& coordinate, typename Emitter::Value offset,
    typename Emitter::Value size, typename Emitter::Value clamp_mode) {
  using Value = Emitter::Value;
  TexelCoordinateCodeEmitter<Emitter> coordinates(e);
  const Value texel_offset = coordinates.TexelOffset(offset, size, clamp_mode);
  const Value texels = e.Int(alu::IntOp::kAdd, coordinate.texels, texel_offset);
  return coordinates.AtLevel(coordinate.normalized, texels, size, clamp_mode);
}

/** The two texels that a linear filter reads along one axis. */
template <typename Value>
struct AxisTaps {
  std::array<Value, 2> texels;
  /** A bool for each texel, true when the tap reads the border color. */
  std::array<Value, 2> is_border;
  /** The weights in 64ths. */
  std::array<Value, 2> weights;
};

/**
 * Emits the texels that a linear filter reads along x or y of a mip level.
 *
 * @param coordinate The result of EmitLevelCoordinate.
 * @param size The texel count of the axis at the level.
 * @param clamp_mode The clamp mode of the axis.
 * @param border_size 1 for a texture that holds a border of one texel along the axis, else 0.
 */
template <typename Emitter>
AxisTaps<typename Emitter::Value> EmitLinearAxisTaps(
    Emitter& e, const typename TexelCoordinateCodeEmitter<Emitter>::TexelCoordinate& coordinate,
    typename Emitter::Value size, typename Emitter::Value clamp_mode,
    typename Emitter::Value border_size) {
  TapIndexCodeEmitter<Emitter> indices(e);
  const auto taps = TexelCoordinateCodeEmitter<Emitter>(e).LinearTaps(coordinate, size, clamp_mode);
  const auto any_first = indices.Index(taps.first, size, clamp_mode, true);
  const auto any_second = indices.Index(taps.second, size, clamp_mode, true);
  const auto first = indices.InBorder(any_first, size, border_size);
  const auto placed_second = indices.InBorder(any_second, size, border_size);
  const auto second = indices.NextInBorder(first, placed_second, size, clamp_mode, border_size);
  return {{first.index, second.index},
          {first.is_border, second.is_border},
          {taps.first_weight, taps.second_weight}};
}

/** What the four taps of a bilinear fetch read. */
template <typename Emitter>
struct BilinearTexels {
  using Value = Emitter::Value;

  std::array<typename TapIndexCodeEmitter<Emitter>::TapUnit, 2> columns;
  std::array<typename TapIndexCodeEmitter<Emitter>::TapUnit, 2> rows;
  /** The texel of each tap in its block. */
  std::array<Value, 4> block_texels;
  /** The column of each tap in its unit. */
  std::array<Value, 4> positions;
  std::array<Value, 4> weights;
  std::array<Value, 4> is_border;
};

/** Emits the four taps of a bilinear fetch from the taps along x and along y. */
template <typename Emitter>
BilinearTexels<Emitter> EmitBilinearTexels(Emitter& e,
                                           const AxisTaps<typename Emitter::Value>& column,
                                           const AxisTaps<typename Emitter::Value>& row,
                                           typename Emitter::Value unit_shift_x,
                                           typename Emitter::Value unit_shift_y) {
  TapIndexCodeEmitter<Emitter> tap_index(e);
  BilinearTexels<Emitter> texels;
  texels.columns[0] = tap_index.Unit(column.texels[0], unit_shift_x);
  texels.columns[1] = tap_index.Unit(column.texels[1], unit_shift_x);
  texels.rows[0] = tap_index.Unit(row.texels[0], unit_shift_y);
  texels.rows[1] = tap_index.Unit(row.texels[1], unit_shift_y);
  for (size_t tap = 0; tap < 4; ++tap) {
    texels.positions[tap] = texels.columns[tap & 1].position;
    texels.block_texels[tap] = BlockDecodeCodeEmitter<Emitter>(e).Texel(
        texels.positions[tap], texels.rows[tap >> 1].position);
  }
  texels.weights = EmitTapWeights<Emitter>(e, column.weights, row.weights);
  texels.is_border = EmitTapBorders<Emitter>(e, column.is_border, row.is_border);
  return texels;
}

/** How the mip levels and the taps of a fetch blend. */
template <typename Value>
struct FetchBlend {
  /** The mip levels that the fetch reads, 1 or 2. */
  Value level_count;
  /** The weight of the first mip level in 64ths. */
  Value first_weight;
  /** The result of AnisotropicTapCodeEmitter::WeightBits. */
  Value weight_bits;
  /** A bool, true for a fetch of several taps. */
  Value has_line;
  /** A bool, true for a fetch of two mip levels or several taps. */
  Value is_sum;
};

/**
 * Emits how the mip levels and the taps of a fetch blend.
 *
 * @param second_weight SelectedLevel::second_weight of the fetch.
 * @param tap_count SelectedLevel::tap_count of the fetch.
 */
template <typename Emitter>
FetchBlend<typename Emitter::Value> EmitFetchBlend(Emitter& e,
                                                   typename Emitter::Value second_weight,
                                                   typename Emitter::Value tap_count) {
  using Value = Emitter::Value;
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value two = e.Constant(2);
  const Value is_blended = e.Compare(alu::IntCompare::kNotEqual, second_weight, zero);
  FetchBlend<Value> blend;
  blend.level_count = e.Select(is_blended, two, one);
  const Value whole_weight = e.Constant(64);
  blend.first_weight = e.Int(alu::IntOp::kSubtract, whole_weight, second_weight);
  blend.weight_bits = AnisotropicTapCodeEmitter<Emitter>(e).WeightBits(tap_count);
  blend.has_line = e.Compare(alu::IntCompare::kGreater, tap_count, one);
  blend.is_sum = e.Logical(alu::BoolOp::kOr, is_blended, blend.has_line);
  return blend;
}

/** One of the mip levels of a fetch. */
template <typename Value>
struct WeightedLevel {
  Value mip;
  /** The weight of the level in 64ths times the weight of the tap. */
  Value weight;
};

/**
 * Emits one of the mip levels of a fetch.
 *
 * @param level The result of EmitSelectedLevel.
 * @param first_weight FetchBlend::first_weight of the fetch.
 * @param index 0 for the first level and 1 for the second one.
 * @param tap_weight The result of AnisotropicTapCodeEmitter::Weight.
 */
template <typename Emitter>
WeightedLevel<typename Emitter::Value> EmitWeightedLevel(
    Emitter& e, const SelectedLevel<typename Emitter::Value>& level,
    typename Emitter::Value first_weight, typename Emitter::Value index,
    typename Emitter::Value tap_weight) {
  using Value = Emitter::Value;
  const Value zero = e.Constant(0);
  const Value mip = e.Int(alu::IntOp::kAdd, level.first, index);
  const Value is_first = e.Compare(alu::IntCompare::kEqual, index, zero);
  const Value mip_weight = e.Select(is_first, first_weight, level.second_weight);
  const Value weight = e.MultiplyLow(mip_weight, tap_weight);
  return {mip, weight};
}

/**
 * Emits the border mark that TexelDecodeCodeEmitter::Result takes. A fetch of one texel returns the
 * border color as it is, and a blend its bits in the format.
 *
 * @param is_linear SelectedLevel::is_linear of the fetch.
 * @param has_blend A bool, true for a fetch of several mip levels, layers or taps.
 * @param is_border A bool, true when the first tap reads the border color.
 */
template <typename Emitter>
Emitter::Value EmitPointBorder(Emitter& e, typename Emitter::Value is_linear,
                               typename Emitter::Value has_blend,
                               typename Emitter::Value is_border) {
  using Value = Emitter::Value;
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value one_level_border = e.Select(has_blend, zero, one);
  const Value point_border = e.Select(is_linear, zero, one_level_border);
  const Value is_point = e.Compare(alu::IntCompare::kNotEqual, point_border, zero);
  return e.Logical(alu::BoolOp::kAnd, is_point, is_border);
}

}  // namespace rex::gpu::fetch
