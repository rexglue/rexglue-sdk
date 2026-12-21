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

#include <rex/types.h>

#include <rex/xenos/format.h>

#include "shadergen/texture_decode_code.h"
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
 * Emits the blend of the taps of a filtered fetch of 8 bit channels and the conversion of the
 * blend to float32 bits, in integers, so the result doesn't depend on the host sampler.
 *
 * The console blends one component this way:
 * - The sum of the channel of each tap times the weight of the tap is cut to 4 fraction bits in
 *   component x and to 8 in components y, z and w, toward minus infinity. The component is the
 *   one after the format has filled the four components from its channels, before the exponent
 *   bias and the swizzle of the fetch constant.
 * - Unsigned channels: with V the cut sum, the result is the floor of 257 V + 1/2, plus 1/2 more
 *   from 128 on, in 65536ths.
 * - Signed and biased channels: the rule of ConvertSigned. The console results of these were
 *   measured, and the evidence pack doesn't hold them.
 *
 * A channel of a border tap holds the border color in 255ths.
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
 * The steps use alu::IntOp kAnd, kOr, kShiftLeft, kShiftRight, kSignedShiftRight, kAdd,
 * kSubtract and kMin, and alu::IntCompare kEqual, kNotEqual, kGreater and kSignedGreaterEqual.
 * Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class Blend8CodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit Blend8CodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the cut sum of one component.
   *
   * @param channels The channel of each tap, 0 to 255.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 11 or more.
   * @param fraction_bits The fraction bits that the blend keeps, at most weight_bits.
   * @return The blend with fraction_bits fraction bits.
   */
  Value Blend(std::span<const Value> channels, std::span<const Value> weights, u32 weight_bits,
              Value fraction_bits) {
    const Value sum = Sum(channels, weights);
    const Value shift = GetShift(weight_bits, fraction_bits);
    return e_.Int(alu::IntOp::kShiftRight, sum, shift);
  }

  /**
   * Emits the cut sum of one component of signed channels. The sum is cut toward minus infinity.
   *
   * @param channels The channel value of each tap, -128 to 255 in two's complement.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 11 or more.
   * @param fraction_bits The fraction bits that the blend keeps, at most weight_bits.
   * @return The blend with fraction_bits fraction bits in two's complement.
   */
  Value BlendSigned(std::span<const Value> channels, std::span<const Value> weights,
                    u32 weight_bits, Value fraction_bits) {
    const Value sum = Sum(channels, weights);
    const Value shift = GetShift(weight_bits, fraction_bits);
    return e_.Int(alu::IntOp::kSignedShiftRight, sum, shift);
  }

  /**
   * Emits the conversion of the blend of one component.
   *
   * @param blend The blend that Blend returns.
   * @param fraction_bits The fraction bits of the blend, 1 to 11.
   * @return The float32 bits of the component, a multiple of 1/65536 from 0 to 1.
   */
  Value Convert(Value blend, Value fraction_bits) {
    const Value one = e_.Constant(1);
    const Value fraction_less_one = With(alu::IntOp::kSubtract, fraction_bits, 1);
    const Value half = e_.Int(alu::IntOp::kShiftLeft, one, fraction_less_one);
    const Value scale = e_.Constant(257);
    const Value scaled = e_.MultiplyLow(blend, scale);
    const Value rounded = e_.Int(alu::IntOp::kAdd, scaled, half);
    const Value upper_unit = e_.Constant(128);
    const Value upper_start = e_.Int(alu::IntOp::kShiftLeft, upper_unit, fraction_bits);
    const Value upper_first = With(alu::IntOp::kSubtract, upper_start, 1);
    const Value is_upper = e_.Compare(alu::IntCompare::kGreater, blend, upper_first);
    const Value zero = e_.Constant(0);
    const Value upper_half = e_.Select(is_upper, half, zero);
    const Value raised = e_.Int(alu::IntOp::kAdd, rounded, upper_half);
    const Value value = e_.Int(alu::IntOp::kShiftRight, raised, fraction_bits);
    const Value exponent_base = e_.Constant(kExponentBase);
    return GetFloatBits(value, exponent_base);
  }

  /**
   * Emits the conversion of the blend of one component of signed or biased channels. With V the
   * blend in 127ths, V of -127 or less reads -1, and the other values read
   * sign(V) floor(129 m + 1/2 + [m >= 64] / 2) / 16384 with m = |V|.
   *
   * @param blend The blend that BlendSigned returns.
   * @param fraction_bits The fraction bits of the blend, 1 to 11.
   * @return The float32 bits of the component, a multiple of 1/16384 from -1 to 1.
   */
  Value ConvertSigned(Value blend, Value fraction_bits) {
    const Value one = e_.Constant(1);
    const Value fraction_less_one = With(alu::IntOp::kSubtract, fraction_bits, 1);
    const Value half = e_.Int(alu::IntOp::kShiftLeft, one, fraction_less_one);
    const Value zero = e_.Constant(0);
    const Value lowest_unit = e_.Constant(127);
    const Value lowest_magnitude = e_.Int(alu::IntOp::kShiftLeft, lowest_unit, fraction_bits);
    const Value lowest = e_.Int(alu::IntOp::kSubtract, zero, lowest_magnitude);
    const Value is_lowest = e_.Compare(alu::IntCompare::kSignedGreaterEqual, lowest, blend);
    const Value is_negative = IsWith(alu::IntCompare::kGreater, blend, 0x7FFFFFFF);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, blend);
    const Value magnitude = e_.Select(is_negative, negated, blend);
    const Value scale = e_.Constant(129);
    const Value scaled = e_.MultiplyLow(magnitude, scale);
    const Value rounded = e_.Int(alu::IntOp::kAdd, scaled, half);
    const Value upper_unit = e_.Constant(64);
    const Value upper_start = e_.Int(alu::IntOp::kShiftLeft, upper_unit, fraction_bits);
    const Value upper_first = With(alu::IntOp::kSubtract, upper_start, 1);
    const Value is_upper = e_.Compare(alu::IntCompare::kGreater, magnitude, upper_first);
    const Value upper_half = e_.Select(is_upper, half, zero);
    const Value raised = e_.Int(alu::IntOp::kAdd, rounded, upper_half);
    const Value value = e_.Int(alu::IntOp::kShiftRight, raised, fraction_bits);
    const Value exponent_base = e_.Constant(kSignedExponentBase);
    const Value bits = GetFloatBits(value, exponent_base);
    const Value signed_bits = GetSignedBits(bits, is_negative);
    const Value minus_one = e_.Constant(kMinusOne);
    return e_.Select(is_lowest, minus_one, signed_bits);
  }

  /**
   * Emits the conversion of the blend of one component in the integer number mode, the blend with
   * its fraction bits as a float32.
   *
   * @param blend The blend that Blend or BlendSigned returns.
   * @param fraction_bits The fraction bits of the blend, 0 to 11.
   * @param is_signed A bool, true when the blend is in two's complement.
   * @return The float32 bits of the component.
   */
  Value ConvertInteger(Value blend, Value fraction_bits, Value is_signed) {
    const Value is_below_zero = IsWith(alu::IntCompare::kGreater, blend, 0x7FFFFFFF);
    const Value is_negative = e_.Logical(alu::BoolOp::kAnd, is_signed, is_below_zero);
    const Value zero = e_.Constant(0);
    const Value negated = e_.Int(alu::IntOp::kSubtract, zero, blend);
    const Value magnitude = e_.Select(is_negative, negated, blend);
    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value exponent_base = e_.Int(alu::IntOp::kSubtract, unit_base, fraction_bits);
    const Value bits = GetFloatBits(magnitude, exponent_base);
    return GetSignedBits(bits, is_negative);
  }

  /**
   * Emits the blend and the conversion of one component in every sign mode and number mode. The
   * unsigned and the gamma sign mode take Blend and Convert, the signed and the biased sign mode
   * BlendSigned and ConvertSigned, and the integer number mode ConvertInteger.
   *
   * @param channels The channel value of each tap: the unsigned value 0 to 255, the linear value
   *     of the 8 bit curve in the gamma sign mode, the two's complement value in the signed sign
   *     mode, or the value less 128 in the biased sign mode.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 11 or more.
   * @param fraction_bits The fraction bits that the blend keeps, 1 to 11.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component.
   */
  Value Lane(std::span<const Value> channels, std::span<const Value> weights, u32 weight_bits,
             Value fraction_bits, Value sign, Value number_mode) {
    const Value sum = Sum(channels, weights);
    const Value shift = GetShift(weight_bits, fraction_bits);
    const Value unsigned_blend = e_.Int(alu::IntOp::kShiftRight, sum, shift);
    const Value signed_blend = e_.Int(alu::IntOp::kSignedShiftRight, sum, shift);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value blend = e_.Select(has_sign, signed_blend, unsigned_blend);
    const Value unsigned_fraction = Convert(blend, fraction_bits);
    const Value signed_fraction = ConvertSigned(blend, fraction_bits);
    const Value integer = ConvertInteger(blend, fraction_bits, has_sign);
    const Value fraction = e_.Select(has_sign, signed_fraction, unsigned_fraction);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * Emits a filtered fetch of 8_8_8_8 texels with unsigned fraction channels, from the texels of
   * the taps to the result, by the steps of TexelDecodeCodeEmitter::Channel, EmitBorderColor8,
   * Blend and Convert.
   *
   * @param words The stored 32 bit word of the texel of each tap.
   * @param is_border A bool for each tap, true when the tap reads the border color.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 11 or more.
   * @param border_color The border color field of the fetch constant, 0 to 3.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
   * @return The float32 bits of components x to w.
   */
  std::array<Value, 4> BlendTexels(std::span<const Value> words, std::span<const Value> is_border,
                                   std::span<const Value> weights, u32 weight_bits,
                                   Value border_color, Value force_alpha) {
    const TextureFormatRow& row =
        kTextureFormatRows[static_cast<u32>(xenos::TextureFormat::k_8_8_8_8)];
    std::array<Value, 4> result;
    for (u32 component = 0; component < 4; ++component) {
      const Value border = EmitBorderColor8(e_, border_color, force_alpha, component);
      std::array<Value, kMaxTapCount> channels;
      for (size_t tap = 0; tap < words.size(); ++tap) {
        const Value channel =
            TexelDecodeCodeEmitter(e_).Channel(words[tap], row.components[component]);
        channels[tap] = e_.Select(is_border[tap], border, channel);
      }
      const Value fraction_bits = e_.Constant(kFractionBits[component]);
      const Value blend =
          Blend(std::span(channels).first(words.size()), weights, weight_bits, fraction_bits);
      result[component] = Convert(blend, fraction_bits);
    }
    return result;
  }

 private:
  /** The taps of a fetch that filters along two axes. */
  static constexpr size_t kMaxTapCount = 4;
  /** The fraction bits that the blend of components x to w keeps. */
  static constexpr std::array<u32, 4> kFractionBits = {4, 8, 8, 8};
  /**
   * The float32 exponent field of 1/65536, less the 1 that the leading mantissa bit adds at bit
   * 23.
   */
  static constexpr u32 kExponentBase = 127 - 16 - 1;
  /** The float32 exponent field of 1/16384, less 1. */
  static constexpr u32 kSignedExponentBase = 127 - 14 - 1;
  /** The float32 exponent field of 1, less 1. */
  static constexpr u32 kUnitExponentBase = 127 - 1;
  /** The float32 bits of -1. */
  static constexpr u32 kMinusOne = UINT32_C(0xBF800000);

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** The sum of the channel of each tap times the weight of the tap. */
  Value Sum(std::span<const Value> channels, std::span<const Value> weights) {
    // One step for each statement, so every compiler emits the steps in the same order.
    Value sum = e_.MultiplyLow(channels[0], weights[0]);
    for (size_t tap = 1; tap < channels.size(); ++tap) {
      const Value term = e_.MultiplyLow(channels[tap], weights[tap]);
      sum = e_.Int(alu::IntOp::kAdd, sum, term);
    }
    return sum;
  }

  /** The shift that cuts a sum with weight_bits fraction bits to fraction_bits. */
  Value GetShift(u32 weight_bits, Value fraction_bits) {
    const Value weight_bit_count = e_.Constant(weight_bits);
    return e_.Int(alu::IntOp::kSubtract, weight_bit_count, fraction_bits);
  }

  /**
   * The float32 bits of a whole number below 2^24 times a power of two.
   *
   * @param exponent_base The float32 exponent field of the number 1 times the power of two, less
   *     1.
   */
  Value GetFloatBits(Value value, Value exponent_base) {
    // The highest set bit moves to bit 23, where it adds 1 to the exponent field below it. The OR
    // gives a zero a set bit for emitters with no HighestBit of 0.
    const Value nonzero = With(alu::IntOp::kOr, value, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(23);
    // A value of 2^24 or more gives an unused result with every shift below 32.
    const Value distance = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value shift = With(alu::IntOp::kMin, distance, 31);
    const Value mantissa = e_.Int(alu::IntOp::kShiftLeft, value, shift);
    const Value exponent = e_.Int(alu::IntOp::kAdd, highest_bit, exponent_base);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kAdd, mantissa, exponent_field);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, value, zero);
    return e_.Select(is_zero, zero, bits);
  }

  /** Sets the sign bit of float32 bits that are not 0. */
  Value GetSignedBits(Value bits, Value is_negative) {
    const Value zero = e_.Constant(0);
    const Value is_nonzero = e_.Compare(alu::IntCompare::kNotEqual, bits, zero);
    const Value has_sign_bit = e_.Logical(alu::BoolOp::kAnd, is_negative, is_nonzero);
    const Value sign_bit_value = e_.Constant(UINT32_C(0x80000000));
    const Value sign_bit = e_.Select(has_sign_bit, sign_bit_value, zero);
    return e_.Int(alu::IntOp::kOr, bits, sign_bit);
  }

  Emitter& e_;
};

