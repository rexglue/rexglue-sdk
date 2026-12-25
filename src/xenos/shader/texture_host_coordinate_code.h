/**
 * @file        xenos/shader/texture_host_coordinate_code.h
 * @brief       The shader code steps of the coordinate of a Xenos texture fetch that a host sampler
 * reads, written once for the shader back ends.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu {

/** Texel fraction added to fetch coordinates so the host picks the texel the console truncates to.
 */
constexpr f32 kTextureCoordinateRoundingOffset = 1.5f / 1024.0f;

/**
 * The console truncates texture coordinates toward zero to this fraction of a texel of the base
 * level before it picks the texels and the weights of linear filtering.
 */
constexpr f32 kTextureCoordinateFractions = 64.0f;
/**
 * Error of the host's interpolation in a normalized coordinate, added to its magnitude before the
 * truncation so coordinates at texel centers don't blend 1/64 of the previous texel.
 */
constexpr f32 kTextureCoordinateInterpolationError = 1.0f / static_cast<f32>(1 << 21);
/** Texel coordinates are clamped to it with their sign. NaN becomes it with the sign of the NaN. */
constexpr f32 kTextureCoordinateMax = static_cast<f32>(1 << 24);

}  // namespace rex::gpu

namespace rex::gpu::fetch {

/**
 * Emits the float steps that a host sampler read takes on its coordinate. A normalized coordinate
 * is cut to 1/64 texel of the size it is read at, and the read adds the rounding offset.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * For 32-bit floats it provides the type Float and:
 * - Float FloatConstant(f32);
 * - Float FloatAdd(Float, Float), FloatSubtract, FloatMultiply and FloatDivide;
 * - Float FloatMin(Float, Float) and FloatMax, which take the number of a pair with one NaN;
 * - Float FloatAbs(Float) and FloatTruncate(Float);
 * - Float CopySign(Float magnitude, Float sign);
 * - Value FloatLess(Float, Float), a bool that is false for a NaN;
 * - Float FloatSelect(Value condition, Float, Float).
 *
 * @tparam Emitter The emitter of a shader back end, or one that calculates on the CPU.
 */
template <typename Emitter>
class HostCoordinateCodeEmitter {
 public:
  using Value = Emitter::Value;
  using Float = Emitter::Float;

  /**
   * Creates the steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit HostCoordinateCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the cut of a normalized coordinate. A NaN reads as the largest coordinate of its sign.
   * The magnitude takes the error of the host's interpolation before the cut.
   *
   * @param coordinate The normalized coordinate.
   * @param size The texel count of the axis.
   * @return The texel coordinate in 64ths of a texel, a whole number with the sign of the
   *     coordinate.
   */
  Float Cut(Float coordinate, Float size) {
    const Float texels = e_.FloatMultiply(coordinate, size);
    return CutTexels(texels, size);
  }

  /**
   * Emits Cut for a coordinate that counts texels, as the layer of a stacked texture does.
   *
   * @param texels The coordinate in texels.
   * @param size The texel count of the axis.
   * @return The result of Cut.
   */
  Float CutTexels(Float texels, Float size) {
    const Float magnitude = e_.FloatAbs(texels);
    const Float highest = e_.FloatConstant(kTextureCoordinateMax);
    const Float limited_magnitude = e_.FloatMin(magnitude, highest);
    const Float limited = e_.CopySign(limited_magnitude, texels);
    const Float error_scale = e_.FloatConstant(kTextureCoordinateInterpolationError);
    const Float error = e_.FloatMultiply(size, error_scale);
    const Float zero = e_.FloatConstant(0.0f);
    const Value is_negative = e_.FloatLess(limited, zero);
    const Float negated = e_.FloatSubtract(zero, error);
    const Float signed_error = e_.FloatSelect(is_negative, negated, error);
    const Float raised = e_.FloatAdd(limited, signed_error);
    const Float fractions = e_.FloatConstant(kTextureCoordinateFractions);
    const Float scaled = e_.FloatMultiply(raised, fractions);
    return e_.FloatTruncate(scaled);
  }

  /**
   * Emits the coordinate that the host sampler reads.
   *
   * @param cut The result of Cut.
   * @param size The texel count of the axis.
   */
  Float FetchCoordinate(Float cut, Float size) {
    const Float inverse = e_.FloatConstant(1.0f / kTextureCoordinateFractions);
    const Float texels = e_.FloatMultiply(cut, inverse);
    const Float offset = e_.FloatConstant(kTextureCoordinateRoundingOffset);
    const Float raised = e_.FloatAdd(texels, offset);
    return e_.FloatDivide(raised, size);
  }

  /**
   * Emits a normalized coordinate that TexelCoordinateCodeEmitter cuts to the same 64ths as Cut,
   * for a cut below 2^23 in magnitude. It is half a 64th past the cut.
   *
   * @param cut The result of Cut.
   * @param size The texel count of the axis.
   */
  Float WeightsCoordinate(Float cut, Float size) {
    const Float magnitude = e_.FloatAbs(cut);
    const Float half = e_.FloatConstant(0.5f);
    const Float raised = e_.FloatAdd(magnitude, half);
    const Float fractions = e_.FloatConstant(kTextureCoordinateFractions);
    const Float length = e_.FloatMultiply(size, fractions);
    const Float quotient = e_.FloatDivide(raised, length);
    return e_.CopySign(quotient, cut);
  }

