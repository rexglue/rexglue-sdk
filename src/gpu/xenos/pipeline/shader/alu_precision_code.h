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
 * Emits the steps of alu::AddBits, MultiplyBits, MultiplyAddBits and DotBits in integers, so the
 * rounding, denormals and NaNs don't depend on the host. Every shift is below 32. The emitter
 * provides, for 32-bit unsigned values and bools:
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
    return e_.Select(
        e_.Logical(BoolOp::kOr, a_operand.special.condition, b_operand.special.condition),
        AddSpecials(a_operand.special, b_operand.special),
        AddTerms(a_operand.term, b_operand.term));
  }

  Value Multiply(Value a, Value b) {
    const Operand product = GetProduct(a, b);
    return e_.Select(product.special.condition, product.special.bits,
                     Assemble(product.term.sign, product.term.exponent, product.term.mantissa));
  }

  Value MultiplyAdd(Value a, Value b, Value c) {
    const Operand product = GetProduct(a, b);
    const Operand c_operand = GetOperand(c);
    return e_.Select(
        e_.Logical(BoolOp::kOr, product.special.condition, c_operand.special.condition),
        AddSpecials(product.special, c_operand.special), AddTerms(product.term, c_operand.term));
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
      sum = e_.Int(IntOp::kAdd, align(sum, exponent), align(value, product.term.exponent));
      exponent = larger_exponent;
      const Value product_special = WithGeneratedNaN(product.special.bits);
      const Value both_special =
          e_.Select(e_.Compare(IntCompare::kEqual, special.bits, product_special), special.bits,
                    e_.Constant(kGeneratedNaN));
      special.bits =
          e_.Select(product.special.condition,
                    e_.Select(special.condition, both_special, product_special), special.bits);
      special.condition = e_.Logical(BoolOp::kOr, special.condition, product.special.condition);
    }
    return e_.Select(special.condition, special.bits,
                     Pack(With(IntOp::kAnd, sum, kSignBit), GetMagnitude(sum),
                          With(IntOp::kSubtract, exponent, 1)));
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
    return e_.Compare(IntCompare::kGreater, With(IntOp::kAnd, bits, 0x7FFFFFFF),
                      e_.Constant(kInfinity));
  }
  Value WithGeneratedNaN(Value bits) {
    return e_.Select(IsNaN(bits), e_.Constant(kGeneratedNaN), bits);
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
    return {{With(IntOp::kAnd, bits, kSignBit), e_.Select(is_zero, zero, mantissa),
             e_.Select(is_zero, e_.Constant(kZeroExponent), exponent)},
            {e_.Compare(IntCompare::kEqual, exponent, e_.Constant(0xFF)), bits}};
  }

  Operand GetProduct(Value a, Value b) {
    const Operand a_operand = GetOperand(a), b_operand = GetOperand(b);
    // The 47 or 48 bit product without its low 23 bits.
    const Value product =
        e_.Int(IntOp::kMultiplyHigh, Shift(IntOp::kShiftLeft, a_operand.term.mantissa, 8),
               Shift(IntOp::kShiftLeft, b_operand.term.mantissa, 1));
    const Value carry = Shift(IntOp::kShiftRight, product, 24);
    const Value is_nonzero = e_.Compare(IntCompare::kNotEqual, product, e_.Constant(0));
    const Value sign = e_.Int(IntOp::kXor, a_operand.term.sign, b_operand.term.sign);
    const Value exponent =
        e_.Int(IntOp::kAdd, e_.Int(IntOp::kAdd, a_operand.term.exponent, b_operand.term.exponent),
               With(IntOp::kSubtract, carry, 127));
    return {{e_.Select(is_nonzero, sign, e_.Constant(0)),
             e_.Int(IntOp::kShiftRight, product, carry), exponent},
            {e_.Logical(
                 BoolOp::kAnd, is_nonzero,
                 e_.Logical(BoolOp::kOr, a_operand.special.condition, b_operand.special.condition)),
             e_.Select(IsNaN(a), a, e_.Select(IsNaN(b), b, With(IntOp::kOr, sign, kInfinity)))}};
  }

  /** Either is an infinity or a NaN. */
  Value AddSpecials(const Special& a, const Special& b) {
    const Value both = e_.Logical(BoolOp::kAnd, a.condition, b.condition);
    const Value opposite =
        e_.Logical(BoolOp::kAnd, both, e_.Compare(IntCompare::kNotEqual, a.bits, b.bits));
    const Value infinities =
        e_.Select(opposite, e_.Constant(kGeneratedNaN), e_.Select(a.condition, a.bits, b.bits));
    return e_.Select(
        e_.Logical(BoolOp::kAnd, a.condition, IsNaN(a.bits)), a.bits,
        e_.Select(e_.Logical(BoolOp::kAnd, b.condition, IsNaN(b.bits)), b.bits, infinities));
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
    return e_.Select(e_.Compare(IntCompare::kEqual, sum, e_.Constant(0)), zero_sign,
                     Pack(e_.Int(IntOp::kXor, sign, With(IntOp::kAnd, sum, kSignBit)),
                          GetMagnitude(sum), With(IntOp::kSubtract, exponent, 1)));
  }

  /** magnitude * 2^(exponent - 150) cut to 24 bits, or +0 for a magnitude of 0. */
  Value Pack(Value sign, Value magnitude, Value exponent) {
    const Value highest_bit = e_.HighestBit(With(IntOp::kOr, magnitude, 1));
    const Value mantissa =
        Shift(IntOp::kShiftRight,
              e_.Int(IntOp::kShiftLeft, magnitude, With(IntOp::kXor, highest_bit, 31)), 8);
    return e_.Select(
        e_.Compare(IntCompare::kEqual, magnitude, e_.Constant(0)), e_.Constant(0),
        Assemble(sign, e_.Int(IntOp::kAdd, exponent, With(IntOp::kSubtract, highest_bit, 23)),
                 mantissa));
  }

  /** Overflow saturates and denormals are flushed. */
  Value Assemble(Value sign, Value exponent, Value mantissa) {
    const Value normal = e_.Int(IntOp::kOr, Shift(IntOp::kShiftLeft, exponent, 23),
                                With(IntOp::kAnd, mantissa, 0x7FFFFF));
    const Value saturated =
        e_.Select(e_.Compare(IntCompare::kSignedGreaterEqual, exponent, e_.Constant(255)),
                  e_.Constant(0x7F7FFFFF), normal);
    return e_.Int(IntOp::kOr, sign,
                  e_.Select(e_.Compare(IntCompare::kSignedGreaterEqual, e_.Constant(0), exponent),
                            e_.Constant(0), saturated));
  }

  Emitter& e_;
};

}  // namespace rex::gpu::alu
