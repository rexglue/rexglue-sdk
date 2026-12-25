/**
 * @file        shadergen/texture_anisotropy_code.h
 * @brief       The shader code steps of the taps of an anisotropic Xenos texture fetch.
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

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/texture_coordinate_code.h"

namespace rex::gpu::fetch {

/**
 * Emits the taps of an anisotropic fetch, in integers from the ratio of the footprint and the
 * float32 bits of the longer gradient, so the taps don't depend on the host sampler. Each tap is a
 * point or a bilinear fetch.
 *
 * The console takes n taps on a line through the coordinate of the fetch:
 * - n is the smallest even number whose binary logarithm in 64ths is not below the ratio, at most
 *   the ratio that the anisotropy filter allows. A ratio of 0 or less, an anisotropy filter that is
 *   off or a walk bit of 0 gives one tap.
 * - Tap i is (2 i - (n - 1)) h from the coordinate, with h the gradient over 2 n. The gradient, the
 *   reciprocal of 2 n and their product keep 10 mantissa bits each. For a ratio below half an
 *   octave a power of two makes h smaller. An h below 2^-15 is 0.
 * - The distance of a tap from the coordinate is cut toward zero to a multiple of 2^-24.
 * - With W the smallest power of two not below n, the middle W - n taps have the weight 2 / W and
 *   the others 1 / W.
 *
 * The emitter provides what TexelCoordinateCodeEmitter takes, and HighestBit(Value), the index of
 * the highest set bit. Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class AnisotropicTapCodeEmitter {
 public:
  using Value = Emitter::Value;
  using NormalizedCoordinate = TexelCoordinateCodeEmitter<Emitter>::NormalizedCoordinate;

  /** The first tap of a fetch and the distance of two taps, along one axis. */
  struct TapLine {
    NormalizedCoordinate first;
    /** Half the distance from a tap to the next one. */
    NormalizedCoordinate half_step;
  };

  /**
   * Creates the tap steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit AnisotropicTapCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the number of taps.
   *
   * @param ratio The result of TextureLODCodeEmitter::Ratio.
   * @param aniso_filter The anisotropy filter, 0 to 7.
   * @param walk The anisotropy walk bit of the magnification or the minification filter.
   * @return 1, or an even number up to 16.
   */
  Value Count(Value ratio, Value aniso_filter, Value walk) {
    // One step for each statement, so every compiler emits the steps in the same order.
    Value any_count = e_.Constant(2);
    for (size_t i = 0; i < kCountRatios.size(); ++i) {
      const Value is_above = IsWith(alu::IntCompare::kGreater, ratio, kCountRatios[i]);
      const Value count = e_.Constant(2 * static_cast<u32>(i) + 4);
      any_count = e_.Select(is_above, count, any_count);
    }
    const Value one = e_.Constant(1);
    const Value doubled_highest = e_.Int(alu::IntOp::kShiftLeft, one, aniso_filter);
    const Value highest = With(alu::IntOp::kShiftRight, doubled_highest, 1);
    const Value count = e_.Int(alu::IntOp::kMin, any_count, highest);
    const Value has_ratio = e_.Compare(alu::IntCompare::kSignedGreaterEqual, ratio, one);
    const Value has_filter = IsWith(alu::IntCompare::kGreater, aniso_filter, 1);
    const Value has_walk = IsWith(alu::IntCompare::kNotEqual, walk, 0);
    const Value is_wanted = e_.Logical(alu::BoolOp::kAnd, has_ratio, has_filter);
    const Value is_on = e_.Logical(alu::BoolOp::kAnd, is_wanted, has_walk);
    return e_.Select(is_on, count, one);
  }

  /**
   * Emits the binary logarithm of the sum of the weights.
   *
   * @param count The result of Count.
   * @return 0 to 4.
   */
  Value WeightBits(Value count) {
    const Value last = With(alu::IntOp::kSubtract, count, 1);
    const Value doubled = With(alu::IntOp::kShiftLeft, last, 1);
    const Value nonzero = With(alu::IntOp::kOr, doubled, 1);
    return e_.HighestBit(nonzero);
  }

  /**
   * Emits the weight of one tap.
   *
   * @param tap The tap, 0 to count - 1.
   * @param count The result of Count.
   * @param weight_bits The result of WeightBits.
   * @return 1 or 2.
   */
  Value Weight(Value tap, Value count, Value weight_bits) {
    const Value one = e_.Constant(1);
    const Value sum = e_.Int(alu::IntOp::kShiftLeft, one, weight_bits);
    const Value doubled_count = e_.Int(alu::IntOp::kSubtract, sum, count);
    const Value half_count = With(alu::IntOp::kShiftRight, count, 1);
    const Value half_doubled = With(alu::IntOp::kShiftRight, doubled_count, 1);
    const Value first_doubled = e_.Int(alu::IntOp::kSubtract, half_count, half_doubled);
    const Value position = e_.Int(alu::IntOp::kSubtract, tap, first_doubled);
    const Value is_doubled = e_.Compare(alu::IntCompare::kLess, position, doubled_count);
    const Value two = e_.Constant(2);
    return e_.Select(is_doubled, two, one);
  }

  /**
   * Emits the line of the taps along one axis.
   *
   * @param coordinate The normalized coordinate of the fetch.
   * @param gradient The float32 bits of the component of the longer gradient.
   * @param ratio The result of TextureLODCodeEmitter::Ratio.
   * @param count The result of Count.
   * @return The line. One tap is at the coordinate.
   */
  TapLine Line(const NormalizedCoordinate& coordinate, Value gradient, Value ratio, Value count) {
    TexelCoordinateCodeEmitter<Emitter> coordinates(e_);
    const NormalizedCoordinate half_step = HalfStep(gradient, ratio, count);
    const NormalizedCoordinate negated = coordinates.Negate(half_step);
    const Value last = With(alu::IntOp::kSubtract, count, 1);
    const NormalizedCoordinate first = coordinates.Add(coordinate, negated, last);
    return {first, half_step};
  }

  /**
   * Emits the normalized coordinate of one tap along one axis.
   *
   * @param line The result of Line.
   * @param tap The tap, 0 to count - 1.
   * @param count The result of Count.
   * @return The coordinate.
   */
  NormalizedCoordinate Tap(const TapLine& line, Value tap, Value count) {
    const Value half_steps = With(alu::IntOp::kShiftLeft, tap, 1);
    const NormalizedCoordinate place =
        TexelCoordinateCodeEmitter<Emitter>(e_).Add(line.first, line.half_step, half_steps);
    // The coordinate of the fetch is a multiple of 2^-24, so the cut of the distance toward zero
    // rounds the sum up for a tap below the coordinate and down for one above it.
    const Value last = With(alu::IntOp::kSubtract, count, 1);
    const Value lowest_fraction = e_.Constant(0xFF);
    const Value zero = e_.Constant(0);
    const Value is_reversed = IsWith(alu::IntCompare::kGreater, line.half_step.whole, 0x7FFFFFFF);
    const Value is_first_half = e_.Compare(alu::IntCompare::kLess, half_steps, last);
    const Value is_second_half = e_.Compare(alu::IntCompare::kGreater, half_steps, last);
    const Value is_below = e_.Select(is_reversed, is_second_half, is_first_half);
    const Value rounding = e_.Select(is_below, lowest_fraction, zero);
    const Value raised_fraction = e_.Int(alu::IntOp::kAdd, place.fraction, rounding);
    const Value is_carried = e_.Compare(alu::IntCompare::kLess, raised_fraction, rounding);
    const Value one = e_.Constant(1);
    const Value carry = e_.Select(is_carried, one, zero);
    const Value whole = e_.Int(alu::IntOp::kAdd, place.whole, carry);
    const Value fraction = With(alu::IntOp::kAnd, raised_fraction, 0xFFFFFF00);
    return {whole, fraction};
  }

 private:
  /** The highest ratio of 2, 4, 6, 8, 10, 12 and 14 taps, floor(64 log2(n)). */
  static constexpr std::array<u32, 7> kCountRatios = {64, 128, 165, 192, 212, 229, 243};
  /** The float32 bits of 131008, the largest gradient. */
  static constexpr u32 kLargestGradient = 0x47FFE000;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  NormalizedCoordinate HalfStep(Value gradient, Value ratio, Value count) {
    const Value any_magnitude = With(alu::IntOp::kAnd, gradient, 0x7FFFFFFF);
    const Value magnitude = With(alu::IntOp::kMin, any_magnitude, kLargestGradient);
    const Value exponent = With(alu::IntOp::kShiftRight, magnitude, 23);
    const Value mantissa_at_0 = With(alu::IntOp::kShiftRight, magnitude, 13);
    const Value stored_mantissa = With(alu::IntOp::kAnd, mantissa_at_0, 0x3FF);
    const Value mantissa = With(alu::IntOp::kOr, stored_mantissa, 0x400);

    // 1 / (2 n) is the reciprocal mantissa times 2^(-10 - octave).
    const Value last = With(alu::IntOp::kSubtract, count, 1);
    const Value index = With(alu::IntOp::kShiftRight, last, 1);
    const Value octaves = e_.Constant(0x55554432);
    const Value octave_offset = With(alu::IntOp::kShiftLeft, index, 2);
    const Value octave_at_0 = e_.Int(alu::IntOp::kShiftRight, octaves, octave_offset);
    const Value octave = With(alu::IntOp::kAnd, octave_at_0, 15);
    const Value is_6 = IsWith(alu::IntCompare::kEqual, count, 6);
    const Value is_10 = IsWith(alu::IntCompare::kEqual, count, 10);
    const Value is_12 = IsWith(alu::IntCompare::kEqual, count, 12);
    const Value is_14 = IsWith(alu::IntCompare::kEqual, count, 14);
    const Value is_third = e_.Logical(alu::BoolOp::kOr, is_6, is_12);
    const Value whole = e_.Constant(1024);
    const Value third = e_.Constant(1365);
    const Value fifth = e_.Constant(1638);
    const Value seventh = e_.Constant(1170);
    const Value third_or_whole = e_.Select(is_third, third, whole);
    const Value fifth_or_other = e_.Select(is_10, fifth, third_or_whole);
    const Value reciprocal = e_.Select(is_14, seventh, fifth_or_other);

    const Value product = e_.MultiplyLow(mantissa, reciprocal);
    const Value carry = With(alu::IntOp::kShiftRight, product, 21);
    const Value cut_count = With(alu::IntOp::kAdd, carry, 10);
    const Value any_number = e_.Int(alu::IntOp::kShiftRight, product, cut_count);
    const Value lowered_exponent = e_.Int(alu::IntOp::kSubtract, exponent, octave);
    const Value product_exponent = e_.Int(alu::IntOp::kAdd, lowered_exponent, carry);

    // A ratio of 32 and more leaves the step, and one below 4 divides it by 32.
    const Value positive_ratio = With(alu::IntOp::kSignedMax, ratio, 1);
    const Value limited_ratio = With(alu::IntOp::kMin, positive_ratio, 32);
    const Value ratio_bit = e_.HighestBit(limited_ratio);
    const Value five = e_.Constant(5);
    const Value any_fade = e_.Int(alu::IntOp::kSubtract, five, ratio_bit);
    const Value is_low = IsWith(alu::IntCompare::kLess, limited_ratio, 4);
    const Value fade = e_.Select(is_low, five, any_fade);
    const Value step_exponent = e_.Int(alu::IntOp::kSubtract, product_exponent, fade);
    const Value lowest_exponent = e_.Constant(127 - 15);
    const Value is_nonzero =
        e_.Compare(alu::IntCompare::kSignedGreaterEqual, step_exponent, lowest_exponent);
    const Value zero = e_.Constant(0);
    const Value number = e_.Select(is_nonzero, any_number, zero);

    // The number counts 2^(step_exponent - 127 - 10), which is 7 or more bits above 2^-32.
    const Value shift = With(alu::IntOp::kSubtract, step_exponent, 127 + 10 - 32);
    const Value is_above_fraction = IsWith(alu::IntCompare::kGreater, shift, 31);
    const Value fraction_count = With(alu::IntOp::kAnd, shift, 31);
    const Value shifted = e_.Int(alu::IntOp::kShiftLeft, number, fraction_count);
    const Value fraction = e_.Select(is_above_fraction, zero, shifted);
    const Value word_bits = e_.Constant(32);
    const Value whole_distance = e_.Int(alu::IntOp::kSubtract, word_bits, shift);
    const Value whole_count = With(alu::IntOp::kMin, whole_distance, 31);
    const Value small_whole = e_.Int(alu::IntOp::kShiftRight, number, whole_count);
    const Value whole_part = e_.Select(is_above_fraction, shifted, small_whole);
    const Value is_negative = IsWith(alu::IntCompare::kGreater, gradient, 0x7FFFFFFF);
    const NormalizedCoordinate step = {whole_part, fraction};
    return TexelCoordinateCodeEmitter<Emitter>(e_).WithSign(step, is_negative);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