  /**
   * Emits the texel coordinate of an unnormalized coordinate, before the offset of the fetch
   * instruction.
   *
   * @param coordinate The coordinate of the axis.
   * @param size The texel count of the axis.
   * @param counts_texels A bool, true when the clamp mode takes the coordinate in texels.
   */
  Float UnnormalizedTexels(Float coordinate, Float size, Value counts_texels) {
    const Float one = e_.FloatConstant(1.0f);
    const Float scale = e_.FloatSelect(counts_texels, one, size);
    return e_.FloatMultiply(coordinate, scale);
  }

  /**
   * Emits the clamps of the halfway and the mirrored border modes, which a host sampler does not
   * have.
   *
   * @param coordinate The result of FetchCoordinate.
   * @param size The texel count of the axis.
   * @param clamp_mode The clamp mode of the axis, 0 to 7.
   */
  Float HalfwayClamp(Float coordinate, Float size, Value clamp_mode) {
    // Modes 5 and 7 read nothing before the center of the first texel.
    const Value five = e_.Constant(5);
    const Value center_bits = e_.Int(alu::IntOp::kAnd, clamp_mode, five);
    const Value is_from_center = e_.Compare(alu::IntCompare::kEqual, center_bits, five);
    const Float half = e_.FloatConstant(0.5f);
    const Float first_center = e_.FloatDivide(half, size);
    const Float magnitude = e_.FloatAbs(coordinate);
    const Float from_center = e_.FloatMax(magnitude, first_center);
    const Float mirrored = e_.FloatSelect(is_from_center, from_center, coordinate);
    // Modes 4 and 5 stop at the last texel.
    const Value six = e_.Constant(6);
    const Value halfway_bits = e_.Int(alu::IntOp::kAnd, clamp_mode, six);
    const Value four = e_.Constant(4);
    const Value is_halfway = e_.Compare(alu::IntCompare::kEqual, halfway_bits, four);
    const Float offset = e_.FloatConstant(kTextureCoordinateRoundingOffset);
    const Float margin = e_.FloatDivide(offset, size);
    const Float one = e_.FloatConstant(1.0f);
    const Float last = e_.FloatSubtract(one, margin);
    const Float below_last = e_.FloatMin(mirrored, last);
    const Float zero = e_.FloatConstant(0.0f);
    const Float inside = e_.FloatMax(below_last, zero);
    return e_.FloatSelect(is_halfway, inside, mirrored);
  }

  /**
   * Emits the size that an unnormalized coordinate of a 2D fetch counts texels of, which is the
   * size of the mip level that a fetch constant with an equal lowest and highest level reads.
   *
   * @param size The texel count of the axis at mip level 0.
   * @param lowest The lowest mip level field of the fetch constant.
   * @param highest The highest mip level field of the fetch constant.
   */
  Value LockedSize(Value size, Value lowest, Value highest) {
    const Value shifted = e_.Int(alu::IntOp::kShiftRight, size, lowest);
    const Value one = e_.Constant(1);
    const Value level_size = e_.Int(alu::IntOp::kMax, shifted, one);
    const Value is_locked = e_.Compare(alu::IntCompare::kEqual, lowest, highest);
    return e_.Select(is_locked, level_size, size);
  }

  /**
   * Emits the direction that a host cube map reads a face coordinate at.
   *
   * @param s The coordinate across the face, 0 to 1.
   * @param t The coordinate down the face, 0 to 1.
   * @param face The face, 0 to 5 for +X, -X, +Y, -Y, +Z and -Z.
   * @return The direction, with a major axis of 1 in magnitude.
   */
  std::array<Float, 3> CubeDirection(Float s, Float t, Value face) {
    const Float two = e_.FloatConstant(2.0f);
    const Float minus_one = e_.FloatConstant(-1.0f);
    const Float one = e_.FloatConstant(1.0f);
    const Float s_doubled = e_.FloatMultiply(s, two);
    const Float across = e_.FloatAdd(s_doubled, minus_one);
    const Float t_doubled = e_.FloatMultiply(t, two);
    const Float down = e_.FloatAdd(t_doubled, minus_one);
    const Value bit = e_.Constant(1);
    const Value low_bit = e_.Int(alu::IntOp::kAnd, face, bit);
    const Value is_negative = e_.Compare(alu::IntCompare::kEqual, low_bit, bit);
    const Float sign = e_.FloatSelect(is_negative, minus_one, one);
    const Value axis = e_.Int(alu::IntOp::kShiftRight, face, bit);
    const Value zero = e_.Constant(0);
    const Value is_x = e_.Compare(alu::IntCompare::kEqual, axis, zero);
    const Value is_y = e_.Compare(alu::IntCompare::kEqual, axis, bit);
    const Float signed_across = e_.FloatMultiply(across, sign);
    const Float signed_down = e_.FloatMultiply(down, sign);
    const Float up = e_.FloatMultiply(down, minus_one);
    const Float against = e_.FloatMultiply(signed_across, minus_one);
    const Float x_or_z = e_.FloatSelect(is_y, across, signed_across);
    const Float x = e_.FloatSelect(is_x, sign, x_or_z);
    const Float y = e_.FloatSelect(is_y, sign, up);
    const Float z_or_y = e_.FloatSelect(is_y, signed_down, sign);
    const Float z = e_.FloatSelect(is_x, against, z_or_y);
    return {x, y, z};
  }

 private:
  Emitter& e_;
};

}  // namespace rex::gpu::fetch
