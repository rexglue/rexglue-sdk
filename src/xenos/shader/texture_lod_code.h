/**
 * @file        xenos/shader/texture_lod_code.h
 * @brief       The shader code steps of the Xenos level of detail, the mip levels that a texture
 * fetch reads and the gradients of a pixel quad, written once for the shader translators.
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

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu::fetch {

namespace detail {

/**
 * floor(64 log2(1 + j / 64)) - j for j from 0 to 63, a number from 0 to 5. Entry b holds bit b of
 * the numbers, j from 0 to 31 in its first word and from 32 to 63 in its second word.
 */
constexpr std::array<std::array<u32, 2>, 3> MakeLogOffsetBits() {
  std::array<std::array<u32, 2>, 3> bits = {};
  for (u32 j = 0; j < 64; ++j) {
    f64 power = 1.0 + j / 64.0;
    u32 log = 0;
    for (u32 digit = 0; digit < 6; ++digit) {
      power *= power;
      log <<= 1;
      if (power >= 2.0) {
        power /= 2.0;
        log |= 1;
      }
    }
    for (u32 bit = 0; bit < 3; ++bit) {
      bits[bit][j / 32] |= (((log - j) >> bit) & 1) << (j % 32);
    }
  }
  return bits;
}

inline constexpr std::array<std::array<u32, 2>, 3> kLogOffsetBits = MakeLogOffsetBits();

}  // namespace detail

