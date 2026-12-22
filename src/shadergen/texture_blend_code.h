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
    // The blend of 256 L counts 256ths of a 255th, so 1 fraction bit of it is 9 of L.
    const Value lane_bits = e_.Constant(kGammaLaneBits - 8);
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
 * Emits the blend of the codes of the taps of a filtered fetch, the sum of the code of each tap
 * times the weight of the tap cut toward zero to a whole code, in integers. The sums of the high
 * and the low 16 bits of the codes are apart, so every step fits 32 bits.
 *
 * The emitter provides `Value Constant(u32)`, `Value Int(alu::IntOp, Value, Value)` and
 * `Value MultiplyLow(Value, Value)`, the low 32 bits of the unsigned product. The steps use
 * alu::IntOp kAnd, kShiftLeft, kShiftRight and kAdd. Every shift is below 32, and no step is a
 * float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class CodeBlendCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit CodeBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the blend of one code.
   *
   * @param codes The 32 bit unsigned code of each tap.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 1 to 16.
   * @return The blend cut toward zero.
   */
  Value Blend(std::span<const Value> codes, std::span<const Value> weights, u32 weight_bits) {
    // One step for each statement, so every compiler emits the steps in the same order.
    Value high_sum = GetHighTerm(codes[0], weights[0]);
    Value low_sum = GetLowTerm(codes[0], weights[0]);
    for (size_t tap = 1; tap < codes.size(); ++tap) {
      const Value high_term = GetHighTerm(codes[tap], weights[tap]);
      high_sum = e_.Int(alu::IntOp::kAdd, high_sum, high_term);
      const Value low_term = GetLowTerm(codes[tap], weights[tap]);
      low_sum = e_.Int(alu::IntOp::kAdd, low_sum, low_term);
    }
    const Value high = With(alu::IntOp::kShiftLeft, high_sum, 16 - weight_bits);
    const Value low = With(alu::IntOp::kShiftRight, low_sum, weight_bits);
    return e_.Int(alu::IntOp::kAdd, high, low);
  }

 private:
  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  /** The high 16 bits of a code times the weight of its tap. */
  Value GetHighTerm(Value code, Value weight) {
    const Value high = With(alu::IntOp::kShiftRight, code, 16);
    return e_.MultiplyLow(high, weight);
  }

  /** The low 16 bits of a code times the weight of its tap. */
  Value GetLowTerm(Value code, Value weight) {
    const Value low = With(alu::IntOp::kAnd, code, 0xFFFF);
    return e_.MultiplyLow(low, weight);
  }

  Emitter& e_;
};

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
    const Value lane_shift = e_.Int(alu::IntOp::kSubtract, weight_bits, lane_bits);
    const Value blend = e_.Int(alu::IntOp::kSignedShiftRight, sum, lane_shift);

    const Value is_widened = IsWidenedTo10(width, sign, number_mode);
    const Value ten = e_.Constant(10);
    const Value code_width = e_.Select(is_widened, ten, width);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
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
   * @param integer_bits The fraction bits that integer number mode reads in the 32 bits.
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
    const Value fraction = e_.Select(is_one, one_bits, below_one);

    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value integer_base = e_.Int(alu::IntOp::kSubtract, unit_base, integer_bits);
    const Value integer = decoder.Truncate(magnitude, integer_base);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    const Value any_bits = e_.Select(is_integer, integer, fraction);
    const Value is_nonzero = IsWith(alu::IntCompare::kNotEqual, any_bits, 0);
    const Value has_sign_bit = e_.Logical(alu::BoolOp::kAnd, is_negative, is_nonzero);
    const Value sign_bit = e_.Select(has_sign_bit, top_bit, zero);
    const Value bits = e_.Int(alu::IntOp::kOr, any_bits, sign_bit);

    const Value linear_bits = e_.Constant(24);
    const Value byte_width = e_.Constant(8);
    const Value linear = ConvertBlend(whole, linear_bits, byte_width, sign, number_mode);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    return e_.Select(is_gamma, linear, bits);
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
 * Emits the blend of a bilinear fetch of a format of any decode class, from the stored words of
 * the four taps to the float32 bits of the result components before the exponent bias and the
 * swizzle of the fetch constant, in integers.
 *
 * The decode class, the channel width and the gamma curve select the data path of a component:
 * - Lane8 of LaneBlendCodeEmitter for channels of 1 to 8 bits, the video formats and DXT1, DXT2_3,
 *   DXT4_5 and DXT3A_AS_1_1_1_1. Each texel of a video format gives its own Cr, Y and Cb.
 * - Lane16 for 16 bit channels, the MPEG formats after their clamp, the AS_16_16_16_16 formats,
 *   DXN, DXT3A, DXT5A and CTX1. An 8 bit channel or an interpolated value keeps the width 8.
 * - Lane32 for 24_8, 32, 32_32, 32_32_32_32 and the 32 bit fixed point value of an EXPAND channel.
 * - The byte blend of ByteBlendCodeEmitter for 2_10_10_10, 10_11_11, 11_11_10 and the float
 *   formats. The point decode of the class reads the blended bits. A signed channel of a packed
 *   format has its top bit flipped before the blend and after it. With all four components of a
 *   packed format in the gamma sign mode, component c reads byte c of the texel by the rule of
 *   Lane8, and the number of the whole and the fraction bits of the channel gives the fraction.
 *
 * In a format of one or two channels, z and w take the sign modes of x and y. In a format of three
 * channels, w copies channel x and has its own sign mode.
 *
 * The byte curve applies to each byte of a stored word of 16 or 32 bits by the sign mode of the
 * component with the number of the byte, whichever component reads the word, and the unit curve of
 * 32_32 and 32_32_FLOAT to each half in the same way. An EXPAND format has no curve, and the gamma
 * sign mode reads as the unsigned one.
 *
 * A border tap reads the border color in four byte lanes, component i in lane i. Byte i of a wide
 * operand comes from lane i modulo 4, or modulo 2 of the pair of the component for 16 bits. A lane
 * of 255 gives the byte of the highest value of the channel, or of 1 for a float. Any other lane
 * gives the byte of the border color at the top of an unsigned channel and of the value 0 for the
 * others. In the gamma sign mode the byte is the one of the lane.
 *
 * The integer number mode of DXT3A_AS_1_1_1_1 in the gamma sign mode gives 64 for a set bit, and
 * the fraction number mode gives 0.
 *
 * The emitter provides what TexelDecodeCodeEmitter and LaneBlendCodeEmitter take.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @tparam Gamma The gamma curves, TextureGammaCodeEmitter or a type with its methods that calls
 *     functions of the curves.
 * @tparam Blends The blends, void for the steps of LaneBlendCodeEmitter and
 *     ByteBlendCodeEmitter::Blend, or a type with the methods Lane8Operand, Lane8, Lane16Operand,
 *     Lane16, Lane32, Sum and Bytes that calls functions of the blends.
 */
