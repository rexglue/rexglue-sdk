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
 * @modified    Rien Gupta, 2026 - The shader code steps of the toward zero sums and products
 */

#pragma once

#include <span>

#include <rex/types.h>

#include "xenos/shader/alu_precision.h"

namespace rex::gpu::alu {

enum class IntOp : u8 {
  kAnd,
  kOr,
  kXor,
  kShiftLeft,
  kShiftRight,
  kAdd,
  kSubtract,
  /** The high 32 bits of the unsigned product. */
  kMultiplyHigh,
  kMin,
  kMax,
  kSignedShiftRight,
  kSignedMax,
};

/** Unsigned unless signed. */
enum class IntCompare : u8 {
  kEqual,
  kNotEqual,
  kLess,
  kGreater,
  kSignedGreaterEqual,
};

enum class BoolOp : u8 {
  kAnd,
  kOr,
};

/**
 * Emits the steps of alu::AddBits, MultiplyBits, MultiplyAddBits and DotBits and of frc in
 * integers, so the rounding, denormals and NaNs don't depend on the host. Every shift is below 32.
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(IntOp, Value, Value);
 * - Value Compare(IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value HighestBit(Value), the index of the highest set bit, 31 or more for 0;
 * - Value Logical(BoolOp, Value, Value) for bools.
 */
template <typename Emitter>
class SumCodeEmitter {
 public:
  using Value = Emitter::Value;

  explicit SumCodeEmitter(Emitter& emitter) : e_(emitter) {}

  Value Add(Value a, Value b) {
    const Operand a_operand = GetOperand(a), b_operand = GetOperand(b);
    const Value either_special =
        e_.Logical(BoolOp::kOr, a_operand.special.condition, b_operand.special.condition);
    const Value specials = AddSpecials(a_operand.special, b_operand.special);
    const Value terms = AddTerms(a_operand.term, b_operand.term);
    return e_.Select(either_special, specials, terms);
  }

  Value Multiply(Value a, Value b) {
    const Operand product = GetProduct(a, b);
    return e_.Select(product.special.condition, product.special.bits,
                     Assemble(product.term.sign, product.term.exponent, product.term.mantissa));
  }

  Value MultiplyAdd(Value a, Value b, Value c) {
    const Operand product = GetProduct(a, b);
    const Operand c_operand = GetOperand(c);
    const Value either_special =
        e_.Logical(BoolOp::kOr, product.special.condition, c_operand.special.condition);
    const Value specials = AddSpecials(product.special, c_operand.special);
    const Value terms = AddTerms(product.term, c_operand.term);
    return e_.Select(either_special, specials, terms);
  }

  /**
   * Emits frc, a plus the negated floor of a in the sum of Add. The fraction of a negative number
   * below 2^-24 in magnitude is the largest float below 1, never 1. A NaN keeps its bits, an
   * infinity gives the generated NaN and a denormal gives +0.
   *
   * @param a The float32 bits of the operand.
   * @return The float32 bits of the fraction.
   */
  Value Fraction(Value a) {
    const Value exponent_bits = Shift(IntOp::kShiftRight, a, 23);
    const Value exponent = With(IntOp::kAnd, exponent_bits, 0xFF);
    const Value fraction_field = With(IntOp::kAnd, a, 0x7FFFFF);
    const Value mantissa = With(IntOp::kOr, fraction_field, UINT32_C(0x800000));
    // At exponent 126 the mantissa has 31 fraction bits. Its negation modulo 1 is the fraction of
    // a negative number, and the arithmetic shift rounds it down.
    const Value magnitude = Shift(IntOp::kShiftLeft, mantissa, 7);
    const Value value = GetSigned(a, magnitude);
    const Value left_excess = With(IntOp::kSubtract, exponent, 126);
    const Value left_shift = With(IntOp::kMin, left_excess, 31);
    const Value half_exponent = e_.Constant(126);
    const Value right_excess = e_.Int(IntOp::kSubtract, half_exponent, exponent);
    const Value right_shift = With(IntOp::kMin, right_excess, 31);
    const Value shifted_left = e_.Int(IntOp::kShiftLeft, value, left_shift);
    const Value shifted_right = e_.Int(IntOp::kSignedShiftRight, value, right_shift);
    const Value is_left = e_.Compare(IntCompare::kSignedGreaterEqual, exponent, half_exponent);
    const Value shifted = e_.Select(is_left, shifted_left, shifted_right);
    const Value fraction = With(IntOp::kAnd, shifted, 0x7FFFFFFF);
    const Value zero = e_.Constant(0);
    const Value fraction_exponent = e_.Constant(150 - 31);
    const Value packed = Pack(zero, fraction, fraction_exponent);
    const Value one = e_.Constant(UINT32_C(0x3F800000));
    const Value is_unchanged = e_.Compare(IntCompare::kLess, a, one);
    const Value normal = e_.Select(is_unchanged, a, packed);
    const Value is_zero = e_.Compare(IntCompare::kEqual, exponent, zero);
    const Value finite = e_.Select(is_zero, zero, normal);
    const Value is_nan = IsNaN(a);
    const Value generated_nan = e_.Constant(kGeneratedNaN);
    const Value special = e_.Select(is_nan, a, generated_nan);
    const Value special_exponent = e_.Constant(0xFF);
    const Value is_special = e_.Compare(IntCompare::kEqual, exponent, special_exponent);
    return e_.Select(is_special, special, finite);
  }

