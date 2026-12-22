/**
 * @file        shadergen/texture_blend_code.h
 * @brief       The shader code steps that blend the taps of a filtered Xenos texture fetch.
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
#include <type_traits>

#include <rex/types.h>

#include <rex/xenos/format.h>

#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_gamma_code.h"
#include "shadergen/texture_video_code.h"
#include "xenos/shader/float16_code.h"
#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/texture_border_code.h"
#include "xenos/shader/texture_format_row.h"

namespace rex::gpu::fetch {

/**
 * Emits the weights of the four taps of a bilinear fetch, each the product of a weight along x
 * and a weight along y.
 *
 * @tparam Emitter An emitter with `Value MultiplyLow(Value, Value)`, the low 32 bits of the
 *     unsigned product.
 * @param e The emitter.
 * @param column_weights The weights of the first and the second tap along x in 64ths.
 * @param row_weights The weights of the first and the second tap along y in 64ths.
 * @return The weights in 4096ths, for the taps in the order first row then second row, and in a
 *     row first column then second column.
 */
template <typename Emitter>
std::array<typename Emitter::Value, 4> EmitTapWeights(
    Emitter& e, std::span<const typename Emitter::Value, 2> column_weights,
    std::span<const typename Emitter::Value, 2> row_weights) {
  using Value = Emitter::Value;
  const Value first_row_first = e.MultiplyLow(column_weights[0], row_weights[0]);
  const Value first_row_second = e.MultiplyLow(column_weights[1], row_weights[0]);
  const Value second_row_first = e.MultiplyLow(column_weights[0], row_weights[1]);
  const Value second_row_second = e.MultiplyLow(column_weights[1], row_weights[1]);
  return {first_row_first, first_row_second, second_row_first, second_row_second};
}

/**
 * Emits the border marks of the four taps of a bilinear fetch. A tap reads the border color when
 * its column or its row does.
 *
 * @tparam Emitter An emitter with `Value Logical(alu::BoolOp, Value, Value)` for bools.
 * @param e The emitter.
 * @param is_column_border A bool for the first and the second tap along x, true when the tap is
 *     outside the axis under a clamp mode with a border.
 * @param is_row_border The same for the first and the second tap along y.
 * @return A bool for each tap, in the order of EmitTapWeights.
 */
template <typename Emitter>
std::array<typename Emitter::Value, 4> EmitTapBorders(
    Emitter& e, std::span<const typename Emitter::Value, 2> is_column_border,
    std::span<const typename Emitter::Value, 2> is_row_border) {
  using Value = Emitter::Value;
  using alu::BoolOp;
  const Value first_row_first = e.Logical(BoolOp::kOr, is_column_border[0], is_row_border[0]);
  const Value first_row_second = e.Logical(BoolOp::kOr, is_column_border[1], is_row_border[0]);
  const Value second_row_first = e.Logical(BoolOp::kOr, is_column_border[0], is_row_border[1]);
  const Value second_row_second = e.Logical(BoolOp::kOr, is_column_border[1], is_row_border[1]);
  return {first_row_first, first_row_second, second_row_first, second_row_second};
}

/**
 * Emits the blend of the taps of a filtered fetch in the data paths of the texture unit that hold
 * one channel, and the conversion of the blend to float32 bits, in integers, so the result doesn't
 * depend on the host sampler.
 *
 * A path blends the code of the channel of each tap as a whole number c, the unsigned code, the
 * two's complement value or the code less half its range by the sign mode. The weights count
 * 4096ths, and every cut is toward minus infinity.
 * - Lane8, a channel of 1 to 8 bits. c moves to the top of 8 bits. The blend keeps 4 fraction bits
 *   in component x and 8 in components y, z and w. The component is the one after the format has
 *   filled the four components from its channels, before the exponent bias and the swizzle of the
 *   fetch constant. In fraction number mode a channel of 1 or 4 bits widens to 8 bits first.
 * - Lane16, a channel of up to 16 bits. c moves to the top of 16 bits and splits into the high
 *   byte, with the sign, and the low byte. The blend of the high bytes keeps 8 fraction bits in
 *   components x and z and 11 in y and w, and the blend of the low bytes is exact. Their sum keeps
 *   4 fraction bits in x and z and 8 in y and w.
 * - Lane32, a channel of 24 or 32 bits. c moves to the top of 32 bits and splits above the low
 *   byte. The blend of the high part keeps no fraction bits, and the blend of the low bytes keeps
 *   4.
 *
 * Integer number mode gives the blend with the bits that the path keeps, cut toward zero to
 * float32. Fraction number mode takes the rule of Convert.
 *
 * In the gamma sign mode each tap holds the result of its curve, a linear value in 255ths at the
 * top of the path, and the blend reads as an unsigned 8 bit channel with a fraction.
 *
 * The emitter provides what TexelDecodeCodeEmitter takes. The steps use alu::IntOp kAnd, kOr, kXor,
 * kShiftLeft, kShiftRight, kSignedShiftRight, kAdd, kSubtract and kMin, and alu::IntCompare kEqual,
 * kNotEqual, kLess and kGreater. Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @tparam Gamma The gamma curves, TextureGammaCodeEmitter or a type with its methods that calls
 *     functions of the curves.
 * @tparam Conversion The conversion of a blend, void for the steps of Convert, or a type with that
 *     method that calls a function of the conversion.
 */
template <typename Emitter, typename Gamma = TextureGammaCodeEmitter<Emitter>,
          typename Conversion = void>
class LaneBlendCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit LaneBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the conversion of the blend of a channel of n bits to float32 bits.
   *
   * With V the blend in units of one code, k the magnitude bits of the channel, n or n - 1 with a
   * sign, and m = |V|:
   * - Fraction number mode gives sign(V) (floor(2^k m) + floor(m) + c) / 2^2k. The carry c is
   *   floor((d + h + t + 1) / 2), with d the first bit of 2^k m below the point, h the first bit
   *   of m below the point and t bit k - 1 of m. A V of -(2^k - 1) or less gives -1, and a
   *   negative V that rounds to 0 gives -0.
   * - Integer number mode gives V cut toward zero to float32.
   *
   * @param blend V times 2^fraction_bits, in two's complement in the signed and the biased sign
   *     mode and unsigned in the other sign modes.
   * @param fraction_bits The fraction bits of the blend, 4 to 24. k is not above 16, and
   *     fraction_bits + k is not above 32.
   * @param width The bit count n of the channel.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Convert(Value blend, Value fraction_bits, Value width, Value sign, Value number_mode) {
    // One step for each statement, so every compiler emits the steps in the same order.
    TexelDecodeCodeEmitter<Emitter> decoder(e_);
    const Value zero = e_.Constant(0);
    const Value one = e_.Constant(1);
    const Value has_sign = HasSign(sign);
    const Value is_below_zero = IsWith(alu::IntCompare::kGreater, blend, 0x7FFFFFFF);
    const Value is_negative = e_.Logical(alu::BoolOp::kAnd, has_sign, is_below_zero);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, blend);
    const Value magnitude = e_.Select(is_negative, negated, blend);
    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value value_bits = e_.Select(has_sign, width_less_one, width);

    const Value up_distance = e_.Int(alu::IntOp::kSubtract, value_bits, fraction_bits);
    const Value up_count = With(alu::IntOp::kMin, up_distance, 31);
    const Value scaled_up = e_.Int(alu::IntOp::kShiftLeft, magnitude, up_count);
    const Value down_distance = e_.Int(alu::IntOp::kSubtract, fraction_bits, value_bits);
    const Value down_count = With(alu::IntOp::kMin, down_distance, 31);
    const Value scaled_down = e_.Int(alu::IntOp::kShiftRight, magnitude, down_count);
    const Value is_up = e_.Compare(alu::IntCompare::kLess, fraction_bits, value_bits);
    const Value scaled = e_.Select(is_up, scaled_up, scaled_down);
    const Value whole = e_.Int(alu::IntOp::kShiftRight, magnitude, fraction_bits);
    // With no bit of 2^k m below the point the count is 31, where the magnitude has no bit.
    const Value cut_distance = With(alu::IntOp::kSubtract, down_distance, 1);
    const Value cut_count = With(alu::IntOp::kMin, cut_distance, 31);
    const Value cut_at_0 = e_.Int(alu::IntOp::kShiftRight, magnitude, cut_count);
    const Value cut = With(alu::IntOp::kAnd, cut_at_0, 1);
    const Value half_shift = With(alu::IntOp::kSubtract, fraction_bits, 1);
    const Value half_at_0 = e_.Int(alu::IntOp::kShiftRight, magnitude, half_shift);
    const Value half = With(alu::IntOp::kAnd, half_at_0, 1);
    const Value top_shift = e_.Int(alu::IntOp::kAdd, half_shift, value_bits);
    const Value top_at_0 = e_.Int(alu::IntOp::kShiftRight, magnitude, top_shift);
    const Value top = With(alu::IntOp::kAnd, top_at_0, 1);
    const Value cut_and_half = e_.Int(alu::IntOp::kAdd, cut, half);
    const Value carries = e_.Int(alu::IntOp::kAdd, cut_and_half, top);
    const Value raised = With(alu::IntOp::kAdd, carries, 1);
    const Value carry = With(alu::IntOp::kShiftRight, raised, 1);
    const Value sum = e_.Int(alu::IntOp::kAdd, scaled, whole);
    const Value number = e_.Int(alu::IntOp::kAdd, sum, carry);
    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value number_bits = With(alu::IntOp::kShiftLeft, value_bits, 1);
    const Value number_base = e_.Int(alu::IntOp::kSubtract, unit_base, number_bits);
    const Value below_one = decoder.Truncate(number, number_base);

    // The highest code gives 1, and a lower number than its negative -1.
    const Value past_highest = e_.Int(alu::IntOp::kShiftLeft, one, value_bits);
    const Value highest_code = e_.Int(alu::IntOp::kSubtract, past_highest, one);
    const Value highest = e_.Int(alu::IntOp::kShiftLeft, highest_code, fraction_bits);
    const Value is_highest = e_.Compare(alu::IntCompare::kEqual, magnitude, highest);
    const Value is_past = e_.Compare(alu::IntCompare::kGreater, magnitude, highest);
    const Value is_lowest = e_.Logical(alu::BoolOp::kAnd, is_negative, is_past);
    const Value is_one = e_.Logical(alu::BoolOp::kOr, is_highest, is_lowest);
    const Value one_bits = e_.Constant(kOne);
    const Value fraction = e_.Select(is_one, one_bits, below_one);

    const Value integer_base = e_.Int(alu::IntOp::kSubtract, unit_base, fraction_bits);
    const Value integer = decoder.Truncate(magnitude, integer_base);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    const Value bits = e_.Select(is_integer, integer, fraction);
    const Value sign_bit_value = e_.Constant(UINT32_C(0x80000000));
    const Value sign_bit = e_.Select(is_negative, sign_bit_value, zero);
    return e_.Int(alu::IntOp::kOr, bits, sign_bit);
  }

  /**
   * Emits the operand of one tap for Lane8.
   *
   * @param channel The bits of the channel of the tap.
   * @param width The bit count of the channel, 1 to 8. Other widths give an unused value with every
   *     shift below 32.
   * @param sign The sign mode of the component. The gamma sign mode takes the 8 bit curve of the
   *     bits of the channel repeated to a byte.
   * @param number_mode The number mode of the fetch constant.
   * @return The operand, -128 to 255 in two's complement.
   */
  Value Lane8Operand(Value channel, Value width, Value sign, Value number_mode) {
    const Value byte = TexelDecodeCodeEmitter<Emitter>(e_).RepeatToByte(channel, width);
    const Value linear = Gamma(e_).Byte(byte);
    const Value eight = e_.Constant(8);
    const Value distance = e_.Int(alu::IntOp::kSubtract, eight, width);
    const Value count = With(alu::IntOp::kMin, distance, 31);
    const Value shifted = e_.Int(alu::IntOp::kShiftLeft, channel, count);
    const Value is_widened = IsWidened(width, number_mode);
    const Value code = e_.Select(is_widened, byte, shifted);
    const Value value = GetSignedValue(code, 0x80, sign);

    // The magnitude of a widened channel of 4 bits with a sign is its 3 bits repeated to 7. It is
    // the shifted code, 16 times the 4 bit magnitude, and its bits 3 and 6 lower.
    const Value shifted_value = GetSignedValue(shifted, 0x80, sign);
    const Value is_negative = IsWith(alu::IntCompare::kGreater, shifted_value, 0x7FFFFFFF);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, shifted_value);
    const Value magnitude = e_.Select(is_negative, negated, shifted_value);
    const Value second = With(alu::IntOp::kShiftRight, magnitude, 3);
    const Value third = With(alu::IntOp::kShiftRight, magnitude, 6);
    const Value first_two = e_.Int(alu::IntOp::kOr, magnitude, second);
    const Value repeated = e_.Int(alu::IntOp::kOr, first_two, third);
    const Value limited = With(alu::IntOp::kMin, repeated, 128);
    const Value negated_repeated = e_.Int(alu::IntOp::kSubtract, zero, limited);
    const Value repeated_value = e_.Select(is_negative, negated_repeated, limited);

    const Value is_four_bits = IsWith(alu::IntCompare::kEqual, width, 4);
    const Value has_sign = HasSign(sign);
    const Value is_signed_four = e_.Logical(alu::BoolOp::kAnd, is_four_bits, has_sign);
    const Value is_repeated = e_.Logical(alu::BoolOp::kAnd, is_signed_four, is_widened);
    const Value by_sign = e_.Select(is_repeated, repeated_value, value);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    return e_.Select(is_gamma, linear, by_sign);
  }

  /**
   * Emits the blend of a channel of 1 to 8 bits.
   *
   * @param operands The operand of each tap, from Lane8Operand.
   * @param weights The weight of each tap. The weights add up to 4096.
   * @param component The component, 0 to 3 for x to w.
   * @param width The bit count of the channel. Other widths up to 11 give an unused value with
   *     every shift below 32.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane8(std::span<const Value> operands, std::span<const Value> weights, Value component,
              Value width, Value sign, Value number_mode) {
    const Value sum = Sum(operands, weights);
    const Value lane_bits = GetLane8Bits(component);
    const Value weight_bits = e_.Constant(kWeightBits);
    const Value shift = e_.Int(alu::IntOp::kSubtract, weight_bits, lane_bits);
    const Value blend = e_.Int(alu::IntOp::kSignedShiftRight, sum, shift);
    return Lane8Result(blend, lane_bits, width, sign, number_mode);
  }

  /**
   * Emits the conversion of the blend of a channel of 1 to 8 bits.
   *
   * @param blend The blend of the operands of Lane8Operand times 2^lane_bits, cut to a whole
   *     number.
   * @param lane_bits The fraction bits of the blend, 4 or 8.
   * @param width The bit count of the channel, as Lane8 takes it.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane8Result(Value blend, Value lane_bits, Value width, Value sign, Value number_mode) {
    const Value is_widened = IsWidened(width, number_mode);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    const Value is_byte = e_.Logical(alu::BoolOp::kOr, is_widened, is_gamma);
    const Value eight = e_.Constant(8);
    const Value code_width = e_.Select(is_byte, eight, width);
    const Value past_code = e_.Int(alu::IntOp::kSubtract, eight, code_width);
    const Value fraction_bits = e_.Int(alu::IntOp::kAdd, lane_bits, past_code);
    return ConvertBlend(blend, fraction_bits, code_width, sign, number_mode);
  }

  /**
   * Emits the fraction bits that Lane8 keeps of a component.
   *
   * @param component The component, 0 to 3 for x to w.
   * @return 4 for component x and 8 for the others.
   */
  Value GetLane8Bits(Value component) {
    const Value is_x = IsWith(alu::IntCompare::kEqual, component, 0);
    const Value x_bits = e_.Constant(4);
    const Value other_bits = e_.Constant(8);
    return e_.Select(is_x, x_bits, other_bits);
  }

  /**
   * Emits the exact blend of small operands.
   *
   * @param operands The operand of each tap, below 2^19 in magnitude.
   * @param weights The weight of each tap. The weights add up to 4096.
   * @return The sum of the operand of each tap times the weight of the tap, in 4096ths.
   */
  Value Sum(std::span<const Value> operands, std::span<const Value> weights) {
    Value sum = e_.MultiplyLow(operands[0], weights[0]);
    for (size_t tap = 1; tap < operands.size(); ++tap) {
      const Value term = e_.MultiplyLow(operands[tap], weights[tap]);
      sum = e_.Int(alu::IntOp::kAdd, sum, term);
    }
    return sum;
  }

  /**
   * Emits the operand of one tap for Lane16.
   *
   * @param code The code of the channel of the tap at the top of 16 bits, or 256 times the linear
   *     value in 255ths in the gamma sign mode.
   * @param width The bit count of the channel. In fraction number mode a channel of 2 bits widens
   *     to 10 bits.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The operand, -32768 to 65535 in two's complement.
   */
  Value Lane16Operand(Value code, Value width, Value sign, Value number_mode) {
    const Value value = GetSignedValue(code, 0x8000, sign);
    // A code of 2 bits is 0 to 3 without a sign, and -2 to 1 with one, where -2 gives the lowest
    // number of 10 bits and 1 the highest.
    const Value unsigned_code = With(alu::IntOp::kShiftRight, code, 14);
    const Value unsigned_scale = e_.Constant(341 << 6);
    const Value unsigned_value = e_.MultiplyLow(unsigned_code, unsigned_scale);
    const Value is_negative = IsWith(alu::IntCompare::kGreater, value, 0x7FFFFFFF);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, value);
    const Value magnitude = e_.Select(is_negative, negated, value);
    const Value magnitude_code = With(alu::IntOp::kShiftRight, magnitude, 14);
    const Value signed_scale = e_.Constant(511 << 6);
    const Value scaled = e_.MultiplyLow(magnitude_code, signed_scale);
    const Value limited = With(alu::IntOp::kMin, scaled, 0x8000);
    const Value negated_limited = e_.Int(alu::IntOp::kSubtract, zero, limited);
    const Value signed_value = e_.Select(is_negative, negated_limited, limited);
    const Value has_sign = HasSign(sign);
    const Value widened = e_.Select(has_sign, signed_value, unsigned_value);
    const Value is_widened = IsWidenedTo10(width, sign, number_mode);
    return e_.Select(is_widened, widened, value);
  }

  /**
   * Emits the blend of a channel of up to 16 bits.
   *
   * @param operands The operand of each tap, from Lane16Operand.
   * @param weights The weight of each tap. The weights add up to 4096.
   * @param component The component, 0 to 3 for x to w.
   * @param width The bit count of the channel, 1 to 16.
   * @param sign The sign mode of the component. The gamma sign mode cuts the blend to 9 fraction
   *     bits of a 255th in fraction number mode, and gives at most 1.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane16(std::span<const Value> operands, std::span<const Value> weights, Value component,
               Value width, Value sign, Value number_mode) {
    Value high_sum = GetHighTerm(operands[0], weights[0]);
    Value low_sum = GetLowTerm(operands[0], weights[0]);
    for (size_t tap = 1; tap < operands.size(); ++tap) {
      const Value high_term = GetHighTerm(operands[tap], weights[tap]);
      high_sum = e_.Int(alu::IntOp::kAdd, high_sum, high_term);
      const Value low_term = GetLowTerm(operands[tap], weights[tap]);
      low_sum = e_.Int(alu::IntOp::kAdd, low_sum, low_term);
    }
    const Value odd = With(alu::IntOp::kAnd, component, 1);
    const Value is_odd = IsWith(alu::IntCompare::kNotEqual, odd, 0);
    const Value four = e_.Constant(4);
    const Value eight = e_.Constant(8);
    const Value eleven = e_.Constant(11);
    const Value high_bits = e_.Select(is_odd, eleven, eight);
    const Value lane_bits = e_.Select(is_odd, eight, four);
    const Value weight_bits = e_.Constant(kWeightBits);
    const Value high_shift = e_.Int(alu::IntOp::kSubtract, weight_bits, high_bits);
    const Value high = e_.Int(alu::IntOp::kSignedShiftRight, high_sum, high_shift);
    // The high blend counts units of 2^(8 - high_bits), and the low sum 4096ths.
    const Value place = With(alu::IntOp::kAdd, high_shift, 8);
    const Value placed = e_.Int(alu::IntOp::kShiftLeft, high, place);
    const Value sum = e_.Int(alu::IntOp::kAdd, placed, low_sum);
    return Lane16Result(sum, lane_bits, width, sign, number_mode);
  }

  /**
   * Emits the conversion of the blend of a channel of up to 16 bits.
   *
   * @param sum The blend of the operands of Lane16Operand in 4096ths.
   * @param lane_bits The fraction bits that the result keeps of the blend, 4 or 8.
   * @param width The bit count of the channel, 1 to 16.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane16Result(Value sum, Value lane_bits, Value width, Value sign, Value number_mode) {
    const Value weight_bits = e_.Constant(kWeightBits);
    const Value lane_shift = e_.Int(alu::IntOp::kSubtract, weight_bits, lane_bits);
    const Value blend = e_.Int(alu::IntOp::kSignedShiftRight, sum, lane_shift);

    const Value is_widened = IsWidenedTo10(width, sign, number_mode);
    const Value ten = e_.Constant(10);
    const Value code_width = e_.Select(is_widened, ten, width);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    const Value eight = e_.Constant(8);
    const Value blend_width = e_.Select(is_gamma, eight, code_width);
    const Value lane_end = With(alu::IntOp::kAdd, lane_bits, 16);
    const Value fraction_bits = e_.Int(alu::IntOp::kSubtract, lane_end, blend_width);
    const Value converted = ConvertBlend(blend, fraction_bits, blend_width, sign, number_mode);
    const Value linear = With(alu::IntOp::kShiftRight, sum, kWeightBits + 8 - kGammaBits);
    const Value gamma_fraction = ConvertGamma(linear);
    const Value is_fraction = IsWith(alu::IntCompare::kEqual, number_mode, 0);
    const Value is_gamma_fraction = e_.Logical(alu::BoolOp::kAnd, is_gamma, is_fraction);
    return e_.Select(is_gamma_fraction, gamma_fraction, converted);
  }

  /**
   * Emits the blend of a channel of 24 or 32 bits.
   *
   * @param operands The code of the channel of each tap at the top of 32 bits, or the linear value
   *     in 255ths times 2^24 in the gamma sign mode.
   * @param weights The weight of each tap. The weights add up to 4096.
   * @param width The bit count of the channel, 24 or 32.
   * @param sign The sign mode of the component.
   * @param integer_bits The fraction bits that integer number mode reads in the 32 bits. A blend
   *     below 0 keeps its sign when it cuts to 0.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane32(std::span<const Value> operands, std::span<const Value> weights, Value width,
               Value sign, Value integer_bits, Value number_mode) {
    // The high 24 bits blend as two halves of 12 bits, so every sum fits 32 bits.
    const Value has_sign = HasSign(sign);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value top_bit = e_.Constant(UINT32_C(0x80000000));
    const Value zero = e_.Constant(0);
    const Value bias = e_.Select(is_biased, top_bit, zero);
    Value high_sum = zero;
    Value middle_sum = zero;
    Value low_sum = zero;
    for (size_t tap = 0; tap < operands.size(); ++tap) {
      const Value value = e_.Int(alu::IntOp::kXor, operands[tap], bias);
      const Value unsigned_high = With(alu::IntOp::kShiftRight, value, 20);
      const Value signed_high = With(alu::IntOp::kSignedShiftRight, value, 20);
      const Value high = e_.Select(has_sign, signed_high, unsigned_high);
      const Value high_term = e_.MultiplyLow(high, weights[tap]);
      high_sum = e_.Int(alu::IntOp::kAdd, high_sum, high_term);
      const Value middle_at_0 = With(alu::IntOp::kShiftRight, value, 8);
      const Value middle = With(alu::IntOp::kAnd, middle_at_0, 0xFFF);
      const Value middle_term = e_.MultiplyLow(middle, weights[tap]);
      middle_sum = e_.Int(alu::IntOp::kAdd, middle_sum, middle_term);
      const Value low_term = GetLowTerm(value, weights[tap]);
      low_sum = e_.Int(alu::IntOp::kAdd, low_sum, low_term);
    }
    const Value high_placed = With(alu::IntOp::kShiftLeft, high_sum, 8);
    const Value middle_placed = With(alu::IntOp::kShiftRight, middle_sum, 4);
    const Value high_part = e_.Int(alu::IntOp::kAdd, high_placed, middle_placed);
    const Value low_whole = With(alu::IntOp::kShiftRight, low_sum, kWeightBits);
    const Value whole = e_.Int(alu::IntOp::kAdd, high_part, low_whole);
    const Value low_cut = With(alu::IntOp::kShiftRight, low_sum, kWeightBits - 4);
    const Value sixteenths = With(alu::IntOp::kAnd, low_cut, 15);
    return Lane32Result(whole, sixteenths, width, sign, integer_bits, number_mode);
  }

  /**
   * Emits the conversion of the blend of a channel of 24 or 32 bits.
   *
   * @param whole The blend of the codes at the top of 32 bits, rounded down to a whole number, in
   *     two's complement in the signed and the biased sign mode.
   * @param sixteenths The first 4 fraction bits of the blend.
   * @param width The bit count of the channel, 24 or 32.
   * @param sign The sign mode of the component.
   * @param integer_bits The fraction bits that integer number mode reads in the 32 bits.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane32Result(Value whole, Value sixteenths, Value width, Value sign, Value integer_bits,
                     Value number_mode) {
    const Value has_sign = HasSign(sign);
    const Value top_bit = e_.Constant(UINT32_C(0x80000000));
    const Value zero = e_.Constant(0);
    // The magnitude of the blend, whole and in 16ths.
    const Value is_below_zero = IsWith(alu::IntCompare::kGreater, whole, 0x7FFFFFFF);
    const Value is_negative = e_.Logical(alu::BoolOp::kAnd, has_sign, is_below_zero);
    const Value has_sixteenths = IsWith(alu::IntCompare::kNotEqual, sixteenths, 0);
    const Value one = e_.Constant(1);
    const Value borrow = e_.Select(has_sixteenths, one, zero);
    const Value negated_whole = e_.Int(alu::IntOp::kSubtract, zero, whole);
    const Value negated = e_.Int(alu::IntOp::kSubtract, negated_whole, borrow);
    const Value magnitude = e_.Select(is_negative, negated, whole);
    const Value negated_sixteenths = e_.Int(alu::IntOp::kSubtract, zero, sixteenths);
    const Value any_sixteenths = e_.Select(is_negative, negated_sixteenths, sixteenths);
    const Value half_at_0 = With(alu::IntOp::kShiftRight, any_sixteenths, 3);
    const Value half = With(alu::IntOp::kAnd, half_at_0, 1);

    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value value_bits = e_.Select(has_sign, width_less_one, width);
    const Value top_shift = With(alu::IntOp::kSubtract, value_bits, 1);
    const Value top_at_0 = e_.Int(alu::IntOp::kShiftRight, magnitude, top_shift);
    const Value top = With(alu::IntOp::kAnd, top_at_0, 1);
    // 24 bits. The codes are 256 units apart, and the first 8 bits of the magnitude fill them.
    const Value repeat_count = With(alu::IntOp::kMin, value_bits, 31);
    const Value repeated = e_.Int(alu::IntOp::kShiftRight, magnitude, repeat_count);
    const Value repeated_raised = e_.Int(alu::IntOp::kAdd, repeated, top);
    const Value half_and_top = e_.Int(alu::IntOp::kAdd, half, top);
    const Value raised = With(alu::IntOp::kAdd, half_and_top, 1);
    const Value carry = With(alu::IntOp::kShiftRight, raised, 1);
    const Value is_24_bits = IsWith(alu::IntCompare::kEqual, width, 24);
    const Value rest = e_.Select(is_24_bits, repeated_raised, carry);
    const Value number = e_.Int(alu::IntOp::kAdd, magnitude, rest);
    const Value unsigned_base = e_.Constant(kUnitExponentBase - 32);
    const Value signed_base = e_.Constant(kUnitExponentBase - 31);
    const Value base = e_.Select(has_sign, signed_base, unsigned_base);
    TexelDecodeCodeEmitter<Emitter> decoder(e_);
    const Value below_one = decoder.Truncate(number, base);
    // The highest unsigned code gives 2^32, the number 1.
    const Value is_past = e_.Compare(alu::IntCompare::kLess, number, magnitude);
    const Value signed_past = e_.Constant(UINT32_C(0x7FFFFFFE));
    const Value signed_past_24 = e_.Constant(UINT32_C(0x7FFFFEFF));
    const Value above_lowest = e_.Select(is_24_bits, signed_past_24, signed_past);
    const Value is_below_lowest = e_.Compare(alu::IntCompare::kGreater, magnitude, above_lowest);
    const Value is_lowest = e_.Logical(alu::BoolOp::kAnd, is_negative, is_below_lowest);
    const Value is_one = e_.Logical(alu::BoolOp::kOr, is_past, is_lowest);
    const Value one_bits = e_.Constant(kOne);
    const Value code_fraction = e_.Select(is_one, one_bits, below_one);

    const Value linear_bits = e_.Constant(24);
    const Value byte_width = e_.Constant(8);
    const Value linear = ConvertBlend(whole, linear_bits, byte_width, sign, zero);
    const Value is_full = IsWith(alu::IntCompare::kGreater, whole, UINT32_C(0xFEFFFFFF));
    const Value linear_fraction = e_.Select(is_full, one_bits, linear);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    const Value fraction = e_.Select(is_gamma, linear_fraction, code_fraction);

    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value integer_base = e_.Int(alu::IntOp::kSubtract, unit_base, integer_bits);
    const Value integer = decoder.Truncate(magnitude, integer_base);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    const Value any_bits = e_.Select(is_integer, integer, fraction);
    const Value sign_bit = e_.Select(is_negative, top_bit, zero);
    return e_.Int(alu::IntOp::kOr, any_bits, sign_bit);
  }

 private:
  /** The fraction bits of a weight. */
  static constexpr u32 kWeightBits = 12;
  /** The fraction bits of a 255th that the blend of Lane16 keeps for a fraction in the gamma sign
   * mode. */
  static constexpr u32 kGammaBits = 9;
  /** The float32 exponent field of 1, less 1. */
  static constexpr u32 kUnitExponentBase = 127 - 1;
  /** The float32 bits of 1. */
  static constexpr u32 kOne = UINT32_C(0x3F800000);

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** True for the signed and the biased sign mode. */
  Value HasSign(Value sign) {
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    return e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
  }

  /**
   * The two's complement value or the value less top in the signed and the biased sign mode, and
   * the code in the others.
   *
   * @param top The value of the highest bit of the code.
   */
  Value GetSignedValue(Value code, u32 top, Value sign) {
    const Value flipped = With(alu::IntOp::kXor, code, top);
    const Value signed_value = With(alu::IntOp::kSubtract, flipped, top);
    const Value biased_value = With(alu::IntOp::kSubtract, code, top);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value biased_or_code = e_.Select(is_biased, biased_value, code);
    return e_.Select(is_signed, signed_value, biased_or_code);
  }

  /** True for a channel of 1 or 4 bits in fraction number mode. */
  Value IsWidened(Value width, Value number_mode) {
    const Value is_one_bit = IsWith(alu::IntCompare::kEqual, width, 1);
    const Value is_four_bits = IsWith(alu::IntCompare::kEqual, width, 4);
    const Value is_narrow = e_.Logical(alu::BoolOp::kOr, is_one_bit, is_four_bits);
    const Value is_fraction = IsWith(alu::IntCompare::kEqual, number_mode, 0);
    return e_.Logical(alu::BoolOp::kAnd, is_narrow, is_fraction);
  }

  /** True for a channel of 2 bits in fraction number mode, except in the gamma sign mode. */
  Value IsWidenedTo10(Value width, Value sign, Value number_mode) {
    const Value is_two_bits = IsWith(alu::IntCompare::kEqual, width, 2);
    const Value is_fraction = IsWith(alu::IntCompare::kEqual, number_mode, 0);
    const Value is_two_bit_fraction = e_.Logical(alu::BoolOp::kAnd, is_two_bits, is_fraction);
    const Value has_no_curve = IsWith(alu::IntCompare::kNotEqual, sign, 3);
    return e_.Logical(alu::BoolOp::kAnd, is_two_bit_fraction, has_no_curve);
  }

  /** The bits of a 16 bit operand above its low byte, with the sign, times the weight of its tap.
   */
  Value GetHighTerm(Value operand, Value weight) {
    const Value high = With(alu::IntOp::kSignedShiftRight, operand, 8);
    return e_.MultiplyLow(high, weight);
  }

  /** The low byte of an operand times the weight of its tap. */
  Value GetLowTerm(Value operand, Value weight) {
    const Value low = With(alu::IntOp::kAnd, operand, 0xFF);
    return e_.MultiplyLow(low, weight);
  }

  /**
   * The fraction of a blend of linear values, min(65536, floor(257 V + 1/2 + [V >= 128] / 2)) in
   * 65536ths.
   *
   * @param blend V in 255ths with kGammaBits fraction bits.
   * @return The float32 bits of the component.
   */
  Value ConvertGamma(Value blend) {
    const Value scale = e_.Constant(257);
    const Value scaled = e_.MultiplyLow(blend, scale);
    const Value half = e_.Constant(u32{1} << (kGammaBits - 1));
    const Value rounded = e_.Int(alu::IntOp::kAdd, scaled, half);
    const Value is_upper = IsWith(alu::IntCompare::kGreater, blend, (128 << kGammaBits) - 1);
    const Value zero = e_.Constant(0);
    const Value upper_half = e_.Select(is_upper, half, zero);
    const Value raised = e_.Int(alu::IntOp::kAdd, rounded, upper_half);
    const Value any_number = With(alu::IntOp::kShiftRight, raised, kGammaBits);
    const Value number = With(alu::IntOp::kMin, any_number, 65536);
    const Value base = e_.Constant(kUnitExponentBase - 16);
    return TexelDecodeCodeEmitter<Emitter>(e_).Truncate(number, base);
  }

  /** The conversion of a blend, as Convert or as the call of Conversion. */
  Value ConvertBlend(Value blend, Value fraction_bits, Value width, Value sign, Value number_mode) {
    if constexpr (std::is_void_v<Conversion>) {
      return Convert(blend, fraction_bits, width, sign, number_mode);
    } else {
      return Conversion(e_).Convert(blend, fraction_bits, width, sign, number_mode);
    }
  }

  Emitter& e_;
};