template <typename Emitter, typename Gamma = TextureGammaCodeEmitter<Emitter>,
          typename Blends = void>
class BilinearBlendCodeEmitter {
 public:
  using Value = Emitter::Value;
  using Decoder = TexelDecodeCodeEmitter<Emitter, Gamma>;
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

  /** The component whose sign mode and border color a result component takes. */
  struct Source {
    /** The component, 0 to 3 for x to w. */
    Value index;
    /** Its sign mode. */
    Value sign;
    /** A bool, true for a format of one channel. */
    Value is_single;
  };

  /** What the bytes of the texels and of the border take, the same for every component. */
  struct Lanes {
    /** 255 in byte i when component i is in the gamma sign mode, and 0 in the other bytes. */
    Value gamma;
    /** The border color, from EmitBorderBytes. */
    Value border;
    /** The bytes of the border color that are 255, from EmitBorderBytes. */
    Value full_border;
    /** The top bit of each channel in the signed sign mode, for a packed format. */
    Value signed_bits;
    /** The operand of a border tap of a packed format. */
    Value packed_border;
  };

  /**
   * Creates the blend steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit BilinearBlendCodeEmitter(Emitter& emitter) : e_(emitter) {}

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
    const Value own_index = e_.Constant(component);
    if (component == 0) {
      return {own_index, signs[0], is_single};
    }
    if (component == 1) {
      // A single channel of 24 or 32 bits or of an EXPAND format reads as x in every component.
      if (decode_class != TextureDecodeClass::kFixed24 &&
          decode_class != TextureDecodeClass::kFixed32 &&
          decode_class != TextureDecodeClass::kExpand) {
        return {own_index, signs[1], is_single};
      }
      const Value x_index = e_.Constant(0);
      const Value index = e_.Select(is_single, x_index, own_index);
      const Value sign = e_.Select(is_single, signs[0], signs[1]);
      return {index, sign, is_single};
    }
    const Value is_repeated = IsRepeated(decode_class, fields);
    const Source first = GetSource(decode_class, component - 2, fields, signs);
    const Value index = e_.Select(is_repeated, first.index, own_index);
    const Value sign = e_.Select(is_repeated, first.sign, signs[component]);
    return {index, sign, is_single};
  }

  /**
   * Emits the lanes of a fetch.
   *
   * @param decode_class The decode class of the format.
   * @param fields The fields of components x to w of the row of the format.
   * @param signs The sign modes of components x to w.
   * @param border_color The border color field of the fetch constant, 0 to 3.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
   * @return The lanes.
   */
  Lanes GetLanes(TextureDecodeClass decode_class, std::span<const ChannelField, 4> fields,
                 std::span<const Value, 4> signs, Value border_color, Value force_alpha) {
    const Value zero = e_.Constant(0);
    Value gamma = zero;
    for (u32 component = 0; component < 4; ++component) {
      const Value is_gamma = IsWith(alu::IntCompare::kEqual, signs[component], 3);
      const Value lane = e_.Constant(u32{0xFF} << (component * 8));
      const Value lane_or_zero = e_.Select(is_gamma, lane, zero);
      gamma = e_.Int(alu::IntOp::kOr, gamma, lane_or_zero);
    }
    const BorderBytes<Value> border = EmitBorderBytes(e_, border_color, force_alpha);
    if (decode_class != TextureDecodeClass::kFixedQuotient) {
      return {gamma, border.color, border.full, zero, zero};
    }
    const Value signed_bits = GetSignedBits(fields, signs);
    const Value packed_border =
        GetPackedBorder(fields, signs, border_color, force_alpha, border.color, gamma);
    return {gamma, border.color, border.full, signed_bits, packed_border};
  }