  /** a and b have the same size, and addend is null without one. */
  Value Dot(std::span<const Value> a, std::span<const Value> b, const Value* addend) {
    Operand first = addend ? GetOperand(*addend) : GetProduct(a.back(), b.back());
    Special special{first.special.condition, WithGeneratedNaN(first.special.bits)};
    // In halves of the last mantissa bit at the exponent.
    Value sum = GetSigned(first.term.sign, Shift(IntOp::kShiftLeft, first.term.mantissa, 1));
    Value exponent = first.term.exponent;
    for (size_t i = a.size() - (addend ? 0 : 1); i-- > 0;) {
      const Operand product = GetProduct(a[i], b[i]);
      const Value carry = Shift(IntOp::kShiftRight, GetMagnitude(sum), 25);
      sum = e_.Int(IntOp::kSignedShiftRight, sum, carry);
      exponent = e_.Int(IntOp::kAdd, exponent, carry);
      const Value value =
          GetSigned(product.term.sign, Shift(IntOp::kShiftLeft, product.term.mantissa, 1));
      const Value larger_exponent = e_.Int(IntOp::kSignedMax, exponent, product.term.exponent);
      auto align = [&](Value term, Value term_exponent) {
        return e_.Int(
            IntOp::kSignedShiftRight, term,
            With(IntOp::kMin, e_.Int(IntOp::kSubtract, larger_exponent, term_exponent), 31));
      };
      const Value aligned_sum = align(sum, exponent);
      const Value aligned_value = align(value, product.term.exponent);
      sum = e_.Int(IntOp::kAdd, aligned_sum, aligned_value);
      exponent = larger_exponent;
      const Value product_special = WithGeneratedNaN(product.special.bits);
      const Value same_special = e_.Compare(IntCompare::kEqual, special.bits, product_special);
      const Value generated_nan = e_.Constant(kGeneratedNaN);
      const Value both_special = e_.Select(same_special, special.bits, generated_nan);
      special.bits =
          e_.Select(product.special.condition,
                    e_.Select(special.condition, both_special, product_special), special.bits);
      special.condition = e_.Logical(BoolOp::kOr, special.condition, product.special.condition);
    }
    const Value sign = With(IntOp::kAnd, sum, kSignBit);
    const Value magnitude = GetMagnitude(sum);
    const Value packed_exponent = With(IntOp::kSubtract, exponent, 1);
    const Value packed = Pack(sign, magnitude, packed_exponent);
    return e_.Select(special.condition, special.bits, packed);
  }

 private:
  static constexpr u32 kSignBit = UINT32_C(0x80000000);
  static constexpr u32 kInfinity = UINT32_C(0x7F800000);
  /** Below the exponent of every product, even after adding two of them. */
  static constexpr u32 kZeroExponent = static_cast<u32>(-1024);

  /** mantissa * 2^(exponent - 150), the mantissa 0 or 24 bits, the sign in bit 31. */
  struct Term {
    Value sign;
    Value mantissa;
    Value exponent;
  };
  /** The bits of an infinity or a NaN, if the condition is true. */
  struct Special {
    Value condition;
    Value bits;
  };
  struct Operand {
    Term term;
    Special special;
  };