/**
 * Emits the level of detail of a texture fetch and the mip levels it reads, in integers from the
 * float32 bits of the gradients, so the levels don't depend on the host sampler.
 *
 * A level, a binary logarithm and a ratio are signed numbers of 64ths in two's complement. The
 * console calculates them this way:
 * - The logarithm of 2^e (1 + f) is 64 e + floor(64 log2(1 + j / 64)), with j the first 6 bits of
 *   f. The logarithm of a gradient component in texels is the sum of the logarithms of the
 *   component and of the size of the axis.
 * - A gradient component is a number under every exponent, with a magnitude of at most 131008. A
 *   magnitude below 2^-46 is 0.
 * - The computed level is the logarithm of the longer of the two gradients, -256 levels for two
 *   gradients of 0.
 * - An anisotropy filter takes the logarithm of the length ratio of the footprint off the level.
 * - The value of setTexLOD adds to the level, then the LOD biases of the fetch constant and of the
 *   instruction, and the mip level fields of the fetch constant limit the sum.
 *
 * The gradient exponent bias fields of the fetch constant have no effect.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value MultiplyLow(Value, Value), the low 32 bits of the unsigned product;
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value Logical(alu::BoolOp, Value, Value) for bools;
 * - Value HighestBit(Value), the index of the highest set bit, with any result for 0.
 *
 * Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class TextureLODCodeEmitter {
 public:
  using Value = Emitter::Value;

  /** The level of the gradients of a fetch. */
  struct GradientLevel {
    /** The level in 64ths, without a bias and a limit. */
    Value level;
    /** A bool, true when the horizontal gradient is as long as the vertical one or longer. */
    Value is_horizontal;
  };

  /** The mip levels that a fetch reads. */
  struct MipLevel {
    /** The first mip level. */
    Value first;
    /**
     * The weight of the mip level after the first one in 64ths, 0 to 64. The fetch reads one level
     * when it is 0.
     */
    Value second_weight;
  };

  /**
   * Creates the level steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TextureLODCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the logarithm of a gradient component.
   *
   * @param bits The float32 bits of the component, in normalized coordinates for each pixel.
   * @return The logarithm of its magnitude, below the logarithm of every other component by 2^19
   *     or more for a component of 0.
   */
  Value GradientLog(Value bits) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value magnitude = LimitGradient(bits);
    const Value exponent = With(alu::IntOp::kShiftRight, magnitude, 23);
    const Value step_at_0 = With(alu::IntOp::kShiftRight, magnitude, 17);
    const Value step = With(alu::IntOp::kAnd, step_at_0, 63);
    const Value any_log = Log(exponent, step);
    const Value log = With(alu::IntOp::kSubtract, any_log, 127 * 64);
    const Value is_zero = IsWith(alu::IntCompare::kLess, exponent, kLowestExponent);
    const Value zero_log = e_.Constant(kZeroLog);
    return e_.Select(is_zero, zero_log, log);
  }

  /**
   * Emits the logarithm of a whole number.
   *
   * @param number The number, such as the texel count of an axis.
   * @return The logarithm, 0 for 0.
   */
  Value WholeLog(Value number) {
    // The OR gives a zero a set bit for emitters with no HighestBit of 0.
    const Value nonzero = With(alu::IntOp::kOr, number, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value left_count = With(alu::IntOp::kXor, highest_bit, 31);
    const Value at_top = e_.Int(alu::IntOp::kShiftLeft, number, left_count);
    const Value step_at_0 = With(alu::IntOp::kShiftRight, at_top, 25);
    const Value step = With(alu::IntOp::kAnd, step_at_0, 63);
    return Log(highest_bit, step);
  }

  /**
   * Emits the logarithm of the length of a gradient. With a, b and c the logarithms of its
   * components in descending order and E(d) the number 2^(d / 64) read as a straight line inside
   * each octave, it is a + floor(32 E(b - a)) + floor(16 E(c - b)).
   *
   * @param logs The logarithms of the components in texels, two for a 2D texture or a cube map and
   *     three for a volume.
   * @return The logarithm of the length.
   */
  Value Length(std::span<const Value> logs) {
    const Value first = e_.Int(alu::IntOp::kSignedMax, logs[0], logs[1]);
    const Value second = Smaller(logs[0], logs[1], first);
    if (logs.size() < 3) {
      const Value share = Share(first, second, 1);
      return e_.Int(alu::IntOp::kAdd, first, share);
    }
    const Value longest = e_.Int(alu::IntOp::kSignedMax, first, logs[2]);
    const Value middle = Smaller(first, logs[2], longest);
    const Value next = e_.Int(alu::IntOp::kSignedMax, second, middle);
    const Value third = Smaller(second, middle, next);
    const Value second_share = Share(longest, next, 1);
    const Value any_third_share = Share(next, third, 2);
    const Value lowest = e_.Constant(kNoGradientLevel);
    const Value has_third = e_.Compare(alu::IntCompare::kSignedGreaterEqual, third, lowest);
    const Value zero = e_.Constant(0);
    const Value third_share = e_.Select(has_third, any_third_share, zero);
    const Value length = e_.Int(alu::IntOp::kAdd, longest, second_share);
    return e_.Int(alu::IntOp::kAdd, length, third_share);
  }

  /**
   * Emits the level of the two gradients of a fetch.
   *
   * @param horizontal The result of Length for the horizontal gradient.
   * @param vertical The result of Length for the vertical gradient.
   * @return The level.
   */
  GradientLevel ComputedLevel(Value horizontal, Value vertical) {
    const Value is_horizontal =
        e_.Compare(alu::IntCompare::kSignedGreaterEqual, horizontal, vertical);
    const Value longer = e_.Select(is_horizontal, horizontal, vertical);
    const Value level = With(alu::IntOp::kSignedMax, longer, kNoGradientLevel);
    return {level, is_horizontal};
  }

  /**
   * Emits the logarithm of the area that the two gradients span. The components keep 10 mantissa
   * bits, and both products 10 bits below the larger sum of the exponents of their factors.
   *
   * @param horizontal The float32 bits of components x and y of the horizontal gradient.
   * @param vertical The float32 bits of components x and y of the vertical gradient.
   * @param size_log The sum of the logarithms of the width and the height.
   * @return The logarithm of the area in texels, far below every other one for an area of 0.
   */
  Value AreaLog(std::span<const Value, 2> horizontal, std::span<const Value, 2> vertical,
                Value size_log) {
    const Product first = GetProduct(horizontal[0], vertical[1]);
    const Product second = GetProduct(horizontal[1], vertical[0]);
    const Value exponent = e_.Int(alu::IntOp::kMax, first.exponent, second.exponent);
    const Value first_part = CutProduct(first, exponent);
    const Value second_part = CutProduct(second, exponent);
    const Value sign_difference = e_.Int(alu::IntOp::kXor, first.sign, second.sign);
    const Value is_sum = IsWith(alu::IntCompare::kGreater, sign_difference, 0x7FFFFFFF);
    const Value sum = e_.Int(alu::IntOp::kAdd, first_part, second_part);
    const Value difference = e_.Int(alu::IntOp::kSubtract, first_part, second_part);
    const Value signed_area = e_.Select(is_sum, sum, difference);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, signed_area);
    const Value area = e_.Int(alu::IntOp::kSignedMax, signed_area, negated);

    const Value area_log = WholeLog(area);
    const Value unit_exponent = With(alu::IntOp::kSubtract, exponent, 2 * 127 + kAreaBits);
    const Value unit_log = With(alu::IntOp::kShiftLeft, unit_exponent, 6);
    const Value log = e_.Int(alu::IntOp::kAdd, area_log, unit_log);
    const Value texel_log = e_.Int(alu::IntOp::kAdd, log, size_log);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, area, zero);
    const Value zero_log = e_.Constant(kZeroLog);
    return e_.Select(is_zero, zero_log, texel_log);
  }

  /**
   * Emits the logarithm of the length ratio of the footprint, twice the computed level less the
   * logarithm of the area and the anisotropy bias, and at most the computed level.
   *
   * @param level The computed level.
   * @param area_log The result of AreaLog.
   * @param bias The anisotropy bias field of the fetch constant, 0 to 15, in eighths of a level.
   * @return The logarithm of the ratio. A number of 0 or less is no anisotropy.
   */
  Value Ratio(Value level, Value area_log, Value bias) {
    const Value doubled = With(alu::IntOp::kShiftLeft, level, 1);
    const Value difference = e_.Int(alu::IntOp::kSubtract, doubled, area_log);
    const Value bias_log = With(alu::IntOp::kShiftLeft, bias, 3);
    const Value any_ratio = e_.Int(alu::IntOp::kSubtract, difference, bias_log);
    const Value highest = With(alu::IntOp::kSignedMax, level, 0);
    const Value larger = e_.Int(alu::IntOp::kSignedMax, any_ratio, highest);
    return Smaller(any_ratio, highest, larger);
  }

  /**
   * Emits the level of an anisotropic fetch.
   *
   * @param level The computed level.
   * @param ratio The result of Ratio.
   * @param aniso_filter The anisotropy filter, 0 and 1 for none and 2 to 5 for a ratio of up to 2,
   *     4, 8 and 16.
   * @return The level less the ratio that the filter allows.
   */
  Value AnisotropicLevel(Value level, Value ratio, Value aniso_filter) {
    const Value highest_octave = With(alu::IntOp::kSubtract, aniso_filter, 1);
    const Value any_highest = With(alu::IntOp::kShiftLeft, highest_octave, 6);
    const Value zero = e_.Constant(0);
    const Value is_on = IsWith(alu::IntCompare::kGreater, aniso_filter, 1);
    const Value highest = e_.Select(is_on, any_highest, zero);
    const Value positive = e_.Int(alu::IntOp::kSignedMax, ratio, zero);
    const Value allowed = e_.Int(alu::IntOp::kMin, positive, highest);
    return e_.Int(alu::IntOp::kSubtract, level, allowed);
  }

  /**
   * Emits the level that setTexLOD sets, cut toward zero to 64ths. An infinity and a NaN are large
   * numbers of their sign.
   *
   * @param bits The float32 bits of the value.
   * @return The level, at most 2^24 in magnitude.
   */
  Value RegisterLevel(Value bits) {
    const Value exponent_at_0 = With(alu::IntOp::kShiftRight, bits, 23);
    const Value exponent = With(alu::IntOp::kAnd, exponent_at_0, 0xFF);
    const Value stored_mantissa = With(alu::IntOp::kAnd, bits, 0x7FFFFF);
    const Value mantissa = With(alu::IntOp::kOr, stored_mantissa, 0x800000);
    // The mantissa counts 64ths at the exponent field 144.
    const Value whole_exponent = e_.Constant(144);
    const Value distance = e_.Int(alu::IntOp::kSubtract, whole_exponent, exponent);
    const Value count = With(alu::IntOp::kMin, distance, 31);
    const Value in_range = e_.Int(alu::IntOp::kShiftRight, mantissa, count);
    const Value is_past = e_.Compare(alu::IntCompare::kGreater, exponent, whole_exponent);
    const Value past = e_.Constant(0x1000000);
    const Value magnitude = e_.Select(is_past, past, in_range);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, magnitude);
    const Value is_negative = IsWith(alu::IntCompare::kGreater, bits, 0x7FFFFFFF);
    return e_.Select(is_negative, negated, magnitude);
  }

  /**
   * Emits the sum of a level and the LOD biases.
   *
   * @param level The level.
   * @param constant_bias The LOD bias field of the fetch constant, signed, in 32nds of a level.
   * @param instruction_bias The LOD bias field of the instruction, signed, in 16ths of a level.
   * @return The level with the biases.
   */
  Value BiasedLevel(Value level, Value constant_bias, Value instruction_bias) {
    const Value constant_level = With(alu::IntOp::kShiftLeft, constant_bias, 1);
    const Value instruction_level = With(alu::IntOp::kShiftLeft, instruction_bias, 2);
    const Value sum = e_.Int(alu::IntOp::kAdd, level, constant_level);
    return e_.Int(alu::IntOp::kAdd, sum, instruction_level);
  }

  /**
   * Emits the test that selects the minification filter and the minification walk bit.
   *
   * @param level The result of BiasedLevel, before the mip level limits.
   * @return A bool, false for the magnification filter.
   */
  Value IsMinified(Value level) {
    const Value one = e_.Constant(1);
    return e_.Compare(alu::IntCompare::kSignedGreaterEqual, level, one);
  }

  /**
   * Emits the limits of a level. The highest level wins over a higher lowest level. A texture with
   * no base address has no mip level 0 when its highest level is above 0.
   *
   * @param level The result of BiasedLevel.
   * @param lowest The lowest mip level field of the fetch constant.
   * @param highest The highest mip level field of the fetch constant.
   * @param sizes The texel counts of the axes of mip level 0.
   * @param level_count The mip levels that the host view has, 1 or more.
   * @param has_base A bool, true when the fetch constant holds a base address.
   * @return The level, 0 or more.
   */
  Value LimitedLevel(Value level, Value lowest, Value highest, std::span<const Value> sizes,
                     Value level_count, Value has_base) {
    Value longest = sizes[0];
    for (size_t axis = 1; axis < sizes.size(); ++axis) {
      longest = e_.Int(alu::IntOp::kMax, longest, sizes[axis]);
    }
    const Value last_of_size = e_.HighestBit(longest);
    const Value last_of_view = With(alu::IntOp::kSubtract, level_count, 1);
    const Value last = e_.Int(alu::IntOp::kMin, last_of_size, last_of_view);
    const Value zero = e_.Constant(0);
    const Value one = e_.Constant(1);
    const Value first = e_.Select(has_base, zero, one);
    const Value any_lowest = e_.Int(alu::IntOp::kMin, lowest, last);
    const Value lowest_level = e_.Int(alu::IntOp::kMax, any_lowest, first);
    const Value highest_level = e_.Int(alu::IntOp::kMin, highest, last);
    const Value lowest_limit = With(alu::IntOp::kShiftLeft, lowest_level, 6);
    const Value highest_limit = With(alu::IntOp::kShiftLeft, highest_level, 6);
    const Value raised = e_.Int(alu::IntOp::kSignedMax, level, lowest_limit);
    return e_.Int(alu::IntOp::kMin, raised, highest_limit);
  }

  /**
   * Emits the mip levels of a fetch.
   *
   * @param level The result of LimitedLevel.
   * @param mip_filter The mip filter, 0 for the nearest level, 1 for a blend of two levels and 2
   *     for level 0. 3 reads as 1.
   * @param threshold The trilinear threshold field of the fetch constant, 0 to 3. The blend starts
   *     0, 1/6, 1/4 or 3/8 of a level above the first level and ends as much below the second one.
   * @return The levels.
   */
  MipLevel MipLevels(Value level, Value mip_filter, Value threshold) {
    const Value rounded = With(alu::IntOp::kAdd, level, 32);
    const Value nearest = With(alu::IntOp::kShiftRight, rounded, 6);
    const Value whole = With(alu::IntOp::kShiftRight, level, 6);
    const Value fraction = With(alu::IntOp::kAnd, level, 63);

    // (fraction - 64 t) / (1 - 2 t), as fraction, (3 fraction - 32) / 2, 2 fraction - 32 and
    // 4 fraction - 96.
    const Value scales = e_.Constant(0x4231);
    const Value scale_offset = With(alu::IntOp::kShiftLeft, threshold, 2);
    const Value scale_at_0 = e_.Int(alu::IntOp::kShiftRight, scales, scale_offset);
    const Value scale = With(alu::IntOp::kAnd, scale_at_0, 15);
    const Value starts = e_.Constant(0x60202000);
    const Value start_offset = With(alu::IntOp::kShiftLeft, threshold, 3);
    const Value start_at_0 = e_.Int(alu::IntOp::kShiftRight, starts, start_offset);
    const Value start = With(alu::IntOp::kAnd, start_at_0, 0xFF);
    const Value scaled = e_.MultiplyLow(fraction, scale);
    const Value above_start = e_.Int(alu::IntOp::kSubtract, scaled, start);
    const Value halved = With(alu::IntOp::kSignedShiftRight, above_start, 1);
    const Value is_sixth = IsWith(alu::IntCompare::kEqual, threshold, 1);
    const Value any_weight = e_.Select(is_sixth, halved, above_start);
    const Value zero = e_.Constant(0);
    const Value not_below = e_.Int(alu::IntOp::kSignedMax, any_weight, zero);
    const Value weight = With(alu::IntOp::kMin, not_below, 64);

    const Value blend_bit = With(alu::IntOp::kAnd, mip_filter, 1);
    const Value is_blended = IsWith(alu::IntCompare::kNotEqual, blend_bit, 0);
    const Value is_nearest = IsWith(alu::IntCompare::kEqual, mip_filter, 0);
    const Value nearest_or_base = e_.Select(is_nearest, nearest, zero);
    const Value first = e_.Select(is_blended, whole, nearest_or_base);
    const Value second_weight = e_.Select(is_blended, weight, zero);
    return {first, second_weight};
  }

  /**
   * Emits the texel count of an axis at a mip level.
   *
   * @param size The texel count of mip level 0.
   * @param level The mip level, 0 to 31.
   * @return The texel count, 1 or more.
   */
  Value LevelSize(Value size, Value level) {
    const Value shifted = e_.Int(alu::IntOp::kShiftRight, size, level);
    return With(alu::IntOp::kMax, shifted, 1);
  }

  /**
   * Emits the result of getCompTexLOD or a weight of getWeights.
   *
   * @param level The number in 64ths, below 2^24 in magnitude.
   * @return The float32 bits of the number.
   */
  Value LevelBits(Value level) {
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, level);
    const Value magnitude = e_.Int(alu::IntOp::kSignedMax, level, negated);
    const Value nonzero = With(alu::IntOp::kOr, magnitude, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(23);
    const Value left_count = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    // The highest set bit is at bit 23, where it adds 1 to the exponent field below it.
    const Value mantissa = e_.Int(alu::IntOp::kShiftLeft, magnitude, left_count);
    const Value exponent = With(alu::IntOp::kAdd, highest_bit, 127 - 6 - 1);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kAdd, mantissa, exponent_field);
    const Value sign_bit = With(alu::IntOp::kAnd, level, UINT32_C(0x80000000));
    const Value signed_bits = e_.Int(alu::IntOp::kOr, bits, sign_bit);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, level, zero);
    return e_.Select(is_zero, zero, signed_bits);
  }

 private:
  /** The logarithm of 0, below every other one by more than the logarithm of an axis. */
  static constexpr u32 kZeroLog = static_cast<u32>(-(1 << 20));
  /** The level of two gradients of 0. */
  static constexpr u32 kNoGradientLevel = static_cast<u32>(-256 * 64);
  /** The float32 bits of 131008, the largest gradient. */
  static constexpr u32 kLargestGradient = 0x47FFE000;
  /** The exponent field of the smallest gradient that is not 0. */
  static constexpr u32 kLowestExponent = 127 - 46;
  /** The bits of the products of AreaLog below the exponent. */
  static constexpr u32 kAreaBits = 10;

  /** The product of two gradient components with 10 mantissa bits each. */
  struct Product {
    /** The product of the mantissas, 0 when a component is 0. */
    Value mantissa;
    /** The sum of the exponent fields, 0 when a component is 0. */
    Value exponent;
    /** The sign in bit 31. */
    Value sign;
  };

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** The bits of the magnitude of a gradient component. */
  Value LimitGradient(Value bits) {
    const Value magnitude = With(alu::IntOp::kAnd, bits, 0x7FFFFFFF);
    return With(alu::IntOp::kMin, magnitude, kLargestGradient);
  }

  /** The logarithm from the exponent and the first 6 bits of the mantissa. */
  Value Log(Value exponent, Value step) {
    const Value position = With(alu::IntOp::kAnd, step, 31);
    const Value is_upper = IsWith(alu::IntCompare::kGreater, step, 31);
    Value offset = GetOffsetBit(0, position, is_upper);
    for (u32 bit = 1; bit < 3; ++bit) {
      const Value offset_bit = GetOffsetBit(bit, position, is_upper);
      const Value placed = With(alu::IntOp::kShiftLeft, offset_bit, bit);
      offset = e_.Int(alu::IntOp::kOr, offset, placed);
    }
    const Value exponent_log = With(alu::IntOp::kShiftLeft, exponent, 6);
    const Value fraction_log = e_.Int(alu::IntOp::kAdd, step, offset);
    return e_.Int(alu::IntOp::kAdd, exponent_log, fraction_log);
  }

  /** One bit of the number that detail::kLogOffsetBits holds for a step. */
  Value GetOffsetBit(u32 bit, Value position, Value is_upper) {
    const Value lower_word = e_.Constant(detail::kLogOffsetBits[bit][0]);
    const Value upper_word = e_.Constant(detail::kLogOffsetBits[bit][1]);
    const Value word = e_.Select(is_upper, upper_word, lower_word);
    const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, position);
    return With(alu::IntOp::kAnd, at_0, 1);
  }

  /** The smaller one of two signed numbers, from the larger one. */
  Value Smaller(Value a, Value b, Value larger) {
    const Value sum = e_.Int(alu::IntOp::kAdd, a, b);
    return e_.Int(alu::IntOp::kSubtract, sum, larger);
  }

  /**
   * floor(2^(6 - octave) E(smaller - larger)) of Length, which adds a shorter component to the
   * logarithm of a longer one.
   */
  Value Share(Value larger, Value smaller, u32 octave) {
    const Value difference = e_.Int(alu::IntOp::kSubtract, smaller, larger);
    const Value whole = With(alu::IntOp::kSignedShiftRight, difference, 6);
    const Value fraction = With(alu::IntOp::kAnd, difference, 63);
    const Value raised = With(alu::IntOp::kAdd, fraction, 64);
    const Value first_octave = e_.Constant(octave);
    const Value distance = e_.Int(alu::IntOp::kSubtract, first_octave, whole);
    const Value count = With(alu::IntOp::kMin, distance, 31);
    return e_.Int(alu::IntOp::kShiftRight, raised, count);
  }

  Product GetProduct(Value a, Value b) {
    const Value a_magnitude = LimitGradient(a);
    const Value b_magnitude = LimitGradient(b);
    const Value a_exponent = With(alu::IntOp::kShiftRight, a_magnitude, 23);
    const Value b_exponent = With(alu::IntOp::kShiftRight, b_magnitude, 23);
    const Value lower_exponent = e_.Int(alu::IntOp::kMin, a_exponent, b_exponent);
    const Value is_zero = IsWith(alu::IntCompare::kLess, lower_exponent, kLowestExponent);
    const Value a_mantissa = GetMantissa(a_magnitude);
    const Value b_mantissa = GetMantissa(b_magnitude);
    const Value any_mantissa = e_.MultiplyLow(a_mantissa, b_mantissa);
    const Value any_exponent = e_.Int(alu::IntOp::kAdd, a_exponent, b_exponent);
    const Value zero = e_.Constant(0);
    const Value mantissa = e_.Select(is_zero, zero, any_mantissa);
    const Value exponent = e_.Select(is_zero, zero, any_exponent);
    const Value sign = e_.Int(alu::IntOp::kXor, a, b);
    return {mantissa, exponent, sign};
  }

  /** The first 10 mantissa bits of a float32 below its leading bit. */
  Value GetMantissa(Value bits) {
    const Value at_0 = With(alu::IntOp::kShiftRight, bits, 13);
    const Value stored = With(alu::IntOp::kAnd, at_0, 0x3FF);
    return With(alu::IntOp::kOr, stored, 0x400);
  }

  /** The product in units of 2^(exponent - kAreaBits). */
  Value CutProduct(const Product& product, Value exponent) {
    const Value distance = e_.Int(alu::IntOp::kSubtract, exponent, product.exponent);
    const Value any_count = With(alu::IntOp::kAdd, distance, kAreaBits);
    const Value count = With(alu::IntOp::kMin, any_count, 31);
    return e_.Int(alu::IntOp::kShiftRight, product.mantissa, count);
  }

  Emitter& e_;
};

