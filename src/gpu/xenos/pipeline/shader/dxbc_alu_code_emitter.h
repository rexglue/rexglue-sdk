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
 * @modified    Rien Gupta, 2026 - Moved the code emitter of the DXBC shader translator here
 */

#pragma once

#include <array>

#include <rex/assert.h>
#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"

namespace rex::gpu {

class DXBCShaderTranslator::ALUCodeEmitter {
 public:
  using Value = dxbc::Src;

  /**
   * Values are the components in mask of a temp, or with a mask of 0 single components, 4 to a
   * temp. The temps are released on destruction.
   */
  ALUCodeEmitter(DXBCShaderTranslator& translator, u32 mask)
      : translator_(translator), a_(translator.a_), mask_(mask) {}
  ~ALUCodeEmitter() { translator_.PopSystemTemp(temp_count_); }
  ALUCodeEmitter(const ALUCodeEmitter&) = delete;
  ALUCodeEmitter& operator=(const ALUCodeEmitter&) = delete;

  Value Constant(u32 value) { return dxbc::Src::LU(value); }
  /** One for each component of the mask, at its position. */
  Value Constants(const std::array<u32, 4>& values) { return dxbc::Src::LP(values.data()); }
  Value Int(alu::IntOp op, const Value& a, const Value& b) {
    const auto [dest, result] = NewValue();
    switch (op) {
      case alu::IntOp::kAnd:
        a_.OpAnd(dest, a, b);
        break;
      case alu::IntOp::kOr:
        a_.OpOr(dest, a, b);
        break;
      case alu::IntOp::kXor:
        a_.OpXOr(dest, a, b);
        break;
      case alu::IntOp::kShiftLeft:
        a_.OpIShL(dest, a, b);
        break;
      case alu::IntOp::kShiftRight:
        a_.OpUShR(dest, a, b);
        break;
      case alu::IntOp::kAdd:
        a_.OpIAdd(dest, a, b);
        break;
      case alu::IntOp::kSubtract:
        a_.OpIAdd(dest, a, -b);
        break;
      case alu::IntOp::kMultiply:
        a_.OpUMul(dxbc::Dest::Null(), dest, a, b);
        break;
      case alu::IntOp::kMin:
        a_.OpUMin(dest, a, b);
        break;
      case alu::IntOp::kMax:
        a_.OpUMax(dest, a, b);
        break;
      case alu::IntOp::kSignedMax:
        a_.OpIMax(dest, a, b);
        break;
    }
    return result;
  }
  Value Compare(alu::IntCompare op, const Value& a, const Value& b) {
    const auto [dest, result] = NewValue();
    switch (op) {
      case alu::IntCompare::kEqual:
        a_.OpIEq(dest, a, b);
        break;
      case alu::IntCompare::kNotEqual:
        a_.OpINE(dest, a, b);
        break;
      case alu::IntCompare::kLess:
        a_.OpULT(dest, a, b);
        break;
      case alu::IntCompare::kGreaterEqual:
        a_.OpUGE(dest, a, b);
        break;
      case alu::IntCompare::kGreater:
        a_.OpULT(dest, b, a);
        break;
      case alu::IntCompare::kSignedGreaterEqual:
        a_.OpIGE(dest, a, b);
        break;
    }
    return result;
  }
  Value Select(const Value& condition, const Value& if_true, const Value& if_false) {
    const auto [dest, result] = NewValue();
    a_.OpMovC(dest, condition, if_true, if_false);
    return result;
  }
  Value HighestBit(const Value& value) {
    // firstbit_hi counts from the top, 0xFFFFFFFF for 0.
    const auto [dest, first_bit_high] = NewValue();
    a_.OpFirstBitHi(dest, value);
    return Int(alu::IntOp::kXor, first_bit_high, Constant(31));
  }
  std::array<Value, 4> Coefficients(alu::ScalarEstimateOp op, const Value& segment) {
    REX_ASSERT(segment.type == dxbc::OperandType::kTemp && !segment.absolute && !segment.negate);
    translator_.estimate_coefficients_used_ = true;
    const u32 row_temp = PushTemp();
    a_.OpMov(dxbc::Dest::R(row_temp),
             dxbc::Src::ICB(dxbc::Index(segment.index_1d.index, segment.swizzle & 3,
                                        static_cast<u32>(op) * 32)));
    return {dxbc::Src::R(row_temp, dxbc::Src::kXXXX), dxbc::Src::R(row_temp, dxbc::Src::kYYYY),
            dxbc::Src::R(row_temp, dxbc::Src::kZZZZ), dxbc::Src::R(row_temp, dxbc::Src::kWWWW)};
  }
  /** Applies float modifiers before the value is used as bits. */
  Value Bits(const Value& value) {
    if (!value.absolute && !value.negate) {
      return value;
    }
    const auto [dest, result] = NewValue();
    a_.OpMov(dest, value);
    return result;
  }

