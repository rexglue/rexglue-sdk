/**
 * @file        shadergen/texture_gamma_code.h
 * @brief       The shader code steps of the gamma curves of a Xenos texture fetch.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu::fetch {

/**
 * Emits the gamma curves of the gamma sign mode in integers. A curve maps stored bits to a linear
 * value, and the results are whole numbers in units that each method gives.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * The steps use alu::IntOp kAnd, kOr, kShiftLeft, kShiftRight, kAdd, kSubtract and kMin, and
 * alu::IntCompare kLess. Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class TextureGammaCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the gamma steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TextureGammaCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the 8 bit curve. The linear value of a code u in 255ths is u / 4 below 64,
   * (u - 32) / 2 below 96, u - 64 below 192 and 2 u - 255 from 192, rounded half up.
   *
   * @param code The 8 bit code.
   * @return The linear value in 255ths, 0 to 255.
   */
  Value Byte(Value code) {
    const Value quarter_raised = With(alu::IntOp::kAdd, code, 2);
    const Value quarter = With(alu::IntOp::kShiftRight, quarter_raised, 2);
    const Value half_raised = With(alu::IntOp::kSubtract, code, 31);
    const Value half = With(alu::IntOp::kShiftRight, half_raised, 1);
    const Value whole = With(alu::IntOp::kSubtract, code, 64);
    const Value doubled = With(alu::IntOp::kShiftLeft, code, 1);
    const Value twice = With(alu::IntOp::kSubtract, doubled, 255);
    const Value is_below_192 = IsWith(alu::IntCompare::kLess, code, 192);
    const Value from_96 = e_.Select(is_below_192, whole, twice);
    const Value is_below_96 = IsWith(alu::IntCompare::kLess, code, 96);
    const Value from_64 = e_.Select(is_below_96, half, from_96);
    const Value is_below_64 = IsWith(alu::IntCompare::kLess, code, 64);
    return e_.Select(is_below_64, quarter, from_64);
  }

  /**
   * Emits the 16 bit unit curve. With g the highest 10 bits of the unit, the linear value in 16ths
   * of a 255th is g below 256, 2 g - 255 below 384, 4 g - 1020 below 768 and 8 g - 4080 from 768,
   * and it wraps at 256 255ths.
   *
   * @param unit The 16 bit unit.
   * @return The linear value in 16ths of a 255th, 0 to 4095.
   */
  Value Unit(Value unit) {
    const Value high = With(alu::IntOp::kShiftRight, unit, 6);
    const Value doubled = With(alu::IntOp::kShiftLeft, high, 1);
    const Value twice = With(alu::IntOp::kSubtract, doubled, 255);
    const Value quadrupled = With(alu::IntOp::kShiftLeft, high, 2);
    const Value four_times = With(alu::IntOp::kSubtract, quadrupled, 1020);
    const Value octupled = With(alu::IntOp::kShiftLeft, high, 3);
    const Value eight_times = With(alu::IntOp::kSubtract, octupled, 4080);
    const Value is_below_768 = IsWith(alu::IntCompare::kLess, high, 768);
    const Value from_384 = e_.Select(is_below_768, four_times, eight_times);
    const Value is_below_384 = IsWith(alu::IntCompare::kLess, high, 384);
    const Value from_256 = e_.Select(is_below_384, twice, from_384);
    const Value is_below_256 = IsWith(alu::IntCompare::kLess, high, 256);
    const Value linear = e_.Select(is_below_256, high, from_256);
    return With(alu::IntOp::kAnd, linear, 0xFFF);
  }

  /**
   * Emits the 8 bit curve of every byte of a word.
   *
   * @param word The 32 bit word.
   * @return The word with each byte replaced by its linear value in 255ths.
   */
  Value Bytes(Value word) {
    const Value low_byte = With(alu::IntOp::kAnd, word, 0xFF);
    Value result = Byte(low_byte);
    for (u32 shift = 8; shift < 32; shift += 8) {
      const Value at_0 = With(alu::IntOp::kShiftRight, word, shift);
      const Value code = With(alu::IntOp::kAnd, at_0, 0xFF);
      const Value linear = Byte(code);
      const Value placed = With(alu::IntOp::kShiftLeft, linear, shift);
      result = e_.Int(alu::IntOp::kOr, result, placed);
    }
    return result;
  }

  /**
   * Emits the 16 bit unit curve of both halves of a word.
   *
   * @param word The 32 bit word.
   * @return The word with each half replaced by 256 times its linear value in 255ths.
   */
  Value Units(Value word) {
    const Value low_unit = With(alu::IntOp::kAnd, word, 0xFFFF);
    const Value low_linear = Unit(low_unit);
    const Value low = With(alu::IntOp::kShiftLeft, low_linear, 4);
    const Value high_unit = With(alu::IntOp::kShiftRight, word, 16);
    const Value high_linear = Unit(high_unit);
    const Value high = With(alu::IntOp::kShiftLeft, high_linear, 20);
    return e_.Int(alu::IntOp::kOr, low, high);
  }

  /**
   * Emits the fraction of a 16 bit channel whose bytes took the 8 bit curve,
   * min(65536, 257 h + l + ((h | l) >> 7)).
   *
   * @param high The linear value h of the high byte in 255ths.
   * @param low The linear value l of the low byte in 255ths.
   * @return The fraction in 65536ths.
   */
  Value PairFraction(Value high, Value low) {
    const Value shifted = With(alu::IntOp::kShiftLeft, high, 8);
    const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, high);
    const Value sum = e_.Int(alu::IntOp::kAdd, scaled, low);
    const Value either = e_.Int(alu::IntOp::kOr, high, low);
    const Value upper = With(alu::IntOp::kShiftRight, either, 7);
    const Value raised = e_.Int(alu::IntOp::kAdd, sum, upper);
    return With(alu::IntOp::kMin, raised, 65536);
  }

  /**
   * Emits the integer of a 16 bit channel whose bytes took the 8 bit curve, h + l / 256.
   *
   * @param high The linear value h of the high byte in 255ths.
   * @param low The linear value l of the low byte in 255ths.
   * @return The integer in 256ths.
   */
  Value PairInteger(Value high, Value low) {
    const Value shifted = With(alu::IntOp::kShiftLeft, high, 8);
    return e_.Int(alu::IntOp::kOr, shifted, low);
  }

  /**
   * Emits the fraction of a linear value L in 255ths of the unit curve,
   * min(65536, floor(257 L + 1/2 + [L >= 128] / 2)).
   *
   * @param linear The result of Unit, L in 16ths.
   * @return The fraction in 65536ths.
   */
  Value UnitFraction(Value linear) {
    const Value shifted = With(alu::IntOp::kShiftLeft, linear, 8);
    const Value scaled = e_.Int(alu::IntOp::kAdd, shifted, linear);
    const Value half = e_.Constant(8);
    const Value is_lower = IsWith(alu::IntCompare::kLess, linear, 2048);
    const Value full = e_.Constant(16);
    const Value rounding = e_.Select(is_lower, half, full);
    const Value raised = e_.Int(alu::IntOp::kAdd, scaled, rounding);
    const Value fraction = With(alu::IntOp::kShiftRight, raised, 4);
    return With(alu::IntOp::kMin, fraction, 65536);
  }

 private:
  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
