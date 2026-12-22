/**
 * @file        xenos/shader/alu_flush_code.h
 * @brief       The shader code steps of the Xenos denormal flush of compare operands, written once
 * for the shader translators.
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
 * Emits the denormal flush of a compare operand in integers, so the compare result doesn't depend
 * on the denormal mode of the host.
 *
 * The console reads a denormal operand of a compare as a zero of the same sign, in both shader
 * stages. With the float32 bits of the operand:
 * - an exponent field of 0 gives the sign bit alone, so a denormal gives a zero of its sign and a
 *   zero keeps its bits
 * - every other exponent field gives the bits unchanged, so a normal number, an infinity and a NaN
 *   with its payload keep their bits
 *
 * A flushed value is a zero, a normal number, an infinity or a NaN, and a float compare of two
 * such values has one IEEE result on every host.
 *
 * The flush is for the value a compare reads, never for the value an operation returns. The
 * operations that select an operand (max, min and the conditional moves) compare the flushed
 * operands and return the selected operand with its unflushed bits.
 *
 * The operands to flush:
 * - both operands of seq, sne, sgt and sge, and the operand of their scalar forms
 * - the operand that cndeq, cndge and cndgt compare with 0
 * - the operands of the set predicate and the kill compares
 * - both operands of max, min and their scalar forms, and of the maxa, maxas and maxasf results
 * - the four components that max4 compares
 * - the three components of cube, before the major axis compares and the face sign compare. The
 *   multiply of the major axis takes the unflushed component
 * - the operand of floor and frc and their scalar forms, and the value that maxasf takes the
 *   floor of for the address register
 *
 * The alpha test is the exception. The console keeps denormals there, and its operands are not
 * flushed.
 *
 * The emitter provides, for 32-bit unsigned values and bools, each a scalar or a vector with the
 * steps applied to every component:
 * - Value Constant(u32);
 * - Value Int(IntOp, Value, Value);
 * - Value Compare(IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * Flush uses IntOp kAnd and IntCompare kEqual. No step is a shift or a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class FlushCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the flush steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit FlushCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the flush of float32 values that a compare reads.
   *
   * @param bits The float32 bits of each component, with the absolute value and the negation of
   *     the operand applied.
   * @return The bits of each component for the compare, a zero of the same sign for a denormal.
   *     The caller casts them to a float for the compare and keeps the unflushed value for the
   *     result.
   */
  Value Flush(Value bits) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value exponent_mask = e_.Constant(kExponentMask);
    const Value exponent_field = e_.Int(IntOp::kAnd, bits, exponent_mask);
    const Value zero = e_.Constant(0);
    const Value is_zero_or_denormal = e_.Compare(IntCompare::kEqual, exponent_field, zero);
    const Value sign_mask = e_.Constant(kSignBit);
    const Value sign = e_.Int(IntOp::kAnd, bits, sign_mask);
    return e_.Select(is_zero_or_denormal, sign, bits);
  }

 private:
  static constexpr u32 kSignBit = UINT32_C(0x80000000);
  static constexpr u32 kExponentMask = UINT32_C(0x7F800000);

  Emitter& e_;
};

}  // namespace rex::gpu::alu