  Value FloatConstant(f32 value) { return dxbc::Src::LF(value); }
  Value Float(alu::FloatOp op, const Value& a, const Value& b) {
    const auto [dest, result] = NewValue();
    switch (op) {
      case alu::FloatOp::kAdd:
        a_.OpAdd(dest, a, b);
        break;
      case alu::FloatOp::kSubtract:
        a_.OpAdd(dest, a, -b);
        break;
      case alu::FloatOp::kMultiply:
        a_.OpMul(dest, a, b);
        break;
    }
    return result;
  }
  Value Absolute(const Value& a) { return a.Abs(); }
  Value Compare(alu::FloatCompare op, const Value& a, const Value& b) {
    const auto [dest, result] = NewValue();
    switch (op) {
      case alu::FloatCompare::kEqual:
        a_.OpEq(dest, a, b);
        break;
      case alu::FloatCompare::kNotEqual: {
        // ne is unordered, true for NaN.
        const auto [greater_dest, greater] = NewValue();
        a_.OpLT(dest, a, b);
        a_.OpLT(greater_dest, b, a);
        return Logical(alu::BoolOp::kOr, result, greater);
      }
      case alu::FloatCompare::kLess:
        a_.OpLT(dest, a, b);
        break;
    }
    return result;
  }
  Value Logical(alu::BoolOp op, const Value& a, const Value& b) {
    const auto [dest, result] = NewValue();
    switch (op) {
      case alu::BoolOp::kAnd:
        a_.OpAnd(dest, a, b);
        break;
      case alu::BoolOp::kOr:
        a_.OpOr(dest, a, b);
        break;
      case alu::BoolOp::kNotEqual:
        a_.OpXOr(dest, a, b);
        break;
    }
    return result;
  }
  Value StepDown(const Value& a) {
    const auto [dest, result] = NewValue();
    a_.OpIAdd(dest, a, dxbc::Src::LI(-1));
    return result;
  }

 private:
  u32 PushTemp() {
    ++temp_count_;
    return translator_.PushSystemTemp();
  }
  struct NewValueResult {
    dxbc::Dest dest;
    Value value;
  };
  NewValueResult NewValue() {
    if (mask_) {
      const u32 temp = PushTemp();
      return {dxbc::Dest::R(temp, mask_), dxbc::Src::R(temp)};
    }
    if (component_temp_ == UINT32_MAX || next_component_ >= 4) {
      component_temp_ = PushTemp();
      next_component_ = 0;
    }
    const u32 component = next_component_++;
    return {dxbc::Dest::R(component_temp_, u32{1} << component),
            dxbc::Src::R(component_temp_).Select(component)};
  }

  DXBCShaderTranslator& translator_;
  dxbc::Assembler& a_;
  u32 mask_;
  u32 temp_count_ = 0;
  u32 component_temp_ = UINT32_MAX;
  u32 next_component_ = 0;
};

}  // namespace rex::gpu