/**
 * Emits the blend of the taps of a filtered fetch of 16 bit channels and the conversion of the
 * blend, in integers, so the result doesn't depend on the host sampler.
 *
 * The console blends one component of 16 bit unsigned fraction channels this way:
 * - The sum of the high byte of the channel of each tap times the weight of the tap is cut
 *   toward zero to 8 fraction bits in components x and z and to 11 in y and w.
 * - The low bytes blend exactly.
 * - V, 256 times the cut high blend plus the low blend, is cut toward zero to 4 fraction bits in
 *   x and z and to 8 in y and w.
 * - The result is floor(65537 V + 1/2 + [V >= 32768] / 2) / 2^32, cut toward zero to float32.
 *
 * In the gamma sign mode the channel of a tap is 256 L, with L the linear value in 255ths of the
 * texel. The blend of the high and the low bytes is the same, V is cut toward zero to 9 fraction
 * bits, and the result is min(65536, floor(257 V + 1/2 + [V >= 128] / 2)) in 65536ths.
 *
 * The emitter provides what TexelDecodeCodeEmitter takes. The steps use alu::IntOp kAnd, kOr,
 * kShiftLeft, kShiftRight, kAdd, kSubtract and kMin, and alu::IntCompare kEqual, kNotEqual and
 * kGreater. Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class Split16CodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit Split16CodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the cut blend V of one component.
   *
   * @param channels The 16 bit channel of each tap.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 11 or 12.
   * @param high_bits The fraction bits that the blend of the high bytes keeps, at most
   *     weight_bits.
   * @param lane_bits The fraction bits that V keeps, at most weight_bits.
   * @return V with lane_bits fraction bits.
   */
  Value Blend(std::span<const Value> channels, std::span<const Value> weights, u32 weight_bits,
              Value high_bits, Value lane_bits) {
    // One step for each statement, so every compiler emits the steps in the same order.
    Value high_sum = GetHighTerm(channels[0], weights[0]);
    Value low_sum = GetLowTerm(channels[0], weights[0]);
    for (size_t tap = 1; tap < channels.size(); ++tap) {
      const Value high_term = GetHighTerm(channels[tap], weights[tap]);
      high_sum = e_.Int(alu::IntOp::kAdd, high_sum, high_term);
      const Value low_term = GetLowTerm(channels[tap], weights[tap]);
      low_sum = e_.Int(alu::IntOp::kAdd, low_sum, low_term);
    }
    const Value weight_bit_count = e_.Constant(weight_bits);
    const Value high_shift = e_.Int(alu::IntOp::kSubtract, weight_bit_count, high_bits);
    const Value high = e_.Int(alu::IntOp::kShiftRight, high_sum, high_shift);
    // The high blend counts units of 2^(8 - high_bits), and the low sum units of 2^-weight_bits.
    const Value place_bits = With(alu::IntOp::kAdd, weight_bit_count, 8);
    const Value place = e_.Int(alu::IntOp::kSubtract, place_bits, high_bits);
    const Value placed = e_.Int(alu::IntOp::kShiftLeft, high, place);
    const Value sum = e_.Int(alu::IntOp::kAdd, placed, low_sum);
    const Value lane_shift = e_.Int(alu::IntOp::kSubtract, weight_bit_count, lane_bits);
    return e_.Int(alu::IntOp::kShiftRight, sum, lane_shift);
  }

  /**
   * Emits the conversion of the blend of one component of unsigned fraction channels.
   *
   * @param blend The V that Blend returns.
   * @param lane_bits The fraction bits of V, 1 to 8.
   * @return The float32 bits of the component, from 0 to 1.
   */
  Value Convert(Value blend, Value lane_bits) {
    // 65537 V is V times 2^16 plus V. The whole part of V times 2^16 fits 32 bits.
    const Value sixteen = e_.Constant(16);
    const Value high_shift = e_.Int(alu::IntOp::kSubtract, sixteen, lane_bits);
    const Value high = e_.Int(alu::IntOp::kShiftLeft, blend, high_shift);
    const Value one = e_.Constant(1);
    const Value lane_less_one = With(alu::IntOp::kSubtract, lane_bits, 1);
    const Value half = e_.Int(alu::IntOp::kShiftLeft, one, lane_less_one);
    const Value upper_unit = e_.Constant(32768);
    const Value upper_start = e_.Int(alu::IntOp::kShiftLeft, upper_unit, lane_bits);
    const Value upper_first = With(alu::IntOp::kSubtract, upper_start, 1);
    const Value is_upper = e_.Compare(alu::IntCompare::kGreater, blend, upper_first);
    const Value zero = e_.Constant(0);
    const Value upper_half = e_.Select(is_upper, half, zero);
    const Value rounded = e_.Int(alu::IntOp::kAdd, blend, half);
    const Value raised = e_.Int(alu::IntOp::kAdd, rounded, upper_half);
    const Value low = e_.Int(alu::IntOp::kShiftRight, raised, lane_bits);
    const Value number = e_.Int(alu::IntOp::kAdd, high, low);
    const Value exponent_base = e_.Constant(kUnitExponentBase - 32);
    const Value below_one = TexelDecodeCodeEmitter<Emitter>(e_).Truncate(number, exponent_base);
    // V of 65535 gives 2^32, the number 1.
    const Value full_unit = e_.Constant(65535);
    const Value full = e_.Int(alu::IntOp::kShiftLeft, full_unit, lane_bits);
    const Value is_full = e_.Compare(alu::IntCompare::kEqual, blend, full);
    const Value unit = e_.Constant(kOne);
    return e_.Select(is_full, unit, below_one);
  }

  /**
   * Emits the conversion of the blend of one component in the integer number mode, V as a
   * float32.
   *
   * @param blend The V that Blend returns.
   * @param lane_bits The fraction bits of V, 0 to 9.
   * @return The float32 bits of the component.
   */
  Value ConvertInteger(Value blend, Value lane_bits) {
    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value exponent_base = e_.Int(alu::IntOp::kSubtract, unit_base, lane_bits);
    return TexelDecodeCodeEmitter<Emitter>(e_).Truncate(blend, exponent_base);
  }

  /**
   * Emits the cut blend V of one component in the gamma sign mode.
   *
   * @param linear256 256 L of each tap, with L the linear value of the tap in 255ths.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 11 or 12.
   * @param high_bits The fraction bits that the blend of the high bytes keeps, at most
   *     weight_bits.
   * @return V in 255ths with 9 fraction bits.
   */
  Value BlendGamma(std::span<const Value> linear256, std::span<const Value> weights,
                   u32 weight_bits, Value high_bits) {
    const Value lane_bits = e_.Constant(kGammaLaneBits);
    return Blend(linear256, weights, weight_bits, high_bits, lane_bits);
  }

  /**
   * Emits the conversion of the blend of one component in the gamma sign mode.
   *
   * @param blend The V that BlendGamma returns.
   * @return The result in 65536ths, 0 to 65536.
   */
  Value ConvertGamma(Value blend) {
    const Value scale = e_.Constant(257);
    const Value scaled = e_.MultiplyLow(blend, scale);
    const Value half = e_.Constant(u32{1} << (kGammaLaneBits - 1));
    const Value rounded = e_.Int(alu::IntOp::kAdd, scaled, half);
    const Value is_upper = IsWith(alu::IntCompare::kGreater, blend, (128 << kGammaLaneBits) - 1);
    const Value zero = e_.Constant(0);
    const Value upper_half = e_.Select(is_upper, half, zero);
    const Value raised = e_.Int(alu::IntOp::kAdd, rounded, upper_half);
    const Value number = With(alu::IntOp::kShiftRight, raised, kGammaLaneBits);
    return With(alu::IntOp::kMin, number, 65536);
  }

 private:
  /** The fraction bits that V keeps in the gamma sign mode. */
  static constexpr u32 kGammaLaneBits = 9;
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

  /** The high byte of a 16 bit channel times the weight of its tap. */
  Value GetHighTerm(Value channel, Value weight) {
    const Value high = With(alu::IntOp::kShiftRight, channel, 8);
    return e_.MultiplyLow(high, weight);
  }

  /** The low byte of a 16 bit channel times the weight of its tap. */
  Value GetLowTerm(Value channel, Value weight) {
    const Value low = With(alu::IntOp::kAnd, channel, 0xFF);
    return e_.MultiplyLow(low, weight);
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

}  // namespace rex::gpu::fetch