/**
 * Emits the blend of the taps of a filtered fetch of a float format, in integers.
 *
 * The console doesn't blend floats. Each byte of a stored 32 bit word blends as an unsigned 8 bit
 * value, the sum of the byte of each tap times the weight of the tap, cut toward zero to a whole
 * number. k_32_FLOAT returns the blended word as the float32 bits of all four components.
 *
 * A border tap holds the bits of the border color.
 *
 * The emitter provides `Value Constant(u32)`, `Value Int(alu::IntOp, Value, Value)` and
 * `Value MultiplyLow(Value, Value)`, the low 32 bits of the unsigned product. The steps use
 * alu::IntOp kAnd, kOr, kShiftLeft, kShiftRight and kAdd. Every shift is below 32, and no step is
 * a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class ByteBlendCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit ByteBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the blend of one stored word.
   *
   * @param words The stored word of each tap.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 6 for the two taps of one axis and 12 for
   *     the four taps of two.
   * @return The blended word.
   */
  Value Blend(std::span<const Value> words, std::span<const Value> weights, u32 weight_bits) {
    // One step for each statement, so every compiler emits the steps in the same order.
    Value blended = BlendByte(words, weights, weight_bits, 0);
    for (u32 offset = 8; offset < 32; offset += 8) {
      const Value byte = BlendByte(words, weights, weight_bits, offset);
      const Value placed = With(alu::IntOp::kShiftLeft, byte, offset);
      blended = e_.Int(alu::IntOp::kOr, blended, placed);
    }
    return blended;
  }

 private:
  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  /** The byte of a tap at a bit offset, times the weight of the tap. */
  Value GetTerm(Value word, Value weight, u32 offset) {
    const Value at_0 = offset ? With(alu::IntOp::kShiftRight, word, offset) : word;
    const Value byte = With(alu::IntOp::kAnd, at_0, 0xFF);
    return e_.MultiplyLow(byte, weight);
  }

  Value BlendByte(std::span<const Value> words, std::span<const Value> weights, u32 weight_bits,
                  u32 offset) {
    Value sum = GetTerm(words[0], weights[0], offset);
    for (size_t tap = 1; tap < words.size(); ++tap) {
      const Value term = GetTerm(words[tap], weights[tap], offset);
      sum = e_.Int(alu::IntOp::kAdd, sum, term);
    }
    return With(alu::IntOp::kShiftRight, sum, weight_bits);
  }

  Emitter& e_;
};

/**
 * The fraction bits that LevelBlendCodeEmitter keeps of the blend of each byte of an operand, 0 to
 * 12. Bits 4 i to 4 i + 3 hold the count of byte i.
 */
template <typename Value>
struct LaneBits {
  /** The bits of a mip level that blends with another one. */
  Value blended;
  /** The bits of the only mip level of a tap. */
  Value single;
  /** The bits of a tap, after the blend of its mip levels. */
  Value tap;
};

/** How the byte blends of the mip levels and the anisotropic taps of a component convert. */
enum class LevelBlendRule : u8 {
  /** As a channel of the 8 bit or the 16 bit path. */
  kLane,
  /** As a fixed point word of 32 bits. */
  kWord,
  /** As the bits of a float. */
  kFloat,
  /** As a channel of a packed format. */
  kPacked,
};

/**
 * Emits the blend of the two mip levels and of the anisotropic taps of a fetch, in integers, so
 * the result doesn't depend on the host sampler.
 *
 * Every data path blends the bytes of its channel one by one. An operand is a word of 32 bits with
 * the channel at its top, and the blend of a byte is a number of 4096ths:
 * - Bytes gives the blend of the texels that a point or a bilinear filter reads in one mip level.
 * - AddLevel cuts it to the bits of LaneBits. Of two mip levels each blend times its weight is cut
 *   to 11 fraction bits, and the two products add.
 * - AddTap cuts the sum to the bits of a tap and adds it to the other taps, times its weight.
 * - Total divides the sum of the taps by the sum of their weights.
 *
 * Every cut is toward minus infinity.
 *
 * The emitter provides `Value Constant(u32)`, `Value Int(alu::IntOp, Value, Value)`,
 * `Value MultiplyLow(Value, Value)`, the low 32 bits of the unsigned product, and
 * `Value Select(Value condition, Value if_true, Value if_false)`. The steps use alu::IntOp kAnd,
 * kShiftLeft, kShiftRight, kSignedShiftRight, kAdd and kSubtract. Every shift is below 32, and no
 * step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class LevelBlendCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit LevelBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the blend of each byte of the operands of one mip level.
   *
   * @param operands The operand of each texel.
   * @param weights The weight of each texel. The weights add up to 4096.
   * @param is_signed A bool, true when the highest byte holds a sign.
   * @return The blends of bytes 0 to 3 in 4096ths.
   */
  std::array<Value, 4> Bytes(std::span<const Value> operands, std::span<const Value> weights,
                             Value is_signed) {
    // One step for each statement, so every compiler emits the steps in the same order.
    std::array<Value, 4> bytes = {};
    for (u32 byte = 0; byte < 4; ++byte) {
      Value sum = GetTerm(operands[0], weights[0], byte, is_signed);
      for (size_t tap = 1; tap < operands.size(); ++tap) {
        const Value term = GetTerm(operands[tap], weights[tap], byte, is_signed);
        sum = e_.Int(alu::IntOp::kAdd, sum, term);
      }
      bytes[byte] = sum;
    }
    return bytes;
  }

  /**
   * Emits the sum of a tap with one more mip level.
   *
   * @param sums The sums of the mip levels before this one, 0 for the first level.
   * @param bytes The result of Bytes for the level.
   * @param bits The LaneBits of the operands.
   * @param level_weight The weight of the level in 64ths, 0 to 64.
   * @param is_blended A bool, true when the tap reads two mip levels.
   * @return The sums of bytes 0 to 3 in 4096ths.
   */
  std::array<Value, 4> AddLevel(std::span<const Value, 4> sums, std::span<const Value, 4> bytes,
                                const LaneBits<Value>& bits, Value level_weight, Value is_blended) {
    const Value lane_bits = e_.Select(is_blended, bits.blended, bits.single);
    std::array<Value, 4> result = {};
    for (u32 byte = 0; byte < 4; ++byte) {
      const Value cut = Cut(bytes[byte], lane_bits, byte);
      const Value product = e_.MultiplyLow(cut, level_weight);
      const Value cut_product = With(alu::IntOp::kSignedShiftRight, product, 7);
      const Value blended = With(alu::IntOp::kShiftLeft, cut_product, 1);
      const Value term = e_.Select(is_blended, blended, cut);
      result[byte] = e_.Int(alu::IntOp::kAdd, sums[byte], term);
    }
    return result;
  }

  /**
   * Emits the sum of the taps with one more tap.
   *
   * @param sums The sums of the taps before this one, 0 for the first tap.
   * @param bytes The result of AddLevel for the last mip level of the tap.
   * @param tap_bits LaneBits::tap of the operands.
   * @param tap_weight The weight of the tap, 1 or 2.
   * @return The sums of bytes 0 to 3.
   */
  std::array<Value, 4> AddTap(std::span<const Value, 4> sums, std::span<const Value, 4> bytes,
                              Value tap_bits, Value tap_weight) {
    std::array<Value, 4> result = {};
    for (u32 byte = 0; byte < 4; ++byte) {
      const Value cut = Cut(bytes[byte], tap_bits, byte);
      const Value term = e_.MultiplyLow(cut, tap_weight);
      result[byte] = e_.Int(alu::IntOp::kAdd, sums[byte], term);
    }
    return result;
  }

  /**
   * Emits the blend of all taps.
   *
   * @param sums The result of AddTap for the last tap.
   * @param weight_bits The binary logarithm of the sum of the tap weights.
   * @return The blends of bytes 0 to 3 in 4096ths.
   */
  std::array<Value, 4> Total(std::span<const Value, 4> sums, Value weight_bits) {
    std::array<Value, 4> result = {};
    for (u32 byte = 0; byte < 4; ++byte) {
      result[byte] = e_.Int(alu::IntOp::kSignedShiftRight, sums[byte], weight_bits);
    }
    return result;
  }

 private:
  /** The fraction bits of a weight. */
  static constexpr u32 kWeightBits = 12;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  /** A byte of an operand times the weight of its texel. */
  Value GetTerm(Value operand, Value weight, u32 byte, Value is_signed) {
    const Value at_0 = byte ? With(alu::IntOp::kShiftRight, operand, byte * 8) : operand;
    const Value code = byte < 3 ? With(alu::IntOp::kAnd, at_0, 0xFF) : at_0;
    if (byte < 3) {
      return e_.MultiplyLow(code, weight);
    }
    const Value signed_code = With(alu::IntOp::kSignedShiftRight, operand, 24);
    const Value value = e_.Select(is_signed, signed_code, code);
    return e_.MultiplyLow(value, weight);
  }

  /** The blend of a byte with the fraction bits that the count of the byte keeps. */
  Value Cut(Value value, Value lane_bits, u32 byte) {
    const Value at_0 = byte ? With(alu::IntOp::kShiftRight, lane_bits, byte * 4) : lane_bits;
    const Value count = With(alu::IntOp::kAnd, at_0, 15);
    const Value weight_bits = e_.Constant(kWeightBits);
    const Value lost = e_.Int(alu::IntOp::kSubtract, weight_bits, count);
    const Value all_bits = e_.Constant(UINT32_C(0xFFFFFFFF));
    const Value mask = e_.Int(alu::IntOp::kShiftLeft, all_bits, lost);
    return e_.Int(alu::IntOp::kAnd, value, mask);
  }

  Emitter& e_;
};