/**
 * Emits the gradients of a pixel quad that getGradients returns and that a fetch with a computed
 * level of detail reads, in integers from the float32 bits of the coordinates of the pixels.
 *
 * A gradient component is the difference of the coordinates of two pixels, cut toward zero to 10
 * mantissa bits and to a multiple of 2^-24, and at most 131008 in magnitude. For a cube map both
 * coordinates are limited to 1 to 2, and their difference is exact before that cut. For any other
 * texture the coordinate with the smaller exponent is first cut toward zero to the unit of the last
 * mantissa bit of the other one. An infinity and a NaN are large numbers. A denormal is 0, and so
 * is a coordinate 11 or more octaves below the other one.
 *
 * The emitter provides what TextureLODCodeEmitter takes. Every shift is below 32, and no step is a
 * float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class QuadGradientCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the gradient steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit QuadGradientCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the range of a face coordinate of a cube map.
   *
   * @param bits The float32 bits of the coordinate.
   * @return The float32 bits of the coordinate limited to 1 to 2.
   */
  Value LimitFaceCoordinate(Value bits) {
    const Value raised = With(alu::IntOp::kSignedMax, bits, UINT32_C(0x3F800000));
    return With(alu::IntOp::kMin, raised, UINT32_C(0x40000000));
  }

  /**
   * Emits one gradient component, the exact difference of two cube coordinates or the difference
   * after the cut of the smaller coordinate.
   *
   * @param end The float32 bits of the coordinate at the top right pixel for a horizontal gradient
   *     and at the bottom left pixel for a vertical one.
   * @param start The float32 bits of the coordinate at the top left pixel.
   * @param operand_mask The bits that stay of the smaller mantissa after its shift to the exponent
   *     of the larger one. It is 0xFFFFFFFF for coordinates of a cube map from LimitFaceCoordinate
   *     and 0xFFFFFF80 for any other coordinate.
   * @return The float32 bits of the component.
   */
  Value Difference(Value end, Value start, Value operand_mask) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value end_magnitude = With(alu::IntOp::kAnd, end, 0x7FFFFFFF);
    const Value start_magnitude = With(alu::IntOp::kAnd, start, 0x7FFFFFFF);
    const Value larger = e_.Int(alu::IntOp::kMax, end_magnitude, start_magnitude);
    const Value smaller = e_.Int(alu::IntOp::kMin, end_magnitude, start_magnitude);
    const Value is_start_larger =
        e_.Compare(alu::IntCompare::kLess, end_magnitude, start_magnitude);
    const Value negated_start = With(alu::IntOp::kXor, start, UINT32_C(0x80000000));
    const Value signed_larger = e_.Select(is_start_larger, negated_start, end);
    const Value sign = With(alu::IntOp::kAnd, signed_larger, UINT32_C(0x80000000));

    const Value exponent = With(alu::IntOp::kShiftRight, larger, 23);
    const Value smaller_exponent = With(alu::IntOp::kShiftRight, smaller, 23);
    const Value distance = e_.Int(alu::IntOp::kSubtract, exponent, smaller_exponent);
    const Value count = With(alu::IntOp::kMin, distance, 31);
    const Value is_lost = IsWith(alu::IntCompare::kGreater, distance, 10);
    const Value zero = e_.Constant(0);
    const Value larger_mantissa = GetMantissa(larger, exponent);
    const Value any_smaller_mantissa = GetMantissa(smaller, smaller_exponent);
    const Value smaller_mantissa = e_.Select(is_lost, zero, any_smaller_mantissa);
    const Value shifted_mantissa = e_.Int(alu::IntOp::kShiftRight, smaller_mantissa, count);
    const Value cut_mantissa = e_.Int(alu::IntOp::kAnd, shifted_mantissa, operand_mask);
    const Value negated_mantissa = e_.Int(alu::IntOp::kSubtract, zero, cut_mantissa);
    const Value sign_difference = e_.Int(alu::IntOp::kXor, end, start);
    const Value is_sum = IsWith(alu::IntCompare::kGreater, sign_difference, 0x7FFFFFFF);
    const Value term = e_.Select(is_sum, cut_mantissa, negated_mantissa);
    const Value magnitude = e_.Int(alu::IntOp::kAdd, larger_mantissa, term);

    const Value nonzero = With(alu::IntOp::kOr, magnitude, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value left_count = With(alu::IntOp::kXor, highest_bit, 31);
    const Value at_top = e_.Int(alu::IntOp::kShiftLeft, magnitude, left_count);
    const Value mantissa_at_0 = With(alu::IntOp::kShiftRight, at_top, 8);
    const Value mantissa = With(alu::IntOp::kAnd, mantissa_at_0, 0x7FFFFF);
    const Value raised_exponent = e_.Int(alu::IntOp::kAdd, exponent, highest_bit);
    const Value result_exponent = With(alu::IntOp::kSubtract, raised_exponent, kLeadingBit);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, result_exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kOr, exponent_field, mantissa);
    // From 2^-14 on 10 mantissa bits stay, and one less for each octave below.
    const Value cut_exponent = With(alu::IntOp::kMin, result_exponent, kHalfNormalExponent);
    const Value cut_base = e_.Constant(kHalfNormalExponent + 13);
    const Value any_cut_count = e_.Int(alu::IntOp::kSubtract, cut_base, cut_exponent);
    const Value cut_count = With(alu::IntOp::kMin, any_cut_count, 31);
    const Value all_bits = e_.Constant(UINT32_C(0xFFFFFFFF));
    const Value mask = e_.Int(alu::IntOp::kShiftLeft, all_bits, cut_count);
    const Value cut = e_.Int(alu::IntOp::kAnd, bits, mask);
    const Value limited = With(alu::IntOp::kMin, cut, kLargestGradient);
    const Value signed_bits = e_.Int(alu::IntOp::kOr, limited, sign);

    const Value lowest_exponent = e_.Constant(kHalfNormalExponent - 10);
    const Value is_in_range =
        e_.Compare(alu::IntCompare::kSignedGreaterEqual, result_exponent, lowest_exponent);
    const Value is_nonzero = e_.Compare(alu::IntCompare::kNotEqual, magnitude, zero);
    const Value has_result = e_.Logical(alu::BoolOp::kAnd, is_in_range, is_nonzero);
    return e_.Select(has_result, signed_bits, zero);
  }

 private:
  /** The bit of the leading mantissa bit in the sum of Difference. */
  static constexpr u32 kLeadingBit = 30;
  /** The float32 exponent field of 2^-14, the smallest normal float16. */
  static constexpr u32 kHalfNormalExponent = 127 - 14;
  /** The float32 bits of 131008. */
  static constexpr u32 kLargestGradient = 0x47FFE000;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** The mantissa of a float32 magnitude with its leading bit at kLeadingBit, 0 for a denormal. */
  Value GetMantissa(Value magnitude, Value exponent) {
    const Value shifted = With(alu::IntOp::kShiftLeft, magnitude, kLeadingBit - 23);
    const Value stored = With(alu::IntOp::kAnd, shifted, UINT32_C(0x3FFFFF80));
    const Value mantissa = With(alu::IntOp::kOr, stored, u32{1} << kLeadingBit);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, exponent, zero);
    return e_.Select(is_zero, zero, mantissa);
  }

  Emitter& e_;
};

