/**
 * @file        tests/unit/gpu/cpu_code_emitter.h
 * @brief       A code emitter that runs the shader code steps on the CPU.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <cmath>

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::test {

/**
 * Runs the shader code steps on the CPU. A zero's highest bit is -1 as SPIR-V FindUMsb gives it,
 * or 32 as 31 XOR DXBC firstbit_hi gives it.
 */
class CPUCodeEmitter {
 public:
  using Value = u32;
  using Float = f32;

  explicit CPUCodeEmitter(bool zero_highest_bit_32 = false)
      : zero_highest_bit_32_(zero_highest_bit_32) {}

  /** Whether a shift was by 32 or more, or a select was of a value that is not a bool. */
  bool IsMisused() const { return misused_; }

  Value Constant(u32 value) { return value; }
  Value Int(gpu::alu::IntOp op, u32 a, u32 b) {
    switch (op) {
      case gpu::alu::IntOp::kAnd:
        return a & b;
      case gpu::alu::IntOp::kOr:
        return a | b;
      case gpu::alu::IntOp::kXor:
        return a ^ b;
      case gpu::alu::IntOp::kShiftLeft:
        misused_ |= b >= 32;
        return a << (b & 31);
      case gpu::alu::IntOp::kShiftRight:
        misused_ |= b >= 32;
        return a >> (b & 31);
      case gpu::alu::IntOp::kAdd:
        return a + b;
      case gpu::alu::IntOp::kSubtract:
        return a - b;
      case gpu::alu::IntOp::kMultiplyHigh:
        return static_cast<u32>((u64{a} * b) >> 32);
      case gpu::alu::IntOp::kMin:
        return std::min(a, b);
      case gpu::alu::IntOp::kMax:
        return std::max(a, b);
      case gpu::alu::IntOp::kSignedShiftRight:
        misused_ |= b >= 32;
        return static_cast<u32>(static_cast<i32>(a) >> (b & 31));
      case gpu::alu::IntOp::kSignedMax:
        return static_cast<u32>(std::max(static_cast<i32>(a), static_cast<i32>(b)));
    }
    return 0;
  }
  /** The low 32 bits of the unsigned product. */
  Value MultiplyLow(u32 a, u32 b) const { return a * b; }
  Value Compare(gpu::alu::IntCompare op, u32 a, u32 b) {
    switch (op) {
      case gpu::alu::IntCompare::kEqual:
        return a == b;
      case gpu::alu::IntCompare::kNotEqual:
        return a != b;
      case gpu::alu::IntCompare::kLess:
        return a < b;
      case gpu::alu::IntCompare::kGreater:
        return a > b;
      case gpu::alu::IntCompare::kSignedGreaterEqual:
        return static_cast<i32>(a) >= static_cast<i32>(b);
    }
    return 0;
  }
  Value Select(u32 condition, u32 if_true, u32 if_false) {
    misused_ |= condition > 1;
    return condition ? if_true : if_false;
  }
  Value HighestBit(u32 value) const {
    if (!value) {
      return zero_highest_bit_32_ ? 32 : UINT32_MAX;
    }
    return 31 - static_cast<u32>(std::countl_zero(value));
  }
  Value Logical(gpu::alu::BoolOp op, u32 a, u32 b) {
    switch (op) {
      case gpu::alu::BoolOp::kAnd:
        return a & b;
      case gpu::alu::BoolOp::kOr:
        return a | b;
    }
    return 0;
  }

  Float FloatConstant(f32 value) const { return value; }
  Float FloatAdd(f32 a, f32 b) const { return a + b; }
  Float FloatSubtract(f32 a, f32 b) const { return a - b; }
  Float FloatMultiply(f32 a, f32 b) const { return a * b; }
  Float FloatDivide(f32 a, f32 b) const { return a / b; }
  Float FloatMin(f32 a, f32 b) const { return std::fmin(a, b); }
  Float FloatMax(f32 a, f32 b) const { return std::fmax(a, b); }
  Float FloatAbs(f32 a) const { return std::fabs(a); }
  Float FloatTruncate(f32 a) const { return std::trunc(a); }
  Float CopySign(f32 magnitude, f32 sign) const { return std::copysign(magnitude, sign); }
  Value FloatLess(f32 a, f32 b) const { return a < b; }
  Float FloatSelect(u32 condition, f32 if_true, f32 if_false) {
    misused_ |= condition > 1;
    return condition ? if_true : if_false;
  }

 private:
  bool zero_highest_bit_32_;
  bool misused_ = false;
};

}  // namespace rex::test
