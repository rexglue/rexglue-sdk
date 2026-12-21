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

#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/texture_border_code.h"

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
 * Emits the blend of the taps of a filtered fetch of 8 bit unsigned fraction channels and the
 * conversion of the blend to float32 bits, in integers, so the result doesn't depend on the host
 * sampler.
 *
 * The console blends one component this way:
 * - The sum of the channel of each tap times the weight of the tap is cut toward zero to 4
 *   fraction bits in component x and to 8 in components y, z and w. The component is the one
 *   after the format has filled the four components from its channels, before the exponent bias
 *   and the swizzle of the fetch constant.
 * - With V the cut sum, the result is the floor of 257 V + 1/2, plus 1/2 more from 128 on, in
 *   65536ths.
 *
 * A channel of a border tap holds the border color in 255ths.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value MultiplyLow(Value, Value), the low 32 bits of the unsigned product;
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value HighestBit(Value), the index of the highest set bit, with any result for 0.
 *
 * The steps use alu::IntOp kAnd, kOr, kShiftLeft, kShiftRight, kAdd and kSubtract, and
 * alu::IntCompare kEqual, kNotEqual and kGreater. Every shift is below 32, and no step is a float
 * operation.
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
   * Emits the read of one channel of an 8_8_8_8 texel.
   *
   * @param word The stored 32 bit word of the texel, with x in bits 0 to 7.
   * @param component The component of the fetch result, 0 to 3 for x to w.
   * @return The channel, 0 to 255.
   */
  Value Channel(Value word, u32 component) {
    const Value at_0 = component ? With(alu::IntOp::kShiftRight, word, component * 8) : word;
    return With(alu::IntOp::kAnd, at_0, 0xFF);
  }

  /**
   * Emits the cut sum of one component.
   *
   * @param channels The channel of each tap, 0 to 255.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 6 for the two taps of one axis and 12 for
   *     the four taps of two.
   * @param component The component of the fetch result, 0 to 3 for x to w.
   * @return The blend with the fraction bits of the component.
   */
  Value Blend(std::span<const Value> channels, std::span<const Value> weights, u32 weight_bits,
              u32 component) {
    // One step for each statement, so every compiler emits the steps in the same order.
    Value sum = e_.MultiplyLow(channels[0], weights[0]);
    for (size_t tap = 1; tap < channels.size(); ++tap) {
      const Value term = e_.MultiplyLow(channels[tap], weights[tap]);
      sum = e_.Int(alu::IntOp::kAdd, sum, term);
    }
    const u32 fraction_bits = kFractionBits[component];
    if (weight_bits < fraction_bits) {
      return With(alu::IntOp::kShiftLeft, sum, fraction_bits - weight_bits);
    }
    return With(alu::IntOp::kShiftRight, sum, weight_bits - fraction_bits);
  }

  /**
   * Emits the conversion of the blend of one component.
   *
   * @param blend The blend that Blend returns for the component.
   * @param component The component of the fetch result, 0 to 3 for x to w.
   * @return The float32 bits of the component, a multiple of 1/65536 from 0 to 1.
   */
  Value Convert(Value blend, u32 component) {
    const u32 fraction_bits = kFractionBits[component];
    const u32 half = u32{1} << (fraction_bits - 1);
    const Value scale = e_.Constant(257);
    const Value scaled = e_.MultiplyLow(blend, scale);
    const Value rounded = With(alu::IntOp::kAdd, scaled, half);
    const Value upper_first = e_.Constant((u32{128} << fraction_bits) - 1);
    const Value is_upper = e_.Compare(alu::IntCompare::kGreater, blend, upper_first);
    const Value zero = e_.Constant(0);
    const Value half_value = e_.Constant(half);
    const Value upper_half = e_.Select(is_upper, half_value, zero);
    const Value raised = e_.Int(alu::IntOp::kAdd, rounded, upper_half);
    const Value value = With(alu::IntOp::kShiftRight, raised, fraction_bits);
    // The value in 65536ths as float32 bits. The highest set bit moves to bit 23, where it adds
    // 1 to the exponent field below it. The OR gives a zero a set bit for emitters with no
    // HighestBit of 0.
    const Value nonzero = With(alu::IntOp::kOr, value, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(23);
    const Value shift = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value mantissa = e_.Int(alu::IntOp::kShiftLeft, value, shift);
    const Value exponent = With(alu::IntOp::kAdd, highest_bit, kExponentBase);
    const Value exponent_field = With(alu::IntOp::kShiftLeft, exponent, 23);
    const Value bits = e_.Int(alu::IntOp::kAdd, mantissa, exponent_field);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, value, zero);
    return e_.Select(is_zero, zero, bits);
  }

  /**
   * Emits a filtered fetch of 8_8_8_8 texels with unsigned fraction channels, from the texels of
   * the taps to the result, by the steps of Channel, EmitBorderColor8, Blend and Convert.
   *
   * @param words The stored 32 bit word of the texel of each tap.
   * @param is_border A bool for each tap, true when the tap reads the border color.
   * @param weights The weight of each tap. The weights add up to 2^weight_bits.
   * @param weight_bits The fraction bits of a weight, 6 for the two taps of one axis and 12 for
   *     the four taps of two.
   * @param border_color The border color field of the fetch constant, 0 to 3.
   * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
   * @return The float32 bits of components x to w.
   */
  std::array<Value, 4> BlendTexels(std::span<const Value> words, std::span<const Value> is_border,
                                   std::span<const Value> weights, u32 weight_bits,
                                   Value border_color, Value force_alpha) {
    std::array<Value, 4> result;
    for (u32 component = 0; component < 4; ++component) {
      const Value border = EmitBorderColor8(e_, border_color, force_alpha, component);
      std::array<Value, kMaxTapCount> channels;
      for (size_t tap = 0; tap < words.size(); ++tap) {
        const Value channel = Channel(words[tap], component);
        channels[tap] = e_.Select(is_border[tap], border, channel);
      }
      const Value blend =
          Blend(std::span(channels).first(words.size()), weights, weight_bits, component);
      result[component] = Convert(blend, component);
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

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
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