/**
 * Emits the read of the coordinates that the pixels of a quad hold, from fine derivatives of whole
 * numbers. A derivative of two whole numbers below 65536 is their exact difference, so the read
 * keeps the bits of every float32, a NaN and a denormal too.
 *
 * The caller takes the fine derivatives of the results of Halves and of the lowest bits of the
 * pixel position, and the vertical fine derivative of the result of Other for the row. The steps
 * give the same corners for a quad that starts at an even or an odd pixel position.
 *
 * The emitter provides `Value Constant(u32)`, `Value Int(alu::IntOp, Value, Value)`,
 * `Value Compare(alu::IntCompare, Value, Value)`, a bool, and
 * `Value Select(Value condition, Value if_true, Value if_false)`. No step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class QuadReadCodeEmitter {
 public:
  using Value = Emitter::Value;

  /** The values of the four pixels of a quad, as one of the pixels reads them. */
  struct Pixels {
    Value own;
    /** The value of the other pixel in the row. */
    Value row;
    /** The value of the other pixel in the column. */
    Value column;
    Value diagonal;
  };

  /**
   * Creates the read steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit QuadReadCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the halves of the bits of a float32.
   *
   * @param bits The bits.
   * @return The low and the high 16 bits.
   */
  std::array<Value, 2> Halves(Value bits) {
    const Value low = With(alu::IntOp::kAnd, bits, 0xFFFF);
    const Value high = With(alu::IntOp::kShiftRight, bits, 16);
    return {low, high};
  }

  /**
   * Emits the test for the left pixel of a row or the upper pixel of a column, the one that a
   * derivative subtracts.
   *
   * @param parity The lowest bit of the position of this pixel along the axis.
   * @param derivative The fine derivative of the parity along the axis, in two's complement.
   * @return A bool.
   */
  Value IsFirst(Value parity, Value derivative) {
    const Value doubled = With(alu::IntOp::kShiftLeft, parity, 1);
    const Value one = e_.Constant(1);
    const Value first_derivative = e_.Int(alu::IntOp::kSubtract, one, doubled);
    return e_.Compare(alu::IntCompare::kEqual, derivative, first_derivative);
  }

  /**
   * Emits the value of the other pixel of a row or a column.
   *
   * @param own The value of this pixel, a whole number below 65536.
   * @param derivative The fine derivative of the value along the axis, in two's complement.
   * @param is_first The result of IsFirst for the axis.
   * @return The value of the other pixel.
   */
  Value Other(Value own, Value derivative, Value is_first) {
    const Value sum = e_.Int(alu::IntOp::kAdd, own, derivative);
    const Value difference = e_.Int(alu::IntOp::kSubtract, own, derivative);
    return e_.Select(is_first, sum, difference);
  }

  /**
   * Emits the value of the pixel at one corner of the quad.
   *
   * @param pixels The values of the pixels.
   * @param is_left The result of IsFirst for the row.
   * @param is_upper The result of IsFirst for the column.
   * @param is_right_corner True for a corner on the right.
   * @param is_lower_corner True for a corner at the bottom.
   * @return The value.
   */
  Value Corner(const Pixels& pixels, Value is_left, Value is_upper, bool is_right_corner,
               bool is_lower_corner) {
    const Value own_row = Pick(is_left, pixels.own, pixels.row, is_right_corner);
    const Value other_row = Pick(is_left, pixels.column, pixels.diagonal, is_right_corner);
    return Pick(is_upper, own_row, other_row, is_lower_corner);
  }

  /**
   * Emits the bits of a float32 from its halves.
   *
   * @param low The low 16 bits.
   * @param high The high 16 bits.
   * @return The bits.
   */
  Value Join(Value low, Value high) {
    const Value placed = With(alu::IntOp::kShiftLeft, high, 16);
    return e_.Int(alu::IntOp::kOr, low, placed);
  }

 private:
  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  /** The value of the first or the second pixel of a pair. */
  Value Pick(Value is_first, Value own, Value other, bool is_second) {
    return is_second ? e_.Select(is_first, other, own) : e_.Select(is_first, own, other);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