  /**
   * Emits the blend of one result component.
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
                  std::span<const Value, 4> offsets, const ChannelField& field, Value gamma_curve,
                  Value component, const Source& source, const Lanes& lanes, Value number_mode) {
    const Value is_unit_curve =
        IsWith(alu::IntCompare::kEqual, gamma_curve, static_cast<u32>(TextureGammaCurve::kUnit16));
    switch (decode_class) {
      case TextureDecodeClass::kFixed: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        const Value narrow =
            Narrow(decode_class, taps, channels, field, component, source, lanes, number_mode);
        const Value wide =
            WideFixed(taps, channels, field, is_unit_curve, component, source, lanes, number_mode);
        const Value has_wide_grid = IsWith(alu::IntCompare::kGreater, field.grid, 8);
        const Value is_wide = e_.Logical(alu::BoolOp::kOr, has_wide_grid, is_unit_curve);
        return e_.Select(is_wide, wide, narrow);
      }
      case TextureDecodeClass::kVideo: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return Narrow(decode_class, taps, channels, field, component, source, lanes, number_mode);
      }
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXT3A: {
        const std::array<Value, 4> channels = GetBlockChannels(decode_class, taps, offsets, field);
        const Value narrow =
            Narrow(decode_class, taps, channels, field, component, source, lanes, number_mode);
        const Value wide = WideByte(taps, channels, 8, component, source, lanes, number_mode);
        return e_.Select(is_unit_curve, wide, narrow);
      }
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1: {
        // The values are in 32nds of the 8 bit unit.
        const std::array<Value, 4> values = GetBlockChannels(decode_class, taps, offsets, field);
        return WideByte(taps, values, 3, component, source, lanes, number_mode);
      }
      case TextureDecodeClass::kFixed16: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return Fixed16(taps, channels, is_unit_curve, component, source, lanes, number_mode);
      }
      case TextureDecodeClass::kMPEG: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return MPEG(taps, channels, component, source, lanes, number_mode);
      }
      case TextureDecodeClass::kFixed24:
      case TextureDecodeClass::kFixed32:
        return FixedWide(decode_class, taps, offsets, field, is_unit_curve, component, source,
                         lanes, number_mode);
      case TextureDecodeClass::kExpand: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return Expand(taps, channels, source, lanes, number_mode);
      }
      case TextureDecodeClass::kFixedQuotient:
        return Packed(taps, field, component, source, lanes, number_mode);
      case TextureDecodeClass::kFloat16: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return Float16(taps, channels, is_unit_curve, component, source, lanes);
      }
      case TextureDecodeClass::kFloat32:
        return Float32(taps, field, is_unit_curve, component, source, lanes);
      case TextureDecodeClass::kDepthFloat: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return DepthFloat(taps, channels, lanes);
      }
    }
    return e_.Constant(0);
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
    const Lanes lanes = GetLanes(decode_class, fields, signs, border_color, force_alpha);
    std::array<Value, 4> result = {};
    for (u32 component = 0; component < 4; ++component) {
      std::array<Value, 4> offsets;
      for (size_t tap = 0; tap < 4; ++tap) {
        offsets[tap] = decoder.GetComponentOffset(decode_class, component, positions[tap]);
      }
      const Source source = GetSource(decode_class, component, fields, signs);
      const Value component_value = e_.Constant(component);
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

  /** True for a format of one or two channels. The class gives the count for a block format. */
  Value IsRepeated(TextureDecodeClass decode_class, std::span<const ChannelField, 4> fields) {
    switch (decode_class) {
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

  /** The operand of each tap, border_operand for a border tap. */
  std::array<Value, 4> SelectBorder(const Taps& taps, Value border_operand,
                                    std::span<const Value, 4> operands) {
    std::array<Value, 4> result;
    for (size_t tap = 0; tap < 4; ++tap) {
      result[tap] = e_.Select(taps.is_border[tap], border_operand, operands[tap]);
    }
    return result;
  }

  /** The byte blend of the words of the taps, as ByteBlendCodeEmitter or as the call of Blends. */
  Value BlendBytes(std::span<const Value, 4> words, std::span<const Value, 4> weights) {
    if constexpr (std::is_void_v<Blends>) {
      return ByteBlendCodeEmitter<Emitter>(e_).Blend(words, weights, kWeightBits);
    } else {
      return Blends(e_).Bytes(words, weights);
    }
  }

  /** The channel of a component of each tap. */
  std::array<Value, 4> GetChannels(const Taps& taps, std::span<const Value, 4> offsets,
                                   const ChannelField& field) {
    Decoder decoder(e_);
    std::array<Value, 4> channels;
    for (size_t tap = 0; tap < 4; ++tap) {
      channels[tap] = decoder.Channel(taps.texels[tap], field, offsets[tap]);
    }
    return channels;
  }

  /** The channel value of a component of each tap of a block class. */
  std::array<Value, 4> GetBlockChannels(TextureDecodeClass decode_class, const Taps& taps,
                                        std::span<const Value, 4> offsets,
                                        const ChannelField& field) {
    Decoder decoder(e_);
    std::array<Value, 4> channels;
    for (size_t tap = 0; tap < 4; ++tap) {
      channels[tap] = decoder.BlockChannel(decode_class, taps.texels[tap], field, offsets[tap]);
    }
    return channels;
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

  /** The blend of a channel of 1 to 8 bits. */
  Value Narrow(TextureDecodeClass decode_class, const Taps& taps,
               std::span<const Value, 4> channels, const ChannelField& field, Value component,
               const Source& source, const Lanes& lanes, Value number_mode) {
    BlendEmitter blends(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      operands[tap] = blends.Lane8Operand(channels[tap], field.width, source.sign, number_mode);
    }
    const Value border = GetByte(lanes.border, component);
    const Value is_full = IsWith(alu::IntCompare::kEqual, border, 255);
    const Value highest_signed = e_.Constant(127);
    const Value highest = e_.Constant(255);
    const Value middle = e_.Constant(128);
    const Value zero = e_.Constant(0);
    const Value signed_border = e_.Select(is_full, highest_signed, zero);
    const Value biased_border = e_.Select(is_full, highest, middle);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, source.sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
    const Value biased_or_border = e_.Select(is_biased, biased_border, border);
    const Value border_byte = e_.Select(is_signed, signed_border, biased_or_border);
    const Value eight = e_.Constant(8);
    const Value distance = e_.Int(alu::IntOp::kSubtract, eight, field.width);
    const Value count = With(alu::IntOp::kMin, distance, 31);
    const Value border_channel = e_.Int(alu::IntOp::kShiftRight, border_byte, count);
    const Value border_code =
        blends.Lane8Operand(border_channel, field.width, source.sign, number_mode);
    Value border_operand = e_.Select(is_gamma, border, border_code);
    if (decode_class == TextureDecodeClass::kDXT3A) {
      // The gamma sign mode of DXT3A_AS_1_1_1_1. A set bit reads as 64 and a border tap as 0.
      for (size_t tap = 0; tap < 4; ++tap) {
        const Value bit_value = With(alu::IntOp::kShiftLeft, channels[tap], 6);
        operands[tap] = e_.Select(is_gamma, bit_value, operands[tap]);
      }
      border_operand = e_.Select(is_gamma, zero, border_code);
    }
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);
    const Value value =
        blends.Lane8(selected, taps.weights, component, field.width, source.sign, number_mode);
    if (decode_class != TextureDecodeClass::kDXT3A) {
      return value;
    }
    const Value is_fraction = IsWith(alu::IntCompare::kEqual, number_mode, 0);
    const Value is_gamma_fraction = e_.Logical(alu::BoolOp::kAnd, is_gamma, is_fraction);
    return e_.Select(is_gamma_fraction, zero, value);
  }

  /**
   * The blend of the 16 bit codes of the taps, or of 256 times their linear values in the gamma
   * sign mode, by the 16 bit path.
   */
  Value Wide(const Taps& taps, std::span<const Value, 4> codes, Value border_code, Value width,
             Value component, const Source& source, Value number_mode) {
    BlendEmitter blends(e_);
    const std::array<Value, 4> selected = SelectBorder(taps, border_code, codes);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      operands[tap] = blends.Lane16Operand(selected[tap], width, source.sign, number_mode);
    }
    return blends.Lane16(operands, taps.weights, component, width, source.sign, number_mode);
  }

  /** The border code of an 8 bit value in the 16 bit path. The low byte is 0 below the value 1. */
  Value GetByteBorder(Value component, const Source& source, const Lanes& lanes) {
    const Value full = GetPair(lanes.full_border, component);
    const Value code = GetBorderCode(full, 0x8000, source, lanes);
    const Value is_highest = IsWith(alu::IntCompare::kEqual, code, 0xFFFF);
    const Value high_byte = With(alu::IntOp::kAnd, code, 0xFF00);
    const Value value = e_.Select(is_highest, code, high_byte);
    const Value color = GetPair(lanes.border, component);
    const Value linear = With(alu::IntOp::kAnd, color, 0xFF00);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    return e_.Select(is_gamma, linear, value);
  }

  /**
   * The blend of an 8 bit value, or of an interpolated value with 5 fraction bits, by the 16 bit
   * path. The gamma sign mode takes the unit curve of the 16 bits.
   *
   * @param shift The shift that moves the value to the top of 16 bits.
   */
  Value WideByte(const Taps& taps, std::span<const Value, 4> values, u32 shift, Value component,
                 const Source& source, const Lanes& lanes, Value number_mode) {
    Gamma gamma(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    std::array<Value, 4> codes;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value code = With(alu::IntOp::kShiftLeft, values[tap], shift);
      const Value unit = gamma.Unit(code);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      codes[tap] = e_.Select(is_gamma, linear, code);
    }
    const Value border = GetByteBorder(component, source, lanes);
    const Value width = e_.Constant(8);
    return Wide(taps, codes, border, width, component, source, number_mode);
  }

  /** A 16 bit code with the byte curve in the byte lanes of the gamma sign mode. */
  Value CurvePair(Value code, Value component, const Lanes& lanes) {
    const Value curved = Gamma(e_).Bytes(code);
    const Value gamma_pair = GetPair(lanes.gamma, component);
    return SelectBits(code, curved, gamma_pair);
  }

  /**
   * The blend of a channel of the AS_16_16_16_16 formats with fixed point channels, of 2, 8, 10 or
   * 11 bits, by the 16 bit path.
   */
  Value WideFixed(const Taps& taps, std::span<const Value, 4> channels, const ChannelField& field,
                  Value is_unit_curve, Value component, const Source& source, const Lanes& lanes,
                  Value number_mode) {
    Gamma gamma(e_);
    Decoder decoder(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value is_unit_gamma = e_.Logical(alu::BoolOp::kAnd, is_gamma, is_unit_curve);
    const Value sixteen = e_.Constant(16);
    const Value shift = e_.Int(alu::IntOp::kSubtract, sixteen, field.width);
    std::array<Value, 4> codes;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value code = e_.Int(alu::IntOp::kShiftLeft, channels[tap], shift);
      const Value curved = CurvePair(code, component, lanes);
      const Value unit_code = decoder.GetGammaUnit(channels[tap], field.width);
      const Value unit = gamma.Unit(unit_code);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      const Value byte_or_code = e_.Select(is_unit_curve, code, curved);
      codes[tap] = e_.Select(is_unit_gamma, linear, byte_or_code);
    }
    const Value byte_border = GetByteBorder(component, source, lanes);
    const Value full = GetPair(lanes.full_border, component);
    const Value border_code = GetBorderCode(full, 0x8000, source, lanes);
    const Value border_channel = e_.Int(alu::IntOp::kShiftRight, border_code, shift);
    const Value channel_border = e_.Int(alu::IntOp::kShiftLeft, border_channel, shift);
    const Value is_byte = IsWith(alu::IntCompare::kEqual, field.width, 8);
    const Value has_byte_border = e_.Logical(alu::BoolOp::kOr, is_byte, is_gamma);
    const Value border = e_.Select(has_byte_border, byte_border, channel_border);
    return Wide(taps, codes, border, field.width, component, source, number_mode);
  }

  /** The blend of a 16 bit fixed point channel (TextureDecodeClass::kFixed16). */
  Value Fixed16(const Taps& taps, std::span<const Value, 4> channels, Value is_unit_curve,
                Value component, const Source& source, const Lanes& lanes, Value number_mode) {
    Gamma gamma(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    std::array<Value, 4> codes;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value unit = gamma.Unit(channels[tap]);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      const Value unit_value = e_.Select(is_gamma, linear, channels[tap]);
      const Value byte_value = CurvePair(channels[tap], component, lanes);
      codes[tap] = e_.Select(is_unit_curve, unit_value, byte_value);
    }
    const Value full = GetPair(lanes.full_border, component);
    const Value border_code = GetBorderCode(full, 0x8000, source, lanes);
    const Value color = GetPair(lanes.border, component);
    const Value border = e_.Select(is_gamma, color, border_code);
    const Value width = e_.Constant(16);
    return Wide(taps, codes, border, width, component, source, number_mode);
  }

  /**
   * The blend of a channel of the MPEG formats (TextureDecodeClass::kMPEG). With a component in
   * the gamma sign mode every component reads the bytes of
   * TextureVideoCodeEmitter::GammaBytesMPEG in place of the clamped channel. A border tap reads the
   * value 0 in the signed, the unsigned and the biased sign mode.
   */
  Value MPEG(const Taps& taps, std::span<const Value, 4> channels, Value component,
             const Source& source, const Lanes& lanes, Value number_mode) {
    TextureVideoCodeEmitter<Emitter> video(e_);
    const Value has_gamma = IsWith(alu::IntCompare::kNotEqual, lanes.gamma, 0);
    std::array<Value, 4> codes;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value clamped = video.ClampMPEG(channels[tap]);
      const Value bytes = video.GammaBytesMPEG(channels[tap]);
      codes[tap] = e_.Select(has_gamma, bytes, clamped);
    }
    const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value middle = e_.Constant(0x8000);
    const Value zero = e_.Constant(0);
    const Value code_border = e_.Select(is_biased, middle, zero);
    const Value color = GetPair(lanes.border, component);
    const Value border = e_.Select(is_gamma, color, code_border);
    const Value width = e_.Constant(16);
    return Wide(taps, codes, border, width, component, source, number_mode);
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

  /** The blend of a fixed point channel of 24 or 32 bits. */
  Value FixedWide(TextureDecodeClass decode_class, const Taps& taps,
                  std::span<const Value, 4> offsets, const ChannelField& field, Value is_unit_curve,
                  Value component, const Source& source, const Lanes& lanes, Value number_mode) {
    Decoder decoder(e_);
    const u32 width = decode_class == TextureDecodeClass::kFixed32 ? 32 : 24;
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      Value code;
      if (width == 32) {
        code = decoder.Word(taps.texels[tap], field.word);
      } else {
        const Value channel = decoder.Channel(taps.texels[tap], field, offsets[tap]);
        code = With(alu::IntOp::kShiftLeft, channel, 8);
      }
      operands[tap] = CurveWord(code, is_unit_curve, component, lanes);
    }
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value border_code = GetBorderCode(lanes.full_border, UINT32_C(0x80000000), source, lanes);
    const Value border = e_.Select(is_gamma, lanes.border, border_code);
    const std::array<Value, 4> selected = SelectBorder(taps, border, operands);
    const Value width_value = e_.Constant(width);
    const Value integer_bits = e_.Constant(32 - width);
    return BlendEmitter(e_).Lane32(selected, taps.weights, width_value, source.sign, integer_bits,
                                   number_mode);
  }

