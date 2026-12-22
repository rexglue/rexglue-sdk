/**
 * @file        shadergen/texture_decode_code.h
 * @brief       The shader code steps that turn the stored bits of a texel into the result of a
 * Xenos texture fetch.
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
#include <type_traits>

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/float16_code.h"
#include "xenos/shader/texture_border_code.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/vertex_fetch_code.h"

#include "shadergen/texture_block_code.h"
#include "shadergen/texture_gamma_code.h"
#include "shadergen/texture_video_code.h"

namespace rex::gpu::fetch {

/**
 * Emits the fetch constant swizzle of one result component.
 *
 * The emitter provides `Value Constant(u32)`, `Value Compare(alu::IntCompare, Value, Value)` and
 * `Value Select(Value condition, Value if_true, Value if_false)`. The steps use alu::IntCompare
 * kEqual.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param components The float32 bits of components x to w before the swizzle.
 * @param selector The swizzle field of the result component. 0 to 3 pick a component, 5 is the
 *     constant 1, and every other value is the constant 0.
 * @return The float32 bits of the result component.
 */
template <typename Emitter>
Emitter::Value EmitTextureSwizzle(Emitter& e,
                                  std::span<const typename Emitter::Value, 4> components,
                                  typename Emitter::Value selector) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  Value result = e.Constant(0);
  const Value one_selector = e.Constant(5);
  const Value is_one = e.Compare(IntCompare::kEqual, selector, one_selector);
  const Value one = e.Constant(UINT32_C(0x3F800000));
  result = e.Select(is_one, one, result);
  for (u32 index = 4; index-- > 0;) {
    const Value number = e.Constant(index);
    const Value is_component = e.Compare(IntCompare::kEqual, selector, number);
    result = e.Select(is_component, components[index], result);
  }
  return result;
}

/**
 * Emits the decode of the stored bits of a texel to the float32 bits of the result components, in
 * integers, so the result doesn't depend on a host view format or a host conversion.
 *
 * The sign mode of a component is 0 for unsigned, 1 for signed, 2 for biased and 3 for gamma.
 * With u the bits of a channel of n bits, its value s is u, the two's complement value or
 * u - 2^(n-1). The gamma sign mode takes the curve of the TextureGammaCurve of the format row, and
 * a row with no curve reads as unsigned. The number mode is 0 for a fraction and 1 for an integer.
 *
 * In integer number mode every fixed point class gives s, cut toward zero to float32.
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
 * The steps use alu::IntOp kAnd, kOr, kXor, kShiftLeft, kShiftRight, kAdd, kSubtract, kMin, kMax
 * and kSignedMax, and alu::IntCompare kEqual, kNotEqual, kLess, kGreater and kSignedGreaterEqual.
 * Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @tparam Gamma The gamma curves, TextureGammaCodeEmitter or a type with its methods that calls
 *     functions of the curves.
 * @tparam Rules The 8 bit rule and the 32nds rule of the block classes, void for the steps of
 *     Fixed and Interpolated, or a type with those two methods that calls functions of the rules.
 */
template <typename Emitter, typename Gamma = TextureGammaCodeEmitter<Emitter>,
          typename Rules = void>
class TexelDecodeCodeEmitter {
 public:
  using Value = Emitter::Value;

  /** The values of a TextureFormatChannel. */
  struct ChannelField {
    Value word;
    Value offset;
    Value width;
    Value grid;
  };

  /**
   * Creates the decode steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TexelDecodeCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the read of a channel of a format that the translator knows.
   *
   * @param word The stored 32 bit word that holds the channel.
   * @param field The bits of the channel, below 32 bits wide.
   * @return The bits of the channel.
   */
  Value Channel(Value word, const TextureFormatChannel& field) {
    const Value at_0 = field.offset ? With(alu::IntOp::kShiftRight, word, field.offset) : word;
    return With(alu::IntOp::kAnd, at_0, (u32{1} << field.width) - 1);
  }

  /**
   * Emits the bit offset of a texel in a unit that is a row of texels.
   *
   * @param position The texel in the unit, counted from 0.
   * @param position_shift TextureFormatRow::position_shift of the format.
   * @param position_flip TextureFormatRow::position_flip of the format.
   * @return The bits to add to the offset of every field.
   */
  Value PositionOffset(Value position, Value position_shift, Value position_flip) {
    const Value flipped = e_.Int(alu::IntOp::kXor, position, position_flip);
    return e_.Int(alu::IntOp::kShiftLeft, flipped, position_shift);
  }

  /**
   * Emits the select of one of the stored words of a texel.
   *
   * @param words The four 32 bit words that the host view gives for the texel or its unit.
   * @param index The word, 0 to 3.
   * @return The word.
   */
  Value Word(std::span<const Value, 4> words, Value index) {
    Value word = words[3];
    for (u32 i = 3; i-- > 0;) {
      const Value is_word = IsWith(alu::IntCompare::kEqual, index, i);
      word = e_.Select(is_word, words[i], word);
    }
    return word;
  }

