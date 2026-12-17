/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the shader code steps of the console scalar estimates
 *              and toward zero sums and products out of the shader translators
 */

#pragma once

#include <array>

#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/alu_precision.h"

namespace rex::gpu::alu {

enum class IntOp : u8 {
  kAnd,
  kOr,
  kXor,
  kShiftLeft,
  kShiftRight,
  kAdd,
  kSubtract,
  kMultiply,
  kMin,
  kMax,
  kSignedMax,
};

/** Unsigned unless signed. */
enum class IntCompare : u8 {
  kEqual,
  kNotEqual,
  kLess,
  kGreaterEqual,
  kGreater,
  kSignedGreaterEqual,
};

enum class FloatOp : u8 {
  kAdd,
  kSubtract,
  kMultiply,
};

/** Ordered. */
enum class FloatCompare : u8 {
  kEqual,
  kNotEqual,
  kLess,
};

enum class BoolOp : u8 {
  kAnd,
  kOr,
  kNotEqual,
};

/**
 * Emits the steps of alu::Rcp, Rsq, Sqrt, Exp or Log for the bits of a float, giving the bits of
 * the result. Every shift is below 32. The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(IntOp, Value, Value), the low 32 bits for a multiply;
 * - Value Compare(IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value HighestBit(Value), the index of the highest set bit, 31 or more for 0;
 * - std::array<Value, 4> Coefficients(ScalarEstimateOp, Value segment), the segment's row.
 */
template <typename Emitter>
Emitter::Value EmitScalarEstimate(Emitter& e, ScalarEstimateOp op, typename Emitter::Value bits) {
  using Value = Emitter::Value;
  const ScalarEstimate& estimate = GetScalarEstimate(op);
  auto constant = [&](u32 value) { return e.Constant(value); };
  auto int_op = [&](IntOp int_op_code, Value a, Value b) { return e.Int(int_op_code, a, b); };
  auto int_op_constant = [&](IntOp int_op_code, Value a, u32 b) {
    return e.Int(int_op_code, a, e.Constant(b));
  };
  auto compare = [&](IntCompare compare_op, Value a, Value b) {
    return e.Compare(compare_op, a, b);
  };
  auto select = [&](Value condition, Value a, Value b) { return e.Select(condition, a, b); };
  auto round_to_odd_1 = [&](Value a) {
    return int_op(IntOp::kOr, int_op_constant(IntOp::kShiftRight, a, 1),
                  int_op_constant(IntOp::kAnd, a, 1));
  };
  auto shift_right_sticky = [&](Value a, u32 shift) {
    return int_op(
        IntOp::kOr,
        int_op_constant(IntOp::kShiftLeft, int_op_constant(IntOp::kShiftRight, a, shift), 1),
        int_op_constant(IntOp::kMin, int_op_constant(IntOp::kAnd, a, (u32{1} << shift) - 1), 1));
  };
  // floor(C1 * offset / 2^(low_bits + shift)) from 32-bit pieces.
  auto split_linear = [&](Value c1, Value offset, u32 low_bits, u32 shift) {
    const Value high =
        int_op(IntOp::kMultiply, c1, int_op_constant(IntOp::kShiftRight, offset, low_bits));
    const Value low =
        int_op_constant(IntOp::kShiftRight,
                        int_op(IntOp::kMultiply, c1,
                               int_op_constant(IntOp::kAnd, offset, (u32{1} << low_bits) - 1)),
                        low_bits);
    return int_op_constant(IntOp::kShiftRight, int_op(IntOp::kAdd, high, low), shift);
  };

  const Value const_0 = constant(0);
  const Value sign = int_op_constant(IntOp::kAnd, bits, UINT32_C(0x80000000));
  const Value is_negative = compare(IntCompare::kNotEqual, sign, const_0);
  const Value exponent =
      int_op_constant(IntOp::kAnd, int_op_constant(IntOp::kShiftRight, bits, 23), 0xFF);
  const Value is_exponent_0 = compare(IntCompare::kEqual, exponent, const_0);
  const Value is_exponent_255 = compare(IntCompare::kEqual, exponent, constant(0xFF));

  // The segment and the offset within it, of the mantissa or for EXP of the fixed point fraction.
  Value segment = const_0, offset = const_0, exp_integer = const_0, exp_fraction = const_0;
  switch (op) {
    case ScalarEstimateOp::kRcp:
    case ScalarEstimateOp::kLog:
      segment = int_op_constant(IntOp::kAnd, int_op_constant(IntOp::kShiftRight, bits, 18), 0x1F);
      offset = int_op_constant(IntOp::kAnd, bits, 0x3FFFF);
      break;
    case ScalarEstimateOp::kRsq:
    case ScalarEstimateOp::kSqrt:
      // Segments 16 to 31 are for an odd unbiased exponent, an even biased one.
      segment = int_op_constant(
          IntOp::kXor,
          int_op_constant(IntOp::kAnd, int_op_constant(IntOp::kShiftRight, bits, 19), 0x1F), 0x10);
      offset = int_op_constant(IntOp::kAnd, bits, 0x7FFFF);
      break;
    case ScalarEstimateOp::kExp: {
      // |x| truncated to fixed point with 23 fraction bits, the shifts clamped where the result is
      // replaced anyway.
      const Value significand =
          int_op_constant(IntOp::kOr, int_op_constant(IntOp::kAnd, bits, 0x7FFFFF), 0x800000);
      const Value shift_right = int_op_constant(
          IntOp::kMin,
          int_op(IntOp::kSubtract, constant(127), int_op_constant(IntOp::kMin, exponent, 127)), 24);
      const Value shift_left = int_op_constant(
          IntOp::kMin,
          int_op_constant(IntOp::kSubtract, int_op_constant(IntOp::kMax, exponent, 127), 127), 7);
      // A shift by 24 leaves 0 of the 24-bit significand.
      const Value fixed = int_op(IntOp::kShiftLeft,
                                 int_op(IntOp::kShiftRight, significand, shift_right), shift_left);
      exp_integer = int_op_constant(IntOp::kShiftRight, fixed, 23);
      exp_fraction = int_op_constant(IntOp::kAnd, fixed, 0x7FFFFF);
      // 2^-(i + f) = 2^-(i + 1) * 2^(1 - f), with 1 - f in ones' complement.
      const Value mantissa_input =
          select(is_negative, int_op_constant(IntOp::kXor, exp_fraction, 0x7FFFFF), exp_fraction);
      segment = int_op_constant(IntOp::kShiftRight, mantissa_input, 18);
      offset = int_op_constant(IntOp::kAnd, mantissa_input, 0x3FFFF);
    } break;
  }

  const std::array<Value, 4> coefficients = e.Coefficients(op, segment);
  const Value square_input = shift_right_sticky(offset, estimate.square_input_shift);
  const Value square = round_to_odd_1(
      int_op_constant(IntOp::kShiftRight, int_op(IntOp::kMultiply, square_input, square_input),
                      estimate.square_shift));
  const Value square_coarse = int_op_constant(
      IntOp::kShiftLeft,
      round_to_odd_1(int_op_constant(IntOp::kShiftRight, square, estimate.square_coarse_shift)),
      estimate.square_coarse_shift + 1);
  Value cubic =
      int_op(IntOp::kMultiply, coefficients[3], shift_right_sticky(offset, estimate.block_shift));
  if (estimate.cubic_rounds_up) {
    cubic = int_op_constant(IntOp::kAdd, cubic, (u32{1} << estimate.cubic_shift) - 1);
  }
  cubic = round_to_odd_1(int_op_constant(IntOp::kShiftRight, cubic, estimate.cubic_shift));
  const Value quadratic = int_op(IntOp::kMultiply, coefficients[2], square);
  const Value cubic_term = int_op(IntOp::kMultiply, cubic, square_coarse);

  Value result = const_0;
  switch (op) {
    case ScalarEstimateOp::kRcp:
    case ScalarEstimateOp::kRsq: {
      const u32 offset_bits = op == ScalarEstimateOp::kRcp ? 18 : 19;
      const Value higher_order =
          int_op(IntOp::kAdd, coefficients[0],
                 int_op_constant(IntOp::kShiftRight,
                                 int_op(IntOp::kSubtract, quadratic, cubic_term), offset_bits - 3));
      // The linear term is subtracted in ones' complement.
      const Value mantissa = int_op_constant(
          IntOp::kShiftRight,
          int_op(IntOp::kSubtract, higher_order,
                 int_op_constant(IntOp::kAdd,
                                 split_linear(coefficients[1], offset, 12, offset_bits - 12), 1)),
          1);
      if (op == ScalarEstimateOp::kRsq) {
        result = int_op(
            IntOp::kAdd,
            int_op_constant(IntOp::kShiftLeft,
                            int_op(IntOp::kSubtract, constant(189),
                                   int_op_constant(IntOp::kShiftRight,
                                                   int_op_constant(IntOp::kAdd, exponent, 1), 1)),
                            23),
            mantissa);
        result = select(is_exponent_255, const_0, result);
        result = select(is_negative, constant(UINT32_C(0xFFC00000)), result);
      } else {
        const Value magnitude =
            int_op(IntOp::kAdd,
                   int_op_constant(IntOp::kShiftLeft,
                                   int_op(IntOp::kSubtract, constant(252), exponent), 23),
                   mantissa);
        // Results below the normal range are +0 whatever the sign.
        result = select(compare(IntCompare::kSignedGreaterEqual, magnitude, constant(1 << 23)),
                        int_op(IntOp::kOr, sign, magnitude), const_0);
        result = select(is_exponent_255, sign, result);
      }
      // Denormals are zero.
      result =
          select(is_exponent_0, int_op_constant(IntOp::kOr, sign, UINT32_C(0x7F800000)), result);
    } break;
    case ScalarEstimateOp::kSqrt: {
      const Value higher_order = int_op(
          IntOp::kSubtract, coefficients[0],
          int_op_constant(
              IntOp::kShiftRight,
              int_op_constant(IntOp::kAdd, int_op(IntOp::kSubtract, quadratic, cubic_term), 0x7FFF),
              15));
      // The mantissa of a result in [1, 2).
      const Value mantissa = int_op_constant(
          IntOp::kAnd,
          int_op_constant(
              IntOp::kShiftRight,
              int_op(IntOp::kAdd, split_linear(coefficients[1], offset, 12, 6), higher_order), 2),
          0x7FFFFF);
      result = int_op(
          IntOp::kOr,
          int_op_constant(
              IntOp::kShiftLeft,
              int_op_constant(IntOp::kShiftRight, int_op_constant(IntOp::kAdd, exponent, 127), 1),
              23),
          mantissa);
      result = select(is_exponent_255, bits, result);
      result = select(is_negative, constant(UINT32_C(0xFFC00000)), result);
      // Denormals are zero.
      result = select(is_exponent_0, sign, result);
    } break;
    case ScalarEstimateOp::kExp: {
      const Value higher_order = int_op(
          IntOp::kAdd, coefficients[0],
          int_op_constant(IntOp::kShiftRight, int_op(IntOp::kAdd, quadratic, cubic_term), 14));
      // floor((C1 * offset + higher_order * 2^17) / 2^19) in 32 bits.
      const Value linear_low = int_op(
          IntOp::kAdd,
          int_op(IntOp::kMultiply, coefficients[1], int_op_constant(IntOp::kAnd, offset, 0x1FF)),
          int_op_constant(IntOp::kShiftLeft, int_op_constant(IntOp::kAnd, higher_order, 3), 17));
      const Value linear_high = int_op(
          IntOp::kAdd,
          int_op(IntOp::kMultiply, coefficients[1], int_op_constant(IntOp::kShiftRight, offset, 9)),
          int_op_constant(IntOp::kShiftRight, linear_low, 9));
      const Value mantissa =
          int_op_constant(IntOp::kAnd,
                          int_op(IntOp::kAdd, int_op_constant(IntOp::kShiftRight, higher_order, 2),
                                 int_op_constant(IntOp::kShiftRight, linear_high, 10)),
                          0x7FFFFF);
      const Value positive = int_op(
          IntOp::kOr,
          int_op_constant(IntOp::kShiftLeft, int_op_constant(IntOp::kAdd, exp_integer, 127), 23),
          mantissa);
      // Results below the normal range are +0.
      const Value negative =
          select(compare(IntCompare::kGreaterEqual, exp_integer, constant(126)), const_0,
                 int_op(IntOp::kOr,
                        int_op_constant(IntOp::kShiftLeft,
                                        int_op(IntOp::kSubtract, constant(126), exp_integer), 23),
                        mantissa));
      const Value negative_exact =
          select(compare(IntCompare::kLess, exp_integer, constant(127)),
                 int_op_constant(IntOp::kShiftLeft,
                                 int_op(IntOp::kSubtract, constant(127), exp_integer), 23),
                 const_0);
      result = select(
          is_negative,
          select(compare(IntCompare::kEqual, exp_fraction, const_0), negative_exact, negative),
          positive);
      result = select(compare(IntCompare::kGreaterEqual, exponent, constant(127 + 7)),
                      select(is_negative, const_0, constant(UINT32_C(0x7F800000))), result);
      // Denormals are zero.
      result = select(is_exponent_0, constant(UINT32_C(0x3F800000)), result);
    } break;
    case ScalarEstimateOp::kLog: {
      // log2 of the mantissa with 25 fraction bits.
      const Value mantissa_log = int_op(
          IntOp::kSubtract,
          int_op(IntOp::kAdd, coefficients[0], split_linear(coefficients[1], offset, 9, 8)),
          int_op_constant(
              IntOp::kShiftRight,
              int_op_constant(IntOp::kAdd, int_op(IntOp::kSubtract, quadratic, cubic_term), 0x7FFF),
              15));
      // The exponent added, negative sums negated in ones' complement.
      const Value is_below_1 = compare(IntCompare::kLess, exponent, constant(127));
      const Value magnitude =
          select(is_below_1,
                 int_op(IntOp::kOr,
                        int_op_constant(IntOp::kShiftLeft,
                                        int_op(IntOp::kSubtract, constant(126), exponent), 25),
                        int_op_constant(IntOp::kXor, mantissa_log, 0x1FFFFFF)),
                 int_op(IntOp::kOr,
                        int_op_constant(IntOp::kShiftLeft,
                                        int_op_constant(IntOp::kSubtract, exponent, 127), 25),
                        mantissa_log));
      // Normalized with the low bits truncated, one of the shifts is 0. A zero magnitude, with no
      // highest bit, is replaced below.
      const Value msb = int_op_constant(IntOp::kMin, e.HighestBit(magnitude), 31);
      const Value significand = int_op(
          IntOp::kShiftLeft,
          int_op(IntOp::kShiftRight, magnitude,
                 int_op_constant(IntOp::kSubtract, int_op_constant(IntOp::kMax, msb, 23), 23)),
          int_op(IntOp::kSubtract, constant(23), int_op_constant(IntOp::kMin, msb, 23)));
      result = int_op(
          IntOp::kOr, select(is_below_1, constant(UINT32_C(0x80000000)), const_0),
          int_op(IntOp::kOr,
                 int_op_constant(IntOp::kShiftLeft, int_op_constant(IntOp::kAdd, msb, 102), 23),
                 int_op_constant(IntOp::kAnd, significand, 0x7FFFFF)));
      result = select(compare(IntCompare::kEqual, magnitude, const_0), const_0, result);
      result = select(is_exponent_255, bits, result);
      result = select(is_negative, constant(UINT32_C(0xFFC00000)), result);
      // Denormals are zero, and the sign of a zero doesn't matter.
      result = select(is_exponent_0, constant(UINT32_C(0xFF800000)), result);
    } break;
  }
  // NaNs pass through.
  return select(compare(IntCompare::kGreater, int_op_constant(IntOp::kAnd, bits, 0x7FFFFFFF),
                        constant(UINT32_C(0x7F800000))),
                bits, result);
}

/**
 * Emits a sum or product of floats or float vectors rounded toward zero, with the result rounded
 * to nearest and the exact error of that rounding: steps the result toward zero by a unit if the
 * error shows it rounded away, and saturates overflow from finite operands. The emitter provides,
 * for floats and bools of the operands' width:
 * - Value FloatConstant(f32);
 * - Value Float(FloatOp, Value, Value), not fused or reassociated;
 * - Value Absolute(Value);
 * - Value Compare(FloatCompare, Value, Value);
 * - Value Logical(BoolOp, Value, Value);
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value StepDown(Value), the bits minus 1.
 */
template <typename Emitter>
Emitter::Value EmitRoundTowardZero(Emitter& e, typename Emitter::Value rounded,
                                   typename Emitter::Value error, typename Emitter::Value a,
                                   typename Emitter::Value b) {
  using Value = Emitter::Value;
  const Value zero = e.FloatConstant(0.0f);
  const Value infinity = e.FloatConstant(INFINITY);
  // Opposite signs mean the rounding went away from zero.
  Value step = e.Logical(BoolOp::kAnd, e.Compare(FloatCompare::kNotEqual, error, zero),
                         e.Logical(BoolOp::kNotEqual, e.Compare(FloatCompare::kLess, error, zero),
                                   e.Compare(FloatCompare::kLess, rounded, zero)));
  step = e.Logical(BoolOp::kAnd, step, e.Compare(FloatCompare::kNotEqual, rounded, zero));
  // Overflow from finite operands saturates.
  const Value overflowed =
      e.Logical(BoolOp::kAnd, e.Compare(FloatCompare::kEqual, e.Absolute(rounded), infinity),
                e.Logical(BoolOp::kAnd, e.Compare(FloatCompare::kNotEqual, e.Absolute(a), infinity),
                          e.Compare(FloatCompare::kNotEqual, e.Absolute(b), infinity)));
  step = e.Logical(BoolOp::kOr, step, overflowed);
  return e.Select(step, e.StepDown(rounded), rounded);
}

/** a + b rounded toward zero, see EmitRoundTowardZero. */
template <typename Emitter>
Emitter::Value EmitAddTowardZero(Emitter& e, typename Emitter::Value a, typename Emitter::Value b) {
  using Value = Emitter::Value;
  const Value sum = e.Float(FloatOp::kAdd, a, b);
  // Two-sum error of the rounded sum, exact unless it overflowed.
  const Value b_rounded = e.Float(FloatOp::kSubtract, sum, a);
  const Value error = e.Float(
      FloatOp::kAdd, e.Float(FloatOp::kSubtract, a, e.Float(FloatOp::kSubtract, sum, b_rounded)),
      e.Float(FloatOp::kSubtract, b, b_rounded));
  return EmitRoundTowardZero(e, sum, error, a, b);
}

/**
 * a * b rounded toward zero, see EmitRoundTowardZero. A fused multiply-add is not guaranteed to be
 * fused on every host, so the error comes from a Veltkamp split and a Dekker sum. The operands are
 * first scaled by powers of two, normal ones into [2^-32, 2^32), so no step overflows or loses bits
 * below the normal range, and the error is exact whenever the product is normal or overflows.
 */
template <typename Emitter>
Emitter::Value EmitMultiplyTowardZero(Emitter& e, typename Emitter::Value a,
                                      typename Emitter::Value b) {
  using Value = Emitter::Value;
  const Value product = e.Float(FloatOp::kMultiply, a, b);
  const Value one = e.FloatConstant(1.0f);
  auto scale = [&](Value value) {
    // Exact: [1, 2^128) by 2^-64 and [2^-149, 1) by 2^64, then halfway again by 2^32.
    for (f32 factor : {0x1p64f, 0x1p32f}) {
      value = e.Float(FloatOp::kMultiply, value,
                      e.Select(e.Compare(FloatCompare::kLess, e.Absolute(value), one),
                               e.FloatConstant(factor), e.FloatConstant(1.0f / factor)));
    }
    return value;
  };
  const Value a_scaled = scale(a), b_scaled = scale(b);
  const Value product_scaled = e.Float(FloatOp::kMultiply, a_scaled, b_scaled);
  const Value split_factor = e.FloatConstant(4097.0f);
  auto split = [&](Value value, Value& high, Value& low) {
    const Value scaled = e.Float(FloatOp::kMultiply, value, split_factor);
    high = e.Float(FloatOp::kSubtract, scaled, e.Float(FloatOp::kSubtract, scaled, value));
    low = e.Float(FloatOp::kSubtract, value, high);
  };
  Value a_high = a_scaled, a_low = a_scaled, b_high = b_scaled, b_low = b_scaled;
  split(a_scaled, a_high, a_low);
  split(b_scaled, b_high, b_low);
  // The scaled product rounded the same way as the product.
  Value error =
      e.Float(FloatOp::kSubtract, e.Float(FloatOp::kMultiply, a_high, b_high), product_scaled);
  error = e.Float(FloatOp::kAdd, error, e.Float(FloatOp::kMultiply, a_high, b_low));
  error = e.Float(FloatOp::kAdd, error, e.Float(FloatOp::kMultiply, a_low, b_high));
  error = e.Float(FloatOp::kAdd, error, e.Float(FloatOp::kMultiply, a_low, b_low));
  return EmitRoundTowardZero(e, product, error, a, b);
}

}  // namespace rex::gpu::alu