/**
 * Emits a fetch of a format of any decode class, from the stored words of its taps to the float32
 * bits of the result components before the exponent bias and the swizzle of the fetch constant, in
 * integers. A bilinear fetch blends four taps. A point fetch is the blend of one tap of the full
 * weight, with the same data paths.
 *
 * The decode class, the channel width and the gamma curve select the data path of a component:
 * - Lane8 of LaneBlendCodeEmitter for channels of 1 to 8 bits, the video formats and DXT1, DXT2_3,
 *   DXT4_5 and DXT3A_AS_1_1_1_1. Each texel of a video format gives its own Cr, Y and Cb.
 * - Lane16 for 16 bit channels, the MPEG formats after their clamp, the AS_16_16_16_16 formats,
 *   DXN, DXT3A, DXT5A and CTX1. An 8 bit channel or an interpolated value keeps the width 8.
 * - Lane32 for 24_8, 32, 32_32, 32_32_32_32 and the 32 bit fixed point value of an EXPAND channel.
 * - The byte blend of ByteBlendCodeEmitter for 2_10_10_10, 10_11_11, 11_11_10 and the float
 *   formats. The point decode of the class reads the blended bits. A signed channel of a packed
 *   format has its top bit flipped before the blend and after it. With component x of a packed
 *   format in the gamma sign mode, channel c blends byte c of the texel by the rule of Lane8 in its
 *   own sign mode. The highest bits of the blend, as many as the channel has, give the fraction.
 *
 * The Lane8 path applies the sign mode of the result component, for a component that repeats a
 * channel too. The other paths apply the sign mode of the stored channel. In a format of one or two
 * channels z and w take the sign modes of x and y, and w of 10_11_11 and 11_11_10 is a copy of x.
 *
 * The byte curve applies to each byte of a stored word of 16 or 32 bits by the sign mode of the
 * component with the number of the byte, whichever component reads the word, and the unit curve of
 * 32_32 and 32_32_FLOAT to each half in the same way. An EXPAND format takes its own curve of the
 * two highest bits of a byte. The curve applies to the bytes of a code that the high byte of the
 * channel gives.
 *
 * A border tap reads the border color in four byte lanes, component i in lane i. Byte i of a wide
 * operand comes from lane i modulo 4, or modulo 2 of the pair of the component for 16 bits. A lane
 * of 255 gives the byte of the highest value of the channel, or of 1 for a float. Any other lane
 * gives the byte of the border color at the top of an unsigned channel and of the value 0 for the
 * others. The bits below the channel are 0.
 *
 * In the gamma sign mode a border tap of a stored word reads the bytes of the lanes, and byte 1 of
 * a word with an odd index in the texel reads y | z. A border tap of the AS_16_16_16_16 formats and
 * of an interpolated value reads the border code of the unsigned sign mode in place of a linear
 * value.
 *
 * A fetch of one tap has no border operand. TexelDecodeCodeEmitter::Result gives its border.
 *
 * The integer number mode of DXT3A_AS_1_1_1_1 in the gamma sign mode gives 64 for a set bit, and
 * the fraction number mode gives 0.
 *
 * A fetch of two mip levels or of more than one anisotropic tap takes LevelComponent for each mip
 * level of each tap, LevelBlendCodeEmitter for their sums and LevelResult for the conversion. Its
 * paths have the operands and the conversions of a fetch of one mip level. With one mip level and
 * one tap the result is the one of Component. A byte lane is the byte of a stored word, or the
 * component for a channel of up to 8 bits, and the blend of a byte with another mip level keeps 4
 * fraction bits in lane 0, 8 in lane 1 and 12 in lanes 2 and 3.
 *
 * The emitter provides what TexelDecodeCodeEmitter and LaneBlendCodeEmitter take.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @tparam TapCount The taps of a fetch, 1 for a point fetch and 4 for a bilinear fetch.
 * @tparam Gamma The gamma curves, TextureGammaCodeEmitter or a type with its methods that calls
 *     functions of the curves.
 * @tparam Blends The blends, void for the steps of LaneBlendCodeEmitter and
 *     ByteBlendCodeEmitter::Blend, or a type with the methods Lane8Operand, Lane8, Lane8Result,
 *     Lane16Operand, Lane16, Lane16Result, Lane32, Lane32Result, Sum and Bytes that calls functions
 *     of the blends.
 */
template <typename Emitter, size_t TapCount = 4, typename Gamma = TextureGammaCodeEmitter<Emitter>,
          typename Blends = void>
class TapBlendCodeEmitter {
 public:
  using Value = Emitter::Value;
  using Decoder = TexelDecodeCodeEmitter<Emitter>;
  using ChannelField = Decoder::ChannelField;

  /** The taps of a fetch, in the order of EmitTapWeights. */
  struct Taps {
    /** The four 32 bit words that the host view gives for the texel or the unit of each tap. */
    std::array<std::array<Value, 4>, TapCount> texels;
    /** A bool for each tap, true when the tap reads the border color. Unused for one tap. */
    std::array<Value, TapCount> is_border;
    /** The weight of each tap in 4096ths, 4096 for one tap. */
    std::array<Value, TapCount> weights;
  };

  /** What a result component takes from the sign modes and the fields of the format. */
  struct Source {
    /** The component whose sign mode and border color it takes, 0 to 3 for x to w. */
    Value index;
    /** The sign mode of that component. */
    Value sign;
    /** A bool, true for a format of one channel. */
    Value is_single;
    /**
     * The sign mode that selects the scale of Lane32 in integer number mode. It is the sign mode of
     * w for the components that read channel x, and the one of the source for the others.
     */
    Value scale_sign;
  };

  /** What the bytes of the texels and of the border take, the same for every component. */
  struct Lanes {
    /** 255 in byte i when component i is in the gamma sign mode, and 0 in the other bytes. */
    Value gamma;
    /** The border color, from EmitBorderBytes. The border fields are 0 for one tap. */
    Value border;
    /** The bytes of the border color that are 255, from EmitBorderBytes. */
    Value full_border;
    /** The top bit of each channel in the signed sign mode, for a packed format. */
    Value signed_bits;
    /** The operand of a border tap of a packed format. */
    Value packed_border;
  };

  /** The operands of one component for LevelBlendCodeEmitter. */
  struct LevelOperands {
    /** The channel of each tap at the top of 32 bits. */
    std::array<Value, TapCount> words;
    /** A bool, true when the top byte of a word holds a sign. */
    Value is_signed;
    LaneBits<Value> bits;
  };

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TapBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the source of one result component.
   *
   * @param decode_class The decode class of the format.
   * @param component The component, 0 to 3 for x to w.
   * @param fields The fields of components x to w of the row of the format.
   * @param signs The sign modes of components x to w.
   * @return The source.
   */
  Source GetSource(TextureDecodeClass decode_class, u32 component,
                   std::span<const ChannelField, 4> fields, std::span<const Value, 4> signs) {
    const Value is_single = IsSameField(fields[1], fields[0]);
    const ChannelSource channel =
        GetChannelSource(decode_class, component, fields, signs, is_single);
    const Value reads_x = IsSameField(fields[component], fields[0]);
    const Value scale_sign = e_.Select(reads_x, signs[3], channel.sign);
    return {channel.index, channel.sign, is_single, scale_sign};
  }

  /**
   * Emits Lanes::gamma, the same for every decode class.
   *
   * @param signs The sign modes of components x to w.
   * @return The gamma lanes.
   */
  Value GetGammaLanes(std::span<const Value, 4> signs) {
    const Value zero = e_.Constant(0);
    Value gamma = zero;
    for (u32 component = 0; component < 4; ++component) {
      const Value is_gamma = IsWith(alu::IntCompare::kEqual, signs[component], 3);
      const Value lane = e_.Constant(u32{0xFF} << (component * 8));
      const Value lane_or_zero = e_.Select(is_gamma, lane, zero);
      gamma = e_.Int(alu::IntOp::kOr, gamma, lane_or_zero);
    }
    return gamma;
  }

  /**
   * Emits the lanes of a fetch.
   *
   * @param decode_class The decode class of the format.
   * @param fields The fields of components x to w of the row of the format.
   * @param signs The sign modes of components x to w.
   * @param border_color The border color field of the fetch constant, 0 to 3. Unused for one tap.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1. Unused for one tap.
   * @return The lanes.
   */
  Lanes GetLanes(TextureDecodeClass decode_class, std::span<const ChannelField, 4> fields,
                 std::span<const Value, 4> signs, Value border_color, Value force_alpha) {
    const Value zero = e_.Constant(0);
    const Value gamma = GetGammaLanes(signs);
    const Value signed_bits =
        decode_class == TextureDecodeClass::kFixedQuotient ? GetSignedBits(fields, signs) : zero;
    if constexpr (!kHasBorder) {
      return {gamma, zero, zero, signed_bits, zero};
    }
    const BorderBytes<Value> border = EmitBorderBytes(e_, border_color, force_alpha);
    if (decode_class != TextureDecodeClass::kFixedQuotient) {
      return {gamma, border.color, border.full, zero, zero};
    }
    const Value packed_border =
        GetPackedBorder(fields, signs, border_color, force_alpha, border.color, gamma);
    return {gamma, border.color, border.full, signed_bits, packed_border};
  }