  /**
   * The blend of a float16 channel of an EXPAND format as its 32 bit fixed point value. A border
   * tap reads 1 when every byte lane is 255, and else 0.
   */
  Value Expand(const Taps& taps, std::span<const Value, 4> channels, const Source& source,
               const Lanes& lanes, Value number_mode) {
    Decoder decoder(e_);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      operands[tap] = decoder.ExpandToFixed(channels[tap]);
    }
    const Value is_full = IsWith(alu::IntCompare::kEqual, lanes.full_border, UINT32_C(0xFFFFFFFF));
    const Value unit = e_.Constant(0x10000);
    const Value zero = e_.Constant(0);
    const Value value = e_.Select(is_full, unit, zero);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, source.sign, 2);
    const Value middle = e_.Constant(UINT32_C(0x80000000));
    const Value bias = e_.Select(is_biased, middle, zero);
    const Value border = e_.Int(alu::IntOp::kXor, value, bias);
    const std::array<Value, 4> selected = SelectBorder(taps, border, operands);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    const Value sign = e_.Select(is_gamma, zero, source.sign);
    const Value width = e_.Constant(32);
    const Value integer_bits = e_.Constant(16);
    return BlendEmitter(e_).Lane32(selected, taps.weights, width, sign, integer_bits, number_mode);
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

  /**
   * The blend of a channel of 2_10_10_10, 10_11_11 or 11_11_10
   * (TextureDecodeClass::kFixedQuotient).
   */
  Value Packed(const Taps& taps, const ChannelField& field, Value component, const Source& source,
               const Lanes& lanes, Value number_mode) {
    Gamma gamma(e_);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value word = taps.texels[tap][0];
      const Value bytes = gamma.Bytes(word);
      const Value curved = SelectBits(word, bytes, lanes.gamma);
      operands[tap] = e_.Int(alu::IntOp::kXor, curved, lanes.signed_bits);
    }
    const Value lane = With(alu::IntOp::kShiftRight, field.offset, 3);
    const Value border = GetByte(lanes.border, component);
    std::array<Value, 4> bytes;
    for (size_t tap = 0; tap < 4; ++tap) {
      bytes[tap] = GetByte(operands[tap], lane);
    }
    const std::array<Value, 4> selected_bytes = SelectBorder(taps, border, bytes);
    const Value linear = PackedGamma(taps, selected_bytes, lane, field.width, number_mode);

    const std::array<Value, 4> selected = SelectBorder(taps, lanes.packed_border, operands);
    const Value blended = BlendBytes(selected, taps.weights);
    const Value code = PackedCode(blended, field, source.sign, number_mode);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, lanes.gamma, UINT32_C(0xFFFFFFFF));
    return e_.Select(is_gamma, linear, code);
  }

  /**
   * The result of a channel of a packed format with every component in the gamma sign mode. The
   * linear value blends by the rule of Lane8, and the number of its highest bits as many as the
   * channel has gives the fraction, cut toward zero.
   *
   * @param bytes The linear value of each tap in 255ths.
   * @param lane The byte of the texel that the component reads.
   */
  Value PackedGamma(const Taps& taps, std::span<const Value, 4> bytes, Value lane, Value width,
                    Value number_mode) {
    Decoder decoder(e_);
    const Value sum = BlendEmitter(e_).Sum(bytes, taps.weights);
    const Value is_x = IsWith(alu::IntCompare::kEqual, lane, 0);
    const Value x_bits = e_.Constant(4);
    const Value other_bits = e_.Constant(8);
    const Value lane_bits = e_.Select(is_x, x_bits, other_bits);
    const Value weight_bits = e_.Constant(kWeightBits);
    const Value cut = e_.Int(alu::IntOp::kSubtract, weight_bits, lane_bits);
    const Value blend = e_.Int(alu::IntOp::kShiftRight, sum, cut);
    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value integer_base = e_.Int(alu::IntOp::kSubtract, unit_base, lane_bits);
    const Value integer = decoder.Truncate(blend, integer_base);
    const Value blend_width = With(alu::IntOp::kAdd, lane_bits, 8);
    const Value past_channel = e_.Int(alu::IntOp::kSubtract, blend_width, width);
    const Value number = e_.Int(alu::IntOp::kShiftRight, blend, past_channel);
    const Value zero = e_.Constant(0);
    const Value fraction = decoder.FixedQuotient(number, width, zero, zero);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    return e_.Select(is_integer, integer, fraction);
  }

  /**
   * The point decode of a channel of the blended word of a packed format. In the gamma sign mode
   * the channel is a linear value with the bits past the eighth as its fraction.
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
    const Value wide_width = With(alu::IntOp::kMax, field.width, 8);
    const Value fraction_bits = With(alu::IntOp::kSubtract, wide_width, 8);
    const Value unit_base = e_.Constant(kUnitExponentBase);
    const Value linear_base = e_.Int(alu::IntOp::kSubtract, unit_base, fraction_bits);
    const Value linear = decoder.Truncate(code, linear_base);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, sign, 3);
    const Value is_integer = IsWith(alu::IntCompare::kNotEqual, number_mode, 0);
    const Value is_gamma_integer = e_.Logical(alu::BoolOp::kAnd, is_gamma, is_integer);
    return e_.Select(is_gamma_integer, linear, value);
  }

  /** The byte blend of a float16 channel, then its decode. */
  Value Float16(const Taps& taps, std::span<const Value, 4> channels, Value is_unit_curve,
                Value component, const Source& source, const Lanes& lanes) {
    Gamma gamma(e_);
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value unit = gamma.Unit(channels[tap]);
      const Value linear = With(alu::IntOp::kShiftLeft, unit, 4);
      const Value unit_value = e_.Select(is_gamma, linear, channels[tap]);
      const Value byte_value = CurvePair(channels[tap], component, lanes);
      operands[tap] = e_.Select(is_unit_curve, unit_value, byte_value);
    }
    const Value full = GetPair(lanes.full_border, component);
    const Value one_or_zero = With(alu::IntOp::kAnd, full, 0x3C00);
    const Value color = GetPair(lanes.border, component);
    const Value border = e_.Select(is_gamma, color, one_or_zero);
    const std::array<Value, 4> selected = SelectBorder(taps, border, operands);
    const Value blended = BlendBytes(selected, taps.weights);
    return float16::DecodeCodeEmitter(e_).Decode(blended);
  }

  /** The byte blend of a float32 channel. */
  Value Float32(const Taps& taps, const ChannelField& field, Value is_unit_curve, Value component,
                const Source& source, const Lanes& lanes) {
    Decoder decoder(e_);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value word = decoder.Word(taps.texels[tap], field.word);
      operands[tap] = CurveWord(word, is_unit_curve, component, lanes);
    }
    const Value one_or_zero = With(alu::IntOp::kAnd, lanes.full_border, UINT32_C(0x3F800000));
    const Value is_gamma = IsWith(alu::IntCompare::kEqual, source.sign, 3);
    // The border of a single channel reads as a float in the gamma sign mode too.
    const Value color_or_float = e_.Select(source.is_single, one_or_zero, lanes.border);
    const Value border = e_.Select(is_gamma, color_or_float, one_or_zero);
    const std::array<Value, 4> selected = SelectBorder(taps, border, operands);
    return BlendBytes(selected, taps.weights);
  }

  /** The byte blend of the 24 bit float of 24_8_FLOAT, then its decode. */
  Value DepthFloat(const Taps& taps, std::span<const Value, 4> channels, const Lanes& lanes) {
    Gamma gamma(e_);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value word = With(alu::IntOp::kShiftLeft, channels[tap], 8);
      const Value bytes = gamma.Bytes(word);
      operands[tap] = SelectBits(word, bytes, lanes.gamma);
    }
    const Value border = With(alu::IntOp::kAnd, lanes.full_border, UINT32_C(0xF0000000));
    const std::array<Value, 4> selected = SelectBorder(taps, border, operands);
    const Value blended = BlendBytes(selected, taps.weights);
    const Value channel = With(alu::IntOp::kShiftRight, blended, 8);
    return Decoder(e_).DepthFloat(channel);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
