/**
 * @file        xenos/shader/float16_code.h
 * @brief       The shader code steps of the Xenos float16 decode and encode, written once for the
 * shader translators.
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

namespace rex::gpu::float16 {

/**
 * Emits the conversion of a Xenos float16 to float32 bits in integers, so denormals and exponent
 * 31 don't depend on the host. Vertex fetches and texture fetches read a float16 the same way.
 *
 * With sign s, exponent e and mantissa m of the 16 bits:
 * - e = 0 gives (-1)^s * m * 2^-24. Denormals keep their values as normal float32 values, and
 *   0x8000 gives -0.
 * - e = 1 to 31 gives (-1)^s * (1 + m / 1024) * 2^(e - 15). Exponent 31 is a normal exponent, so
 *   0x7C00 gives 65536 and 0x7FFF gives 131008.
 * - No input gives an infinity or a NaN, and every result is exact.
 *
 * The sign mode and the number mode of a texture fetch constant don't change the result.
 *
 * The emitter provides, for 32-bit unsigned values and bools, each a scalar or a vector with the
 * steps applied to every component:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value HighestBit(Value), the index of the highest set bit, with any result for 0.
 *
 * Decode uses alu::IntOp kAnd, kOr, kShiftLeft, kAdd and kSubtract, and alu::IntCompare kEqual and
 * kLess. Every shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class DecodeCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the decode steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit DecodeCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the conversion of float16 values to float32 bits.
   *
   * @param half The float16 in bits 0 to 15 of each component. Bits 16 to 31 are ignored, so a
   *     word of two packed values needs no mask for the low one.
   * @return The float32 bits of each component. The caller applies an exponent bias to them and
   *     casts them to a float.
   */
  Value Decode(Value half) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value magnitude = With(alu::IntOp::kAnd, half, 0x7FFF);
    // Exponents 1 to 31. The fields move to their float32 places and the exponent grows by
    // 127 - 15.
    const Value normal_fields = With(alu::IntOp::kShiftLeft, magnitude, 13);
    const Value normal = With(alu::IntOp::kAdd, normal_fields, kExponentOffset << 23);
    // Exponent 0. The highest set bit of the mantissa, 9 or below, moves to bit 23, where it adds
    // 1 to the exponent field below it. The OR gives a zero a set bit for emitters with no
    // HighestBit of 0, and a zero is replaced below.
    const Value nonzero = With(alu::IntOp::kOr, magnitude, 1);
    const Value highest_bit = e_.HighestBit(nonzero);
    const Value top_bit = e_.Constant(23);
    const Value shift = e_.Int(alu::IntOp::kSubtract, top_bit, highest_bit);
    const Value denormal_mantissa = e_.Int(alu::IntOp::kShiftLeft, magnitude, shift);
    const Value denormal_exponent = With(alu::IntOp::kAdd, highest_bit, kDenormalExponentBase);
    const Value denormal_exponent_field = With(alu::IntOp::kShiftLeft, denormal_exponent, 23);
    const Value denormal = e_.Int(alu::IntOp::kAdd, denormal_mantissa, denormal_exponent_field);
    const Value zero = e_.Constant(0);
    const Value is_zero = e_.Compare(alu::IntCompare::kEqual, magnitude, zero);
    const Value below_normal = e_.Select(is_zero, zero, denormal);
    const Value lowest_normal = e_.Constant(kLowestNormal);
    const Value is_below_normal = e_.Compare(alu::IntCompare::kLess, magnitude, lowest_normal);
    const Value bits = e_.Select(is_below_normal, below_normal, normal);
    const Value sign_at_31 = With(alu::IntOp::kShiftLeft, half, 16);
    const Value sign = With(alu::IntOp::kAnd, sign_at_31, UINT32_C(0x80000000));
    return e_.Int(alu::IntOp::kOr, bits, sign);
  }

 private:
  /** The lowest float16 magnitude with exponent 1, the first that is not a denormal. */
  static constexpr u32 kLowestNormal = 0x0400;
  /** The float32 exponent field of a float16 exponent field of 0, for exponents 1 to 31. */
  static constexpr u32 kExponentOffset = 127 - 15;
  /**
   * The float32 exponent field of a denormal with its highest set bit at index 0, less the 1 that
   * the bit adds. The denormal is 2^-24, exponent field 103.
   */
  static constexpr u32 kDenormalExponentBase = 127 - 24 - 1;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Emitter& e_;
};

/**
 * Emits the conversion of float32 bits to a Xenos float16 in integers, as a memory export converts
 * them.
 *
 * - The value is rounded to the nearest float16. One halfway between two has the larger magnitude.
 * - Magnitudes below 2^-14 give denormals, and exponent 31 is a normal exponent.
 * - Magnitudes of 131040 and above, infinities and NaNs give 0x7FFF with their sign.
 *
 * The emitter provides what DecodeCodeEmitter requires but HighestBit. Encode uses alu::IntOp kAnd,
 * kOr, kShiftRight, kAdd, kSubtract and kMin, and alu::IntCompare kLess. Every shift is below 32,
 * and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class EncodeCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the encode steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit EncodeCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the conversion of float32 values to float16 values.
   *
   * @param bits The float32 bits of each component.
   * @return The float16 in bits 0 to 15 of each component, with bits 16 to 31 clear.
   */
  Value Encode(Value bits) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value magnitude = With(alu::IntOp::kAnd, bits, 0x7FFFFFFF);
    // Both cases have the float16 above 13 fractional bits.
    const Value normal = With(alu::IntOp::kSubtract, magnitude, kExponentOffset << 23);
    const Value exponent = With(alu::IntOp::kShiftRight, magnitude, 23);
    const Value lowest_exponent = e_.Constant(kExponentOffset + 1);
    const Value unlimited_shift = e_.Int(alu::IntOp::kSubtract, lowest_exponent, exponent);
    // A shift by 24 clears the mantissa.
    const Value shift = With(alu::IntOp::kMin, unlimited_shift, 24);
    const Value fraction = With(alu::IntOp::kAnd, magnitude, 0x7FFFFF);
    const Value mantissa = With(alu::IntOp::kOr, fraction, 0x800000);
    const Value denormal = e_.Int(alu::IntOp::kShiftRight, mantissa, shift);
    const Value lowest_normal = e_.Constant((kExponentOffset + 1) << 23);
    const Value is_denormal = e_.Compare(alu::IntCompare::kLess, magnitude, lowest_normal);
    const Value fixed = e_.Select(is_denormal, denormal, normal);
    const Value biased = With(alu::IntOp::kAdd, fixed, 0x1000);
    const Value rounded = With(alu::IntOp::kShiftRight, biased, 13);
    const Value limited = With(alu::IntOp::kMin, rounded, 0x7FFF);
    const Value sign_at_15 = With(alu::IntOp::kShiftRight, bits, 16);
    const Value sign = With(alu::IntOp::kAnd, sign_at_15, 0x8000);
    return e_.Int(alu::IntOp::kOr, limited, sign);
  }

 private:
  /** The float32 exponent field of a float16 exponent field of 0, for exponents 1 to 31. */
  static constexpr u32 kExponentOffset = 127 - 15;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::float16