  /**
   * Emits one result component.
   *
   * @param decode_class The decode class of the format.
   * @param taps The taps of the fetch.
   * @param offsets The result of TexelDecodeCodeEmitter::GetComponentOffset for each tap.
   * @param field The field of the component in the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param component The component, 0 to 3 for x to w.
   * @param source The result of GetSource for the component.
   * @param lanes The result of GetLanes.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component, before the exponent bias and the swizzle.
   */
  Value Component(TextureDecodeClass decode_class, const Taps& taps,
                  std::span<const Value, TapCount> offsets, const ChannelField& field,
                  Value gamma_curve, Value component, const Source& source, const Lanes& lanes,
                  Value number_mode) {
    const Value is_unit_curve =
        IsWith(alu::IntCompare::kEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kUnit16));
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXT3A: {
        const std::array<Value, TapCount> channels =
            GetChannels(decode_class, taps, offsets, field);
        const Value narrow =
            Narrow(decode_class, taps, channels, field, component, source, lanes, number_mode);
        const Value wide = Wide(decode_class, taps, channels, field, is_unit_curve, component,
                                source, lanes, number_mode);
        const Value is_wide = IsWide(decode_class, field, is_unit_curve);
        return e_.Select(is_wide, wide, narrow);
      }
      case TextureDecodeClass::kVideo: {
        const std::array<Value, TapCount> channels =
            GetChannels(decode_class, taps, offsets, field);
        return Narrow(decode_class, taps, channels, field, component, source, lanes, number_mode);
      }
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1:
      case TextureDecodeClass::kFixed16:
      case TextureDecodeClass::kMPEG: {
        const std::array<Value, TapCount> channels =
            GetChannels(decode_class, taps, offsets, field);
        return Wide(decode_class, taps, channels, field, is_unit_curve, component, source, lanes,
                    number_mode);
      }
      case TextureDecodeClass::kFixed24:
      case TextureDecodeClass::kFixed32:
      case TextureDecodeClass::kExpand: {
        const std::array<Value, TapCount> operands = GetFixedWords(
            decode_class, taps, offsets, field, is_unit_curve, component, source, lanes);
        const Value width = GetFixedWidth(decode_class);
        const Value channel_bits = e_.Constant(GetChannelIntegerBits(decode_class));
        const Value integer_bits = GetIntegerBits(channel_bits, source);
        return BlendEmitter(e_).Lane32(operands, taps.weights, width, source.sign, integer_bits,
                                       number_mode);
      }
      case TextureDecodeClass::kFixedQuotient:
        return Packed(taps, field, source, lanes, number_mode);
      case TextureDecodeClass::kFloat16:
      case TextureDecodeClass::kFloat32:
      case TextureDecodeClass::kDepthFloat: {
        const std::array<Value, TapCount> operands = GetFloatBits(
            decode_class, taps, offsets, field, is_unit_curve, component, source, lanes);
        const Value blended = BlendBytes(operands, taps.weights);
        return DecodeFloat(decode_class, blended);
      }
    }
    return e_.Constant(0);
  }

  /** The rule that LevelResult takes for a decode class. */
  static constexpr LevelBlendRule GetLevelRule(TextureDecodeClass decode_class) {
    switch (decode_class) {
      case TextureDecodeClass::kFixed24:
      case TextureDecodeClass::kFixed32:
      case TextureDecodeClass::kExpand:
        return LevelBlendRule::kWord;
      case TextureDecodeClass::kFloat16:
      case TextureDecodeClass::kFloat32:
      case TextureDecodeClass::kDepthFloat:
        return LevelBlendRule::kFloat;
      case TextureDecodeClass::kFixedQuotient:
        return LevelBlendRule::kPacked;
      default:
        return LevelBlendRule::kLane;
    }
  }

  /**
   * The class whose GetSource, GetLanes and LevelComponent have the steps of a decode class. The
   * block classes differ in GetChannels.
   */
  static constexpr TextureDecodeClass GetLevelClass(TextureDecodeClass decode_class) {
    switch (decode_class) {
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
        return TextureDecodeClass::kDXT1;
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1:
        return TextureDecodeClass::kDXN;
      default:
        return decode_class;
    }
  }

  /**
   * Emits the channel of a component of each tap, or the channel value of a block class.
   *
   * @param decode_class The decode class of the format.
   * @param taps The taps of the fetch.
   * @param offsets The result of TexelDecodeCodeEmitter::GetComponentOffset for each tap.
   * @param field The field of the component in the row of the format.
   * @return The channel of each tap.
   */
  std::array<Value, TapCount> GetChannels(TextureDecodeClass decode_class, const Taps& taps,
                                          std::span<const Value, TapCount> offsets,
                                          const ChannelField& field) {
    Decoder decoder(e_);
    std::array<Value, TapCount> channels;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      channels[tap] =
          Decoder::IsBlockClass(decode_class)
              ? decoder.BlockChannel(decode_class, taps.texels[tap], field, offsets[tap])
              : decoder.Channel(taps.texels[tap], field, offsets[tap]);
    }
    return channels;
  }

  /**
   * Emits the operands of one component of one mip level for LevelBlendCodeEmitter.
   *
   * @param decode_class The decode class of the format.
   * @param taps The taps of the mip level. Their weights are for LevelBlendCodeEmitter::Bytes.
   * @param channels The result of GetChannels for a class of LevelBlendRule::kLane. Unused for the
   *     others.
   * @param offsets The result of TexelDecodeCodeEmitter::GetComponentOffset for each tap. Unused
   * for a class of LevelBlendRule::kLane.
   * @param field The field of the component in the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param component The component, 0 to 3 for x to w.
   * @param source The result of GetSource for the component.
   * @param lanes The result of GetLanes.
   * @param number_mode The number mode of the fetch constant.
   * @return The operands and the fraction bits of their bytes.
   */
  LevelOperands LevelComponent(TextureDecodeClass decode_class, const Taps& taps,
                               std::span<const Value, TapCount> channels,
                               std::span<const Value, TapCount> offsets, const ChannelField& field,
                               Value gamma_curve, Value component, const Source& source,
                               const Lanes& lanes, Value number_mode) {
    const Value is_unit_curve =
        IsWith(alu::IntCompare::kEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kUnit16));
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXT3A: {
        const LevelOperands narrow =
            NarrowLevel(decode_class, taps, channels, field, component, source, lanes, number_mode);
        const LevelOperands wide = WideLevel(decode_class, taps, channels, field, is_unit_curve,
                                             component, source, lanes, number_mode);
        const Value is_wide = IsWide(decode_class, field, is_unit_curve);
        return SelectLevel(is_wide, wide, narrow, narrow.is_signed);
      }
      case TextureDecodeClass::kVideo: {
        return NarrowLevel(decode_class, taps, channels, field, component, source, lanes,
                           number_mode);
      }
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1:
      case TextureDecodeClass::kFixed16:
      case TextureDecodeClass::kMPEG: {
        return WideLevel(decode_class, taps, channels, field, is_unit_curve, component, source,
                         lanes, number_mode);
      }
      case TextureDecodeClass::kFixed24:
      case TextureDecodeClass::kFixed32:
      case TextureDecodeClass::kExpand: {
        std::array<Value, TapCount> words = GetFixedWords(decode_class, taps, offsets, field,
                                                          is_unit_curve, component, source, lanes);
        const Value zero = e_.Constant(0);
        const Value top_bit = e_.Constant(UINT32_C(0x80000000));
        const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
        const Value bias = e_.Select(is_biased, top_bit, zero);
        for (size_t tap = 0; tap < TapCount; ++tap) {
          words[tap] = e_.Int(alu::IntOp::kXor, words[tap], bias);
        }
        const Value is_signed = HasSign(source.sign);
        const Value blended = e_.Constant(kWordBlendedBits);
        const Value single = e_.Constant(0xCCC4);
        const Value tap_bits = e_.Constant(0xCCC8);
        const LaneBits<Value> bits = {blended, single, tap_bits};
        return {words, is_signed, bits};
      }
      case TextureDecodeClass::kFixedQuotient: {
        const std::array<Value, TapCount> codes = GetPackedBytes(taps, source, lanes, number_mode);
        const LevelOperands by_byte = AtTop(codes, 24, source.sign, GetNarrowBits(source.index));
        const std::array<Value, TapCount> words = GetPackedWords(taps, lanes);
        const Value blended = e_.Constant(kWordBlendedBits);
        const LevelOperands by_word = FloatLevel(words, 0, blended, 0x8888);
        const Value is_x_gamma = IsXGamma(lanes);
        const Value is_signed = e_.Logical(alu::BoolOp::kAnd, is_x_gamma, by_byte.is_signed);
        return SelectLevel(is_x_gamma, by_byte, by_word, is_signed);
      }
      case TextureDecodeClass::kFloat16: {
        const std::array<Value, TapCount> halves = GetFloatBits(
            decode_class, taps, offsets, field, is_unit_curve, component, source, lanes);
        const Value blended = GetPairBits(kWordBlendedBits, component);
        return FloatLevel(halves, 16, blended, 0x8800);
      }
      case TextureDecodeClass::kFloat32:
      case TextureDecodeClass::kDepthFloat: {
        const std::array<Value, TapCount> words = GetFloatBits(
            decode_class, taps, offsets, field, is_unit_curve, component, source, lanes);
        const Value blended = e_.Constant(kWordBlendedBits);
        return FloatLevel(words, 0, blended, 0x8888);
      }
    }
    const Value zero = e_.Constant(0);
    const std::array<Value, TapCount> words = {};
    const LaneBits<Value> bits = {zero, zero, zero};
    return {words, zero, bits};
  }

  /**
   * Emits one result component from the blend of its bytes.
   *
   * @param rule The rule of the decode class of the format, from GetLevelRule.
   * @param decode_class The value of the TextureDecodeClass, one with that rule.
   * @param bytes The result of LevelBlendCodeEmitter::Total for the operands of LevelComponent.
   * @param field The field of the component in the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param source The result of GetSource for the component.
   * @param lanes The result of GetLanes. A blender of one tap gives what this takes of them.
   * @param is_blended A bool, true when a tap reads two mip levels.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component, before the exponent bias and the swizzle.
   */
  Value LevelResult(LevelBlendRule rule, Value decode_class, std::span<const Value, 4> bytes,
                    const ChannelField& field, Value gamma_curve, const Source& source,
                    const Lanes& lanes, Value is_blended, Value number_mode) {
    switch (rule) {
      case LevelBlendRule::kLane:
        return LaneResult(decode_class, bytes, field, gamma_curve, source, number_mode);
      case LevelBlendRule::kWord:
        return FixedWordResult(decode_class, bytes, source, is_blended, number_mode);
      case LevelBlendRule::kFloat: {
        const Value word = GetWord(bytes);
        const Value half = With(alu::IntOp::kShiftRight, word, 16);
        const Value half_value = DecodeFloat(TextureDecodeClass::kFloat16, half);
        const Value depth_value = DecodeFloat(TextureDecodeClass::kDepthFloat, word);
        const Value is_half = IsClass(decode_class, TextureDecodeClass::kFloat16);
        const Value is_depth = IsClass(decode_class, TextureDecodeClass::kDepthFloat);
        const Value depth_or_word = e_.Select(is_depth, depth_value, word);
        return e_.Select(is_half, half_value, depth_or_word);
      }
      case LevelBlendRule::kPacked: {
        const Value blend = With(alu::IntOp::kSignedShiftRight, bytes[3], 4);
        const Value lane_bits = e_.Constant(8);
        const Value by_byte = PackedBytesResult(blend, lane_bits, field.width, source, number_mode);
        const Value word = GetWord(bytes);
        const Value code = PackedCode(word, field, source.sign, number_mode);
        const Value is_x_gamma = IsXGamma(lanes);
        return e_.Select(is_x_gamma, by_byte, code);
      }
    }
    return e_.Constant(0);
  }

  /**
   * Emits the four result components.
   *
   * @param decode_class The decode class of the format.
   * @param taps The taps of the fetch.
   * @param positions The result of TexelDecodeCodeEmitter::PositionOffset for each tap. For a
   *     block class, the texel of the tap in its block, 4 y + x.
   * @param fields The fields of components x to w of the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param signs The sign modes of components x to w.
   * @param number_mode The number mode of the fetch constant.
   * @param border_color The border color field of the fetch constant, 0 to 3. Unused for one tap.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1. Unused for one tap.
   * @return The float32 bits of components x to w, before the exponent bias and the swizzle.
   */
  std::array<Value, 4> Blend(TextureDecodeClass decode_class, const Taps& taps,
                             std::span<const Value, TapCount> positions,
                             std::span<const ChannelField, 4> fields, Value gamma_curve,
                             std::span<const Value, 4> signs, Value number_mode, Value border_color,
                             Value force_alpha) {
    Decoder decoder(e_);
    const Lanes lanes = GetLanes(decode_class, fields, signs, border_color, force_alpha);
    std::array<Value, 4> result = {};
    for (u32 component = 0; component < 4; ++component) {
      const Value component_value = e_.Constant(component);
      std::array<Value, TapCount> offsets;
      for (size_t tap = 0; tap < TapCount; ++tap) {
        offsets[tap] = decoder.GetComponentOffset(decode_class, component_value, positions[tap]);
      }
      const Source source = GetSource(decode_class, component, fields, signs);
      result[component] = Component(decode_class, taps, offsets, fields[component], gamma_curve,
                                    component_value, source, lanes, number_mode);
    }
    return result;
  }

 private:
  /** The blends of the paths, or their calls. */
  using BlendEmitter =
      std::conditional_t<std::is_void_v<Blends>, LaneBlendCodeEmitter<Emitter, Gamma>, Blends>;

  /** The fraction bits of a weight. */
  static constexpr u32 kWeightBits = 12;
  /** False for a point fetch. */
  static constexpr bool kHasBorder = TapCount > 1;
  /** The float32 exponent field of 1, less 1. */
  static constexpr u32 kUnitExponentBase = 127 - 1;
  /** LaneBits::blended of byte lanes 0 to 3. */
  static constexpr u32 kWordBlendedBits = 0xCC84;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** True when the value of a decode class is one class. */
  Value IsClass(Value decode_class, TextureDecodeClass expected) {
    return IsWith(alu::IntCompare::kEqual, decode_class, static_cast<u32>(expected));
  }

  /** True for the signed and the biased sign mode. */
  Value HasSign(Value sign) {
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    return e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
  }

  /** The bits of b where mask has a 1 and the bits of a where it has a 0. */
  Value SelectBits(Value a, Value b, Value mask) {
    const Value difference = e_.Int(alu::IntOp::kXor, a, b);
    const Value taken = e_.Int(alu::IntOp::kAnd, difference, mask);
    return e_.Int(alu::IntOp::kXor, a, taken);
  }

  /** The byte of a word that a component index selects. */
  Value GetByte(Value word, Value index) {
    const Value shift = With(alu::IntOp::kShiftLeft, index, 3);
    const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, shift);
    return With(alu::IntOp::kAnd, at_0, 0xFF);
  }

  /** Bytes 0 and 1 of a word for components x and z, and bytes 2 and 3 for y and w. */
  Value GetPair(Value word, Value component) {
    const Value odd = With(alu::IntOp::kAnd, component, 1);
    const Value shift = With(alu::IntOp::kShiftLeft, odd, 4);
    const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, shift);
    return With(alu::IntOp::kAnd, at_0, 0xFFFF);
  }

  /** True when two components read the same field. */
  Value IsSameField(const ChannelField& a, const ChannelField& b) {
    const Value is_same_word = e_.Compare(alu::IntCompare::kEqual, a.word, b.word);
    const Value is_same_offset = e_.Compare(alu::IntCompare::kEqual, a.offset, b.offset);
    return e_.Logical(alu::BoolOp::kAnd, is_same_word, is_same_offset);
  }

  /** True for a class where a single channel has the sign mode of x in every component. */
  static constexpr bool IsSharedByAll(TextureDecodeClass decode_class) {
    return decode_class == TextureDecodeClass::kFixed24 ||
           decode_class == TextureDecodeClass::kFixed32 ||
           decode_class == TextureDecodeClass::kExpand ||
           decode_class == TextureDecodeClass::kFloat32 ||
           decode_class == TextureDecodeClass::kDepthFloat;
  }

  /**
   * True for a format of one or two channels whose z and w take the sign modes of x and y. The
   * class gives the count for a block format.
   */
  Value IsRepeated(TextureDecodeClass decode_class, std::span<const ChannelField, 4> fields) {
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
      case TextureDecodeClass::kVideo:
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5: {
        const Value zero = e_.Constant(0);
        return IsWith(alu::IntCompare::kNotEqual, zero, 0);
      }
      case TextureDecodeClass::kDXT3A:
        // The components of DXT3A_AS_1_1_1_1 are the four bits of the value.
        return IsWith(alu::IntCompare::kNotEqual, fields[0].width, 1);
      default:
        return IsSameField(fields[2], fields[0]);
    }
  }

  /** The component that a stored channel takes its sign mode from, and the sign mode. */
  struct ChannelSource {
    Value index;
    Value sign;
  };

  /** The source of a component, from the rules of its decode class. */
  ChannelSource GetChannelSource(TextureDecodeClass decode_class, u32 component,
                                 std::span<const ChannelField, 4> fields,
                                 std::span<const Value, 4> signs, Value is_single) {
    const Value own_index = e_.Constant(component);
    if (component == 0) {
      return {own_index, signs[0]};
    }
    const Value x_index = e_.Constant(0);
    if (component == 1) {
      // A single channel of these classes reads as x in every component.
      if (!IsSharedByAll(decode_class)) {
        return {own_index, signs[1]};
      }
      const Value index = e_.Select(is_single, x_index, own_index);
      const Value sign = e_.Select(is_single, signs[0], signs[1]);
      return {index, sign};
    }
    if (decode_class == TextureDecodeClass::kFixedQuotient && component == 3) {
      const Value has_fourth = HasFourthChannel(fields);
      const Value index = e_.Select(has_fourth, own_index, x_index);
      const Value sign = e_.Select(has_fourth, signs[3], signs[0]);
      return {index, sign};
    }
    const Value is_repeated = IsRepeated(decode_class, fields);
    const ChannelSource first =
        GetChannelSource(decode_class, component - 2, fields, signs, is_single);
    const Value index = e_.Select(is_repeated, first.index, own_index);
    const Value sign = e_.Select(is_repeated, first.sign, signs[component]);
    return {index, sign};
  }

  /** Replaces the operand of each border tap. */
  void SelectBorder(const Taps& taps, Value border_operand, std::array<Value, TapCount>& operands) {
    for (size_t tap = 0; tap < TapCount; ++tap) {
      operands[tap] = e_.Select(taps.is_border[tap], border_operand, operands[tap]);
    }
  }

  /**
   * The byte blend of the words of the taps, as ByteBlendCodeEmitter or as the call of Blends. The
   * blend of one tap is its word.
   */
  Value BlendBytes(std::span<const Value, TapCount> words,
                   std::span<const Value, TapCount> weights) {
    if constexpr (TapCount == 1) {
      return words[0];
    } else if constexpr (std::is_void_v<Blends>) {
      return ByteBlendCodeEmitter<Emitter>(e_).Blend(words, weights, kWeightBits);
    } else {
      return Blends(e_).Bytes(words, weights);
    }
  }

  /** True for a component that takes the 16 bit path in place of the 8 bit path. */
  Value IsWide(TextureDecodeClass decode_class, const ChannelField& field, Value is_unit_curve) {
    if (decode_class != TextureDecodeClass::kFixed) {
      return is_unit_curve;
    }
    const Value has_wide_grid = IsWith(alu::IntCompare::kGreater, field.grid, 8);
    return e_.Logical(alu::BoolOp::kOr, has_wide_grid, is_unit_curve);
  }

  /**
   * The border code of a channel at the top of 16 or 32 bits. A full byte lane gives the byte of
   * the highest code, and any other lane the byte of the value 0, or of the border color in the
   * unsigned sign mode.
   *
   * @param full The full byte lanes of the bits, 255 in each.
   * @param top The value of the highest bit.
   */
  Value GetBorderCode(Value full, u32 top, const Source& source, const Lanes& lanes) {
    const Value is_signed = IsWith(alu::IntCompare::kEqual, source.sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
    const Value own = GetByte(lanes.border, source.index);
    const Value scale = e_.Constant(top >> 7);
    const Value own_code = e_.MultiplyLow(own, scale);
    const Value zero = e_.Constant(0);
    const Value top_code = e_.Constant(top);
    const Value biased_or_own = e_.Select(is_biased, top_code, own_code);
    const Value code = e_.Select(is_signed, zero, biased_or_own);
    const Value highest_signed = e_.Constant(top - 1);
    const Value highest_unsigned = e_.Constant(top | (top - 1));
    const Value highest = e_.Select(is_signed, highest_signed, highest_unsigned);
    return SelectBits(code, highest, full);
  }

  /**
   * The bytes that a border tap of a stored word reads in the gamma sign mode.
   *
   * @param word The index of the word in the texel.
   */
  Value GetLinearBorder(Value word, const Lanes& lanes) {
    const Value odd = With(alu::IntOp::kAnd, word, 1);
    const Value is_odd = IsWith(alu::IntCompare::kNotEqual, odd, 0);
    const Value third_at_1 = With(alu::IntOp::kShiftRight, lanes.border, 8);
    const Value third = With(alu::IntOp::kAnd, third_at_1, 0xFF00);
    const Value joined = e_.Int(alu::IntOp::kOr, lanes.border, third);
    return e_.Select(is_odd, joined, lanes.border);
  }

  /** The operand of a border tap for Lane8 of a channel of 1 to 8 bits. */
  Value GetNarrowBorder(Value width, Value component, Value sign, const Lanes& lanes,
                        Value number_mode) {
    const Value border = GetByte(lanes.border, component);
    const Value is_full = IsWith(alu::IntCompare::kEqual, border, 255);
    const Value highest_signed = e_.Constant(127);
    const Value highest = e_.Constant(255);
    const Value middle = e_.Constant(128);
    const Value zero = e_.Constant(0);
    const Value signed_border = e_.Select(is_full, highest_signed, zero);
    const Value biased_border = e_.Select(is_full, highest, middle);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value biased_or_border = e_.Select(is_biased, biased_border, border);
    const Value border_byte = e_.Select(is_signed, signed_border, biased_or_border);
    const Value eight = e_.Constant(8);
    const Value distance = e_.Int(alu::IntOp::kSubtract, eight, width);
    const Value count = With(alu::IntOp::kMin, distance, 31);
    const Value border_channel = e_.Int(alu::IntOp::kShiftRight, border_byte, count);
    const Value border_code =
        BlendEmitter(e_).Lane8Operand(border_channel, width, sign, number_mode);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    return e_.Select(is_gamma, border, border_code);
  }

  /** The operands of Lane8 of a channel of 1 to 8 bits. */
  std::array<Value, TapCount> GetNarrowOperands(TextureDecodeClass decode_class, const Taps& taps,
                                                std::span<const Value, TapCount> channels,
                                                const ChannelField& field, Value component,
                                                const Source& source, const Lanes& lanes,
                                                Value number_mode) {
    BlendEmitter blends(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value zero = e_.Constant(0);
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      operands[tap] = blends.Lane8Operand(channels[tap], field.width, source.sign, number_mode);
    }
    if (decode_class == TextureDecodeClass::kDXT3A) {
      // The gamma sign mode of DXT3A_AS_1_1_1_1. A set bit reads as 64 and a border tap as 0.
      for (size_t tap = 0; tap < TapCount; ++tap) {
        const Value bit_value = With(alu::IntOp::kShiftLeft, channels[tap], 6);
        operands[tap] = e_.Select(is_gamma, bit_value, operands[tap]);
      }
    }
    if constexpr (kHasBorder) {
      Value border = GetNarrowBorder(field.width, component, source.sign, lanes, number_mode);
      if (decode_class == TextureDecodeClass::kDXT3A) {
        border = e_.Select(is_gamma, zero, border);
      }
      SelectBorder(taps, border, operands);
    }
    return operands;
  }

  /** The result of Lane8, or 0 for the gamma fraction of DXT3A_AS_1_1_1_1. */
  Value FinishNarrow(TextureDecodeClass decode_class, Value value, const Source& source,
                     Value number_mode) {
    if (decode_class != TextureDecodeClass::kDXT3A) {
      return value;
    }
    const Value zero = e_.Constant(0);
    const Value is_gamma_fraction = IsGammaFraction(source, number_mode);
    return e_.Select(is_gamma_fraction, zero, value);
  }

  /** True for fraction number mode in the gamma sign mode. */
  Value IsGammaFraction(const Source& source, Value number_mode) {
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value is_fraction = IsWith(alu::IntCompare::kEqual, number_mode, 0);
    return e_.Logical(alu::BoolOp::kAnd, is_gamma, is_fraction);
  }

  /** The blend of a channel of 1 to 8 bits. */
  Value Narrow(TextureDecodeClass decode_class, const Taps& taps,
               std::span<const Value, TapCount> channels, const ChannelField& field,
               Value component, const Source& source, const Lanes& lanes, Value number_mode) {
    const std::array<Value, TapCount> operands = GetNarrowOperands(
        decode_class, taps, channels, field, component, source, lanes, number_mode);
    const Value value = BlendEmitter(e_).Lane8(operands, taps.weights, component, field.width,
                                               source.sign, number_mode);
    return FinishNarrow(decode_class, value, source, number_mode);
  }

  /** LaneBits of a channel of up to 8 bits in a byte lane. */
  LaneBits<Value> GetNarrowBits(Value lane) {
    const Value offset = With(alu::IntOp::kShiftLeft, lane, 2);
    const Value blended_bits = e_.Constant(kWordBlendedBits);
    const Value blended_at_0 = e_.Int(alu::IntOp::kShiftRight, blended_bits, offset);
    const Value blended = With(alu::IntOp::kShiftLeft, blended_at_0, 12);
    const Value single_bits = e_.Constant(0x8884);
    const Value single_at_0 = e_.Int(alu::IntOp::kShiftRight, single_bits, offset);
    const Value single = With(alu::IntOp::kShiftLeft, single_at_0, 12);
    const Value tap = e_.Constant(0x8000);
    return {blended, single, tap};
  }

  /** The counts of bytes 0 and 1 for components x and z, and of bytes 2 and 3 for y and w. */
  Value GetPairBits(u32 bits, Value component) {
    const Value lanes = e_.Constant(bits);
    const Value odd = With(alu::IntOp::kAnd, component, 1);
    const Value offset = With(alu::IntOp::kShiftLeft, odd, 3);
    const Value pair = e_.Int(alu::IntOp::kShiftRight, lanes, offset);
    return With(alu::IntOp::kShiftLeft, pair, 8);
  }

  /** The operands of a path at the top of 32 bits. */
  LevelOperands AtTop(std::span<const Value, TapCount> operands, u32 shift, Value sign,
                      const LaneBits<Value>& bits) {
    std::array<Value, TapCount> words;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      words[tap] = With(alu::IntOp::kShiftLeft, operands[tap], shift);
    }
    const Value is_signed = HasSign(sign);
    return {words, is_signed, bits};
  }

  /** The operands of the byte blend at the top of 32 bits. */
  LevelOperands FloatLevel(std::span<const Value, TapCount> operands, u32 shift, Value blended,
                           u32 tap_bits) {
    const Value zero = e_.Constant(0);
    const Value tap = e_.Constant(tap_bits);
    const LaneBits<Value> bits = {blended, zero, tap};
    return AtTop(operands, shift, zero, bits);
  }

  /** The operands of one of two paths, with the sign mark of the result. */
  LevelOperands SelectLevel(Value condition, const LevelOperands& if_true,
                            const LevelOperands& if_false, Value is_signed) {
    std::array<Value, TapCount> words;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      words[tap] = e_.Select(condition, if_true.words[tap], if_false.words[tap]);
    }
    const Value blended = e_.Select(condition, if_true.bits.blended, if_false.bits.blended);
    const Value single = e_.Select(condition, if_true.bits.single, if_false.bits.single);
    const Value tap_bits = e_.Select(condition, if_true.bits.tap, if_false.bits.tap);
    const LaneBits<Value> bits = {blended, single, tap_bits};
    return {words, is_signed, bits};
  }

  LevelOperands NarrowLevel(TextureDecodeClass decode_class, const Taps& taps,
                            std::span<const Value, TapCount> channels, const ChannelField& field,
                            Value component, const Source& source, const Lanes& lanes,
                            Value number_mode) {
    const std::array<Value, TapCount> operands = GetNarrowOperands(
        decode_class, taps, channels, field, component, source, lanes, number_mode);
    return AtTop(operands, 24, source.sign, GetNarrowBits(component));
  }

  /** The result of a class of LevelBlendRule::kLane. Lane8 and Lane16 give the two paths. */
  Value LaneResult(Value decode_class, std::span<const Value, 4> bytes, const ChannelField& field,
                   Value gamma_curve, const Source& source, Value number_mode) {
    BlendEmitter blends(e_);
    const Value lane_bits = e_.Constant(8);
    const Value is_fixed = IsClass(decode_class, TextureDecodeClass::kFixed);
    const Value is_fixed_16 = IsClass(decode_class, TextureDecodeClass::kFixed16);
    const Value is_mpeg = IsClass(decode_class, TextureDecodeClass::kMPEG);
    const Value is_word = e_.Logical(alu::BoolOp::kOr, is_fixed_16, is_mpeg);
    const Value byte_width = e_.Constant(8);
    // The shifts of the 8 bit path are below 32 only for the width of its channels.
    const Value narrow_width = e_.Select(is_word, byte_width, field.width);
    const Value blend = With(alu::IntOp::kSignedShiftRight, bytes[3], kWeightBits - 8);
    const Value any_narrow =
        blends.Lane8Result(blend, lane_bits, narrow_width, source.sign, number_mode);
    const Value is_bits = IsClass(decode_class, TextureDecodeClass::kDXT3A);
    const Value is_gamma_fraction = IsGammaFraction(source, number_mode);
    const Value is_zero = e_.Logical(alu::BoolOp::kAnd, is_bits, is_gamma_fraction);
    const Value zero = e_.Constant(0);
    const Value narrow = e_.Select(is_zero, zero, any_narrow);

    const Value word_width = e_.Constant(16);
    const Value byte_or_word = e_.Select(is_word, word_width, byte_width);
    const Value width = e_.Select(is_fixed, field.width, byte_or_word);
    const Value high = With(alu::IntOp::kShiftLeft, bytes[3], 8);
    const Value sum = e_.Int(alu::IntOp::kAdd, high, bytes[2]);
    const Value wide = blends.Lane16Result(sum, lane_bits, width, source.sign, number_mode);

    // The classes with one path, and the ones where the curve or the grid of the format selects.
    const Value is_dxn = IsClass(decode_class, TextureDecodeClass::kDXN);
    const Value is_dxt5a = IsClass(decode_class, TextureDecodeClass::kDXT5A);
    const Value is_ctx1 = IsClass(decode_class, TextureDecodeClass::kCTX1);
    const Value is_dxt5a_or_ctx1 = e_.Logical(alu::BoolOp::kOr, is_dxt5a, is_ctx1);
    const Value is_interpolated = e_.Logical(alu::BoolOp::kOr, is_dxn, is_dxt5a_or_ctx1);
    const Value is_wide_class = e_.Logical(alu::BoolOp::kOr, is_word, is_interpolated);
    const Value is_unit_curve =
        IsWith(alu::IntCompare::kEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kUnit16));
    const Value has_wide_grid = IsWith(alu::IntCompare::kGreater, field.grid, 8);
    const Value is_wide_fixed = e_.Logical(alu::BoolOp::kAnd, is_fixed, has_wide_grid);
    const Value is_wide_format = e_.Logical(alu::BoolOp::kOr, is_unit_curve, is_wide_fixed);
    const Value is_wide = e_.Logical(alu::BoolOp::kOr, is_wide_class, is_wide_format);
    return e_.Select(is_wide, wide, narrow);
  }

  /** The bit count of the channel of a component of the 16 bit path. */
  Value GetWideWidth(TextureDecodeClass decode_class, const ChannelField& field) {
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
        return field.width;
      case TextureDecodeClass::kFixed16:
      case TextureDecodeClass::kMPEG:
        return e_.Constant(16);
      default:
        return e_.Constant(8);
    }
  }

  /**
   * The operands of Lane16 from the 16 bit codes of the taps, or from 256 times their linear values
   * in the gamma sign mode.
   */
  std::array<Value, TapCount> GetWideOperands(TextureDecodeClass decode_class, const Taps& taps,
                                              std::span<const Value, TapCount> channels,
                                              const ChannelField& field, Value is_unit_curve,
                                              Value component, const Source& source,
                                              const Lanes& lanes, Value number_mode) {
    const std::array<Value, TapCount> codes =
        GetWideCodes(decode_class, taps, channels, field, is_unit_curve, component, source, lanes);
    const Value width = GetWideWidth(decode_class, field);
    BlendEmitter blends(e_);
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      operands[tap] = blends.Lane16Operand(codes[tap], width, source.sign, number_mode);
    }
    return operands;
  }

  /** The blend of a component of the 16 bit path. */
  Value Wide(TextureDecodeClass decode_class, const Taps& taps,
             std::span<const Value, TapCount> channels, const ChannelField& field,
             Value is_unit_curve, Value component, const Source& source, const Lanes& lanes,
             Value number_mode) {
    const std::array<Value, TapCount> operands = GetWideOperands(
        decode_class, taps, channels, field, is_unit_curve, component, source, lanes, number_mode);
    const Value width = GetWideWidth(decode_class, field);
    return BlendEmitter(e_).Lane16(operands, taps.weights, component, width, source.sign,
                                   number_mode);
  }

  LevelOperands WideLevel(TextureDecodeClass decode_class, const Taps& taps,
                          std::span<const Value, TapCount> channels, const ChannelField& field,
                          Value is_unit_curve, Value component, const Source& source,
                          const Lanes& lanes, Value number_mode) {
    const std::array<Value, TapCount> operands = GetWideOperands(
        decode_class, taps, channels, field, is_unit_curve, component, source, lanes, number_mode);
    const Value blended = GetPairBits(kWordBlendedBits, component);
    const Value single = GetPairBits(0xB884, component);
    const Value tap = e_.Constant(0xC800);
    const LaneBits<Value> bits = {blended, single, tap};
    return AtTop(operands, 16, source.sign, bits);
  }

  /** The 16 bit code of each tap for the 16 bit path. */
  std::array<Value, TapCount> GetWideCodes(TextureDecodeClass decode_class, const Taps& taps,
                                           std::span<const Value, TapCount> channels,
                                           const ChannelField& field, Value is_unit_curve,
                                           Value component, const Source& source,
                                           const Lanes& lanes) {
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
        return GetFixedCodes(taps, channels, field, is_unit_curve, component, source, lanes);
      case TextureDecodeClass::kFixed16:
        return GetFixed16Codes(taps, channels, field.word, is_unit_curve, component, source, lanes);
      case TextureDecodeClass::kMPEG:
        return GetMPEGCodes(taps, channels, field.word, component, source, lanes);
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1:
        // The values are in 32nds of the 8 bit unit.
        return GetByteCodes(taps, channels, 3, component, source, lanes);
      default:
        return GetByteCodes(taps, channels, 8, component, source, lanes);
    }
  }

  /**
   * The codes of an 8 bit value, or of an interpolated value with 5 fraction bits. The gamma sign
   * mode takes the unit curve of the 16 bits.
   *
   * @param shift The shift that moves the value to the top of 16 bits.
   */
  std::array<Value, TapCount> GetByteCodes(const Taps& taps,
                                           std::span<const Value, TapCount> values, u32 shift,
                                           Value component, const Source& source,
                                           const Lanes& lanes) {
    Gamma gamma(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    std::array<Value, TapCount> codes;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value code = With(alu::IntOp::kShiftLeft, values[tap], shift);
      const Value unit = gamma.Unit(code);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      codes[tap] = e_.Select(is_gamma, linear, code);
    }
    if constexpr (kHasBorder) {
      const Value full = GetPair(lanes.full_border, component);
      const Value border_code = GetBorderCode(full, 0x8000, source, lanes);
      const Value border = With(alu::IntOp::kAnd, border_code, 0xFF00);
      SelectBorder(taps, border, codes);
    }
    return codes;
  }

  /** A 16 bit code with the byte curve in the byte lanes of the gamma sign mode. */
  Value CurvePair(Value code, Value component, const Lanes& lanes) {
    const Value curved = Gamma(e_).Bytes(code);
    const Value gamma_pair = GetPair(lanes.gamma, component);
    return SelectBits(code, curved, gamma_pair);
  }

  /**
   * The codes of a channel of the AS_16_16_16_16 formats with fixed point channels, of 2, 8, 10 or
   * 11 bits.
   */
  std::array<Value, TapCount> GetFixedCodes(const Taps& taps,
                                            std::span<const Value, TapCount> channels,
                                            const ChannelField& field, Value is_unit_curve,
                                            Value component, const Source& source,
                                            const Lanes& lanes) {
    Gamma gamma(e_);
    Decoder decoder(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value is_unit_gamma = e_.Logical(alu::BoolOp::kAnd, is_gamma, is_unit_curve);
    const Value sixteen = e_.Constant(16);
    const Value shift = e_.Int(alu::IntOp::kSubtract, sixteen, field.width);
    std::array<Value, TapCount> codes;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value code = e_.Int(alu::IntOp::kShiftLeft, channels[tap], shift);
      const Value curved = CurvePair(code, component, lanes);
      const Value unit_code = decoder.GetGammaUnit(channels[tap], field.width);
      const Value unit = gamma.Unit(unit_code);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      const Value byte_or_code = e_.Select(is_unit_curve, code, curved);
      codes[tap] = e_.Select(is_unit_gamma, linear, byte_or_code);
    }
    if constexpr (kHasBorder) {
      const Value full = GetPair(lanes.full_border, component);
      const Value border_code = GetBorderCode(full, 0x8000, source, lanes);
      const Value border_channel = e_.Int(alu::IntOp::kShiftRight, border_code, shift);
      const Value channel_border = e_.Int(alu::IntOp::kShiftLeft, border_channel, shift);
      // A linear value of 2 bits repeats to 10 bits.
      const Value two_bit_scale = e_.Constant(340 << 6);
      const Value two_bit_border = e_.MultiplyLow(border_channel, two_bit_scale);
      const Value is_two_bits = IsWith(alu::IntCompare::kEqual, field.width, 2);
      const Value is_two_bit_gamma = e_.Logical(alu::BoolOp::kAnd, is_two_bits, is_gamma);
      const Value border = e_.Select(is_two_bit_gamma, two_bit_border, channel_border);
      SelectBorder(taps, border, codes);
    }
    return codes;
  }

  /** The codes of a 16 bit fixed point channel (TextureDecodeClass::kFixed16). */
  std::array<Value, TapCount> GetFixed16Codes(const Taps& taps,
                                              std::span<const Value, TapCount> channels, Value word,
                                              Value is_unit_curve, Value component,
                                              const Source& source, const Lanes& lanes) {
    Gamma gamma(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    std::array<Value, TapCount> codes;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value unit = gamma.Unit(channels[tap]);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      const Value unit_value = e_.Select(is_gamma, linear, channels[tap]);
      const Value byte_value = CurvePair(channels[tap], component, lanes);
      codes[tap] = e_.Select(is_unit_curve, unit_value, byte_value);
    }
    if constexpr (kHasBorder) {
      const Value full = GetPair(lanes.full_border, component);
      const Value border_code = GetBorderCode(full, 0x8000, source, lanes);
      const Value linear_border = GetLinearBorder(word, lanes);
      const Value color = GetPair(linear_border, component);
      const Value border = e_.Select(is_gamma, color, border_code);
      SelectBorder(taps, border, codes);
    }
    return codes;
  }

  /**
   * The codes of a channel of the MPEG formats (TextureDecodeClass::kMPEG). With a component in
   * the gamma sign mode every component reads the bytes of
   * TextureVideoCodeEmitter::GammaBytesMPEG in place of the clamped channel. A border tap reads 255
   * for a low byte lane of 255 and else the value 0, except in the gamma sign mode.
   */
  std::array<Value, TapCount> GetMPEGCodes(const Taps& taps,
                                           std::span<const Value, TapCount> channels, Value word,
                                           Value component, const Source& source,
                                           const Lanes& lanes) {
    TextureVideoCodeEmitter<Emitter> video(e_);
    const Value has_gamma = IsWith(alu::IntCompare::kNotEqual, lanes.gamma, 0);
    std::array<Value, TapCount> codes;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value clamped = video.ClampMPEG(channels[tap]);
      const Value bytes = video.GammaBytesMPEG(channels[tap]);
      codes[tap] = e_.Select(has_gamma, bytes, clamped);
    }
    if constexpr (kHasBorder) {
      const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
      const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
      const Value middle = e_.Constant(0x8000);
      const Value zero = e_.Constant(0);
      const Value bias = e_.Select(is_biased, middle, zero);
      const Value full = GetPair(lanes.full_border, component);
      const Value one = With(alu::IntOp::kAnd, full, 0xFF);
      const Value code_border = e_.Int(alu::IntOp::kOr, one, bias);
      const Value linear_border = GetLinearBorder(word, lanes);
      const Value color = GetPair(linear_border, component);
      const Value border = e_.Select(is_gamma, color, code_border);
      SelectBorder(taps, border, codes);
    }
    return codes;
  }

  /** A stored 32 bit word with the curve in the byte lanes or the halves of the gamma sign mode. */
  Value CurveWord(Value word, Value is_unit_curve, Value component, const Lanes& lanes) {
    Gamma gamma(e_);
    const Value bytes = gamma.Bytes(word);
    const Value by_byte = SelectBits(word, bytes, lanes.gamma);
    const Value units = gamma.Units(word);
    const Value gamma_pair = GetPair(lanes.gamma, component);
    const Value low_bit = With(alu::IntOp::kAnd, gamma_pair, 1);
    const Value high_at_0 = With(alu::IntOp::kShiftRight, gamma_pair, 15);
    const Value low_mask = e_.Constant(0xFFFF);
    const Value high_mask = e_.Constant(UINT32_C(0xFFFF0000));
    const Value low_half = e_.MultiplyLow(low_bit, low_mask);
    const Value high_half = e_.MultiplyLow(high_at_0, high_mask);
    const Value halves = e_.Int(alu::IntOp::kOr, low_half, high_half);
    const Value by_half = SelectBits(word, units, halves);
    return e_.Select(is_unit_curve, by_half, by_byte);
  }

  /** The bit count of a fixed point channel of Lane32. */
  Value GetFixedWidth(TextureDecodeClass decode_class) {
    return e_.Constant(decode_class == TextureDecodeClass::kFixed24 ? 24 : 32);
  }

  /** The fraction bits of Lane32 in integer number mode of a class. */
  static constexpr u32 GetChannelIntegerBits(TextureDecodeClass decode_class) {
    if (decode_class == TextureDecodeClass::kFixed24) {
      return 8;
    }
    return decode_class == TextureDecodeClass::kExpand ? 16 : 0;
  }

  /** The fraction bits of Lane32 in integer number mode, 24 for the scale of a linear value. */
  Value GetIntegerBits(Value channel_bits, const Source& source) {
    const Value linear_bits = e_.Constant(24);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.scale_sign, 3);
    return e_.Select(is_gamma, linear_bits, channel_bits);
  }

  /** The operands of Lane32 of a channel of 24 or 32 bits or of an EXPAND format. */
  std::array<Value, TapCount> GetFixedWords(TextureDecodeClass decode_class, const Taps& taps,
                                            std::span<const Value, TapCount> offsets,
                                            const ChannelField& field, Value is_unit_curve,
                                            Value component, const Source& source,
                                            const Lanes& lanes) {
    if (decode_class == TextureDecodeClass::kExpand) {
      const std::array<Value, TapCount> channels = GetChannels(decode_class, taps, offsets, field);
      return GetExpandWords(taps, channels, field.word, component, source, lanes);
    }
    Decoder decoder(e_);
    const bool is_32_bits = decode_class == TextureDecodeClass::kFixed32;
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      Value code;
      if (is_32_bits) {
        code = decoder.Word(taps.texels[tap], field.word);
      } else {
        const Value channel = decoder.Channel(taps.texels[tap], field, offsets[tap]);
        code = With(alu::IntOp::kShiftLeft, channel, 8);
      }
      operands[tap] = CurveWord(code, is_unit_curve, component, lanes);
    }
    if constexpr (kHasBorder) {
      const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
      const Value any_code = GetBorderCode(lanes.full_border, UINT32_C(0x80000000), source, lanes);
      const Value border_code =
          is_32_bits ? any_code : With(alu::IntOp::kAnd, any_code, UINT32_C(0xFFFFFF00));
      const Value linear_border = GetLinearBorder(field.word, lanes);
      const Value border = e_.Select(is_gamma, linear_border, border_code);
      SelectBorder(taps, border, operands);
    }
    return operands;
  }

  /** The result of Lane32 from the blend of the bytes of the words. */
  Value FixedWordResult(Value decode_class, std::span<const Value, 4> bytes, const Source& source,
                        Value is_blended, Value number_mode) {
    const Value third = With(alu::IntOp::kShiftLeft, bytes[3], 24 - kWeightBits);
    const Value second = With(alu::IntOp::kShiftLeft, bytes[2], 16 - kWeightBits);
    const Value first = With(alu::IntOp::kShiftRight, bytes[1], kWeightBits - 8);
    const Value high_two = e_.Int(alu::IntOp::kAdd, third, second);
    const Value high = e_.Int(alu::IntOp::kAdd, high_two, first);
    // One mip level keeps no fraction of the bytes above the low byte.
    const Value rest_at_0 = With(alu::IntOp::kAnd, bytes[1], 15);
    const Value any_rest = With(alu::IntOp::kShiftLeft, rest_at_0, 8);
    const Value zero = e_.Constant(0);
    const Value rest = e_.Select(is_blended, any_rest, zero);
    const Value low = e_.Int(alu::IntOp::kAdd, bytes[0], rest);
    const Value low_whole = With(alu::IntOp::kShiftRight, low, kWeightBits);
    const Value whole = e_.Int(alu::IntOp::kAdd, high, low_whole);
    const Value low_cut = With(alu::IntOp::kShiftRight, low, kWeightBits - 4);
    const Value sixteenths = With(alu::IntOp::kAnd, low_cut, 15);
    const Value is_24_bits = IsClass(decode_class, TextureDecodeClass::kFixed24);
    const Value is_expand = IsClass(decode_class, TextureDecodeClass::kExpand);
    const Value width_24 = GetFixedWidth(TextureDecodeClass::kFixed24);
    const Value width_32 = GetFixedWidth(TextureDecodeClass::kFixed32);
    const Value width = e_.Select(is_24_bits, width_24, width_32);
    const Value bits_24 = e_.Constant(GetChannelIntegerBits(TextureDecodeClass::kFixed24));
    const Value bits_expand = e_.Constant(GetChannelIntegerBits(TextureDecodeClass::kExpand));
    const Value expand_or_zero = e_.Select(is_expand, bits_expand, zero);
    const Value channel_bits = e_.Select(is_24_bits, bits_24, expand_or_zero);
    const Value integer_bits = GetIntegerBits(channel_bits, source);
    return BlendEmitter(e_).Lane32Result(whole, sixteenths, width, source.sign, integer_bits,
                                         number_mode);
  }

  /**
   * The operand of a float16 channel of an EXPAND format when a component is in the gamma sign
   * mode. The low byte of the channel reads as 0. With U its 32 bit fixed point value, byte 3 of U
   * above byte 1 of U is a code of 16 bits. A single channel holds the code in both halves of the
   * operand with the curve in the byte lanes. The other formats hold it in the high half, with the
   * curve in the byte lanes of the pair of the component.
   */
  Value ExpandGamma(Value channel, Value component, const Source& source, const Lanes& lanes) {
    const Value high_byte = With(alu::IntOp::kAnd, channel, 0xFF00);
    const Value fixed_point = Decoder(e_).ExpandToFixed(high_byte);
    const Value third = With(alu::IntOp::kAnd, fixed_point, UINT32_C(0xFF000000));
    const Value first_at_2 = With(alu::IntOp::kShiftLeft, fixed_point, 8);
    const Value first = With(alu::IntOp::kAnd, first_at_2, 0xFF0000);
    const Value high_half = e_.Int(alu::IntOp::kOr, third, first);
    const Value low_half = With(alu::IntOp::kShiftRight, high_half, 16);
    const Value both_halves = e_.Int(alu::IntOp::kOr, high_half, low_half);
    const Value word = e_.Select(source.is_single, both_halves, high_half);

    // The curve reads the two highest bits of a byte. A byte from 0x80 gives 255, and a lower one
    // from 0x40 gives 27, the linear value of 0x55.
    const Value top_at_0 = With(alu::IntOp::kShiftRight, word, 7);
    const Value top = With(alu::IntOp::kAnd, top_at_0, 0x01010101);
    const Value second_at_0 = With(alu::IntOp::kShiftRight, word, 6);
    const Value second = With(alu::IntOp::kAnd, second_at_0, 0x01010101);
    const Value no_top = With(alu::IntOp::kXor, top, 0x01010101);
    const Value second_only = e_.Int(alu::IntOp::kAnd, second, no_top);
    const Value full_scale = e_.Constant(255);
    const Value full = e_.MultiplyLow(top, full_scale);
    const Value lower_scale = e_.Constant(27);
    const Value lower = e_.MultiplyLow(second_only, lower_scale);
    const Value curved = e_.Int(alu::IntOp::kOr, full, lower);

    const Value pair = GetPair(lanes.gamma, component);
    const Value pair_lanes = With(alu::IntOp::kShiftLeft, pair, 16);
    const Value gamma_lanes = e_.Select(source.is_single, lanes.gamma, pair_lanes);
    return SelectBits(word, curved, gamma_lanes);
  }

  /**
   * A float16 channel of an EXPAND format of each tap as its 32 bit fixed point value. A border tap
   * reads 1 when every byte lane is 255, and else 0, except in the gamma sign mode.
   */
  std::array<Value, TapCount> GetExpandWords(const Taps& taps,
                                             std::span<const Value, TapCount> channels, Value word,
                                             Value component, const Source& source,
                                             const Lanes& lanes) {
    Decoder decoder(e_);
    const Value has_gamma = IsWith(alu::IntCompare::kNotEqual, lanes.gamma, 0);
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value fixed_point = decoder.ExpandToFixed(channels[tap]);
      const Value curved = ExpandGamma(channels[tap], component, source, lanes);
      operands[tap] = e_.Select(has_gamma, curved, fixed_point);
    }
    if constexpr (kHasBorder) {
      const Value is_full =
          IsWith(alu::IntCompare::kEqual, lanes.full_border, UINT32_C(0xFFFFFFFF));
      const Value unit = e_.Constant(0x10000);
      const Value zero = e_.Constant(0);
      const Value value = e_.Select(is_full, unit, zero);
      const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
      const Value middle = e_.Constant(UINT32_C(0x80000000));
      const Value bias = e_.Select(is_biased, middle, zero);
      const Value border_code = e_.Int(alu::IntOp::kXor, value, bias);
      const Value linear_border = GetLinearBorder(word, lanes);
      const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
      const Value border = e_.Select(is_gamma, linear_border, border_code);
      SelectBorder(taps, border, operands);
    }
    return operands;
  }

  /** True for the fourth channel of a packed format, for 2_10_10_10 and its float layout. */
  Value HasFourthChannel(std::span<const ChannelField, 4> fields) {
    return IsWith(alu::IntCompare::kEqual, fields[3].width, 2);
  }

  /** The top bit of a channel of a packed format, in its place in the word. */
  Value GetTopBit(const ChannelField& field) {
    const Value one = e_.Constant(1);
    const Value past = e_.Int(alu::IntOp::kAdd, field.offset, field.width);
    const Value position = With(alu::IntOp::kSubtract, past, 1);
    return e_.Int(alu::IntOp::kShiftLeft, one, position);
  }

  /** The top bits of the channels of a packed format whose sign mode is signed. */
  Value GetSignedBits(std::span<const ChannelField, 4> fields, std::span<const Value, 4> signs) {
    const Value zero = e_.Constant(0);
    const Value has_fourth = HasFourthChannel(fields);
    Value bits = zero;
    for (u32 channel = 0; channel < 4; ++channel) {
      Value is_signed = IsWith(alu::IntCompare::kEqual, signs[channel], 1);
      if (channel == 3) {
        is_signed = e_.Logical(alu::BoolOp::kAnd, is_signed, has_fourth);
      }
      const Value top = GetTopBit(fields[channel]);
      const Value top_or_zero = e_.Select(is_signed, top, zero);
      bits = e_.Int(alu::IntOp::kOr, bits, top_or_zero);
    }
    return bits;
  }

  /**
   * The operand of a border tap of a packed format, with the top bit of each signed channel
   * flipped. Each channel holds its border code, then the byte lanes apply without the forced
   * alpha. The forced alpha sets the channel of 2 bits.
   */
  Value GetPackedBorder(std::span<const ChannelField, 4> fields, std::span<const Value, 4> signs,
                        Value border_color, Value force_alpha, Value forced_color,
                        Value gamma_lanes) {
    const Value zero = e_.Constant(0);
    const Value one = e_.Constant(1);
    const Value has_fourth = HasFourthChannel(fields);
    Value word = zero;
    for (u32 channel = 0; channel < 4; ++channel) {
      const ChannelField& field = fields[channel];
      const Value index = e_.Constant(channel);
      const Value byte = GetByte(forced_color, index);
      const Value is_full = IsWith(alu::IntCompare::kEqual, byte, 255);
      const Value past = e_.Int(alu::IntOp::kShiftLeft, one, field.width);
      const Value highest = e_.Int(alu::IntOp::kSubtract, past, one);
      const Value top = With(alu::IntOp::kShiftRight, past, 1);
      const Value raised = e_.Int(alu::IntOp::kShiftLeft, byte, field.width);
      const Value scaled = With(alu::IntOp::kShiftRight, raised, 8);
      const Value is_signed = IsWith(alu::IntCompare::kEqual, signs[channel], 1);
      const Value is_biased = IsWith(alu::IntCompare::kEqual, signs[channel], 2);
      const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
      const Value below_full = e_.Select(has_sign, top, scaled);
      const Value code = e_.Select(is_full, highest, below_full);
      Value placed = e_.Int(alu::IntOp::kShiftLeft, code, field.offset);
      if (channel == 3) {
        placed = e_.Select(has_fourth, placed, zero);
      }
      word = e_.Int(alu::IntOp::kOr, word, placed);
    }
    const BorderBytes<Value> border = EmitBorderBytes(e_, border_color, zero);
    const Value all_bits = e_.Constant(UINT32_C(0xFFFFFFFF));
    const Value with_full = SelectBits(word, all_bits, border.full);
    const Value with_gamma = SelectBits(with_full, border.color, gamma_lanes);
    const Value is_forced = IsWith(alu::IntCompare::kNotEqual, force_alpha, 0);
    const Value has_no_curve = IsWith(alu::IntCompare::kNotEqual, signs[3], 3);
    const Value is_alpha = e_.Logical(alu::BoolOp::kAnd, has_fourth, has_no_curve);
    const Value is_forced_alpha = e_.Logical(alu::BoolOp::kAnd, is_forced, is_alpha);
    const Value alpha_bits = e_.Constant(UINT32_C(0xC0000000));
    const Value forced_bits = e_.Select(is_forced_alpha, alpha_bits, zero);
    return e_.Int(alu::IntOp::kOr, with_gamma, forced_bits);
  }

  /** True when component x of a packed format is in the gamma sign mode. */
  Value IsXGamma(const Lanes& lanes) {
    const Value x_lane = With(alu::IntOp::kAnd, lanes.gamma, 0xFF);
    return IsWith(alu::IntCompare::kNotEqual, x_lane, 0);
  }

  /** The stored word of each tap of a packed format with the signed bits flipped. */
  std::array<Value, TapCount> GetPackedWords(const Taps& taps, const Lanes& lanes) {
    Gamma gamma(e_);
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value word = taps.texels[tap][0];
      const Value bytes = gamma.Bytes(word);
      const Value curved = SelectBits(word, bytes, lanes.gamma);
      operands[tap] = e_.Int(alu::IntOp::kXor, curved, lanes.signed_bits);
    }
    if constexpr (kHasBorder) {
      SelectBorder(taps, lanes.packed_border, operands);
    }
    return operands;
  }

  /** The operands of Lane8 of the byte that a component of a packed format reads. */
  std::array<Value, TapCount> GetPackedBytes(const Taps& taps, const Source& source,
                                             const Lanes& lanes, Value number_mode) {
    const Value byte_width = e_.Constant(8);
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      const Value byte = GetByte(taps.texels[tap][0], source.index);
      operands[tap] = BlendEmitter(e_).Lane8Operand(byte, byte_width, source.sign, number_mode);
    }
    if constexpr (kHasBorder) {
      const Value border =
          GetNarrowBorder(byte_width, source.index, source.sign, lanes, number_mode);
      SelectBorder(taps, border, operands);
    }
    return operands;
  }

  /**
   * The blend of a channel of 2_10_10_10, 10_11_11 or 11_11_10
   * (TextureDecodeClass::kFixedQuotient).
   */
  Value Packed(const Taps& taps, const ChannelField& field, const Source& source,
               const Lanes& lanes, Value number_mode) {
    const std::array<Value, TapCount> operands = GetPackedWords(taps, lanes);
    const std::array<Value, TapCount> byte_operands =
        GetPackedBytes(taps, source, lanes, number_mode);
    const Value by_byte = PackedBytes(taps, byte_operands, field.width, source, number_mode);
    const Value blended = BlendBytes(operands, taps.weights);
    const Value code = PackedCode(blended, field, source.sign, number_mode);
    const Value is_x_gamma = IsXGamma(lanes);
    return e_.Select(is_x_gamma, by_byte, code);
  }

  /**
   * The blend of the bytes of a packed format and its result.
   *
   * @param operands The operand of each tap, from Lane8Operand.
   */
  Value PackedBytes(const Taps& taps, std::span<const Value, TapCount> operands, Value width,
                    const Source& source, Value number_mode) {
    const Value sum = BlendEmitter(e_).Sum(operands, taps.weights);
    const Value is_x = IsWith(alu::IntCompare::kEqual, source.index, 0);
    const Value x_bits = e_.Constant(4);
    const Value other_bits = e_.Constant(8);
    const Value lane_bits = e_.Select(is_x, x_bits, other_bits);
    const Value weight_bits = e_.Constant(kWeightBits);
    const Value cut = e_.Int(alu::IntOp::kSubtract, weight_bits, lane_bits);
    const Value blend = e_.Int(alu::IntOp::kSignedShiftRight, sum, cut);
    return PackedBytesResult(blend, lane_bits, width, source, number_mode);
  }

  /**
   * The result of a channel of n bits of a packed format with component x in the gamma sign mode.
   * With V the blend of the bytes in units of one byte code, integer number mode gives V in the
   * gamma sign mode and 2^(n - 8) V in the others. With k the magnitude bits of the channel, n or
   * n - 1 with a sign, fraction number mode gives sign(V) floor(2^(n - 8) |V|) / (2^k - 1), at most
   * 1 in magnitude and cut toward zero.
   *
   * @param blend V times 2^lane_bits, cut to a whole number.
   * @param lane_bits The fraction bits of the blend, 4 or 8.
   */
  Value PackedBytesResult(Value blend, Value lane_bits, Value width, const Source& source,
                          Value number_mode) {
    Decoder decoder(e_);
    const Value is_negative = IsWith(alu::IntCompare::kGreater, blend, 0x7FFFFFFF);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, blend);
    const Value magnitude = e_.Select(is_negative, negated, blend);

    const Value blend_width = With(alu::IntOp::kAdd, lane_bits, 8);
    const Value code_bits = e_.Int(alu::IntOp::kSubtract, blend_width, width);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value integer_bits = e_.Select(is_gamma, lane_bits, code_bits);
    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value integer_base = e_.Int(alu::IntOp::kSubtract, unit_base, integer_bits);
    const Value integer = decoder.Truncate(magnitude, integer_base);

    const Value has_sign = HasSign(source.sign);
    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value value_bits = e_.Select(has_sign, width_less_one, width);
    const Value one = e_.Constant(1);
    const Value past_highest = e_.Int(alu::IntOp::kShiftLeft, one, value_bits);
    const Value highest = e_.Int(alu::IntOp::kSubtract, past_highest, one);
    const Value any_code = e_.Int(alu::IntOp::kShiftRight, magnitude, code_bits);
    const Value code = e_.Int(alu::IntOp::kMin, any_code, highest);
    const Value fraction = decoder.FixedQuotient(code, value_bits, zero, zero);

    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    const Value bits = e_.Select(is_integer, integer, fraction);
    const Value sign_bit_value = e_.Constant(UINT32_C(0x80000000));
    const Value sign_bit = e_.Select(is_negative, sign_bit_value, zero);
    return e_.Int(alu::IntOp::kOr, bits, sign_bit);
  }

  /**
   * The point decode of a channel of the blended word of a packed format. In the gamma sign mode
   * a channel code c of n bits is the linear value 2^(8 - n) c.
   */
  Value PackedCode(Value word, const ChannelField& field, Value sign, Value number_mode) {
    Decoder decoder(e_);
    const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, field.offset);
    const Value one = e_.Constant(1);
    const Value past = e_.Int(alu::IntOp::kShiftLeft, one, field.width);
    const Value mask = With(alu::IntOp::kSubtract, past, 1);
    const Value blended = e_.Int(alu::IntOp::kAnd, at_0, mask);
    const Value top = With(alu::IntOp::kShiftRight, past, 1);
    const Value flipped = e_.Int(alu::IntOp::kXor, blended, top);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value code = e_.Select(is_signed, flipped, blended);
    const Value value = decoder.FixedQuotient(code, field.width, sign, number_mode);
    const Value byte_base = e_.Constant(kUnitExponentBase + 8);
    const Value linear_base = e_.Int(alu::IntOp::kSubtract, byte_base, field.width);
    const Value linear = decoder.Truncate(code, linear_base);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    const Value is_gamma_integer = e_.Logical(alu::BoolOp::kAnd, is_gamma, is_integer);
    return e_.Select(is_gamma_integer, linear, value);
  }

  /** The word that the byte blends give, each cut to a whole number. */
  Value GetWord(std::span<const Value, 4> bytes) {
    Value word = With(alu::IntOp::kShiftRight, bytes[0], kWeightBits);
    for (u32 byte = 1; byte < 4; ++byte) {
      const Value whole = With(alu::IntOp::kShiftRight, bytes[byte], kWeightBits);
      const Value placed = With(alu::IntOp::kShiftLeft, whole, byte * 8);
      word = e_.Int(alu::IntOp::kOr, word, placed);
    }
    return word;
  }

  /** The bits of each tap of a float channel for the byte blend. */
  std::array<Value, TapCount> GetFloatBits(TextureDecodeClass decode_class, const Taps& taps,
                                           std::span<const Value, TapCount> offsets,
                                           const ChannelField& field, Value is_unit_curve,
                                           Value component, const Source& source,
                                           const Lanes& lanes) {
    Decoder decoder(e_);
    std::array<Value, TapCount> operands;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      if (decode_class == TextureDecodeClass::kFloat32) {
        const Value word = decoder.Word(taps.texels[tap], field.word);
        operands[tap] = CurveWord(word, is_unit_curve, component, lanes);
      } else {
        const Value channel = decoder.Channel(taps.texels[tap], field, offsets[tap]);
        operands[tap] = decode_class == TextureDecodeClass::kFloat16
                            ? CurveHalf(channel, is_unit_curve, component, source, lanes)
                            : CurveDepth(channel, lanes);
      }
    }
    if constexpr (kHasBorder) {
      const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
      const Value linear_border = GetLinearBorder(field.word, lanes);
      Value color = linear_border;
      Value full = lanes.full_border;
      u32 one = UINT32_C(0x3F800000);
      if (decode_class == TextureDecodeClass::kFloat16) {
        color = GetPair(linear_border, component);
        full = GetPair(lanes.full_border, component);
        one = 0x3C00;
      } else if (decode_class == TextureDecodeClass::kDepthFloat) {
        one = UINT32_C(0xF0000000);
      }
      const Value one_or_zero = With(alu::IntOp::kAnd, full, one);
      const Value border = e_.Select(is_gamma, color, one_or_zero);
      SelectBorder(taps, border, operands);
    }
    return operands;
  }

  /** The bits of a float16 channel with the curve of the gamma sign mode. */
  Value CurveHalf(Value channel, Value is_unit_curve, Value component, const Source& source,
                  const Lanes& lanes) {
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value unit = Gamma(e_).Unit(channel);
    const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
    const Value unit_value = e_.Select(is_gamma, linear, channel);
    const Value byte_value = CurvePair(channel, component, lanes);
    return e_.Select(is_unit_curve, unit_value, byte_value);
  }

  /** The 24 bit float of 24_8_FLOAT at the top of 32 bits with the curve in the byte lanes. */
  Value CurveDepth(Value channel, const Lanes& lanes) {
    const Value word = With(alu::IntOp::kShiftLeft, channel, 8);
    const Value bytes = Gamma(e_).Bytes(word);
    return SelectBits(word, bytes, lanes.gamma);
  }

  /** The decode of the blended bits of a float channel. */
  Value DecodeFloat(TextureDecodeClass decode_class, Value bits) {
    if (decode_class == TextureDecodeClass::kFloat32) {
      return bits;
    }
    if (decode_class == TextureDecodeClass::kFloat16) {
      return float16::DecodeCodeEmitter(e_).Decode(bits);
    }
    const Value channel = With(alu::IntOp::kShiftRight, bits, 8);
    return Decoder(e_).DepthFloat(channel);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
