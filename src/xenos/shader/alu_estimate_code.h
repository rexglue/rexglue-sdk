/**
 * @file        xenos/shader/alu_estimate_code.h
 * @brief       The shader code steps of the Xenos reciprocal, square root, exponent and logarithm
 *              results that do not depend on the host precision, written once for the shader
 *              translators.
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

namespace rex::gpu::alu {

/**
 * Emits the results of rcp, rsq, sqrt, exp and log for the operands whose result the console gives
 * exactly, and takes the host result for the others. The console result of those is within three
 * steps of the true result for rcp and exp and two steps for rsq and sqrt. For log it is within one
 * step or 2^-22, whichever is larger. The operation takes one operand and is the same in both
 * shader stages.
 *
 * In every operation a NaN operand gives its own bits, and a denormal operand is a zero of its
 * sign. The infinity rules of the c and f forms apply to the results.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(IntOp, Value, Value);
 * - Value Compare(IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * Each function takes the float32 bits of the operand and of the host result for the flushed
 * operand, and returns the float32 bits of the result.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class EstimateCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit EstimateCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /** A zero gives an infinity of its sign, and an operand of 2^126 or above gives +0. */
  Value Reciprocal(Value a, Value host) {
    const Value magnitude = With(IntOp::kAnd, a, kMagnitudeMask);
    const Value is_large = CompareWith(IntCompare::kGreater, magnitude, UINT32_C(0x7E7FFFFF));
    const Value finite = SelectConstant(is_large, 0, host);
    const Value is_negative_infinity = CompareWith(IntCompare::kEqual, a, kSign | kInfinity);
    const Value nonzero = SelectConstant(is_negative_infinity, kSign, finite);
    const Value signed_infinity = GetSignedInfinity(a);
    const Value result = ReplaceZero(magnitude, signed_infinity, nonzero);
    return KeepNaN(a, magnitude, result);
  }

  /** A zero gives an infinity of its sign, a negative operand the generated NaN. */
  Value ReciprocalSquareRoot(Value a, Value host) {
    const Value magnitude = With(IntOp::kAnd, a, kMagnitudeMask);
    const Value is_infinity = CompareWith(IntCompare::kEqual, magnitude, kInfinity);
    const Value positive = SelectConstant(is_infinity, 0, host);
    const Value nonzero = ReplaceNegative(a, positive);
    const Value signed_infinity = GetSignedInfinity(a);
    const Value result = ReplaceZero(magnitude, signed_infinity, nonzero);
    return KeepNaN(a, magnitude, result);
  }

  /** A zero gives a zero of its sign, a negative operand the generated NaN. */
  Value SquareRoot(Value a, Value host) {
    const Value magnitude = With(IntOp::kAnd, a, kMagnitudeMask);
    const Value is_infinity = CompareWith(IntCompare::kEqual, magnitude, kInfinity);
    const Value positive = e_.Select(is_infinity, magnitude, host);
    const Value nonzero = ReplaceNegative(a, positive);
    const Value zero = With(IntOp::kAnd, a, kSign);
    const Value result = ReplaceZero(magnitude, zero, nonzero);
    return KeepNaN(a, magnitude, result);
  }

  /** A zero gives the negative infinity, a negative operand the generated NaN and 1.0 gives +0. */
  Value Logarithm(Value a, Value host) {
    const Value magnitude = With(IntOp::kAnd, a, kMagnitudeMask);
    const Value is_one = CompareWith(IntCompare::kEqual, a, kOne);
    const Value finite = SelectConstant(is_one, 0, host);
    const Value is_infinity = CompareWith(IntCompare::kEqual, a, kInfinity);
    const Value positive = e_.Select(is_infinity, a, finite);
    const Value nonzero = ReplaceNegative(a, positive);
    const Value negative_infinity = e_.Constant(kSign | kInfinity);
    const Value result = ReplaceZero(magnitude, negative_infinity, nonzero);
    return KeepNaN(a, magnitude, result);
  }

  /** A whole operand gives its power of two, 128 or above an infinity and below -126 gives +0. */
  Value Exponent(Value a, Value host) {
    const Value magnitude = With(IntOp::kAnd, a, kMagnitudeMask);
    // The whole part of the magnitude, which equals the magnitude when no bit is shifted out.
    const Value exponent = With(IntOp::kShiftRight, magnitude, 23);
    const Value integer_exponent = e_.Constant(150);
    const Value fraction_bits = e_.Int(IntOp::kSubtract, integer_exponent, exponent);
    const Value shift = With(IntOp::kMin, fraction_bits, 31);
    const Value fraction_field = With(IntOp::kAnd, a, 0x7FFFFF);
    const Value mantissa = With(IntOp::kOr, fraction_field, UINT32_C(0x800000));
    const Value whole = e_.Int(IntOp::kShiftRight, mantissa, shift);
    const Value whole_mantissa = e_.Int(IntOp::kShiftLeft, whole, shift);
    const Value is_whole = e_.Compare(IntCompare::kEqual, whole_mantissa, mantissa);

    const Value sign_mask = With(IntOp::kSignedShiftRight, a, 31);
    const Value flipped = e_.Int(IntOp::kXor, whole, sign_mask);
    const Value signed_whole = e_.Int(IntOp::kSubtract, flipped, sign_mask);
    const Value biased = With(IntOp::kAdd, signed_whole, 127);
    const Value power = With(IntOp::kShiftLeft, biased, 23);
    const Value in_range = e_.Select(is_whole, power, host);

    const Value is_large = CompareWith(IntCompare::kSignedGreaterEqual, a, UINT32_C(0x43000000));
    const Value limited = SelectConstant(is_large, kInfinity, in_range);
    const Value is_small = CompareWith(IntCompare::kGreater, a, UINT32_C(0xC2FC0000));
    const Value nonzero = SelectConstant(is_small, 0, limited);
    const Value one = e_.Constant(kOne);
    const Value result = ReplaceZero(magnitude, one, nonzero);
    return KeepNaN(a, magnitude, result);
  }

 private:
  static constexpr u32 kSign = UINT32_C(0x80000000);
  static constexpr u32 kMagnitudeMask = UINT32_C(0x7FFFFFFF);
  static constexpr u32 kInfinity = UINT32_C(0x7F800000);
  static constexpr u32 kOne = UINT32_C(0x3F800000);
  static constexpr u32 kGeneratedNaN = UINT32_C(0xFFC00000);

  Value With(IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value CompareWith(IntCompare compare, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(compare, a, constant);
  }

  Value SelectConstant(Value condition, u32 if_true, Value if_false) {
    const Value constant = e_.Constant(if_true);
    return e_.Select(condition, constant, if_false);
  }

  Value GetSignedInfinity(Value a) {
    const Value sign = With(IntOp::kAnd, a, kSign);
    return With(IntOp::kOr, sign, kInfinity);
  }

  /** The generated NaN for an operand below -0. */
  Value ReplaceNegative(Value a, Value result) {
    const Value is_negative = CompareWith(IntCompare::kGreater, a, kSign);
    return SelectConstant(is_negative, kGeneratedNaN, result);
  }

  Value ReplaceZero(Value magnitude, Value zero_result, Value result) {
    const Value is_zero = CompareWith(IntCompare::kLess, magnitude, UINT32_C(0x800000));
    return e_.Select(is_zero, zero_result, result);
  }

  Value KeepNaN(Value a, Value magnitude, Value result) {
    const Value is_nan = CompareWith(IntCompare::kGreater, magnitude, kInfinity);
    return e_.Select(is_nan, a, result);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::alu
