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

/**
 * Emits the blend of a bilinear fetch of a format of any decode class, from the stored words of
 * the four taps to the float32 bits of the result components before the exponent bias and the
 * swizzle of the fetch constant, in integers.
 *
 * Each tap gives an operand for each component, the blend of the operands takes the weights of
 * the taps, and the result of the blend converts to the component. The rule of a component
 * follows from the decode class, the channel width, the sign mode and the gamma curve:
 * - 8 bit channels, the channels of the video formats and the 8 bit values of DXT1, DXT2_3,
 *   DXT4_5 and DXT3A take the 8 bit lane rule of Blend8CodeEmitter. A channel of 1 bit reads as 0
 *   or 255. In the gamma sign mode with the byte curve the operand is the linear value of the 8
 *   bit curve. Each texel of a video format gives its own Cr, Y and Cb.
 * - 16_FLOAT, 32_FLOAT, the EXPAND formats and 24_8_FLOAT blend each byte of the stored channel,
 *   then the point decode of the class reads the blended bits. In the gamma sign mode the curve
 *   applies to the stored bits of each tap first.
 *
 * A border tap takes an operand made from the border color C in 255ths:
 * - C for the 8 bit lane rule, C >> 1 in the signed and the biased sign mode;
 * - the float32 bits of the unsigned fraction of C for 32_FLOAT, its half bits for 16_FLOAT and
 *   the EXPAND formats, and its 24 bit float for 24_8_FLOAT.
 *
 * The console results of the unsigned 8 bit lanes of 8_8_8_8, the video formats, the gamma sign
 * mode of 8 and 8_8_8_8, 16_16_FLOAT, 16_16_16_16_FLOAT and 32_FLOAT are in the evidence pack. The
 * signed and the biased 8 bit lanes were measured and are not in the evidence pack. The other
 * rules and the border operands outside 8_8_8_8 are not held by console results. Every rule gives
 * the point decode of the class for four taps of one texel.
 *
 * The emitter provides what TexelDecodeCodeEmitter and Blend8CodeEmitter take.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @tparam Gamma The gamma curves, TextureGammaCodeEmitter or a type with its methods that calls
 *     functions of the curves.
 * @tparam Rules The 8 bit rule and the 32nds rule of TexelDecodeCodeEmitter.
 * @tparam Blends The blends, void for the steps of Blend8CodeEmitter::Lane,
 *     Split16CodeEmitter::Blend, CodeBlendCodeEmitter::Blend and ByteBlendCodeEmitter::Blend, or a
 *     type with the methods Lane8, Split16, Code and Bytes that calls functions of the blends.
 */
template <typename Emitter, typename Gamma = TextureGammaCodeEmitter<Emitter>,
          typename Rules = void, typename Blends = void>
class BilinearBlendCodeEmitter {
 public:
  using Value = Emitter::Value;
  using Decoder = TexelDecodeCodeEmitter<Emitter, Gamma, Rules>;
  using ChannelField = Decoder::ChannelField;

  /** The taps of a bilinear fetch, in the order of EmitTapWeights. */
  struct Taps {
    /** The four 32 bit words that the host view gives for the texel or the unit of each tap. */
    std::array<std::array<Value, 4>, 4> texels;
    /** A bool for each tap, true when the tap reads the border color. */
    std::array<Value, 4> is_border;
    /** The weight of each tap in 4096ths. */
    std::array<Value, 4> weights;
  };

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit BilinearBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the blend of one result component.
   *
   * @param decode_class The decode class of the format.
   * @param taps The taps of the fetch.
   * @param offsets The result of TexelDecodeCodeEmitter::GetComponentOffset for each tap.
   * @param field The field of the component in the row of the format.
   * @param w_width The width of the w field of the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param component The component, 0 to 3 for x to w.
   * @param border The border color of the component in 255ths, from EmitBorderColor8.
   * @param sign The sign mode of the component.
   * @param number_mode The number mode of the fetch constant.
   * @return The float32 bits of the component, before the exponent bias and the swizzle.
   */
  Value Component(TextureDecodeClass decode_class, const Taps& taps,
                  std::span<const Value, 4> offsets, const ChannelField& field, Value w_width,
                  Value gamma_curve, Value component, Value border, Value sign, Value number_mode) {
    Decoder decoder(e_);
    const typename Decoder::GammaFlags flags =
        decoder.GetGammaFlags(sign, gamma_curve, number_mode);
    switch (decode_class) {
      case TextureDecodeClass::kFixed:
      case TextureDecodeClass::kVideo: {
        std::array<Value, 4> channels;
        for (size_t tap = 0; tap < 4; ++tap) {
          channels[tap] = decoder.Channel(taps.texels[tap], field, offsets[tap]);
        }
        return Lane(taps, channels, field.width, component, border, sign, number_mode, flags);
      }
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXT3A: {
        std::array<Value, 4> channels;
        for (size_t tap = 0; tap < 4; ++tap) {
          channels[tap] = decoder.BlockChannel(decode_class, taps.texels[tap], field, offsets[tap]);
        }
        return Lane(taps, channels, field.width, component, border, sign, number_mode, flags);
      }
      case TextureDecodeClass::kExpand:
      case TextureDecodeClass::kFloat16:
      case TextureDecodeClass::kFloat32:
      case TextureDecodeClass::kDepthFloat:
        return Float(decode_class, taps, offsets, field, border, sign, number_mode, flags);
      default:
        return e_.Constant(0);
    }
  }