  Value With(IntOp op, Value a, u32 b) { return e_.Int(op, a, e_.Constant(b)); }
  Value Shift(IntOp op, Value a, u32 shift) { return With(op, a, shift); }

  Value IsNaN(Value bits) {
    const Value magnitude = With(IntOp::kAnd, bits, 0x7FFFFFFF);
    const Value infinity = e_.Constant(kInfinity);
    return e_.Compare(IntCompare::kGreater, magnitude, infinity);
  }
  Value WithGeneratedNaN(Value bits) {
    const Value is_nan = IsNaN(bits);
    const Value generated_nan = e_.Constant(kGeneratedNaN);
    return e_.Select(is_nan, generated_nan, bits);
  }
  /** The value negated if bit 31 of the sign is set. */
  Value GetSigned(Value sign, Value value) {
    const Value mask = Shift(IntOp::kSignedShiftRight, sign, 31);
    return e_.Int(IntOp::kSubtract, e_.Int(IntOp::kXor, value, mask), mask);
  }
  Value GetMagnitude(Value value) { return GetSigned(value, value); }

  Operand GetOperand(Value bits) {
    const Value zero = e_.Constant(0);
    const Value exponent = With(IntOp::kAnd, Shift(IntOp::kShiftRight, bits, 23), 0xFF);
    const Value is_zero = e_.Compare(IntCompare::kEqual, exponent, zero);
    const Value mantissa = With(IntOp::kOr, With(IntOp::kAnd, bits, 0x7FFFFF), UINT32_C(0x800000));
    const Value sign = With(IntOp::kAnd, bits, kSignBit);
    const Value term_mantissa = e_.Select(is_zero, zero, mantissa);
    const Value term_exponent = e_.Select(is_zero, e_.Constant(kZeroExponent), exponent);
    const Value is_special = e_.Compare(IntCompare::kEqual, exponent, e_.Constant(0xFF));
    return {{sign, term_mantissa, term_exponent}, {is_special, bits}};
  }

  Operand GetProduct(Value a, Value b) {
    const Operand a_operand = GetOperand(a), b_operand = GetOperand(b);
    // The 47 or 48 bit product without its low 23 bits.
    const Value a_mantissa = Shift(IntOp::kShiftLeft, a_operand.term.mantissa, 8);
    const Value b_mantissa = Shift(IntOp::kShiftLeft, b_operand.term.mantissa, 1);
    const Value product = e_.Int(IntOp::kMultiplyHigh, a_mantissa, b_mantissa);
    const Value carry = Shift(IntOp::kShiftRight, product, 24);
    const Value is_nonzero = e_.Compare(IntCompare::kNotEqual, product, e_.Constant(0));
    const Value sign = e_.Int(IntOp::kXor, a_operand.term.sign, b_operand.term.sign);
    const Value exponent_sum =
        e_.Int(IntOp::kAdd, a_operand.term.exponent, b_operand.term.exponent);
    const Value carry_bias = With(IntOp::kSubtract, carry, 127);
    const Value exponent = e_.Int(IntOp::kAdd, exponent_sum, carry_bias);
    const Value term_sign = e_.Select(is_nonzero, sign, e_.Constant(0));
    const Value term_mantissa = e_.Int(IntOp::kShiftRight, product, carry);
    const Value is_special = e_.Logical(
        BoolOp::kAnd, is_nonzero,
        e_.Logical(BoolOp::kOr, a_operand.special.condition, b_operand.special.condition));
    const Value a_nan = IsNaN(a);
    const Value b_nan = IsNaN(b);
    const Value infinity = With(IntOp::kOr, sign, kInfinity);
    const Value b_or_infinity = e_.Select(b_nan, b, infinity);
    const Value special_bits = e_.Select(a_nan, a, b_or_infinity);
    return {{term_sign, term_mantissa, exponent}, {is_special, special_bits}};
  }

