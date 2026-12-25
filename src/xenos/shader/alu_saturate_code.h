/**
 * @file        xenos/shader/alu_saturate_code.h
 * @brief       The shader code steps of the Xenos saturate modifier, written once for the shader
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
 * Emits the saturate modifier of an ALU result in integers. The vector and the scalar operation
 * have the same modifier in both shader stages. With the float32 bits of the result:
 * - a NaN keeps its bits, where a host saturate gives 0
 * - any other value with the sign bit set gives +0, which includes -0 and a negative denormal
 * - a value above 1.0 gives 1.0
 * - every other value keeps its bits, which includes a positive denormal
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(IntOp, Value, Value);
 * - Value Compare(IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class SaturateCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the saturate steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit SaturateCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the saturation of a result.
   *
   * @param bits The float32 bits of the result of the operation.
   * @return The float32 bits of the saturated result.
   */
  Value Saturate(Value bits) {
    const Value one = e_.Constant(UINT32_C(0x3F800000));
    const Value limited = e_.Int(IntOp::kMin, bits, one);
    const Value zero = e_.Constant(0);
    const Value is_positive = e_.Compare(IntCompare::kSignedGreaterEqual, bits, zero);
    const Value clamped = e_.Select(is_positive, limited, zero);
    const Value magnitude_mask = e_.Constant(UINT32_C(0x7FFFFFFF));
    const Value magnitude = e_.Int(IntOp::kAnd, bits, magnitude_mask);
    const Value infinity = e_.Constant(UINT32_C(0x7F800000));
    const Value is_nan = e_.Compare(IntCompare::kGreater, magnitude, infinity);
    return e_.Select(is_nan, bits, clamped);
  }

 private:
  Emitter& e_;
};

}  // namespace rex::gpu::alu