  /**
   * Emits the blend of the four result components.
   *
   * @param decode_class The decode class of the format.
   * @param taps The taps of the fetch.
   * @param positions The result of TexelDecodeCodeEmitter::PositionOffset for each tap. For a
   *     block class, the texel of the tap in its block, 4 y + x.
   * @param fields The fields of components x to w of the row of the format.
   * @param gamma_curve The TextureGammaCurve of the row of the format.
   * @param signs The sign modes of components x to w.
   * @param number_mode The number mode of the fetch constant.
   * @param border_color The border color field of the fetch constant, 0 to 3.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
   * @return The float32 bits of components x to w, before the exponent bias and the swizzle.
   */
  std::array<Value, 4> Blend(TextureDecodeClass decode_class, const Taps& taps,
                             std::span<const Value, 4> positions,
                             std::span<const ChannelField, 4> fields, Value gamma_curve,
                             std::span<const Value, 4> signs, Value number_mode, Value border_color,
                             Value force_alpha) {
    Decoder decoder(e_);
    std::array<Value, 4> result = {};
    for (u32 component = 0; component < 4; ++component) {
      std::array<Value, 4> offsets;
      for (size_t tap = 0; tap < 4; ++tap) {
        offsets[tap] = decoder.GetComponentOffset(decode_class, component, positions[tap]);
      }
      const Value border = EmitBorderColor8(e_, border_color, force_alpha, component);
      const Value component_value = e_.Constant(component);
      result[component] =
          Component(decode_class, taps, offsets, fields[component], fields[3].width, gamma_curve,
                    component_value, border, signs[component], number_mode);
    }
    return result;
  }

 private:
  /** The fraction bits of a weight. */
  static constexpr u32 kWeightBits = 12;
  /** The float32 exponent field of 1, less 1. */
  static constexpr u32 kUnitExponentBase = 127 - 1;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** The operand of each tap, border_operand for a border tap. */
  std::array<Value, 4> SelectBorder(const Taps& taps, Value border_operand,
                                    std::span<const Value, 4> operands) {
    std::array<Value, 4> result;
    for (size_t tap = 0; tap < 4; ++tap) {
      result[tap] = e_.Select(taps.is_border[tap], border_operand, operands[tap]);
    }
    return result;
  }

  Value BlendLane(std::span<const Value, 4> operands, std::span<const Value, 4> weights,
                  Value fraction_bits, Value sign, Value number_mode) {
    if constexpr (std::is_void_v<Blends>) {
      return Blend8CodeEmitter<Emitter>(e_).Lane(operands, weights, kWeightBits, fraction_bits,
                                                 sign, number_mode);
    } else {
      return Blends(e_).Lane8(operands, weights, fraction_bits, sign, number_mode);
    }
  }

  Value BlendBytes(std::span<const Value, 4> words, std::span<const Value, 4> weights) {
    if constexpr (std::is_void_v<Blends>) {
      return ByteBlendCodeEmitter<Emitter>(e_).Blend(words, weights, kWeightBits);
    } else {
      return Blends(e_).Bytes(words, weights);
    }
  }