  /** Either is an infinity or a NaN. */
  Value AddSpecials(const Special& a, const Special& b) {
    const Value both = e_.Logical(BoolOp::kAnd, a.condition, b.condition);
    const Value opposite =
        e_.Logical(BoolOp::kAnd, both, e_.Compare(IntCompare::kNotEqual, a.bits, b.bits));
    const Value generated_nan = e_.Constant(kGeneratedNaN);
    const Value first = e_.Select(a.condition, a.bits, b.bits);
    const Value infinities = e_.Select(opposite, generated_nan, first);
    const Value a_nan = e_.Logical(BoolOp::kAnd, a.condition, IsNaN(a.bits));
    const Value b_nan = e_.Logical(BoolOp::kAnd, b.condition, IsNaN(b.bits));
    const Value b_or_infinities = e_.Select(b_nan, b.bits, infinities);
    return e_.Select(a_nan, a.bits, b_or_infinities);
  }

  Value AddTerms(const Term& a, const Term& b) {
    const Value a_larger = e_.Compare(IntCompare::kSignedGreaterEqual, a.exponent, b.exponent);
    const Value sign = e_.Select(a_larger, a.sign, b.sign);
    const Value larger = Shift(IntOp::kShiftLeft, e_.Select(a_larger, a.mantissa, b.mantissa), 1);
    const Value smaller = Shift(IntOp::kShiftLeft, e_.Select(a_larger, b.mantissa, a.mantissa), 1);
    const Value exponent = e_.Int(IntOp::kSignedMax, a.exponent, b.exponent);
    const Value shift =
        With(IntOp::kMin, GetMagnitude(e_.Int(IntOp::kSubtract, a.exponent, b.exponent)), 31);
    // Rounding the smaller term down takes the sum toward zero, the larger one's sign is positive.
    const Value sum =
        e_.Int(IntOp::kAdd, larger,
               e_.Int(IntOp::kSignedShiftRight,
                      GetSigned(e_.Int(IntOp::kXor, a.sign, b.sign), smaller), shift));
    // Terms that cancel have opposite signs, so they give +0, and only -0 + -0 gives -0.
    const Value zero_sign = e_.Int(IntOp::kAnd, a.sign, b.sign);
    const Value is_zero = e_.Compare(IntCompare::kEqual, sum, e_.Constant(0));
    const Value packed_sign = e_.Int(IntOp::kXor, sign, With(IntOp::kAnd, sum, kSignBit));
    const Value magnitude = GetMagnitude(sum);
    const Value packed_exponent = With(IntOp::kSubtract, exponent, 1);
    const Value packed = Pack(packed_sign, magnitude, packed_exponent);
    return e_.Select(is_zero, zero_sign, packed);
  }

  /** magnitude * 2^(exponent - 150) cut to 24 bits, or +0 for a magnitude of 0. */
  Value Pack(Value sign, Value magnitude, Value exponent) {
    const Value highest_bit = e_.HighestBit(With(IntOp::kOr, magnitude, 1));
    const Value mantissa =
        Shift(IntOp::kShiftRight,
              e_.Int(IntOp::kShiftLeft, magnitude, With(IntOp::kXor, highest_bit, 31)), 8);
    const Value is_zero = e_.Compare(IntCompare::kEqual, magnitude, e_.Constant(0));
    const Value zero = e_.Constant(0);
    const Value assembled = Assemble(
        sign, e_.Int(IntOp::kAdd, exponent, With(IntOp::kSubtract, highest_bit, 23)), mantissa);
    return e_.Select(is_zero, zero, assembled);
  }

  /** Overflow saturates and denormals are flushed. */
  Value Assemble(Value sign, Value exponent, Value mantissa) {
    const Value exponent_bits = Shift(IntOp::kShiftLeft, exponent, 23);
    const Value mantissa_bits = With(IntOp::kAnd, mantissa, 0x7FFFFF);
    const Value normal = e_.Int(IntOp::kOr, exponent_bits, mantissa_bits);
    const Value is_overflow =
        e_.Compare(IntCompare::kSignedGreaterEqual, exponent, e_.Constant(255));
    const Value max_normal = e_.Constant(0x7F7FFFFF);
    const Value saturated = e_.Select(is_overflow, max_normal, normal);
    const Value is_flushed = e_.Compare(IntCompare::kSignedGreaterEqual, e_.Constant(0), exponent);
    const Value zero = e_.Constant(0);
    const Value magnitude = e_.Select(is_flushed, zero, saturated);
    return e_.Int(IntOp::kOr, sign, magnitude);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::alu
