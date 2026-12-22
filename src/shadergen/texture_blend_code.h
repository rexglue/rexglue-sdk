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
 * Each tap gives an operand for each component, the blend of the operands takes the weights of
 * the taps, and the result of the blend converts to the component. The rule of a component
 * follows from the decode class, the channel width, the sign mode and the gamma curve:
 * - 8 bit channels, channels of 1 bit in fraction number mode, the channels of the video formats
 * and the 8 bit values of DXT1, DXT2_3, DXT4_5 and DXT3A take the 8 bit lane rule of
 * Blend8CodeEmitter, and so do the channels of 1 to 8 bits in the gamma sign mode with the byte
 * curve. A channel of 1 bit reads as 0 or 255, and a channel of 2 to 7 bits in the gamma sign mode
 * as its bits repeated to a byte. In the gamma sign mode the operand is the linear value of the 8
 * bit curve. Each texel of a video format gives its own Cr, Y and Cb.
 * - 16 bit fixed point channels in the unsigned and the gamma sign mode, and
 *   8_8_8_8_AS_16_16_16_16 in the gamma sign mode, take the rules of Split16CodeEmitter.
 * - 2_10_10_10 and its layouts in the gamma sign mode blend the linear value of the 8 bit curve of
 *   a byte of each tap.
 * - 16_FLOAT, 32_FLOAT, the EXPAND formats and 24_8_FLOAT blend each byte of the stored channel,
 *   then the point decode of the class reads the blended bits. In the gamma sign mode the curve
 *   applies to the stored bits of each tap first. The gamma sign mode of the 24 and 32 bit fixed
 *   point formats and of the MPEG formats takes the same order.
 * - The other channels blend their codes with CodeBlendCodeEmitter, then the point decode of the
 *   class reads the blended code. The code of a signed channel has its top bit flipped before the
 *   blend and after it. The other kFixed channels in the gamma sign mode blend the fraction of the
 *   point decode of each tap, and the interpolated values of DXN, DXT5A and CTX1 their value in
 *   32nds.
 *
 * A border tap takes an operand made from the border color C in 255ths:
 * - C for the 8 bit lane rule, C >> 1 in the signed and the biased sign mode;
 * - 256 C for the operand 256 L of the 16 bit gamma rule;
 * - C in place of the linear value k of the gamma sign mode of 2_10_10_10 and its layouts;
 * - the float32 bits of the unsigned fraction of C for 32_FLOAT, its half bits for 16_FLOAT and
 *   the EXPAND formats, and its 24 bit float for 24_8_FLOAT;
 * - for a code, the bits of C repeated to the width of the channel, or the code of half that
 *   value with the top bit flipped in the signed and the biased sign mode.
 *
 * The console results of the unsigned 8 bit lanes of 8_8_8_8, the video formats, 16_16,
 * 16_16_16_16, 16_16_FLOAT, 16_16_16_16_FLOAT and 32_FLOAT, and of the gamma sign mode of 8,
 * 8_8_8_8, 2_10_10_10, 16, 16_16, 16_16_16_16 and 8_8_8_8_AS_16_16_16_16 are in the evidence pack.
 * The signed and the biased 8 bit lanes were measured and are not in the evidence pack. The other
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
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return Fixed(taps, channels, field, component, border, sign, number_mode, flags, false);
      }
      case TextureDecodeClass::kFixedQuotient: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return FixedQuotient(taps, channels, field, w_width, border, sign, number_mode, flags);
      }
      case TextureDecodeClass::kFixed16: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return Fixed16(taps, channels, component, border, sign, number_mode, flags);
      }
      case TextureDecodeClass::kFixed24:
      case TextureDecodeClass::kFixed32:
        return FixedWide(decode_class, taps, offsets, field, border, sign, number_mode, flags);
      case TextureDecodeClass::kMPEG: {
        const std::array<Value, 4> channels = GetChannels(taps, offsets, field);
        return MPEG(taps, channels, component, border, sign, number_mode, flags);
      }
      case TextureDecodeClass::kDXT1:
      case TextureDecodeClass::kDXT3:
      case TextureDecodeClass::kDXT5:
      case TextureDecodeClass::kDXT3A: {
        const std::array<Value, 4> channels = GetBlockChannels(decode_class, taps, offsets, field);
        return Fixed(taps, channels, field, component, border, sign, number_mode, flags, true);
      }
      case TextureDecodeClass::kDXN:
      case TextureDecodeClass::kDXT5A:
      case TextureDecodeClass::kCTX1: {
        const std::array<Value, 4> values = GetBlockChannels(decode_class, taps, offsets, field);
        return Interpolated(taps, values, border, sign, number_mode, flags);
      }
      case TextureDecodeClass::kExpand:
      case TextureDecodeClass::kFloat16:
      case TextureDecodeClass::kFloat32:
      case TextureDecodeClass::kDepthFloat:
        return Float(decode_class, taps, offsets, field, border, sign, number_mode, flags);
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
  /** The fraction bits that V of the 16 bit gamma rule keeps, in 255ths. */
  static constexpr u32 kGammaLaneBits = 9;
  /** The fraction bits of V of the 16 bit gamma rule in the units of the operand 256 L. */
  static constexpr u32 kGammaCodeBits = kGammaLaneBits - 8;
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

  Value BlendSplit(std::span<const Value, 4> operands, std::span<const Value, 4> weights,
                   Value high_bits, Value lane_bits) {
    if constexpr (std::is_void_v<Blends>) {
      return Split16CodeEmitter<Emitter>(e_).Blend(operands, weights, kWeightBits, high_bits,
                                                   lane_bits);
    } else {
      return Blends(e_).Split16(operands, weights, high_bits, lane_bits);
    }
  }

  Value BlendCode(std::span<const Value, 4> codes, std::span<const Value, 4> weights) {
    if constexpr (std::is_void_v<Blends>) {
      return CodeBlendCodeEmitter<Emitter>(e_).Blend(codes, weights, kWeightBits);
    } else {
      return Blends(e_).Code(codes, weights);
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

  /** The fraction bits of the 8 bit lane rule, 4 in component x and 8 in the others. */
  Value GetLaneFractionBits(Value component) {
    const Value is_x = IsWith(alu::IntCompare::kEqual, component, 0);
    const Value x_bits = e_.Constant(4);
    const Value other_bits = e_.Constant(8);
    return e_.Select(is_x, x_bits, other_bits);
  }

  /** The fraction bits of the high blend of 16 bit channels, 8 in x and z and 11 in y and w. */
  Value GetHighBits(Value component) {
    const Value odd = With(alu::IntOp::kAnd, component, 1);
    const Value is_odd = IsWith(alu::IntCompare::kNotEqual, odd, 0);
    const Value odd_bits = e_.Constant(11);
    const Value even_bits = e_.Constant(8);
    return e_.Select(is_odd, odd_bits, even_bits);
  }

  /** The value of the highest bit of a channel of 1 to 32 bits. */
  Value GetTopBit(Value width) {
    const Value width_less_one = With(alu::IntOp::kSubtract, width, 1);
    const Value count = With(alu::IntOp::kMin, width_less_one, 31);
    const Value one = e_.Constant(1);
    return e_.Int(alu::IntOp::kShiftLeft, one, count);
  }

  /**
   * The operand of a code for CodeBlendCodeEmitter, the code with its top bit flipped in the
   * signed sign mode, which orders the values of the codes as unsigned numbers. The same steps
   * turn a blended operand back into a code.
   */
  Value GetCodeOperand(Value code, Value top, Value is_signed) {
    const Value flipped = e_.Int(alu::IntOp::kXor, code, top);
    return e_.Select(is_signed, flipped, code);
  }

  /**
   * The operand of a border tap for CodeBlendCodeEmitter. The bits of the border color repeat to
   * the width of the channel. In the signed and the biased sign mode the code is the one of the
   * positive value with the top bit flipped.
   */
  Value GetCodeBorder(Value border, Value width, Value top, Value has_sign) {
    const Value byte_ones = e_.Constant(0x01010101);
    const Value repeated = e_.MultiplyLow(border, byte_ones);
    const Value thirty_two = e_.Constant(32);
    const Value shift_distance = e_.Int(alu::IntOp::kSubtract, thirty_two, width);
    const Value shift = With(alu::IntOp::kMin, shift_distance, 31);
    const Value code = e_.Int(alu::IntOp::kShiftRight, repeated, shift);
    const Value half = With(alu::IntOp::kShiftRight, code, 1);
    const Value signed_code = e_.Int(alu::IntOp::kAdd, top, half);
    return e_.Select(has_sign, signed_code, code);
  }

  /** The 8 bit rule, as TexelDecodeCodeEmitter::Fixed or as the call of Rules. */
  Value FixedRule(Value channel, Value width, Value grid, Value sign, Value number_mode) {
    if constexpr (std::is_void_v<Rules>) {
      return Decoder(e_).Fixed(channel, width, grid, sign, number_mode);
    } else {
      return Rules(e_).Fixed(channel, width, grid, sign, number_mode);
    }
  }

  /** The 32nds rule, as TexelDecodeCodeEmitter::Interpolated or as the call of Rules. */
  Value InterpolatedRule(Value value, Value sign, Value number_mode) {
    if constexpr (std::is_void_v<Rules>) {
      return Decoder(e_).Interpolated(value, sign, number_mode);
    } else {
      return Rules(e_).Interpolated(value, sign, number_mode);
    }
  }

  /**
   * The rules of a kFixed channel, of the video formats and of the 8 bit values of the DXT
   * formats.
   * - The 8 bit lane rule for channels of 8 bits, channels of 1 bit in fraction number mode, and
   *   channels of 1 to 8 bits in the gamma sign mode with the byte curve. The operand of a tap is
   * its byte, the linear value of the byte in the gamma sign mode, or the value of the byte under
   * the signed or the biased sign mode.
   * - 8_8_8_8_AS_16_16_16_16 in the gamma sign mode, with the unit curve, takes the 16 bit gamma
   *   rule of Split16CodeEmitter. The operand of a tap is 256 L of the unit curve of the byte at
   *   the top of 16 bits, and the result converts as the point decode does on load.
   * - The other channels in the gamma sign mode blend the fraction F of the point decode of each
   *   tap with CodeBlendCodeEmitter, then convert as the point decode does on load.
   * - The other channels in the other sign modes blend their codes with CodeBlendCodeEmitter,
   *   a signed code with its top bit flipped before the blend and after it, then the point decode
   *   reads the code.
   * - The DXT formats in the gamma sign mode with the unit curve blend the value in 32nds of the
   *   unit curve of each tap, then the 32nds rule reads it.
   *
   * @param is_block True for the DXT formats.
   */
  Value Fixed(const Taps& taps, std::span<const Value, 4> channels, const ChannelField& field,
              Value component, Value border, Value sign, Value number_mode,
              const Decoder::GammaFlags& flags, bool is_block) {
    Decoder decoder(e_);
    Gamma gamma(e_);
    const Value width = field.width;
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value is_byte_curve_gamma =
        e_.Logical(alu::BoolOp::kAnd, flags.has_gamma, flags.is_byte_curve);
    const Value is_narrow = IsWith(alu::IntCompare::kLess, width, 9);
    const Value is_byte_gamma = e_.Logical(alu::BoolOp::kAnd, is_byte_curve_gamma, is_narrow);
    const Value is_byte_width = IsWith(alu::IntCompare::kEqual, width, 8);
    // A channel of 1 bit reads as a byte in fraction number mode, and as its bit in integer number
    // mode.
    const Value is_one_bit = IsWith(alu::IntCompare::kEqual, width, 1);
    const Value is_fraction = IsWith(alu::IntCompare::kEqual, number_mode, 0);
    const Value is_one_bit_fraction = e_.Logical(alu::BoolOp::kAnd, is_one_bit, is_fraction);
    const Value is_lane_width = e_.Logical(alu::BoolOp::kOr, is_byte_width, is_one_bit_fraction);
    const Value is_lane = e_.Select(flags.has_gamma, is_byte_gamma, is_lane_width);
    const Value is_unit_gamma = e_.Logical(alu::BoolOp::kAnd, flags.has_gamma, flags.is_unit_curve);
    const Value is_wide_gamma = e_.Logical(alu::BoolOp::kAnd, is_unit_gamma, is_byte_width);
    const Value top = GetTopBit(width);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value byte = ExpandByte(channels[tap], width);
      const Value linear = gamma.Byte(byte);
      const Value flipped = With(alu::IntOp::kXor, byte, 0x80);
      const Value signed_value = With(alu::IntOp::kSubtract, flipped, 0x80);
      const Value biased_value = With(alu::IntOp::kSubtract, byte, 0x80);
      const Value biased_or_byte = e_.Select(is_biased, biased_value, byte);
      const Value by_sign = e_.Select(is_signed, signed_value, biased_or_byte);
      const Value lane_operand = e_.Select(is_byte_gamma, linear, by_sign);
      const Value unit = With(alu::IntOp::kShiftLeft, channels[tap], 8);
      const Value unit_linear = gamma.Unit(unit);
      const Value code = GetCodeOperand(channels[tap], top, is_signed);
      Value other_operand;
      if (is_block) {
        const Value value = With(alu::IntOp::kShiftLeft, unit_linear, 1);
        other_operand = e_.Select(flags.has_gamma, value, code);
      } else {
        const Value wide_operand = With(alu::IntOp::kShiftLeft, unit_linear, 4);
        const Value number = decoder.GammaWideNumber(channels[tap], width, flags.is_unit_curve);
        const Value number_or_code = e_.Select(flags.has_gamma, number, code);
        other_operand = e_.Select(is_wide_gamma, wide_operand, number_or_code);
      }
      operands[tap] = e_.Select(is_lane, lane_operand, other_operand);
    }
    const Value half_border = With(alu::IntOp::kShiftRight, border, 1);
    const Value lane_border = e_.Select(has_sign, half_border, border);
    const Value code_border = GetCodeBorder(border, width, top, has_sign);
    Value other_border;
    if (is_block) {
      const Value value_border = With(alu::IntOp::kShiftLeft, border, 5);
      other_border = e_.Select(flags.has_gamma, value_border, code_border);
    } else {
      const Value wide_border = With(alu::IntOp::kShiftLeft, border, 8);
      const Value number_border = GetBorderFraction(border);
      const Value number_or_code = e_.Select(flags.has_gamma, number_border, code_border);
      other_border = e_.Select(is_wide_gamma, wide_border, number_or_code);
    }
    const Value border_operand = e_.Select(is_lane, lane_border, other_border);
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);

    const Value fraction_bits = GetLaneFractionBits(component);
    const Value lane = BlendLane(selected, taps.weights, fraction_bits, sign, number_mode);
    const Value code_blend = BlendCode(selected, taps.weights);
    const Value code = GetCodeOperand(code_blend, top, is_signed);
    const Value fixed = FixedRule(code, width, field.grid, sign, number_mode);
    if (is_block) {
      // The blend of values in 32nds stays at most 8160. The limit keeps the steps of the other
      // rules in range.
      const Value value_blend = With(alu::IntOp::kMin, code_blend, 8160);
      const Value zero = e_.Constant(0);
      const Value interpolated = InterpolatedRule(value_blend, zero, number_mode);
      const Value interpolated_or_fixed = e_.Select(flags.has_gamma, interpolated, fixed);
      return e_.Select(is_lane, lane, interpolated_or_fixed);
    }
    const Value high_bits = GetHighBits(component);
    const Value gamma_lane_bits = e_.Constant(kGammaCodeBits);
    const Value wide_blend = BlendSplit(selected, taps.weights, high_bits, gamma_lane_bits);
    const Value wide_number = Split16CodeEmitter<Emitter>(e_).ConvertGamma(wide_blend);
    const Value wide = decoder.WideFraction(wide_number, flags.is_integer);
    // The blend of fractions in 65536ths stays at most 65536. The limit keeps the steps of the
    // other rules in range.
    const Value number_blend = With(alu::IntOp::kMin, code_blend, 65536);
    const Value number = decoder.WideFraction(number_blend, flags.is_integer);
    const Value number_or_fixed = e_.Select(flags.has_gamma, number, fixed);
    const Value other = e_.Select(is_wide_gamma, wide, number_or_fixed);
    return e_.Select(is_lane, lane, other);
  }

  /**
   * The rules of a 16 bit fixed point channel (TextureDecodeClass::kFixed16). The unsigned sign
   * mode takes the 16 bit rule of Split16CodeEmitter. The gamma sign mode takes its 16 bit gamma
   * rule, with the operand 256 L of a tap from the byte curve of each byte or from the unit curve.
   * Integer number mode of both reads V. The signed and the biased sign mode blend the codes with
   * CodeBlendCodeEmitter, then the point decode reads the code.
   */
  Value Fixed16(const Taps& taps, std::span<const Value, 4> channels, Value component, Value border,
                Value sign, Value number_mode, const Decoder::GammaFlags& flags) {
    Gamma gamma(e_);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value top = e_.Constant(0x8000);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value high_code = With(alu::IntOp::kShiftRight, channels[tap], 8);
      const Value high = gamma.Byte(high_code);
      const Value low_code = With(alu::IntOp::kAnd, channels[tap], 0xFF);
      const Value low = gamma.Byte(low_code);
      const Value high_placed = With(alu::IntOp::kShiftLeft, high, 8);
      const Value byte_linear = e_.Int(alu::IntOp::kOr, high_placed, low);
      const Value unit = gamma.Unit(channels[tap]);
      const Value unit_linear = With(alu::IntOp::kShiftLeft, unit, 4);
      const Value linear = e_.Select(flags.is_unit_curve, unit_linear, byte_linear);
      const Value code = GetCodeOperand(channels[tap], top, is_signed);
      operands[tap] = e_.Select(flags.has_gamma, linear, code);
    }
    const Value gamma_border = With(alu::IntOp::kShiftLeft, border, 8);
    const Value width = e_.Constant(16);
    const Value code_border = GetCodeBorder(border, width, top, has_sign);
    const Value border_operand = e_.Select(flags.has_gamma, gamma_border, code_border);
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);

    const Value high_bits = GetHighBits(component);
    const Value odd = With(alu::IntOp::kAnd, component, 1);
    const Value is_odd = IsWith(alu::IntCompare::kNotEqual, odd, 0);
    const Value odd_bits = e_.Constant(8);
    const Value even_bits = e_.Constant(4);
    const Value unsigned_bits = e_.Select(is_odd, odd_bits, even_bits);
    const Value gamma_bits = e_.Constant(kGammaCodeBits);
    const Value lane_bits = e_.Select(flags.has_gamma, gamma_bits, unsigned_bits);
    const Value blend = BlendSplit(selected, taps.weights, high_bits, lane_bits);
    Split16CodeEmitter<Emitter> split(e_);
    const Value fraction = split.Convert(blend, lane_bits);
    // In the gamma sign mode V reads in 255ths, 2^8 times the unit of the blend of 256 L.
    const Value gamma_integer_bits = e_.Constant(kGammaLaneBits);
    const Value integer_bits = e_.Select(flags.has_gamma, gamma_integer_bits, lane_bits);
    const Value integer = split.ConvertInteger(blend, integer_bits);
    const Value gamma_number = split.ConvertGamma(blend);
    const Value fraction_base = e_.Constant(kUnitExponentBase - 16);
    const Value gamma_fraction = Decoder(e_).Truncate(gamma_number, fraction_base);
    const Value any_fraction = e_.Select(flags.has_gamma, gamma_fraction, fraction);
    const Value split_value = e_.Select(flags.is_integer, integer, any_fraction);
    const Value code_blend = BlendCode(selected, taps.weights);
    const Value code = GetCodeOperand(code_blend, top, is_signed);
    const Value fixed = Decoder(e_).FixedWide(code, 16, sign, number_mode);
    return e_.Select(has_sign, fixed, split_value);
  }

  /**
   * The rules of a fixed point channel of 2, 10 or 11 bits with no rounding grid
   * (TextureDecodeClass::kFixedQuotient). The other sign modes blend the codes with
   * CodeBlendCodeEmitter, then the point decode reads the code. In the gamma sign mode the
   * operand of a tap is the
   * linear value k of the 8 bit curve of the byte that holds the lowest bit of the field, and the
   * blend B of k converts as the point decode converts k.
   * - 2_10_10_10: floor(4 B) / 1023 in the 10 bit fields and floor(B / 64) / 3 in the 2 bit
   *   field, cut toward zero.
   * - The other layouts: floor(B 2^(n - 8)) / (2^n - 1) rounded to nearest.
   * - Integer number mode: floor(B).
   */
  Value FixedQuotient(const Taps& taps, std::span<const Value, 4> channels,
                      const ChannelField& field, Value w_width, Value border, Value sign,
                      Value number_mode, const Decoder::GammaFlags& flags) {
    Decoder decoder(e_);
    Gamma gamma(e_);
    // The operand carries the bits below the binary point that the conversion reads: 2 for the
    // 10 bit fields of 2_10_10_10, none for its 2 bit field, n - 8 for the other layouts.
    const Value is_byte_layout = IsWith(alu::IntCompare::kEqual, w_width, 2);
    const Value is_two_bits = IsWith(alu::IntCompare::kEqual, field.width, 2);
    const Value zero = e_.Constant(0);
    const Value two = e_.Constant(2);
    const Value byte_shift = e_.Select(is_two_bits, zero, two);
    const Value width_less_eight = With(alu::IntOp::kSubtract, field.width, 8);
    const Value field_shift = With(alu::IntOp::kMin, width_less_eight, 31);
    const Value shift = e_.Select(is_byte_layout, byte_shift, field_shift);
    const Value byte_index = With(alu::IntOp::kShiftRight, field.offset, 3);
    const Value byte_offset = With(alu::IntOp::kShiftLeft, byte_index, 3);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value top = GetTopBit(field.width);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value word = decoder.Word(taps.texels[tap], field.word);
      const Value at_0 = e_.Int(alu::IntOp::kShiftRight, word, byte_offset);
      const Value byte = With(alu::IntOp::kAnd, at_0, 0xFF);
      const Value linear = gamma.Byte(byte);
      const Value scaled = e_.Int(alu::IntOp::kShiftLeft, linear, shift);
      const Value code = GetCodeOperand(channels[tap], top, is_signed);
      operands[tap] = e_.Select(flags.has_gamma, scaled, code);
    }
    const Value gamma_border = e_.Int(alu::IntOp::kShiftLeft, border, shift);
    const Value code_border = GetCodeBorder(border, field.width, top, has_sign);
    const Value border_operand = e_.Select(flags.has_gamma, gamma_border, code_border);
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);
    const Value blend = BlendCode(selected, taps.weights);

    const Value whole_number = e_.Int(alu::IntOp::kShiftRight, blend, shift);
    const Value integer_base = e_.Constant(kUnitExponentBase);
    const Value whole = decoder.Truncate(whole_number, integer_base);
    const Value two_bit_number = With(alu::IntOp::kShiftRight, blend, 6);
    const Value two_bit_scale = e_.Constant(341);
    const Value two_bit_dividend = e_.MultiplyLow(two_bit_number, two_bit_scale);
    const Value dividend = e_.Select(is_two_bits, two_bit_dividend, blend);
    const Value divisor = e_.Constant(1023);
    const Value period = e_.Constant(10);
    const Value truncated = decoder.Quotient(dividend, divisor, period, false);
    const Value nearest = decoder.QuotientNearest(blend, field.width);
    const Value fraction = e_.Select(is_byte_layout, truncated, nearest);
    const Value gamma_value = e_.Select(flags.is_integer, whole, fraction);
    const Value code = GetCodeOperand(blend, top, is_signed);
    const Value fixed = decoder.FixedQuotient(code, field.width, sign, number_mode);
    return e_.Select(flags.has_gamma, gamma_value, fixed);
  }

  /**
   * The rules of a fixed point channel of 24 or 32 bits (TextureDecodeClass::kFixed24 and
   * kFixed32). The codes blend with CodeBlendCodeEmitter, then the point decode reads the code. In
   * the gamma sign mode the curve of the point decode takes the channel at the top of the word of
   * each tap, the curved words blend byte by byte, and the gamma rule of the point decode reads
   * the blended word.
   */
  Value FixedWide(TextureDecodeClass decode_class, const Taps& taps,
                  std::span<const Value, 4> offsets, const ChannelField& field, Value border,
                  Value sign, Value number_mode, const Decoder::GammaFlags& flags) {
    Decoder decoder(e_);
    Gamma gamma(e_);
    const bool is_32 = decode_class == TextureDecodeClass::kFixed32;
    const u32 width = is_32 ? 32 : 24;
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value top = e_.Constant(u32{1} << (width - 1));
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value channel = is_32 ? decoder.Word(taps.texels[tap], field.word)
                                  : decoder.Channel(taps.texels[tap], field, offsets[tap]);
      const Value word = is_32 ? channel : With(alu::IntOp::kShiftLeft, channel, 8);
      const Value bytes = gamma.Bytes(word);
      const Value units = gamma.Units(word);
      const Value curved = e_.Select(flags.is_unit_curve, units, bytes);
      const Value code = GetCodeOperand(channel, top, is_signed);
      operands[tap] = e_.Select(flags.has_gamma, curved, code);
    }
    const Value byte_ones = e_.Constant(0x01010100);
    const Value gamma_border = e_.MultiplyLow(border, byte_ones);
    const Value width_value = e_.Constant(width);
    const Value code_border = GetCodeBorder(border, width_value, top, has_sign);
    const Value border_operand = e_.Select(flags.has_gamma, gamma_border, code_border);
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);
    const Value code_blend = BlendCode(selected, taps.weights);
    const Value byte_blend = BlendBytes(selected, taps.weights);
    const Value code = GetCodeOperand(code_blend, top, is_signed);
    const Value fixed = decoder.FixedWide(code, width, sign, number_mode);
    const Value curved = decoder.WideLinear(byte_blend, flags.is_integer);
    return e_.Select(flags.has_gamma, curved, fixed);
  }

  /**
   * The rules of a channel of the MPEG formats (TextureDecodeClass::kMPEG). Each tap clamps its
   * channel first. The unsigned sign mode takes the 16 bit rule of Split16CodeEmitter, and the
   * signed and the biased sign mode blend the codes with CodeBlendCodeEmitter. In the gamma sign
   * mode the bytes of TextureVideoCodeEmitter::GammaBytesMPEG of each tap blend byte by byte, then
   * the 16 bit rule of the byte curve reads them.
   */
  Value MPEG(const Taps& taps, std::span<const Value, 4> channels, Value component, Value border,
             Value sign, Value number_mode, const Decoder::GammaFlags& flags) {
    Decoder decoder(e_);
    TextureVideoCodeEmitter<Emitter> video(e_);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value top = e_.Constant(0x8000);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value clamped = video.ClampMPEG(channels[tap]);
      const Value bytes = video.GammaBytesMPEG(channels[tap]);
      const Value code = GetCodeOperand(clamped, top, is_signed);
      operands[tap] = e_.Select(flags.is_gamma_sign, bytes, code);
    }
    const Value width = e_.Constant(16);
    const Value code_border = GetCodeBorder(border, width, top, has_sign);
    const std::array<Value, 4> selected = SelectBorder(taps, code_border, operands);

    const Value high_bits = GetHighBits(component);
    const Value odd = With(alu::IntOp::kAnd, component, 1);
    const Value is_odd = IsWith(alu::IntCompare::kNotEqual, odd, 0);
    const Value odd_bits = e_.Constant(8);
    const Value even_bits = e_.Constant(4);
    const Value lane_bits = e_.Select(is_odd, odd_bits, even_bits);
    const Value split_blend = BlendSplit(selected, taps.weights, high_bits, lane_bits);
    Split16CodeEmitter<Emitter> split(e_);
    const Value fraction = split.Convert(split_blend, lane_bits);
    const Value integer = split.ConvertInteger(split_blend, lane_bits);
    const Value split_value = e_.Select(flags.is_integer, integer, fraction);
    const Value code_blend = BlendCode(selected, taps.weights);
    const Value code = GetCodeOperand(code_blend, top, is_signed);
    const Value fixed = decoder.FixedWide(code, 16, sign, number_mode);
    const Value byte_blend = BlendBytes(selected, taps.weights);
    const Value high = With(alu::IntOp::kShiftRight, byte_blend, 8);
    const Value low = With(alu::IntOp::kAnd, byte_blend, 0xFF);
    const Value gamma_value = decoder.Pair(high, low, flags.is_integer);
    const Value signed_or_split = e_.Select(has_sign, fixed, split_value);
    return e_.Select(flags.is_gamma_sign, gamma_value, signed_or_split);
  }

  /**
   * The rules of an interpolated channel of DXN, DXT5A or CTX1, a value v in 32nds. The values
   * blend with CodeBlendCodeEmitter, a signed value with bit 12 flipped before the blend and
   * after it, then the 32nds rule reads the blend. In the gamma sign mode the operand of a tap is
   * the value in 32nds of the unit curve of 8 v, as the point decode reads it.
   */
  Value Interpolated(const Taps& taps, std::span<const Value, 4> values, Value border, Value sign,
                     Value number_mode, const Decoder::GammaFlags& flags) {
    Gamma gamma(e_);
    const Value is_signed = IsWith(alu::IntCompare::kEqual, sign, 1);
    const Value is_biased = IsWith(alu::IntCompare::kEqual, sign, 2);
    const Value has_sign = e_.Logical(alu::BoolOp::kOr, is_signed, is_biased);
    const Value top = e_.Constant(128 * 32);
    std::array<Value, 4> operands;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value unit = With(alu::IntOp::kShiftLeft, values[tap], 3);
      const Value unit_linear = gamma.Unit(unit);
      const Value linear = With(alu::IntOp::kShiftLeft, unit_linear, 1);
      const Value code = GetCodeOperand(values[tap], top, is_signed);
      operands[tap] = e_.Select(flags.has_gamma, linear, code);
    }
    const Value unsigned_border = With(alu::IntOp::kShiftLeft, border, 5);
    const Value half_border = With(alu::IntOp::kShiftRight, border, 1);
    const Value half_value = With(alu::IntOp::kShiftLeft, half_border, 5);
    const Value signed_border = e_.Int(alu::IntOp::kAdd, top, half_value);
    const Value code_border = e_.Select(has_sign, signed_border, unsigned_border);
    const Value border_operand = e_.Select(flags.has_gamma, unsigned_border, code_border);
    const std::array<Value, 4> selected = SelectBorder(taps, border_operand, operands);
    const Value blend = BlendCode(selected, taps.weights);
    const Value code = GetCodeOperand(blend, top, is_signed);
    const Value zero = e_.Constant(0);
    const Value rule_sign = e_.Select(flags.has_gamma, zero, sign);
    return InterpolatedRule(code, rule_sign, number_mode);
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