  /** The 16 bit unsigned fraction of a border color in 255ths, in 65536ths. */
  Value GetBorderFraction(Value border) {
    const Value shifted = With(alu::IntOp::kShiftLeft, border, 8);
    const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, border);
    const Value upper = With(alu::IntOp::kShiftRight, border, 7);
    return e_.Int(alu::IntOp::kAdd, scaled, upper);
  }

  /**
   * The channel of 1 to 8 bits as a byte, its bits repeated, or 255 for a channel of 1 bit that is
   * set. Other widths give an unused value with every shift below 32.
   */
  Value ExpandByte(Value channel, Value width) {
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
   * The 8 bit lane rule. The operand of a tap is its byte, the linear value of the byte in the
   * gamma sign mode with the byte curve, or the value of the byte under the signed or the biased
   * sign mode.
   */
  Value Lane(const Taps& taps, std::span<const Value, 4> channels, Value width, Value component,
             Value border, Value sign, Value number_mode, const Decoder::GammaFlags& flags) {
    Gamma gamma(e_);
    const Value is_byte_gamma = e_.Logical(alu::BoolOp::kAnd, flags.has_gamma, flags.is_byte_curve);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value byte = ExpandByte(channels[tap], width);
      const Value linear = gamma.Byte(byte);
      const Value flipped = With(alu::IntOp::kXor, byte, 0x80);
      const Value signed_value = With(alu::IntOp::kSubtract, flipped, 0x80);
      const Value biased_value = With(alu::IntOp::kSubtract, byte, 0x80);
      const Value biased_or_byte = e_.Select(is_biased, biased_value, byte);
      const Value by_sign = e_.Select(is_signed, signed_value, biased_or_byte);
      operands[tap] = e_.Select(is_byte_gamma, linear, by_sign);
    }
    const Value half_border = With(alu::IntOp::kShiftRight, border, 1);
    const Value border_operand = e_.Select(has_sign, half_border, border);
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);
    const Value is_x = IsWith(alu::IntCompare::kEqual, component, 0);
    const Value x_bits = e_.Constant(4);
    const Value other_bits = e_.Constant(8);
    const Value fraction_bits = e_.Select(is_x, x_bits, other_bits);
    return BlendLane(selected, taps.weights, fraction_bits, sign, number_mode);
  }

  /**
   * The byte blend of the stored channel of each tap, then the point decode of the class. The
   * channel moves to bit 0 before the blend.
   */
  Value Float(TextureDecodeClass decode_class, const Taps& taps, std::span<const Value, 4> offsets,
              const ChannelField& field, Value border, Value sign, Value number_mode,
              const Decoder::GammaFlags& flags) {
    Decoder decoder(e_);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value channel = decode_class == TextureDecodeClass::kFloat32
                                ? decoder.Word(taps.texels[tap], field.word)
                                : decoder.Channel(taps.texels[tap], field, offsets[tap]);
      operands[tap] = decode_class == TextureDecodeClass::kFloat16 ||
                              decode_class == TextureDecodeClass::kFloat32
                          ? decoder.GammaBits(channel, flags)
                          : channel;
    }
    const Value fraction = GetBorderFraction(border);
    const Value fraction_base = e_.Constant(kUnitExponentBase - 16);
    const Value float_bits = decoder.Truncate(fraction, fraction_base);
    // The half and the 24 bit float of the border color take the exponent and the high mantissa
    // bits of its float32 bits. Every border color other than 0 is a normal number.
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, float_bits, zero);
    Value border_operand = float_bits;
    if (decode_class == TextureDecodeClass::kDepthFloat) {
      const Value depth_at_0 = With(alu::IntOp::kShiftRight, float_bits, 3);
      const Value depth = With(alu::IntOp::kSubtract, depth_at_0, 112 << 20);
      border_operand = e_.Select(is_zero, zero, depth);
    } else if (decode_class != TextureDecodeClass::kFloat32) {
      const Value half_at_0 = With(alu::IntOp::kShiftRight, float_bits, 13);
      const Value half = With(alu::IntOp::kSubtract, half_at_0, 112 << 10);
      border_operand = e_.Select(is_zero, zero, half);
    }
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);
    const Value blended = BlendBytes(selected, taps.weights);
    switch (decode_class) {
      case TextureDecodeClass::kExpand:
        return decoder.Expand(blended, sign, number_mode);
      case TextureDecodeClass::kFloat16:
        return float16::DecodeCodeEmitter(e_).Decode(blended);
      case TextureDecodeClass::kDepthFloat:
        return decoder.DepthFloat(blended);
      default:
        return blended;
    }
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
