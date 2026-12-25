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

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/texture_border_code.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/vertex_fetch_code.h"

#include "shadergen/texture_block_code.h"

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
 * Emits the steps that the fetches of every filter share, in integers, so the result doesn't depend
 * on a host view format or a host conversion. They read the channels of a stored texel, convert
 * values to float32 bits, and apply the border color of a point fetch, the exponent bias and the
 * swizzle. TapBlendCodeEmitter gives the components of a fetch from these steps.
 *
 * The sign mode of a component is 0 for unsigned, 1 for signed, 2 for biased and 3 for gamma.
 * With u the bits of a channel of n bits, its value s is u, the two's complement value or
 * u - 2^(n-1). The number mode is 0 for a fraction and 1 for an integer.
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
 * The steps use alu::IntOp kAnd, kOr, kXor, kShiftLeft, kShiftRight, kAdd, kSubtract, kMin and
 * kMax, and alu::IntCompare kEqual, kNotEqual, kLess and kGreater. Every shift is below 32, and no
 * step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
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
   * True when the texels of a decode class are in blocks of 4 by 4.
   *
   * @param decode_class The decode class of a format.
   * @return True for a block class.
   */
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
   * Creates the decode steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TexelDecodeCodeEmitter(Emitter& emitter) : e_(emitter) {}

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
   * Emits the read of a channel.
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
    const Value fraction = Quotient(dividend, divisor, period);
    const Value signed_fraction = Negate(fraction, value.is_negative);
    const Value zero = e_.Constant(0);
    const Value is_integer = e_.Compare(alu::IntCompare::kNotEqual, number_mode, zero);
    return e_.Select(is_integer, integer, signed_fraction);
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
   * Emits the position offset of the field of one component.
   *
   * @param decode_class The decode class of the format.
   * @param component The component, 0 to 3.
   * @param position_offset The result of PositionOffset.
   * @return The position offset, or 0 for a field of a video format that the texel in the pair
   *     doesn't move. For a block class, the texel in the block, which is the position of the
   *     fetch, with the component in bits 4 and 5.
   */
  Value GetComponentOffset(TextureDecodeClass decode_class, Value component,
                           Value position_offset) {
    if (IsBlockClass(decode_class)) {
      const Value shift = e_.Constant(4);
      const Value component_bits = e_.Int(alu::IntOp::kShiftLeft, component, shift);
      return e_.Int(alu::IntOp::kOr, position_offset, component_bits);
    }
    // Only the luma field of component y moves with the texel in the pair.
    if (decode_class == TextureDecodeClass::kVideo) {
      const Value zero = e_.Constant(0);
      const Value one = e_.Constant(1);
      const Value is_luma = e_.Compare(alu::IntCompare::kEqual, component, one);
      return e_.Select(is_luma, position_offset, zero);
    }
    return position_offset;
  }

  /**
   * Emits the steps after the decode of a point fetch. A border tap takes the border color in
   * place of the decoded components, then the steps of Finish apply.
   *
   * @param components The float32 bits of components x to w of the fetched texel.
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

 private:
  /**
   * Emits the float32 bits of dividend / divisor cut toward zero, for a divisor of 2^period - 1 and
   * a dividend up to the divisor, with a period of 1 or of 9 or more.
   */
  Value Quotient(Value dividend, Value divisor, Value period) {
    const Value nonzero = With(alu::IntOp::kOr, dividend, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(31);
    const Value shift = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value first = e_.Int(alu::IntOp::kShiftLeft, dividend, shift);
    Value repeated = first;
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
    // The quotient is the repeated word times 2^(highest_bit - period - 31).
    const Value mantissa = With(alu::IntOp::kShiftRight, repeated, 8);
    const Value raised_exponent = With(alu::IntOp::kAdd, highest_bit, kUnitExponentBase);
    const Value exponent = e_.Int(alu::IntOp::kSubtract, raised_exponent, period);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kAdd, mantissa, exponent_field);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, dividend, zero);
    const Value below_one = e_.Select(is_zero, zero, bits);
    const Value is_one = e_.Compare(alu::IntCompare::kEqual, dividend, divisor);
    const Value unit = e_.Constant(kOne);
    return e_.Select(is_one, unit, below_one);
  }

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

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