  /**
   * Emits the read of a channel of a format that is a value at run time.
   *
   * @param words The four 32 bit words that the host view gives for the texel or its unit.
   * @param field The bits of the channel, below 32 bits wide.
   * @param position_offset The result of PositionOffset.
   * @return The bits of the channel.
   */
  Value Channel(std::span<const Value, 4> words, const ChannelField& field, Value position_offset) {
    const Value word = Word(words, field.word);
    const Value shift = e_.Int(alu::IntOp::kAdd, field.offset, position_offset);
    const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, shift);
    const Value one = e_.Constant(1);
    const Value past = e_.Int(alu::IntOp::kShiftLeft, one, field.width);
    const Value mask = With(alu::IntOp::kSubtract, past, 1);
    return e_.Int(alu::IntOp::kAnd, at_0, mask);
  }

  /**
   * Emits the conversion of an unsigned integer times a power of two to float32 bits, cut toward
   * zero to 24 significant bits.
   *
   * @param number The integer.
   * @param exponent_base The float32 exponent field of the integer 1 times the power of two, less
   *     1.
   * @return The float32 bits, 0 for 0.
   */
  Value Truncate(Value number, Value exponent_base) {
    // The OR gives a zero a set bit for emitters with no HighestBit of 0.
    const Value nonzero = With(alu::IntOp::kOr, number, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(23);
    const Value right_distance = e_.Int(alu::IntOp::kSubtract, highest_bit, top_bit);
    const Value right_count = With(alu::IntOp::kMin, right_distance, 31);
    const Value right = e_.Int(alu::IntOp::kShiftRight, number, right_count);
    const Value left_distance = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value left_count = With(alu::IntOp::kMin, left_distance, 31);
    const Value left = e_.Int(alu::IntOp::kShiftLeft, number, left_count);
    const Value is_right = e_.Compare(alu::IntCompare::kGreater, highest_bit, top_bit);
    // The highest set bit is at bit 23, where it adds 1 to the exponent field below it.
    const Value mantissa = e_.Select(is_right, right, left);
    const Value exponent = e_.Int(alu::IntOp::kAdd, highest_bit, exponent_base);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kAdd, mantissa, exponent_field);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, number, zero);
    return e_.Select(is_zero, zero, bits);
  }

  /**
   * Emits the decode of a fixed point channel of 1 to 11 bits (TextureDecodeClass::kFixed).
   *
   * In fraction number mode, with m the grid width of the channel:
   * - unsigned, u / (2^n - 1) rounded half up to a multiple of 2^-2m
   * - signed and biased, with k = n - 1, s / (2^k - 1) clamped to -1 and rounded half up to a
   *   multiple of 2^-2k
   * - a signed or biased channel of 1 bit reads as the 8 bit channel 0 or 255
   * - a signed or biased channel of 4 bits reads as the 8 bit value with the 3 magnitude bits
   *   repeated to 7
   *
   * The grid width equals n, except for a channel of 2 bits with a grid width of 10 and a channel
   * of 4 bits with a grid width of 8.
   *
   * @param channel The bits of the channel.
   * @param width The bit count n of the channel.
   * @param grid The grid width m.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Fixed(Value channel, Value width, Value grid, Value sign, Value number_mode) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value one = e_.Constant(1);
    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value top = e_.Int(alu::IntOp::kShiftLeft, one, width_less_one);
    const SignValue value = GetSignValue(channel, top, sign);
    const Value integer = Integer(value);

    // Unsigned. 2^2n / (2^n - 1) is 2^n + 1 and a rest that rounds up from the top bit on.
    const Value shifted = e_.Int(alu::IntOp::kShiftLeft, channel, width);
    const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, channel);
    const Value top_less_one = With(alu::IntOp::kSubtract, top, 1);
    const Value is_upper = e_.Compare(alu::IntCompare::kGreater, channel, top_less_one);
    const Value zero = e_.Constant(0);
    const Value upper = e_.Select(is_upper, one, zero);
    const Value on_own_grid = e_.Int(alu::IntOp::kAdd, scaled, upper);
    // A channel of 2 or 4 bits on another grid. A third of 2^2m is every second bit below bit 2m,
    // and a fifteenth every fourth bit.
    const Value grid_bits = With(alu::IntOp::kShiftLeft, grid, 1);
    const Value grid_one = e_.Int(alu::IntOp::kShiftLeft, one, grid_bits);
    const Value grid_mask = With(alu::IntOp::kSubtract, grid_one, 1);
    const Value is_four_bits = IsWith(alu::IntCompare::kEqual, width, 4);
    const Value every_second = e_.Constant(UINT32_C(0x55555555));
    const Value every_fourth = e_.Constant(UINT32_C(0x11111111));
    const Value period_bits = e_.Select(is_four_bits, every_fourth, every_second);
    const Value unit = e_.Int(alu::IntOp::kAnd, grid_mask, period_bits);
    const Value units = e_.MultiplyLow(channel, unit);
    const Value on_other_grid = e_.Int(alu::IntOp::kAdd, units, upper);
    const Value has_other_grid = e_.Compare(alu::IntCompare::kNotEqual, width, grid);
    const Value unsigned_number = e_.Select(has_other_grid, on_other_grid, on_own_grid);
    const Value width_bits = With(alu::IntOp::kShiftLeft, width, 1);
    const Value unsigned_bits = e_.Select(has_other_grid, grid_bits, width_bits);
    const Value unit_exponent = e_.Constant(kUnitExponentBase);
    const Value unsigned_base = e_.Int(alu::IntOp::kSubtract, unit_exponent, unsigned_bits);
    const Value unsigned_fraction = Truncate(unsigned_number, unsigned_base);

    const Value is_one_bit = e_.Compare(alu::IntCompare::kEqual, width, one);
    const Value full_byte = e_.Constant(255);
    const Value expanded = e_.MultiplyLow(channel, full_byte);
    const Value wide_channel = e_.Select(is_one_bit, expanded, channel);
    const Value seven = e_.Constant(7);
    const Value channel_bits = e_.Select(is_one_bit, seven, width_less_one);
    const Value wide_top = e_.Int(alu::IntOp::kShiftLeft, one, channel_bits);
    const SignValue wide_value = GetSignValue(wide_channel, wide_top, sign);
    const Value channel_limit = With(alu::IntOp::kSubtract, wide_top, 1);
    const Value channel_magnitude = e_.Int(alu::IntOp::kMin, wide_value.magnitude, channel_limit);
    // The 3 magnitude bits of a channel of 4 bits repeat to 7 bits.
    const Value repeat_4 = With(alu::IntOp::kShiftLeft, channel_magnitude, 4);
    const Value repeat_1 = With(alu::IntOp::kShiftLeft, channel_magnitude, 1);
    const Value repeat_low = With(alu::IntOp::kShiftRight, channel_magnitude, 2);
    const Value repeat_high = e_.Int(alu::IntOp::kOr, repeat_4, repeat_1);
    const Value repeated = e_.Int(alu::IntOp::kOr, repeat_high, repeat_low);
    const Value magnitude = e_.Select(is_four_bits, repeated, channel_magnitude);
    const Value value_bits = e_.Select(is_four_bits, seven, channel_bits);
    const Value byte_limit = e_.Constant(127);
    const Value limit = e_.Select(is_four_bits, byte_limit, channel_limit);
    const Value magnitude_shifted = e_.Int(alu::IntOp::kShiftLeft, magnitude, value_bits);
    const Value magnitude_scaled = e_.Int(alu::IntOp::kAdd, magnitude_shifted, magnitude);
    const Value doubled = With(alu::IntOp::kShiftLeft, magnitude, 1);
    const Value is_upper_half = e_.Compare(alu::IntCompare::kGreater, doubled, limit);
    const Value upper_half = e_.Select(is_upper_half, one, zero);
    const Value signed_number = e_.Int(alu::IntOp::kAdd, magnitude_scaled, upper_half);
    const Value signed_bits = With(alu::IntOp::kShiftLeft, value_bits, 1);
    const Value signed_base = e_.Int(alu::IntOp::kSubtract, unit_exponent, signed_bits);
    const Value signed_magnitude = Truncate(signed_number, signed_base);
    const Value signed_fraction = Negate(signed_magnitude, wide_value.is_negative);

    const Value fraction = e_.Select(value.has_sign, signed_fraction, unsigned_fraction);
    const Value is_integer = e_.Compare(alu::IntCompare::kNotEqual, number_mode, zero);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * Emits the decode of a fixed point channel of 2, 10 or 11 bits with no rounding grid
   * (TextureDecodeClass::kFixedQuotient).
   *
   * In fraction number mode the result is u / (2^n - 1), or s / (2^(n-1) - 1) clamped to -1 for a
   * signed or biased channel, cut toward zero to float32. The quotient of a value below 2^p - 1
   * by 2^p - 1 is the value repeated every p bits below the binary point, so no step divides.
   *
   * @param channel The bits of the channel.
   * @param width The bit count n of the channel.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value FixedQuotient(Value channel, Value width, Value sign, Value number_mode) {
    const Value one = e_.Constant(1);
    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value top = e_.Int(alu::IntOp::kShiftLeft, one, width_less_one);
    const SignValue value = GetSignValue(channel, top, sign);
    const Value integer = Integer(value);

    // An unsigned channel of 2 bits reads as u / 3, the quotient of 341 u by 1023.
    const Value is_two_bits = IsWith(alu::IntCompare::kEqual, width, 2);
    const Value ten_bit_scale = e_.Constant(341);
    const Value ten_bit_channel = e_.MultiplyLow(channel, ten_bit_scale);
    const Value unsigned_dividend = e_.Select(is_two_bits, ten_bit_channel, channel);
    const Value ten = e_.Constant(10);
    const Value unsigned_period = e_.Select(is_two_bits, ten, width);
    const Value period = e_.Select(value.has_sign, width_less_one, unsigned_period);
    const Value any_dividend = e_.Select(value.has_sign, value.magnitude, unsigned_dividend);
    const Value period_one = e_.Int(alu::IntOp::kShiftLeft, one, period);
    const Value divisor = With(alu::IntOp::kSubtract, period_one, 1);
    const Value dividend = e_.Int(alu::IntOp::kMin, any_dividend, divisor);
    const Value fraction = Quotient(dividend, divisor, period, false);
    const Value signed_fraction = Negate(fraction, value.is_negative);
    const Value zero = e_.Constant(0);
    const Value is_integer = e_.Compare(alu::IntCompare::kNotEqual, number_mode, zero);
    return e_.Select(is_integer, integer, signed_fraction);
  }

  /**
   * Emits the decode of a fixed point channel of 16, 24 or 32 bits (TextureDecodeClass::kFixed16,
   * kFixed24 and kFixed32).
   *
   * In fraction number mode the result is u / (2^n - 1) rounded half up to a multiple of 2^-32,
   * or s / (2^(n-1) - 1) clamped to -1 and rounded half up to a multiple of 2^-30 for 16 bits and
   * of 2^-31 for 24 and 32 bits, then cut toward zero to float32.
   *
   * @param channel The bits of the channel.
   * @param width The bit count n of the channel, 16, 24 or 32.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value FixedWide(Value channel, u32 width, Value sign, Value number_mode) {
    const u32 top_value = u32{1} << (width - 1);
    const Value top = e_.Constant(top_value);
    const SignValue value = GetSignValue(channel, top, sign);
    const Value integer = Integer(value);

    // Unsigned. 2^32 / (2^n - 1) is 2^(32 - n) times the sum of 2^-kn over every k from 0.
    const Value zero = e_.Constant(0);
    const Value one = e_.Constant(1);
    Value unsigned_number;
    if (width == 16) {
      const Value shifted = With(alu::IntOp::kShiftLeft, channel, 16);
      const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, channel);
      const Value upper = With(alu::IntOp::kShiftRight, channel, 15);
      unsigned_number = e_.Int(alu::IntOp::kAdd, scaled, upper);
    } else if (width == 24) {
      const Value shifted = With(alu::IntOp::kShiftLeft, channel, 8);
      const Value raised = With(alu::IntOp::kAdd, channel, 0x8000);
      const Value rounded = With(alu::IntOp::kShiftRight, raised, 16);
      unsigned_number = e_.Int(alu::IntOp::kAdd, shifted, rounded);
    } else {
      const Value upper = With(alu::IntOp::kShiftRight, channel, 31);
      unsigned_number = e_.Int(alu::IntOp::kAdd, channel, upper);
    }
    const Value unsigned_base = e_.Constant(kUnitExponentBase - 32);
    const Value below_one = Truncate(unsigned_number, unsigned_base);
    const u32 all_bits = top_value | (top_value - 1);
    const Value is_all_bits = IsWith(alu::IntCompare::kEqual, channel, all_bits);
    const Value unit = e_.Constant(kOne);
    const Value unsigned_fraction = e_.Select(is_all_bits, unit, below_one);

    const u32 limit_value = top_value - 1;
    const Value magnitude = With(alu::IntOp::kMin, value.magnitude, limit_value);
    Value signed_number;
    u32 grid_bits = 31;
    if (width == 16) {
      const Value shifted = With(alu::IntOp::kShiftLeft, magnitude, 15);
      const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, magnitude);
      const Value is_upper = IsWith(alu::IntCompare::kGreater, magnitude, 0x3FFF);
      const Value upper = e_.Select(is_upper, one, zero);
      signed_number = e_.Int(alu::IntOp::kAdd, scaled, upper);
      grid_bits = 30;
    } else if (width == 24) {
      const Value shifted = With(alu::IntOp::kShiftLeft, magnitude, 8);
      const Value raised = With(alu::IntOp::kAdd, magnitude, 0x4000);
      const Value rounded = With(alu::IntOp::kShiftRight, raised, 15);
      signed_number = e_.Int(alu::IntOp::kAdd, shifted, rounded);
    } else {
      const Value upper = With(alu::IntOp::kShiftRight, magnitude, 30);
      signed_number = e_.Int(alu::IntOp::kAdd, magnitude, upper);
    }
    const Value signed_base = e_.Constant(kUnitExponentBase - grid_bits);
    const Value signed_magnitude = Truncate(signed_number, signed_base);
    const Value signed_fraction = Negate(signed_magnitude, value.is_negative);

    const Value fraction = e_.Select(value.has_sign, signed_fraction, unsigned_fraction);
    const Value is_integer = e_.Compare(alu::IntCompare::kNotEqual, number_mode, zero);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * Emits the fixed point value of a float16 channel of an EXPAND format. The value of the
   * float16, with exponent 31 as a normal exponent, times 65536 is cut toward zero and limited to
   * the signed 32 bit range.
   *
   * @param channel The 16 bits of the channel.
   * @return The 32 bits of the fixed point value, in two's complement.
   */
  Value ExpandToFixed(Value channel) {
    const Value stored_mantissa = With(alu::IntOp::kAnd, channel, 0x3FF);
    const Value exponent_at_0 = With(alu::IntOp::kShiftRight, channel, 10);
    const Value stored_exponent = With(alu::IntOp::kAnd, exponent_at_0, 31);
    const Value zero = e_.Constant(0);
    const Value has_leading_bit = e_.Compare(alu::IntCompare::kNotEqual, stored_exponent, zero);
    const Value leading_bit_value = e_.Constant(0x400);
    const Value leading_bit = e_.Select(has_leading_bit, leading_bit_value, zero);
    const Value mantissa = e_.Int(alu::IntOp::kOr, stored_mantissa, leading_bit);
    const Value exponent = With(alu::IntOp::kMax, stored_exponent, 1);
    // The mantissa counts 65536ths of 2^(exponent - 9).
    const Value whole_exponent = e_.Constant(9);
    const Value down_distance = e_.Int(alu::IntOp::kSubtract, whole_exponent, exponent);
    const Value down_count = With(alu::IntOp::kMin, down_distance, 31);
    const Value shifted_down = e_.Int(alu::IntOp::kShiftRight, mantissa, down_count);
    const Value up_distance = e_.Int(alu::IntOp::kSubtract, exponent, whole_exponent);
    const Value up_count = With(alu::IntOp::kMin, up_distance, 31);
    const Value shifted_up = e_.Int(alu::IntOp::kShiftLeft, mantissa, up_count);
    const Value is_up = IsWith(alu::IntCompare::kGreater, exponent, 8);
    const Value in_range = e_.Select(is_up, shifted_up, shifted_down);
    // From exponent 30 on the magnitude is 2^31 or more.
    const Value is_past = IsWith(alu::IntCompare::kGreater, exponent, 29);
    const Value lowest = e_.Constant(UINT32_C(0x80000000));
    const Value any_magnitude = e_.Select(is_past, lowest, in_range);
    const Value positive = With(alu::IntOp::kMin, any_magnitude, 0x7FFFFFFF);
    const Value negative = e_.Int(alu::IntOp::kSubtract, zero, any_magnitude);
    const Value is_half_negative = IsWith(alu::IntCompare::kGreater, channel, 0x7FFF);
    return e_.Select(is_half_negative, negative, positive);
  }

  /**
   * Emits the decode of a float16 channel of an EXPAND format (TextureDecodeClass::kExpand).
   *
   * The 32 bits U of ExpandToFixed are a fixed point channel. Integer number mode gives s / 65536,
   * and fraction number mode gives U / (2^32 - 1), or s / (2^31 - 1) clamped to -1 for a signed or
   * biased channel, each cut toward zero to float32.
   *
   * @param channel The 16 bits of the channel.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Expand(Value channel, Value sign, Value number_mode) {
    const Value zero = e_.Constant(0);
    const Value lowest = e_.Constant(UINT32_C(0x80000000));
    const Value fixed_point = ExpandToFixed(channel);
    const SignValue value = GetSignValue(fixed_point, lowest, sign);
    const Value integer_base = e_.Constant(kUnitExponentBase - 16);
    const Value integer_magnitude = Truncate(value.magnitude, integer_base);
    const Value integer = Negate(integer_magnitude, value.is_negative);

    const Value unsigned_divisor = e_.Constant(UINT32_C(0xFFFFFFFF));
    const Value signed_divisor = e_.Constant(0x7FFFFFFF);
    const Value divisor = e_.Select(value.has_sign, signed_divisor, unsigned_divisor);
    const Value dividend = e_.Int(alu::IntOp::kMin, value.magnitude, divisor);
    const Value unsigned_period = e_.Constant(32);
    const Value signed_period = e_.Constant(31);
    const Value period = e_.Select(value.has_sign, signed_period, unsigned_period);
    const Value fraction = Quotient(dividend, divisor, period, true);
    const Value signed_fraction = Negate(fraction, value.is_negative);
    const Value is_integer = e_.Compare(alu::IntCompare::kNotEqual, number_mode, zero);
    return e_.Select(is_integer, integer, signed_fraction);
  }

  /**
   * Emits the decode of a 24 bit float channel with 20 mantissa bits and 4 exponent bits
   * (TextureDecodeClass::kDepthFloat). The sign mode and the number mode don't change the result.
   *
   * @param channel The 24 bits of the channel.
   * @return The float32 bits of the component.
   */
  Value DepthFloat(Value channel) {
    const Value stored_mantissa = With(alu::IntOp::kAnd, channel, 0xFFFFF);
    const Value stored_exponent = With(alu::IntOp::kShiftRight, channel, 20);
    // Exponent 0. The highest set bit of the mantissa moves to bit 20 and leaves the mantissa.
    const Value nonzero = With(alu::IntOp::kOr, stored_mantissa, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value leading_bit = e_.Constant(20);
    const Value shift = e_.Int(alu::IntOp::kSubtract, leading_bit, highest_bit);
    const Value shifted = e_.Int(alu::IntOp::kShiftLeft, stored_mantissa, shift);
    const Value denormal_mantissa = With(alu::IntOp::kAnd, shifted, 0xFFFFF);
    const Value one = e_.Constant(1);
    const Value denormal_exponent = e_.Int(alu::IntOp::kSubtract, one, shift);
    const Value zero = e_.Constant(0);
    const Value is_denormal = e_.Compare(alu::IntCompare::kEqual, stored_exponent, zero);
    const Value mantissa = e_.Select(is_denormal, denormal_mantissa, stored_mantissa);
    const Value exponent = e_.Select(is_denormal, denormal_exponent, stored_exponent);
    const Value float_exponent = With(alu::IntOp::kAdd, exponent, 112);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, float_exponent, 23);
    const Value mantissa_field = With(alu::IntOp::kShiftLeft, mantissa, 3);
    const Value bits = e_.Int(alu::IntOp::kOr, exponent_field, mantissa_field);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, channel, zero);
    return e_.Select(is_zero, zero, bits);
  }

  /**
   * Emits the decode of an interpolated channel of DXN, DXT5A or CTX1
   * (TextureDecodeClass::kDXN, kDXT5A and kCTX1), a value v in 32nds of the 8 bit unit.
   *
   * In fraction number mode:
   * - unsigned, floor(257 v + 1/2 + [v >= 128] / 2) / 65536
   * - signed, with s the two's complement value of v as 8 bits, -1 from s <= -127, else
   *   sign(s) floor(129 |s| + 1/2 + [|s| >= 64] / 2) / 16384, with no clamp at 1
   * - biased, the biased 8 bit channel of v rounded to the nearest whole number, with a value
   *   that ends in a half rounded up below 128 and down from 128
   *
   * Integer number mode gives the biased value of the rounded 8 bit channel in the biased sign
   * mode. In the unsigned and the signed sign mode it gives the fraction stored as a UNORM16 or
   * SNORM16 value, times 255 or 127, rounded to the nearest float32 with ties to even.
   *
   * @param value The channel value v in 32nds, 0 to 8160.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Interpolated(Value value, Value sign, Value number_mode) {
    const Value zero = e_.Constant(0);
    const Value half = e_.Constant(16);
    const Value is_upper = IsWith(alu::IntCompare::kGreater, value, 4095);

    const Value unsigned_scale = e_.Constant(257);
    const Value unsigned_scaled = e_.MultiplyLow(value, unsigned_scale);
    const Value unsigned_raised = e_.Int(alu::IntOp::kAdd, unsigned_scaled, half);
    const Value unsigned_upper = e_.Select(is_upper, half, zero);
    const Value unsigned_rounded = e_.Int(alu::IntOp::kAdd, unsigned_raised, unsigned_upper);
    const Value unsigned_number = With(alu::IntOp::kShiftRight, unsigned_rounded, 5);
    const Value unsigned_base = e_.Constant(kUnitExponentBase - 16);
    const Value unsigned_fraction = Truncate(unsigned_number, unsigned_base);

    // From 128 on, v is the 8 bit two's complement of a value below 0.
    const Value full = e_.Constant(256 * 32);
    const Value negated = e_.Int(alu::IntOp::kSubtract, full, value);
    const Value magnitude = e_.Select(is_upper, negated, value);
    const Value signed_scale = e_.Constant(129);
    const Value signed_scaled = e_.MultiplyLow(magnitude, signed_scale);
    const Value signed_raised = e_.Int(alu::IntOp::kAdd, signed_scaled, half);
    const Value is_upper_magnitude = IsWith(alu::IntCompare::kGreater, magnitude, 64 * 32 - 1);
    const Value signed_upper = e_.Select(is_upper_magnitude, half, zero);
    const Value signed_rounded = e_.Int(alu::IntOp::kAdd, signed_raised, signed_upper);
    const Value signed_number = With(alu::IntOp::kShiftRight, signed_rounded, 5);
    const Value signed_base = e_.Constant(kUnitExponentBase - 14);
    const Value signed_magnitude = Truncate(signed_number, signed_base);
    const Value signed_in_range = Negate(signed_magnitude, is_upper);
    const Value is_lowest_magnitude = IsWith(alu::IntCompare::kGreater, magnitude, 127 * 32 - 1);
    const Value is_lowest = e_.Logical(alu::BoolOp::kAnd, is_upper, is_lowest_magnitude);
    const Value minus_one = e_.Constant(kMinusOne);
    const Value signed_fraction = e_.Select(is_lowest, minus_one, signed_in_range);

    // Biased. The nearest 8 bit channel, by the rounding of the 65536ths that the unsigned rule
    // gives, then the biased 8 bit decode.
    const Value lower_raise = e_.Constant(16);
    const Value upper_raise = e_.Constant(15);
    const Value raise = e_.Select(is_upper, upper_raise, lower_raise);
    const Value raised = e_.Int(alu::IntOp::kAdd, value, raise);
    const Value channel = With(alu::IntOp::kShiftRight, raised, 5);
    const Value channel_width = e_.Constant(8);
    const Value biased = Fixed(channel, channel_width, channel_width, sign, number_mode);

    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value fraction = e_.Select(is_signed, signed_fraction, unsigned_fraction);
    const Value integer = InterpolatedInteger(unsigned_number, signed_number, is_upper, is_signed);
    const Value is_integer = e_.Compare(alu::IntCompare::kNotEqual, number_mode, zero);
    const Value by_number_mode = e_.Select(is_integer, integer, fraction);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    return e_.Select(is_biased, biased, by_number_mode);
  }

  /**
   * Emits the decode of one result component of a texel.
   *
   * @param decode_class The decode class of the format.
   * @param words The four 32 bit words that the host view gives for the texel or its unit.
   * @param field The field of the component in the row of the format.
   * @param w_width The width of the w field of the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param position_offset The result of GetComponentOffset, which is the result of PositionOffset
   *     for a class of a fixed point or float format, or 0 for a field of a video format that the
   *     texel in the pair doesn't move. For a block class it holds the texel in the block, 4 y + x,
   *     in bits 0 to 3 and the component in bits 4 and 5.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component, before the border color, the exponent bias and the
   *     swizzle.
   */
  Value DecodeComponent(TextureDecodeClass decode_class, std::span<const Value, 4> words,
                        const ChannelField& field, Value w_width, Value gamma_curve,
                        Value position_offset, Value sign, Value number_mode) {
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
      case TextureDecodeClass::kVideo: {
        const Value channel = Channel(words, field, position_offset);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return GammaFixed(channel, field, sign, number_mode, flags);
      }
      case TextureDecodeClass::kFixedQuotient: {
        const Value channel = Channel(words, field, position_offset);
        const Value word = Word(words, field.word);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return GammaQuotient(channel, word, field, w_width, sign, number_mode, flags);
      }
      case TextureDecodeClass::kFixed16: {
        const Value channel = Channel(words, field, position_offset);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return Gamma16(channel, sign, number_mode, flags);
      }
      case TextureDecodeClass::kFixed24: {
        const Value channel = Channel(words, field, position_offset);
        const Value fixed = FixedWide(channel, 24, sign, number_mode);
        const Value word = With(alu::IntOp::kShiftLeft, channel, 8);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return GammaWide(fixed, word, flags);
      }
      case TextureDecodeClass::kFixed32: {
        const Value channel = Word(words, field.word);
        const Value fixed = FixedWide(channel, 32, sign, number_mode);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return GammaWide(fixed, channel, flags);
      }
      case TextureDecodeClass::kExpand: {
        const Value channel = Channel(words, field, position_offset);
        return Expand(channel, sign, number_mode);
      }
      case TextureDecodeClass::kFloat16: {
        const Value channel = Channel(words, field, position_offset);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        const Value curved = GammaBits(channel, flags);
        return float16::DecodeCodeEmitter(e_).Decode(curved);
      }
      case TextureDecodeClass::kFloat32: {
        const Value channel = Word(words, field.word);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return GammaBits(channel, flags);
      }
      case TextureDecodeClass::kDepthFloat: {
        const Value channel = Channel(words, field, position_offset);
        return DepthFloat(channel);
      }
      case TextureDecodeClass::kMPEG: {
        const Value channel = Channel(words, field, position_offset);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return MPEG(channel, sign, number_mode, flags);
      }
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXT3A: {
        const Value channel = BlockChannel(decode_class, words, field, position_offset);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return BlockFixed(channel, field, sign, number_mode, flags);
      }
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1: {
        const Value channel = BlockChannel(decode_class, words, field, position_offset);
        const GammaFlags flags = GetGammaFlags(sign, gamma_curve, number_mode);
        return BlockInterpolated(channel, sign, number_mode, flags);
      }
    }
    return e_.Constant(0);
  }

  /**
   * Emits the decode of the four result components of one texel.
   *
   * @param decode_class The decode class of the format.
   * @param words The four 32 bit words that the host view gives for the texel or its unit.
   * @param fields The fields of components x to w of the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param position_offset The result of PositionOffset. For a block class, the texel in the block,
   *     4 y + x.
   * @param signs The sign modes of components x to w.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of components x to w, before the border color, the exponent bias
   *     and the swizzle.
   */
  std::array<Value, 4> Decode(TextureDecodeClass decode_class, std::span<const Value, 4> words,
                              std::span<const ChannelField, 4> fields, Value gamma_curve,
                              Value position_offset, std::span<const Value, 4> signs,
                              Value number_mode) {
    std::array<Value, 4> result = {};
    for (u32 component = 0; component < 4; ++component) {
      const Value offset = GetComponentOffset(decode_class, component, position_offset);
      result[component] = DecodeComponent(decode_class, words, fields[component], fields[3].width,
                                          gamma_curve, offset, signs[component], number_mode);
    }
    return result;
  }

  /**
   * Emits the position offset that DecodeComponent takes for one component.
   *
   * @param decode_class The decode class of the format.
   * @param component The component, 0 to 3.
   * @param position_offset The result of PositionOffset.
   * @return The position offset, or 0 for a field of a video format that the texel in the pair
   *     doesn't move. For a block class, the texel in the block, which is the position of the
   *     fetch, with the component in bits 4 and 5.
   */
  Value GetComponentOffset(TextureDecodeClass decode_class, u32 component, Value position_offset) {
    if (IsBlockClass(decode_class)) {
      const Value component_bits = e_.Constant(component << 4);
      return e_.Int(alu::IntOp::kOr, position_offset, component_bits);
    }
    // Only the luma field of component y moves with the texel in the pair.
    if (decode_class == TextureDecodeClass::kVideo && component != 1) {
      return e_.Constant(0);
    }
    return position_offset;
  }

  /**
   * Emits the steps after the decode of a point fetch. A border tap takes the border color in
   * place of the decoded components, then the steps of Finish apply.
   *
   * @param components The float32 bits that Decode returns.
   * @param is_border A bool, true when the tap reads the border color.
   * @param border_color The border color field of the fetch constant, 0 to 3.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
   * @param exponent_bias The exponent bias field of the fetch constant, signed.
   * @param swizzle The swizzle fields of result components x to w.
   * @return The float32 bits of the fetch result, before the swizzle of the instruction.
   */
  std::array<Value, 4> Result(std::span<const Value, 4> components, Value is_border,
                              Value border_color, Value force_alpha, Value exponent_bias,
                              std::span<const Value, 4> swizzle) {
    std::array<Value, 4> selected = {};
    for (u32 component = 0; component < 4; ++component) {
      const Value border = EmitBorderColorBits(e_, border_color, force_alpha, component);
      selected[component] = e_.Select(is_border, border, components[component]);
    }
    return Finish(selected, exponent_bias, swizzle);
  }

  /**
   * Emits the last steps of a fetch. The exponent bias applies, then the swizzle of the fetch
   * constant. The exponent bias leaves the constants of the swizzle alone.
   *
   * @param components The float32 bits of components x to w, with the border color of a point
   *     fetch or after the blend of a filtered fetch.
   * @param exponent_bias The exponent bias field of the fetch constant, signed.
   * @param swizzle The swizzle fields of result components x to w.
   * @return The float32 bits of the fetch result, before the swizzle of the instruction.
   */
  std::array<Value, 4> Finish(std::span<const Value, 4> components, Value exponent_bias,
                              std::span<const Value, 4> swizzle) {
    std::array<Value, 4> biased = {};
    for (u32 component = 0; component < 4; ++component) {
      biased[component] = EmitTextureExponentBias(e_, components[component], exponent_bias);
    }
    std::array<Value, 4> result = {};
    for (u32 component = 0; component < 4; ++component) {
      result[component] = EmitTextureSwizzle<Emitter>(e_, biased, swizzle[component]);
    }
    return result;
  }

  /**
   * Emits the 8 bit code that repeats the bits of a channel, 0 or 255 for a channel of 1 bit.
   *
   * @param channel The bits of the channel.
   * @param width The bit count of the channel. 1 or 4 to 8 give the code, and other widths an
   *     unused value with every shift below 32.
   * @return The 8 bit code.
   */
  Value RepeatToByte(Value channel, Value width) {
    const Value eight = e_.Constant(8);
    const Value left_distance = e_.Int(alu::IntOp::kSubtract, eight, width);
    const Value left_count = With(alu::IntOp::kMin, left_distance, 31);
    const Value left = e_.Int(alu::IntOp::kShiftLeft, channel, left_count);
    const Value doubled_width = With(alu::IntOp::kShiftLeft, width, 1);
    const Value right_distance = With(alu::IntOp::kSubtract, doubled_width, 8);
    const Value right_count = With(alu::IntOp::kMin, right_distance, 31);
    const Value right = e_.Int(alu::IntOp::kShiftRight, channel, right_count);
    const Value repeated = e_.Int(alu::IntOp::kOr, left, right);
    const Value full_byte = e_.Constant(255);
    const Value expanded = e_.MultiplyLow(channel, full_byte);
    const Value is_one_bit = IsWith(alu::IntCompare::kEqual, width, 1);
    return e_.Select(is_one_bit, expanded, repeated);
  }

  /**
   * Emits the 16 bit unit that the unit curve reads for a channel of 2, 8 or 10 bits. The highest
   * 10 bits of the unit hold the channel in 1020ths, 340 u for 2 bits, 4 u for 8 bits and
   * u - (u >> 8) for 10 bits.
   *
   * @param channel The bits u of the channel.
   * @param width The bit count of the channel. Widths other than 2, 8 and 10 give an unused value.
   * @return The 16 bit unit.
   */
  Value GetGammaUnit(Value channel, Value width) {
    const Value quadrupled = With(alu::IntOp::kShiftLeft, channel, 2);
    const Value carry = With(alu::IntOp::kShiftRight, channel, 8);
    const Value ten_bit = e_.Int(alu::IntOp::kSubtract, channel, carry);
    const Value two_bit_scale = e_.Constant(340);
    const Value two_bit = e_.MultiplyLow(channel, two_bit_scale);
    const Value is_ten_bits = IsWith(alu::IntCompare::kEqual, width, 10);
    const Value is_two_bits = IsWith(alu::IntCompare::kEqual, width, 2);
    const Value wide_input = e_.Select(is_ten_bits, ten_bit, quadrupled);
    const Value input = e_.Select(is_two_bits, two_bit, wide_input);
    return With(alu::IntOp::kShiftLeft, input, 6);
  }

  /** The values of the gamma sign mode of one component. */
  struct GammaFlags {
    /** A bool, true for the gamma sign mode. */
    Value is_gamma_sign;
    /** A bool, true for the gamma sign mode and a row with a curve. */
    Value has_gamma;
    /** A bool, true for TextureGammaCurve::kByte. */
    Value is_byte_curve;
    /** A bool, true for TextureGammaCurve::kUnit16. */
    Value is_unit_curve;
    /** A bool, true for the integer number mode. */
    Value is_integer;
  };

  /**
   * Emits the values of the gamma sign mode of one component.
   *
   * @param sign The sign mode of the component.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param number_mode The number mode of the fetch constant.
   * @return The values.
   */
  GammaFlags GetGammaFlags(Value sign, Value gamma_curve, Value number_mode) {
    const Value is_gamma_sign = IsWith(alu::IntCompare::kEqual, sign, 3);
    const Value has_curve =
        IsWith(alu::IntCompare::kNotEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kNone));
    const Value has_gamma = e_.Logical(alu::BoolOp::kAnd, is_gamma_sign, has_curve);
    const Value is_byte_curve =
        IsWith(alu::IntCompare::kEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kByte));
    const Value is_unit_curve =
        IsWith(alu::IntCompare::kEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kUnit16));
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    return {is_gamma_sign, has_gamma, is_byte_curve, is_unit_curve, is_integer};
  }

  /**
   * Emits the channel value of one component of a texel of a block.
   *
   * @param decode_class The decode class of the format, a block class.
   * @param words The four 32 bit words that the host view gives for the block.
   * @param field The field of the component in the row of the format.
   * @param position_offset The result of GetComponentOffset for the component.
   * @return The 8 bit channel value, the bit of a component of 1 bit, or the value in 32nds of an
   *     interpolated channel.
   */
  Value BlockChannel(TextureDecodeClass decode_class, std::span<const Value, 4> words,
                     const ChannelField& field, Value position_offset) {
    const Value texel = With(alu::IntOp::kAnd, position_offset, 15);
    const Value component = With(alu::IntOp::kShiftRight, position_offset, 4);
    return BlockDecodeCodeEmitter<Emitter>(e_).Channel(decode_class, words, texel, component,
                                                       field.width);
  }

  /**
   * Emits the stored bits of a float channel after the curve of the gamma sign mode, the bits
   * unchanged in the other sign modes.
   *
   * @param channel The bits of the channel.
   * @param flags The values of the gamma sign mode of the component.
   * @return The stored bits that the float decode reads.
   */
  Value GammaBits(Value channel, const GammaFlags& flags) {
    Gamma gamma(e_);
    const Value bytes = gamma.Bytes(channel);
    const Value units = gamma.Units(channel);
    const Value curved = e_.Select(flags.is_unit_curve, units, bytes);
    return e_.Select(flags.has_gamma, curved, channel);
  }

  /**
   * Emits the float32 bits of dividend / divisor cut toward zero, for a divisor of 2^period - 1 and
   * a dividend up to the divisor.
   *
   * @param is_period_wide True for a period of 31 or 32, where one repeat fills the mantissa.
   *     False for a period of 9 or more.
   */
  Value Quotient(Value dividend, Value divisor, Value period, bool is_period_wide) {
    const Value nonzero = With(alu::IntOp::kOr, dividend, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(31);
    const Value shift = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value first = e_.Int(alu::IntOp::kShiftLeft, dividend, shift);
    Value repeated = first;
    if (is_period_wide) {
      // The repeat starts a period below the highest bit, in two shifts that are each below 32.
      const Value near_repeat = e_.Int(alu::IntOp::kShiftRight, dividend, highest_bit);
      const Value rest = With(alu::IntOp::kSubtract, period, 31);
      const Value repeat = e_.Int(alu::IntOp::kShiftRight, near_repeat, rest);
      repeated = e_.Int(alu::IntOp::kOr, repeated, repeat);
    } else {
      Value distance = period;
      const Value zero = e_.Constant(0);
      for (u32 repeat_index = 0; repeat_index < 3; ++repeat_index) {
        const Value count = With(alu::IntOp::kMin, distance, 31);
        const Value shifted = e_.Int(alu::IntOp::kShiftRight, first, count);
        const Value is_in_word = IsWith(alu::IntCompare::kLess, distance, 32);
        const Value repeat = e_.Select(is_in_word, shifted, zero);
        repeated = e_.Int(alu::IntOp::kOr, repeated, repeat);
        distance = e_.Int(alu::IntOp::kAdd, distance, period);
      }
    }
    // The quotient is the repeated word times 2^(highest_bit - period - 31).
    const Value mantissa = With(alu::IntOp::kShiftRight, repeated, 8);
    const Value raised_exponent = With(alu::IntOp::kAdd, highest_bit, kUnitExponentBase);
    const Value exponent = e_.Int(alu::IntOp::kSubtract, raised_exponent, period);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kAdd, mantissa, exponent_field);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, dividend, zero);
    const Value below_one = e_.Select(is_zero, zero, bits);
    const Value is_one = e_.Compare(alu::IntCompare::kEqual, dividend, divisor);
    const Value unit = e_.Constant(kOne);
    return e_.Select(is_one, unit, below_one);
  }

  /**
   * Emits the float32 bits of n / (2^w - 1) for a width w of 10 or 11 and n below 2^w - 1, rounded
   * to nearest. The binary expansion is the w bits of n repeated, so no step divides. Other inputs
   * give an unused result with every shift below 32.
   *
   * @param number The integer n.
   * @param width The width w.
   * @return The float32 bits of the quotient, 0 for 0.
   */
  Value QuotientNearest(Value number, Value width) {
    const Value nonzero = With(alu::IntOp::kOr, number, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value left_distance = e_.Int(alu::IntOp::kSubtract, width_less_one, highest_bit);
    const Value left_count = With(alu::IntOp::kMin, left_distance, 31);
    const Value left = e_.Int(alu::IntOp::kShiftLeft, number, left_count);
    const Value right_distance = With(alu::IntOp::kAdd, highest_bit, 1);
    const Value right_count = With(alu::IntOp::kMin, right_distance, 31);
    const Value right = e_.Int(alu::IntOp::kShiftRight, number, right_count);
    const Value rotated_any = e_.Int(alu::IntOp::kOr, left, right);
    const Value one = e_.Constant(1);
    const Value past_field = e_.Int(alu::IntOp::kShiftLeft, one, width);
    const Value field_mask = e_.Int(alu::IntOp::kSubtract, past_field, one);
    const Value rotated = e_.Int(alu::IntOp::kAnd, rotated_any, field_mask);
    // The repeats at 24 - w, 24 - 2 w and 24 - 3 w fill the 24 bits of the mantissa.
    const Value twenty_four = e_.Constant(24);
    const Value first_count = e_.Int(alu::IntOp::kSubtract, twenty_four, width);
    const Value first = e_.Int(alu::IntOp::kShiftLeft, rotated, first_count);
    const Value second_count = e_.Int(alu::IntOp::kSubtract, first_count, width);
    const Value second = e_.Int(alu::IntOp::kShiftLeft, rotated, second_count);
    const Value third_distance = e_.Int(alu::IntOp::kSubtract, width, second_count);
    const Value third_count = With(alu::IntOp::kMin, third_distance, 31);
    const Value third = e_.Int(alu::IntOp::kShiftRight, rotated, third_count);
    const Value first_two = e_.Int(alu::IntOp::kOr, first, second);
    const Value repeated = e_.Int(alu::IntOp::kOr, first_two, third);
    const Value mantissa = With(alu::IntOp::kAnd, repeated, 0x7FFFFF);
    const Value round_distance = e_.Int(alu::IntOp::kSubtract, third_count, one);
    const Value round_count = With(alu::IntOp::kMin, round_distance, 31);
    const Value round_at_0 = e_.Int(alu::IntOp::kShiftRight, rotated, round_count);
    const Value round = e_.Int(alu::IntOp::kAnd, round_at_0, one);
    const Value base = e_.Constant(127);
    const Value base_less_width = e_.Int(alu::IntOp::kSubtract, base, width);
    const Value exponent = e_.Int(alu::IntOp::kAdd, base_less_width, highest_bit);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value fields = e_.Int(alu::IntOp::kAdd, exponent_field, mantissa);
    const Value bits = e_.Int(alu::IntOp::kAdd, fields, round);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, number, zero);
    return e_.Select(is_zero, zero, bits);
  }

  /**
   * Emits the decode of a fraction F in 65536ths that the run-time converts on load, F cut toward
   * zero to float32 in fraction number mode and the UNORM16 view of F times 255 in integer number
   * mode (texture_fixed_conversion.h).
   *
   * @param number F, 0 to 65536.
   * @param is_integer A bool, true for the integer number mode.
   * @return The float32 bits of the component.
   */
  Value WideFraction(Value number, Value is_integer) {
    const Value wide_base = e_.Constant(kUnitExponentBase - 16);
    const Value wide_fraction = Truncate(number, wide_base);
    const Value is_above_half = IsWith(alu::IntCompare::kGreater, number, 32768);
    const Value one = e_.Constant(1);
    const Value zero = e_.Constant(0);
    const Value view_step = e_.Select(is_above_half, one, zero);
    const Value view = e_.Int(alu::IntOp::kSubtract, number, view_step);
    const Value view_bits = NormalizedBits(view, 16);
    const Value wide_integer = TimesMaxCode(view_bits, 8);
    return e_.Select(is_integer, wide_integer, wide_fraction);
  }

  /**
   * Emits the fraction F of a kFixed channel of 9 or more bits, or of a channel with the unit
   * curve, in the gamma sign mode, as the run-time converts it on load. With the byte curve, the
   * channel at the top of 16 bits takes the 16 bit rule of the byte curve
   * (texture_load_packed.hlsli). With the unit curve, the channel in 1020ths takes the unit curve
   * (texture_load_packed.hlsli, texture_load.hlsli).
   *
   * @param channel The bits of the channel.
   * @param width The bit count of the channel.
   * @param is_unit_curve A bool, true for TextureGammaCurve::kUnit16.
   * @return F in 65536ths, 0 to 65536.
   */
  Value GammaWideNumber(Value channel, Value width, Value is_unit_curve) {
    Gamma gamma(e_);
    const Value sixteen = e_.Constant(16);
    const Value top_distance = e_.Int(alu::IntOp::kSubtract, sixteen, width);
    const Value top_count = With(alu::IntOp::kMin, top_distance, 31);
    const Value top = e_.Int(alu::IntOp::kShiftLeft, channel, top_count);
    const Value high_code = With(alu::IntOp::kShiftRight, top, 8);
    const Value high_masked = With(alu::IntOp::kAnd, high_code, 0xFF);
    const Value high = gamma.Byte(high_masked);
    const Value low_code = With(alu::IntOp::kAnd, top, 0xFF);
    const Value low = gamma.Byte(low_code);
    const Value pair_number = gamma.PairFraction(high, low);

    const Value unit = GetGammaUnit(channel, width);
    const Value unit_linear = gamma.Unit(unit);
    const Value unit_number = gamma.UnitFraction(unit_linear);

    return e_.Select(is_unit_curve, unit_number, pair_number);
  }

  /**
   * Emits the decode of a kFixed24 or kFixed32 word after the curve of the gamma sign mode, by the
   * rule of GammaWide.
   *
   * @param linear The word with bytes 1 to 3 after the byte curve or both halves after the unit
   *     curve, c3, c2 and c1 in bytes 3 to 1.
   * @param is_integer A bool, true for the integer number mode.
   * @return The float32 bits of the component.
   */
  Value WideLinear(Value linear, Value is_integer) {
    const Value third = With(alu::IntOp::kShiftRight, linear, 24);
    const Value third_shifted = With(alu::IntOp::kShiftLeft, third, 8);
    const Value third_scaled = e_.Int(alu::IntOp::kAdd, third_shifted, third);
    const Value second_at_0 = With(alu::IntOp::kShiftRight, linear, 16);
    const Value second = With(alu::IntOp::kAnd, second_at_0, 0xFF);
    const Value sum = e_.Int(alu::IntOp::kAdd, third_scaled, second);
    const Value top_31 = With(alu::IntOp::kShiftRight, linear, 31);
    const Value at_23 = With(alu::IntOp::kShiftRight, linear, 23);
    const Value top_23 = With(alu::IntOp::kAnd, at_23, 1);
    const Value at_15 = With(alu::IntOp::kShiftRight, linear, 15);
    const Value top_15 = With(alu::IntOp::kAnd, at_15, 1);
    const Value top_count = e_.Int(alu::IntOp::kAdd, top_31, top_23);
    const Value top_all = e_.Int(alu::IntOp::kAdd, top_count, top_15);
    const Value top_raised = With(alu::IntOp::kAdd, top_all, 1);
    const Value rounding = With(alu::IntOp::kShiftRight, top_raised, 1);
    const Value raised = e_.Int(alu::IntOp::kAdd, sum, rounding);
    const Value number = With(alu::IntOp::kMin, raised, 65536);
    const Value base = e_.Constant(kUnitExponentBase - 16);
    const Value fraction = Truncate(number, base);
    const Value number_shifted = With(alu::IntOp::kShiftLeft, number, 8);
    const Value integer_number = e_.Int(alu::IntOp::kSubtract, number_shifted, number);
    const Value integer = Truncate(integer_number, base);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * Emits the float32 bits of a 16 bit channel whose bytes took the 8 bit curve.
   *
   * @param high The linear value of the high byte in 255ths.
   * @param low The linear value of the low byte in 255ths.
   * @param is_integer A bool, true for the integer number mode.
   * @return The float32 bits of the component.
   */
  Value Pair(Value high, Value low, Value is_integer) {
    Gamma gamma(e_);
    const Value fraction_number = gamma.PairFraction(high, low);
    const Value fraction_base = e_.Constant(kUnitExponentBase - 16);
    const Value fraction = Truncate(fraction_number, fraction_base);
    const Value integer_number = gamma.PairInteger(high, low);
    const Value integer_base = e_.Constant(kUnitExponentBase - 8);
    const Value integer = Truncate(integer_number, integer_base);
    return e_.Select(is_integer, integer, fraction);
  }

 private:
  /** The value that a sign mode makes of a channel. */
  struct SignValue {
    Value magnitude;
    /** A bool, true for a value below 0. */
    Value is_negative;
    /** A bool, true for the signed and the biased sign mode. */
    Value has_sign;
  };

  /** The float32 bits of 1. */
  static constexpr u32 kOne = UINT32_C(0x3F800000);
  /** The float32 bits of -1. */
  static constexpr u32 kMinusOne = UINT32_C(0xBF800000);

  /** True for a class of a format of 4 by 4 texel blocks. */
  static constexpr bool IsBlockClass(TextureDecodeClass decode_class) {
    switch (decode_class) {
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT3A:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1:
        return true;
      default:
        return false;
    }
  }

  /**
   * The integer number mode of an interpolated channel in the unsigned and the signed sign mode.
   * The fraction is stored as a UNORM16 or SNORM16 value, read back as float32, and multiplied by
   * 255 or 127 with the product rounded to the nearest float32, ties to even.
   *
   * @param unsigned_number The unsigned fraction in 65536ths, 0 to 65536.
   * @param signed_number The magnitude of the signed fraction in 16384ths, 0 to 16513.
   * @param is_negative A bool, true when the signed value is below 0.
   * @param is_signed A bool, true for the signed sign mode.
   */
  Value InterpolatedInteger(Value unsigned_number, Value signed_number, Value is_negative,
                            Value is_signed) {
    // The UNORM16 value of 65536ths, with 65536 and the values above 32768 one lower.
    const Value is_unsigned_upper = IsWith(alu::IntCompare::kGreater, unsigned_number, 32768);
    const Value one = e_.Constant(1);
    const Value zero = e_.Constant(0);
    const Value unsigned_lower = e_.Select(is_unsigned_upper, one, zero);
    const Value unorm = e_.Int(alu::IntOp::kSubtract, unsigned_number, unsigned_lower);
    const Value unorm_bits = NormalizedBits(unorm, 16);
    const Value unsigned_integer = TimesMaxCode(unorm_bits, 8);

    // The SNORM16 magnitude of 16384ths, at most 1, doubled and one lower above 8192.
    const Value fraction = With(alu::IntOp::kMin, signed_number, 16384);
    const Value is_signed_upper = IsWith(alu::IntCompare::kGreater, fraction, 8192);
    const Value signed_lower = e_.Select(is_signed_upper, one, zero);
    const Value doubled = e_.Int(alu::IntOp::kAdd, fraction, fraction);
    const Value snorm = e_.Int(alu::IntOp::kSubtract, doubled, signed_lower);
    const Value snorm_bits = NormalizedBits(snorm, 15);
    const Value signed_product = TimesMaxCode(snorm_bits, 7);
    const Value signed_integer = Negate(signed_product, is_negative);
    return e_.Select(is_signed, signed_integer, unsigned_integer);
  }
  /** The exponent base that Truncate takes for a whole number. */
  static constexpr u32 kUnitExponentBase = 127 - 1;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /**
   * The value of a channel under a sign mode.
   *
   * @param top The value of the highest bit of the channel.
   */
  SignValue GetSignValue(Value channel, Value top, Value sign) {
    const Value flipped = e_.Int(alu::IntOp::kXor, channel, top);
    const Value signed_value = e_.Int(alu::IntOp::kSubtract, flipped, top);
    const Value biased_value = e_.Int(alu::IntOp::kSubtract, channel, top);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value biased_or_unsigned = e_.Select(is_biased, biased_value, channel);
    const Value value = e_.Select(is_signed, signed_value, biased_or_unsigned);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value is_below_zero = IsWith(alu::IntCompare::kGreater, value, 0x7FFFFFFF);
    const Value is_negative = e_.Logical(alu::BoolOp::kAnd, has_sign, is_below_zero);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, value);
    const Value magnitude = e_.Select(is_negative, negated, value);
    return {magnitude, is_negative, has_sign};
  }

  /** Sets the sign bit of float32 bits that are not 0. */
  Value Negate(Value bits, Value is_negative) {
    const Value zero = e_.Constant(0);
    const Value is_nonzero = e_.Compare(alu::IntCompare::kNotEqual, bits, zero);
    const Value has_sign_bit = e_.Logical(alu::BoolOp::kAnd, is_negative, is_nonzero);
    const Value sign_bit_value = e_.Constant(UINT32_C(0x80000000));
    const Value sign_bit = e_.Select(has_sign_bit, sign_bit_value, zero);
    return e_.Int(alu::IntOp::kOr, bits, sign_bit);
  }

  /** The float32 bits of a sign mode value as a whole number, cut toward zero. */
  Value Integer(const SignValue& value) {
    const Value base = e_.Constant(kUnitExponentBase);
    const Value magnitude = Truncate(value.magnitude, base);
    return Negate(magnitude, value.is_negative);
  }

  /** The 8 bit rule of a block class, as Fixed or as the call of Rules. */
  Value FixedRule(Value channel, Value width, Value grid, Value sign, Value number_mode) {
    if constexpr (std::is_void_v<Rules>) {
      return Fixed(channel, width, grid, sign, number_mode);
    } else {
      return Rules(e_).Fixed(channel, width, grid, sign, number_mode);
    }
  }

  /** The 32nds rule of a block class, as Interpolated or as the call of Rules. */
  Value InterpolatedRule(Value value, Value sign, Value number_mode) {
    if constexpr (std::is_void_v<Rules>) {
      return Interpolated(value, sign, number_mode);
    } else {
      return Rules(e_).Interpolated(value, sign, number_mode);
    }
  }

  /**
   * The decode of an 8 bit channel of DXT1, DXT2_3, DXT4_5 or DXT3A (TextureDecodeClass::kDXT1,
   * kDXT3, kDXT5 and kDXT3A) by the 8 bit rule. In the gamma sign mode:
   * - With the byte curve the channel takes the 8 bit curve and reads as an unsigned 8 bit channel.
   * - With the byte curve a channel of 1 bit gives 0 in fraction number mode and 64 for a set bit
   *   in integer number mode.
   * - With the unit curve the channel at the top of a 16 bit unit reads by UnitLinear.
   *
   * @param channel The 8 bit channel value, or the bit of a component of 1 bit.
   * @param field The field of the component in the row of the format.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value BlockFixed(Value channel, const ChannelField& field, Value sign, Value number_mode,
                   const GammaFlags& flags) {
    Gamma gamma(e_);
    const Value byte_linear = gamma.Byte(channel);
    const Value zero = e_.Constant(0);
    const Value bit_scale = e_.Constant(64);
    const Value bit_integer = e_.MultiplyLow(channel, bit_scale);
    const Value bit_linear = e_.Select(flags.is_integer, bit_integer, zero);
    const Value is_one_bit = IsWith(alu::IntCompare::kEqual, field.width, 1);
    const Value linear = e_.Select(is_one_bit, bit_linear, byte_linear);
    const Value is_byte_gamma = e_.Logical(alu::BoolOp::kAnd, flags.has_gamma, flags.is_byte_curve);
    const Value byte_width = e_.Constant(8);
    const Value fixed_channel = e_.Select(is_byte_gamma, linear, channel);
    const Value fixed_width = e_.Select(is_byte_gamma, byte_width, field.width);
    const Value fixed_grid = e_.Select(is_byte_gamma, byte_width, field.grid);
    const Value fixed_sign = e_.Select(is_byte_gamma, zero, sign);
    const Value fixed = FixedRule(fixed_channel, fixed_width, fixed_grid, fixed_sign, number_mode);

    const Value unit = With(alu::IntOp::kShiftLeft, channel, 8);
    const Value unit_value = UnitLinear(unit, flags.is_integer);
    const Value is_unit_gamma = e_.Logical(alu::BoolOp::kAnd, flags.has_gamma, flags.is_unit_curve);
    return e_.Select(is_unit_gamma, unit_value, fixed);
  }

  /**
   * The decode of an interpolated channel of DXN, DXT5A or CTX1 (TextureDecodeClass::kDXN,
   * kDXT5A and kCTX1) by the 32nds rule. In the gamma sign mode the value v in 32nds reads as the
   * 16 bit unit 8 v by UnitLinear.
   *
   * @param value The channel value v in 32nds, 0 to 8160.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value BlockInterpolated(Value value, Value sign, Value number_mode, const GammaFlags& flags) {
    const Value unit = With(alu::IntOp::kShiftLeft, value, 3);
    const Value linear = UnitLinear(unit, flags.is_integer);
    const Value normal = InterpolatedRule(value, sign, number_mode);
    return e_.Select(flags.has_gamma, linear, normal);
  }

  /**
   * The decode of a 16 bit unit by the unit curve. Fraction number mode gives the fraction of the
   * linear value L in 255ths, and integer number mode gives L.
   *
   * @param unit The 16 bit unit.
   * @param is_integer A bool, true for the integer number mode.
   * @return The float32 bits of the component.
   */
  Value UnitLinear(Value unit, Value is_integer) {
    Gamma gamma(e_);
    const Value linear = gamma.Unit(unit);
    const Value number = gamma.UnitFraction(linear);
    const Value fraction_base = e_.Constant(kUnitExponentBase - 16);
    const Value fraction = Truncate(number, fraction_base);
    const Value integer_base = e_.Constant(kUnitExponentBase - 4);
    const Value integer = Truncate(linear, integer_base);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * The float32 bits of a linear value in 255ths, 257 k + [k >= 128] in 65536ths or k.
   *
   * @param linear The linear value k in 255ths.
   * @param is_integer A bool, true for the integer number mode.
   * @return The float32 bits of the component.
   */
  Value Unsigned8(Value linear, Value is_integer) {
    const Value shifted = With(alu::IntOp::kShiftLeft, linear, 8);
    const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, linear);
    const Value upper = With(alu::IntOp::kShiftRight, linear, 7);
    const Value number = e_.Int(alu::IntOp::kAdd, scaled, upper);
    const Value fraction_base = e_.Constant(kUnitExponentBase - 16);
    const Value fraction = Truncate(number, fraction_base);
    const Value integer_base = e_.Constant(kUnitExponentBase);
    const Value integer = Truncate(linear, integer_base);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * The decode of a kFixed channel. In the gamma sign mode a channel of 1 to 8 bits expands to a
   * byte and takes the 8 bit curve. The other widths follow the run-time, which converts them on
   * load. With the byte curve, a channel of 10 or 11 bits at the top of 16 bits takes the 16 bit
   * rule of the byte curve (texture_load_packed.hlsli). With the unit curve, a channel in 1020ths
   * takes the unit curve (texture_load_packed.hlsli, texture_load.hlsli). Both give a fraction F
   * in 65536ths. Integer number mode of those widths reads the UNORM16 view of F times 255, as the
   * run-time does (texture_fixed_conversion.h).
   *
   * @param channel The bits of the channel.
   * @param field The field of the component in the row of the format.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value GammaFixed(Value channel, const ChannelField& field, Value sign, Value number_mode,
                   const GammaFlags& flags) {
    const Value normal = Fixed(channel, field.width, field.grid, sign, number_mode);
    Gamma gamma(e_);

    const Value code = RepeatToByte(channel, field.width);
    const Value linear = gamma.Byte(code);
    const Value byte_value = Unsigned8(linear, flags.is_integer);

    const Value wide_number = GammaWideNumber(channel, field.width, flags.is_unit_curve);
    const Value wide = WideFraction(wide_number, flags.is_integer);
    const Value is_narrow = IsWith(alu::IntCompare::kLess, field.width, 9);
    const Value is_byte = e_.Logical(alu::BoolOp::kAnd, is_narrow, flags.is_byte_curve);
    const Value gamma_value = e_.Select(is_byte, byte_value, wide);
    return e_.Select(flags.has_gamma, gamma_value, normal);
  }

  /**
   * The decode of a kFixedQuotient channel. In the gamma sign mode a field reads the byte that
   * holds its lowest bit after the 8 bit curve, k.
   * - The 2_10_10_10 layout, with a w field of 2 bits. Fraction number mode gives 4 k / 1023 in
   *   the 10 bit fields and (k >> 6) / 3 in the 2 bit field, cut toward zero, and integer number
   *   mode gives k.
   * - The other layouts take the fraction of the run-time (texture_load_packed.hlsli,
   *   texture_fixed_conversion.h), (k << (n - 8)) / (2^n - 1) rounded to nearest even, and
   *   integer number mode gives k.
   *
   * @param channel The bits of the channel.
   * @param word The stored 32 bit word that holds the field.
   * @param field The field of the component in the row of the format.
   * @param w_width The width of the w field of the row.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value GammaQuotient(Value channel, Value word, const ChannelField& field, Value w_width,
                      Value sign, Value number_mode, const GammaFlags& flags) {
    const Value normal = FixedQuotient(channel, field.width, sign, number_mode);
    const Value byte_index = With(alu::IntOp::kShiftRight, field.offset, 3);
    const Value byte_shift = With(alu::IntOp::kShiftLeft, byte_index, 3);
    const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, byte_shift);
    const Value code = With(alu::IntOp::kAnd, at_0, 0xFF);
    const Value linear = Gamma(e_).Byte(code);
    const Value integer_base = e_.Constant(kUnitExponentBase);

    const Value quadrupled = With(alu::IntOp::kShiftLeft, linear, 2);
    // (k >> 6) / 3 is 341 (k >> 6) / 1023.
    const Value two_bits = With(alu::IntOp::kShiftRight, linear, 6);
    const Value two_bit_scale = e_.Constant(341);
    const Value two_bit_dividend = e_.MultiplyLow(two_bits, two_bit_scale);
    const Value is_two_bits = IsWith(alu::IntCompare::kEqual, field.width, 2);
    const Value dividend = e_.Select(is_two_bits, two_bit_dividend, quadrupled);
    const Value divisor = e_.Constant(1023);
    const Value period = e_.Constant(10);
    const Value truncated = Quotient(dividend, divisor, period, false);
    const Value whole = Truncate(linear, integer_base);
    const Value byte_value = e_.Select(flags.is_integer, whole, truncated);

    const Value width_less_eight = With(alu::IntOp::kSubtract, field.width, 8);
    const Value number_count = With(alu::IntOp::kMin, width_less_eight, 31);
    const Value number = e_.Int(alu::IntOp::kShiftLeft, linear, number_count);
    const Value nearest = QuotientNearest(number, field.width);
    const Value field_value = e_.Select(flags.is_integer, whole, nearest);

    const Value is_byte_layout = IsWith(alu::IntCompare::kEqual, w_width, 2);
    const Value gamma_value = e_.Select(is_byte_layout, byte_value, field_value);
    return e_.Select(flags.has_gamma, gamma_value, normal);
  }

  /**
   * The float32 bits of n / (2^width - 1), rounded to nearest. The binary expansion is the width
   * bits of n repeated, so no step divides.
   *
   * @param stored The UNORM16 or SNORM16 magnitude n, 0 to 2^width - 1.
   * @param width 16 for a UNORM16 value, or 15 for the magnitude of a SNORM16 value.
   * @return The float32 bits, 0 for 0.
   */
  Value NormalizedBits(Value stored, u32 width) {
    const Value nonzero = With(alu::IntOp::kOr, stored, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(width - 1);
    const Value left_count = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value left = e_.Int(alu::IntOp::kShiftLeft, stored, left_count);
    const Value right_count = With(alu::IntOp::kAdd, highest_bit, 1);
    const Value right = e_.Int(alu::IntOp::kShiftRight, stored, right_count);
    const Value rotated_any = e_.Int(alu::IntOp::kOr, left, right);
    const Value rotated = With(alu::IntOp::kAnd, rotated_any, (u32{1} << width) - 1);
    const Value exponent = With(alu::IntOp::kAdd, highest_bit, 127 - width);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value high = With(alu::IntOp::kShiftLeft, rotated, 24 - width);
    const Value low = With(alu::IntOp::kShiftRight, rotated, 2 * width - 24);
    const Value mantissa_any = e_.Int(alu::IntOp::kOr, high, low);
    const Value mantissa = With(alu::IntOp::kAnd, mantissa_any, 0x7FFFFF);
    const Value round_at_0 = With(alu::IntOp::kShiftRight, rotated, 2 * width - 25);
    const Value round = With(alu::IntOp::kAnd, round_at_0, 1);
    const Value fields = e_.Int(alu::IntOp::kAdd, exponent_field, mantissa);
    const Value bits = e_.Int(alu::IntOp::kAdd, fields, round);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, stored, zero);
    return e_.Select(is_zero, zero, bits);
  }

  /**
   * The float32 bits of a positive float32 times 2^code_bits - 1, rounded to nearest even.
   *
   * @param bits The float32 bits, 0 or a positive normal number of at most 1.
   * @param code_bits 8 for a product by 255, or 7 for 127.
   * @return The float32 bits of the product, 0 for 0.
   */
  Value TimesMaxCode(Value bits, u32 code_bits) {
    const Value exponent_at_0 = With(alu::IntOp::kShiftRight, bits, 23);
    const Value exponent = With(alu::IntOp::kAnd, exponent_at_0, 0xFF);
    const Value stored_mantissa = With(alu::IntOp::kAnd, bits, 0x7FFFFF);
    const Value mantissa = With(alu::IntOp::kOr, stored_mantissa, 0x800000);
    const Value shifted = With(alu::IntOp::kShiftLeft, mantissa, code_bits);
    const Value product = e_.Int(alu::IntOp::kSubtract, shifted, mantissa);
    const Value top = With(alu::IntOp::kShiftRight, product, 23 + code_bits);
    const Value base_shift = e_.Constant(code_bits - 1);
    const Value shift = e_.Int(alu::IntOp::kAdd, base_shift, top);
    const Value quotient = e_.Int(alu::IntOp::kShiftRight, product, shift);
    const Value one = e_.Constant(1);
    const Value past_rest = e_.Int(alu::IntOp::kShiftLeft, one, shift);
    const Value rest_mask = e_.Int(alu::IntOp::kSubtract, past_rest, one);
    const Value rest = e_.Int(alu::IntOp::kAnd, product, rest_mask);
    const Value half = e_.Int(alu::IntOp::kShiftRight, past_rest, one);
    const Value is_above_half = e_.Compare(alu::IntCompare::kGreater, rest, half);
    const Value is_half = e_.Compare(alu::IntCompare::kEqual, rest, half);
    const Value odd = e_.Int(alu::IntOp::kAnd, quotient, one);
    const Value zero = e_.Constant(0);
    const Value is_odd = e_.Compare(alu::IntCompare::kNotEqual, odd, zero);
    const Value is_tie_up = e_.Logical(alu::BoolOp::kAnd, is_half, is_odd);
    const Value is_up = e_.Logical(alu::BoolOp::kOr, is_above_half, is_tie_up);
    const Value round = e_.Select(is_up, one, zero);
    const Value rounded = e_.Int(alu::IntOp::kAdd, quotient, round);
    const Value raised_exponent = e_.Int(alu::IntOp::kAdd, exponent, shift);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, raised_exponent, 23);
    const Value mantissa_field = With(alu::IntOp::kSubtract, rounded, 0x800000);
    const Value result = e_.Int(alu::IntOp::kAdd, exponent_field, mantissa_field);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, bits, zero);
    return e_.Select(is_zero, zero, result);
  }

  /**
   * The decode of a kFixed16 channel. In the gamma sign mode the byte curve takes each byte, and
   * the unit curve takes the channel, then the 16 bit rule of each curve applies. Integer number
   * mode gives the linear value h + l / 256 or L.
   *
   * @param channel The bits of the channel.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value Gamma16(Value channel, Value sign, Value number_mode, const GammaFlags& flags) {
    const Value normal = FixedWide(channel, 16, sign, number_mode);
    Gamma gamma(e_);
    const Value high_code = With(alu::IntOp::kShiftRight, channel, 8);
    const Value high = gamma.Byte(high_code);
    const Value low_code = With(alu::IntOp::kAnd, channel, 0xFF);
    const Value low = gamma.Byte(low_code);
    const Value pair = Pair(high, low, flags.is_integer);
    const Value unit = UnitLinear(channel, flags.is_integer);
    const Value gamma_value = e_.Select(flags.is_unit_curve, unit, pair);
    return e_.Select(flags.has_gamma, gamma_value, normal);
  }

  /**
   * The decode of a kFixed24 or kFixed32 channel in the gamma sign mode, by the rule of the
   * run-time (texture_load_32_float.hlsli). Bytes 1 to 3 of the word take the byte curve, or both
   * halves take the unit curve, giving c3, c2 and c1. The fraction F is
   * min(65536, 257 c3 + c2 + (top bits of c3, c2 and c1 + 1) / 2) in 65536ths. Fraction number
   * mode reads F and integer number mode reads 255 F, both in 65536ths.
   *
   * @param fixed The decode of the other sign modes.
   * @param word The stored 32 bit word that holds the field.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value GammaWide(Value fixed, Value word, const GammaFlags& flags) {
    Gamma gamma(e_);
    const Value bytes = gamma.Bytes(word);
    const Value units = gamma.Units(word);
    const Value linear = e_.Select(flags.is_unit_curve, units, bytes);
    const Value gamma_value = WideLinear(linear, flags.is_integer);
    return e_.Select(flags.has_gamma, gamma_value, fixed);
  }

  /**
   * The decode of a kMPEG channel. The unsigned, signed and biased sign modes clamp the channel
   * and read it with the 16 bit rules. The gamma sign mode reads the bytes of GammaBytesMPEG with
   * the 16 bit rule of the byte curve.
   *
   * @param channel The bits of the channel.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @param flags The values of the gamma sign mode of the component.
   * @return The float32 bits of the component.
   */
  Value MPEG(Value channel, Value sign, Value number_mode, const GammaFlags& flags) {
    TextureVideoCodeEmitter<Emitter> video(e_);
    const Value clamped = video.ClampMPEG(channel);
    const Value normal = FixedWide(clamped, 16, sign, number_mode);
    const Value bytes = video.GammaBytesMPEG(channel);
    const Value high = With(alu::IntOp::kShiftRight, bytes, 8);
    const Value low = With(alu::IntOp::kAnd, bytes, 0xFF);
    const Value gamma_value = Pair(high, low, flags.is_integer);
    return e_.Select(flags.is_gamma_sign, gamma_value, normal);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
