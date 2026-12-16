/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2018 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <cfloat>
#include <cmath>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include <rex/bit.h>

namespace rex::gpu {
using namespace xenos::ucode;

void DXBCShaderTranslator::KillPixel(bool condition, const dxbc::Src& condition_src,
                                     u8 memexport_em_potentially_written_before) {
  if (!IsPixelShader()) {
    return;
  }
  a_.OpIf(condition, condition_src);
  // Perform outstanding memory exports before the invocation goes inactive and UAV writes stop.
  ExportToMemory(memexport_em_potentially_written_before);
  // Lanes continue after discard because other lanes in the quad may need them for derivatives.
  a_.OpDiscard(true, dxbc::Src::LU(UINT32_MAX));
  if (edram_rov_used_) {
    a_.OpMov(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::LU(0));
  }
  a_.OpEndIf();
}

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

void DXBCShaderTranslator::EmitALUAdd(const dxbc::Dest& dest, const dxbc::Src& a,
                                      const dxbc::Src& b) {
  if (!RoundsTowardZero()) {
    a_.OpAdd(dest, a, b);
    return;
  }
  ALUCodeEmitter emitter(*this, dest.write_mask);
  a_.OpMov(dest, alu::EmitAddTowardZero(emitter, a, b));
}

void DXBCShaderTranslator::EmitALUMultiply(const dxbc::Dest& dest, const dxbc::Src& a,
                                           const dxbc::Src& b) {
  if (!RoundsTowardZero()) {
    a_.OpMul(dest, a, b);
    return;
  }
  ALUCodeEmitter emitter(*this, dest.write_mask);
  a_.OpMov(dest, alu::EmitMultiplyTowardZero(emitter, a, b));
}

void DXBCShaderTranslator::EmitALUFraction(const dxbc::Dest& dest, const dxbc::Src& a) {
  if (!RoundsTowardZero()) {
    a_.OpFrc(dest, a);
    return;
  }
  u32 floor_temp = PushSystemTemp();
  a_.OpRoundNI(dxbc::Dest::R(floor_temp, dest.write_mask), a);
  EmitALUAdd(dest, a, -dxbc::Src::R(floor_temp));
  PopSystemTemp();
}

void DXBCShaderTranslator::EmitScalarEstimate(alu::ScalarEstimateOp op, const dxbc::Src& value) {
  dxbc::Dest ps_dest(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0001));
  dxbc::Src ps_src(dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX));
  if (alu_precision_.exact_scalar_estimates && IsVertexShader() &&
      (alu_precision_.all_vertex_results || alu_result_rounding_sensitive_)) {
    ALUCodeEmitter emitter(*this, 0);
    a_.OpMov(ps_dest, alu::EmitScalarEstimate(emitter, op, emitter.Bits(value)));
    return;
  }
  switch (op) {
    case alu::ScalarEstimateOp::kRcp:
      a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), value);
      break;
    case alu::ScalarEstimateOp::kRsq:
      a_.OpSqRt(ps_dest, value);
      a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      break;
    case alu::ScalarEstimateOp::kSqrt:
      a_.OpSqRt(ps_dest, value);
      break;
    case alu::ScalarEstimateOp::kExp:
      a_.OpExp(ps_dest, value);
      break;
    case alu::ScalarEstimateOp::kLog:
      a_.OpLog(ps_dest, value);
      break;
  }
  ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
}

void DXBCShaderTranslator::ProcessVectorAluOperation(const ParsedALUInstruction& instr,
                                                     u8 memexport_em_potentially_written_before,
                                                     u32& result_swizzle, bool& predicate_written) {
  result_swizzle = dxbc::Src::kXYZW;
  predicate_written = false;

  u32 used_result_components = instr.vector_and_constant_result.GetUsedResultComponents();
  if (!used_result_components &&
      !xenos::ucode::GetAluVectorOpcodeTraits(instr.vector_opcode).changed_state) {
    return;
  }

  u32 operand_count;
  if (instr.vector_opcode == AluVectorOpcode::kCube) {
    operand_count = 1;
  } else {
    operand_count = instr.vector_operand_count;
  }
  u32 operand_needed_components[3];
  for (u32 i = 0; i < operand_count; ++i) {
    operand_needed_components[i] = xenos::ucode::GetAluVectorOpNeededSourceComponents(
        instr.vector_opcode, i + 1, used_result_components);
  }
  if (instr.vector_opcode == AluVectorOpcode::kCube) {
    operand_needed_components[0] &= 0b1101;
  }
  dxbc::Src operands[3]{dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f)};
  u32 operand_temps = 0;
  for (u32 i = 0; i < operand_count; ++i) {
    bool operand_temp_pushed = false;
    operands[i] =
        LoadOperand(instr.vector_operands[i], operand_needed_components[i], operand_temp_pushed);
    operand_temps += static_cast<u32>(operand_temp_pushed);
  }
  // Every return from here on must PopSystemTemp(operand_temps).

  dxbc::Dest per_component_dest(dxbc::Dest::R(system_temp_result_, used_result_components));
  switch (instr.vector_opcode) {
    case AluVectorOpcode::kAdd:
      EmitALUAdd(per_component_dest, operands[0], operands[1]);
      break;
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad: {
      // DXBC mad is avoided to prevent fused multiply add.
      EmitALUMultiply(per_component_dest, operands[0], operands[1]);
      u32 multiplicands_different =
          used_result_components &
          ~instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]);
      if (multiplicands_different) {
        // Shader Model 3 gives +-0 or denormal * anything = +0.
        u32 is_zero_temp = PushSystemTemp();
        a_.OpMin(dxbc::Dest::R(is_zero_temp, multiplicands_different), operands[0].Abs(),
                 operands[1].Abs());
        // min need not flush denormals, but eq does.
        a_.OpEq(dxbc::Dest::R(is_zero_temp, multiplicands_different), dxbc::Src::R(is_zero_temp),
                dxbc::Src::LF(0.0f));
        // `0 + term` is not replaced with movc of the term because +0 + -0 must be +0.
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, multiplicands_different),
                  dxbc::Src::R(is_zero_temp), dxbc::Src::LF(0.0f),
                  dxbc::Src::R(system_temp_result_));
        PopSystemTemp();
      }
      if (instr.vector_opcode == AluVectorOpcode::kMad) {
        EmitALUAdd(per_component_dest, dxbc::Src::R(system_temp_result_), operands[2]);
      }
    } break;

    case AluVectorOpcode::kMax:
    case AluVectorOpcode::kMin: {
      u32 identical = instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) &
                      used_result_components;
      u32 different = used_result_components & ~identical;
      if (different) {
        // Shader Model 3 NaN behavior (`a op b ? a : b`, not fmax/fmin).
        if (instr.vector_opcode == AluVectorOpcode::kMin) {
          a_.OpLT(dxbc::Dest::R(system_temp_result_, different), operands[0], operands[1]);
        } else {
          a_.OpGE(dxbc::Dest::R(system_temp_result_, different), operands[0], operands[1]);
        }
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, different), dxbc::Src::R(system_temp_result_),
                  operands[0], operands[1]);
      }
      if (identical) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, identical), operands[0]);
      }
    } break;

    case AluVectorOpcode::kSeq:
      a_.OpEq(per_component_dest, operands[0], operands[1]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
      break;
    case AluVectorOpcode::kSgt:
      a_.OpLT(per_component_dest, operands[1], operands[0]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
      break;
    case AluVectorOpcode::kSge:
      a_.OpGE(per_component_dest, operands[0], operands[1]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
      break;
    case AluVectorOpcode::kSne:
      a_.OpNE(per_component_dest, operands[0], operands[1]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
      break;

    case AluVectorOpcode::kFrc:
      EmitALUFraction(per_component_dest, operands[0]);
      break;
    case AluVectorOpcode::kTrunc:
      a_.OpRoundZ(per_component_dest, operands[0]);
      break;
    case AluVectorOpcode::kFloor:
      a_.OpRoundNI(per_component_dest, operands[0]);
      break;

    case AluVectorOpcode::kCndEq:
      a_.OpEq(per_component_dest, operands[0], dxbc::Src::LF(0.0f));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_), operands[1], operands[2]);
      break;
    case AluVectorOpcode::kCndGe:
      a_.OpGE(per_component_dest, operands[0], dxbc::Src::LF(0.0f));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_), operands[1], operands[2]);
      break;
    case AluVectorOpcode::kCndGt:
      a_.OpLT(per_component_dest, dxbc::Src::LF(0.0f), operands[0]);
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_), operands[1], operands[2]);
      break;

    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add: {
      u32 component_count;
      if (instr.vector_opcode == AluVectorOpcode::kDp2Add) {
        component_count = 2;
      } else if (instr.vector_opcode == AluVectorOpcode::kDp3) {
        component_count = 3;
      } else {
        component_count = 4;
      }
      result_swizzle = dxbc::Src::kXXXX;
      u32 different = static_cast<u32>((1 << component_count) - 1) &
                      ~instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]);
      for (u32 i = 0; i < component_count; ++i) {
        EmitALUMultiply(dxbc::Dest::R(system_temp_result_, i ? 0b0010 : 0b0001),
                        operands[0].SelectFromSwizzled(i), operands[1].SelectFromSwizzled(i));
        if ((different & (1 << i)) != 0) {
          // SM3 +-0 or denormal * anything = +0, `0 + term` stays as +0 + -0 must be +0.
          a_.OpMin(dxbc::Dest::R(system_temp_result_, 0b0100),
                   operands[0].SelectFromSwizzled(i).Abs(),
                   operands[1].SelectFromSwizzled(i).Abs());
          a_.OpEq(dxbc::Dest::R(system_temp_result_, 0b0100),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f));
          a_.OpMovC(dxbc::Dest::R(system_temp_result_, i ? 0b0010 : 0b0001),
                    dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f),
                    dxbc::Src::R(system_temp_result_, i ? dxbc::Src::kYYYY : dxbc::Src::kXXXX));
        }
        if (i) {
          // DXBC dp# and mad are avoided to prevent fused multiply add.
          EmitALUAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                     dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                     dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
        }
      }
      if (component_count == 2) {
        EmitALUAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                   operands[2].SelectFromSwizzled(0));
      }
    } break;

    case AluVectorOpcode::kCube: {
      // operands[0] is .z_xy, the result is T coordinate, S coordinate, 2 * major axis, face ID.
      constexpr u32 kCubeX = 2, kCubeY = 3, kCubeZ = 0;
      dxbc::Src cube_x_src(operands[0].SelectFromSwizzled(kCubeX));
      dxbc::Src cube_y_src(operands[0].SelectFromSwizzled(kCubeY));
      dxbc::Src cube_z_src(operands[0].SelectFromSwizzled(kCubeZ));
      a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0011), cube_z_src.Abs(),
              operands[0].SwizzleSwizzled(kCubeX | (kCubeY << 2)).Abs());
      a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      dxbc::Dest tc_dest(dxbc::Dest::R(system_temp_result_, 0b0001));
      dxbc::Dest sc_dest(dxbc::Dest::R(system_temp_result_, 0b0010));
      dxbc::Dest ma_dest(dxbc::Dest::R(system_temp_result_, 0b0100));
      dxbc::Dest id_dest(dxbc::Dest::R(system_temp_result_, 0b1000));
      a_.OpIf(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
      {
        u32 ma_neg_component = (used_result_components & 0b1000) ? 3 : 1;
        if (used_result_components & 0b1010) {
          a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component), cube_z_src,
                  dxbc::Src::LF(0.0f));
        }
        if (used_result_components & 0b0001) {
          a_.OpMov(tc_dest, -cube_y_src);
        }
        if (used_result_components & 0b0010) {
          a_.OpMovC(sc_dest, dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                    -cube_x_src, cube_x_src);
        }
        if (used_result_components & 0b0100) {
          a_.OpMov(ma_dest, cube_z_src);
        }
        if (used_result_components & 0b1000) {
          a_.OpMovC(id_dest, dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                    dxbc::Src::LF(5.0f), dxbc::Src::LF(4.0f));
        }
      }
      a_.OpElse();
      {
        a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0001), cube_y_src.Abs(), cube_x_src.Abs());
        a_.OpIf(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
        {
          u32 ma_neg_component = (used_result_components & 0b1000) ? 3 : 0;
          if (used_result_components & 0b1001) {
            a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component), cube_y_src,
                    dxbc::Src::LF(0.0f));
          }
          if (used_result_components & 0b0001) {
            a_.OpMovC(tc_dest, dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                      -cube_z_src, cube_z_src);
          }
          if (used_result_components & 0b0010) {
            a_.OpMov(sc_dest, cube_x_src);
          }
          if (used_result_components & 0b0100) {
            a_.OpMov(ma_dest, cube_y_src);
          }
          if (used_result_components & 0b1000) {
            a_.OpMovC(id_dest, dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                      dxbc::Src::LF(3.0f), dxbc::Src::LF(2.0f));
          }
        }
        a_.OpElse();
        {
          u32 ma_neg_component = (used_result_components & 0b1000) ? 3 : 1;
          if (used_result_components & 0b1010) {
            a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component), cube_x_src,
                    dxbc::Src::LF(0.0f));
          }
          if (used_result_components & 0b0001) {
            a_.OpMov(tc_dest, -cube_y_src);
          }
          if (used_result_components & 0b0010) {
            a_.OpMovC(sc_dest, dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                      cube_z_src, -cube_z_src);
          }
          if (used_result_components & 0b0100) {
            a_.OpMov(ma_dest, cube_x_src);
          }
          if (used_result_components & 0b1000) {
            a_.OpAnd(id_dest, dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                     dxbc::Src::LF(1.0f));
          }
        }
        a_.OpEndIf();
      }
      a_.OpEndIf();
      if (used_result_components & 0b0100) {
        // Like mul: a zero gives +0, an overflow the largest finite value of its sign. Infinity and
        // NaN keep their bits.
        dxbc::Src ma_src(dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        u32 ma_temp = PushSystemTemp();
        a_.OpMul(dxbc::Dest::R(ma_temp, 0b0001), dxbc::Src::LF(2.0f), ma_src);
        a_.OpMin(dxbc::Dest::R(ma_temp, 0b0001), dxbc::Src::R(ma_temp, dxbc::Src::kXXXX),
                 dxbc::Src::LF(FLT_MAX));
        a_.OpMax(dxbc::Dest::R(ma_temp, 0b0001), dxbc::Src::R(ma_temp, dxbc::Src::kXXXX),
                 dxbc::Src::LF(-FLT_MAX));
        a_.OpGE(dxbc::Dest::R(ma_temp, 0b0010), dxbc::Src::LF(FLT_MAX), ma_src.Abs());
        a_.OpEq(dxbc::Dest::R(ma_temp, 0b0100), ma_src, dxbc::Src::LF(0.0f));
        a_.OpMovC(ma_dest, dxbc::Src::R(ma_temp, dxbc::Src::kYYYY),
                  dxbc::Src::R(ma_temp, dxbc::Src::kXXXX), ma_src);
        a_.OpMovC(ma_dest, dxbc::Src::R(ma_temp, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f), ma_src);
        PopSystemTemp();
      }
    } break;

    case AluVectorOpcode::kMax4: {
      result_swizzle = dxbc::Src::kXXXX;
      // W, then Z, Y and X in turn replacing it when greater than or equal. A NaN in W is the
      // result, NaNs in the other lanes are skipped, and the lowest of equal lanes wins.
      a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001), operands[0].SelectFromSwizzled(3));
      for (u32 i = 3; i-- > 0;) {
        a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0010), operands[0].SelectFromSwizzled(i),
                dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
                  operands[0].SelectFromSwizzled(i),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
      }
    } break;

    case AluVectorOpcode::kSetpEqPush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpEq(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      a_.OpEq(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b1100 : 0b1000),
              operands[1].SwizzleSwizzled(0b11000000), dxbc::Src::LF(0.0f));
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(-1.0f),
                  operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kSetpNePush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpEq(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      a_.OpNE(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b1100 : 0b1000),
              operands[1].SwizzleSwizzled(0b11000000), dxbc::Src::LF(0.0f));
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(-1.0f),
                  operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kSetpGtPush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpEq(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      a_.OpLT(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b1100 : 0b1000),
              dxbc::Src::LF(0.0f), operands[1].SwizzleSwizzled(0b11000000));
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(-1.0f),
                  operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kSetpGePush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpEq(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      a_.OpGE(dxbc::Dest::R(system_temp_result_, used_result_components ? 0b1100 : 0b1000),
              operands[1].SwizzleSwizzled(0b11000000), dxbc::Src::LF(0.0f));
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(-1.0f),
                  operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;

    case AluVectorOpcode::kKillEq:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpEq(dxbc::Dest::R(system_temp_result_), operands[0], operands[1]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011), dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_em_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kKillGt:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpLT(dxbc::Dest::R(system_temp_result_), operands[1], operands[0]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011), dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_em_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kKillGe:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpGE(dxbc::Dest::R(system_temp_result_), operands[0], operands[1]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011), dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_em_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kKillNe:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpNE(dxbc::Dest::R(system_temp_result_), operands[0], operands[1]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011), dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_em_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX), dxbc::Src::LF(1.0f));
      }
      break;

    case AluVectorOpcode::kDst:
      if (used_result_components & 0b0001) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001), dxbc::Src::LF(1.0f));
      }
      if (used_result_components & 0b0010) {
        EmitALUMultiply(dxbc::Dest::R(system_temp_result_, 0b0010),
                        operands[0].SelectFromSwizzled(1), operands[1].SelectFromSwizzled(1));
        if (!(instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) & 0b0010)) {
          // Shader Model 3 gives +-0 or denormal * anything = +0.
          a_.OpMin(dxbc::Dest::R(system_temp_result_, 0b0100),
                   operands[0].SelectFromSwizzled(1).Abs(),
                   operands[1].SelectFromSwizzled(1).Abs());
          // min need not flush denormals, but eq does.
          a_.OpEq(dxbc::Dest::R(system_temp_result_, 0b0100),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f));
          a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0010),
                    dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f),
                    dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
        }
      }
      if (used_result_components & 0b0100) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0100), operands[0].SelectFromSwizzled(2));
      }
      if (used_result_components & 0b1000) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b1000), operands[1].SelectFromSwizzled(2));
      }
      break;

    case AluVectorOpcode::kMaxA:
      a_.OpAdd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), operands[0].SelectFromSwizzled(3),
               dxbc::Src::LF(0.5f));
      a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                   dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      a_.OpMax(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(-256.0f));
      a_.OpMin(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(255.0f));
      a_.OpFToI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      if (used_result_components) {
        u32 identical = instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) &
                        used_result_components;
        u32 different = used_result_components & ~identical;
        if (different) {
          // Shader Model 3 NaN behavior (`a >= b ? a : b`, not fmax).
          a_.OpGE(dxbc::Dest::R(system_temp_result_, different), operands[0], operands[1]);
          a_.OpMovC(dxbc::Dest::R(system_temp_result_, different),
                    dxbc::Src::R(system_temp_result_), operands[0], operands[1]);
        }
        if (identical) {
          a_.OpMov(dxbc::Dest::R(system_temp_result_, identical), operands[0]);
        }
      }
      break;

    default:
      REX_UNHANDLED_CASE(instr.vector_opcode);
      EmitTranslationError("Unknown ALU vector operation");
      a_.OpMov(dxbc::Dest::R(system_temp_result_), dxbc::Src::LF(0.0f));
  }

  PopSystemTemp(operand_temps);
}

void DXBCShaderTranslator::ReduceFloatPrecision(const dxbc::Dest& dest, const dxbc::Src& value,
                                                u32 mantissa_bits) {
  // Round to nearest, halfway values away from zero, as Xenia canary 3a44f20 does. The exact
  // precision and midpoint rounding of Xenos are not known. Signed zero stays signed, denormals
  // follow the host float controls, and infinity and NaN stay as the host gave them.
  REX_ASSERT(mantissa_bits > 0 && mantissa_bits < 23);
  const u32 truncate_bits = 23 - mantissa_bits;
  const u32 discarded_mask = (u32(1) << truncate_bits) - 1;
  const u32 truncate_mask = ~discarded_mask;
  const u32 round_bit = u32(1) << (truncate_bits - 1);
  const u32 reduced_ulp = u32(1) << truncate_bits;
  // x the original, y truncated, z rounded, w scratch.
  u32 temp = PushSystemTemp();
  dxbc::Dest x_dest(dxbc::Dest::R(temp, 0b0001)), y_dest(dxbc::Dest::R(temp, 0b0010)),
      z_dest(dxbc::Dest::R(temp, 0b0100)), w_dest(dxbc::Dest::R(temp, 0b1000));
  dxbc::Src x_src(dxbc::Src::R(temp, dxbc::Src::kXXXX)),
      y_src(dxbc::Src::R(temp, dxbc::Src::kYYYY)), z_src(dxbc::Src::R(temp, dxbc::Src::kZZZZ)),
      w_src(dxbc::Src::R(temp, dxbc::Src::kWWWW));
  a_.OpMov(x_dest, value);
  a_.OpAnd(y_dest, x_src, dxbc::Src::LU(truncate_mask));
  a_.OpIAdd(z_dest, y_src, dxbc::Src::LU(reduced_ulp));
  // Rounding never turns a finite result into infinity: then the truncated value.
  a_.OpAnd(w_dest, z_src, dxbc::Src::LU(0x7F800000u));
  a_.OpIEq(w_dest, w_src, dxbc::Src::LU(0x7F800000u));
  a_.OpMovC(z_dest, w_src, y_src, z_src);
  a_.OpAnd(w_dest, x_src, dxbc::Src::LU(discarded_mask));
  a_.OpUGE(w_dest, w_src, dxbc::Src::LU(round_bit));
  a_.OpMovC(y_dest, w_src, z_src, y_src);
  a_.OpAnd(w_dest, x_src, dxbc::Src::LU(0x7F800000u));
  a_.OpIEq(w_dest, w_src, dxbc::Src::LU(0x7F800000u));
  a_.OpMovC(dest, w_src, x_src, y_src);
  PopSystemTemp();
}

void DXBCShaderTranslator::ProcessScalarAluOperation(const ParsedALUInstruction& instr,
                                                     u8 memexport_em_potentially_written_before,
                                                     bool& predicate_written) {
  predicate_written = false;

  if (instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kRetainPrev) {
    return;
  }

  dxbc::Src operands_loaded[2]{dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f)};
  u32 operand_temps = 0;
  for (u32 i = 0; i < instr.scalar_operand_count; ++i) {
    bool operand_temp_pushed = false;
    operands_loaded[i] =
        LoadOperand(instr.scalar_operands[i], (1 << instr.scalar_operands[i].component_count) - 1,
                    operand_temp_pushed);
    operand_temps += static_cast<u32>(operand_temp_pushed);
  }
  // Every return from here on must PopSystemTemp(operand_temps).
  dxbc::Src operand_0_a(operands_loaded[0].SelectFromSwizzled(0));
  dxbc::Src operand_0_b(operands_loaded[0].SelectFromSwizzled(1));
  dxbc::Src operand_1(operands_loaded[1].SelectFromSwizzled(0));

  dxbc::Dest ps_dest(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0001));
  dxbc::Src ps_src(dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX));
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAdds:
      EmitALUAdd(ps_dest, operand_0_a, operand_0_b);
      break;
    case AluScalarOpcode::kAddsPrev:
      EmitALUAdd(ps_dest, operand_0_a, ps_src);
      break;
    case AluScalarOpcode::kMuls:
      EmitALUMultiply(ps_dest, operand_0_a, operand_0_b);
      if (instr.scalar_operands[0].components[0] != instr.scalar_operands[0].components[1]) {
        // Shader Model 3 gives +-0 or denormal * anything = +0.
        u32 is_zero_temp = PushSystemTemp();
        a_.OpMin(dxbc::Dest::R(is_zero_temp, 0b0001), operand_0_a.Abs(), operand_0_b.Abs());
        // min need not flush denormals, but eq does.
        a_.OpEq(dxbc::Dest::R(is_zero_temp, 0b0001), dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(0.0f));
        a_.OpMovC(ps_dest, dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX), dxbc::Src::LF(0.0f),
                  ps_src);
        PopSystemTemp();
      }
      break;
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2: {
      u32 test_temp = PushSystemTemp();
      if (instr.scalar_opcode == AluScalarOpcode::kMulsPrev2) {
        // ps > -FLT_MAX and src0.b > 0: a NaN or -Inf ps or a NaN src0.b fails, a +Inf one passes.
        a_.OpLT(dxbc::Dest::R(test_temp, 0b0001), dxbc::Src::LF(-FLT_MAX), ps_src);
        a_.OpLT(dxbc::Dest::R(test_temp, 0b0010), dxbc::Src::LF(0.0f), operand_0_b);
        a_.OpAnd(dxbc::Dest::R(test_temp, 0b0001), dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
                 dxbc::Src::R(test_temp, dxbc::Src::kYYYY));
        a_.OpIf(true, dxbc::Src::R(test_temp, dxbc::Src::kXXXX));
      }
      // Shader Model 3 gives +-0 or denormal * anything = +0.
      a_.OpMin(dxbc::Dest::R(test_temp, 0b0001), operand_0_a.Abs(), ps_src.Abs());
      // min need not flush denormals, but eq does.
      a_.OpEq(dxbc::Dest::R(test_temp, 0b0001), dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
              dxbc::Src::LF(0.0f));
      EmitALUMultiply(ps_dest, operand_0_a, ps_src);
      a_.OpMovC(ps_dest, dxbc::Src::R(test_temp, dxbc::Src::kXXXX), dxbc::Src::LF(0.0f), ps_src);
      if (instr.scalar_opcode == AluScalarOpcode::kMulsPrev2) {
        a_.OpElse();
        a_.OpMov(ps_dest, dxbc::Src::LF(-FLT_MAX));
        a_.OpEndIf();
      }
      PopSystemTemp();
    } break;

    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
      if (instr.scalar_operands[0].components[0] == instr.scalar_operands[0].components[1]) {
        a_.OpMov(ps_dest, operand_0_a);
      } else {
        // Shader Model 3 NaN behavior (`a op b ? a : b`, not fmax/fmin).
        if (instr.scalar_opcode == AluScalarOpcode::kMins) {
          a_.OpLT(ps_dest, operand_0_a, operand_0_b);
        } else {
          a_.OpGE(ps_dest, operand_0_a, operand_0_b);
        }
        a_.OpMovC(ps_dest, ps_src, operand_0_a, operand_0_b);
      }
      break;

    case AluScalarOpcode::kSeqs:
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSgts:
      a_.OpLT(ps_dest, dxbc::Src::LF(0.0f), operand_0_a);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSges:
      a_.OpGE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSnes:
      a_.OpNE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;

    case AluScalarOpcode::kFrcs:
      EmitALUFraction(ps_dest, operand_0_a);
      break;
    case AluScalarOpcode::kTruncs:
      a_.OpRoundZ(ps_dest, operand_0_a);
      break;
    case AluScalarOpcode::kFloors:
      a_.OpRoundNI(ps_dest, operand_0_a);
      break;

    case AluScalarOpcode::kExp:
      EmitScalarEstimate(alu::ScalarEstimateOp::kExp, operand_0_a);
      break;
    case AluScalarOpcode::kLogc: {
      EmitScalarEstimate(alu::ScalarEstimateOp::kLog, operand_0_a);
      u32 is_neg_infinity_temp = PushSystemTemp();
      a_.OpEq(dxbc::Dest::R(is_neg_infinity_temp, 0b0001), ps_src, dxbc::Src::LF(-INFINITY));
      a_.OpMovC(ps_dest, dxbc::Src::R(is_neg_infinity_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(-FLT_MAX), ps_src);
      PopSystemTemp();
    } break;
    case AluScalarOpcode::kLog:
      EmitScalarEstimate(alu::ScalarEstimateOp::kLog, operand_0_a);
      break;
    case AluScalarOpcode::kRcpc:
    case AluScalarOpcode::kRsqc: {
      EmitScalarEstimate(instr.scalar_opcode == AluScalarOpcode::kRsqc
                             ? alu::ScalarEstimateOp::kRsq
                             : alu::ScalarEstimateOp::kRcp,
                         operand_0_a);
      u32 is_infinity_temp = PushSystemTemp();
      a_.OpEq(dxbc::Dest::R(is_infinity_temp, 0b0001), ps_src.Abs(), dxbc::Src::LF(INFINITY));
      // Adding 0xFFFFFFFF turns +-Infinity (0x7F800000, 0xFF800000) into +-FLT_MAX.
      a_.OpIAdd(ps_dest, ps_src, dxbc::Src::R(is_infinity_temp, dxbc::Src::kXXXX));
      PopSystemTemp();
    } break;
    case AluScalarOpcode::kRcpf:
    case AluScalarOpcode::kRsqf: {
      EmitScalarEstimate(instr.scalar_opcode == AluScalarOpcode::kRsqf
                             ? alu::ScalarEstimateOp::kRsq
                             : alu::ScalarEstimateOp::kRcp,
                         operand_0_a);
      u32 is_not_infinity_temp = PushSystemTemp();
      a_.OpNE(dxbc::Dest::R(is_not_infinity_temp, 0b0001), ps_src.Abs(), dxbc::Src::LF(INFINITY));
      a_.OpOr(dxbc::Dest::R(is_not_infinity_temp, 0b0001),
              dxbc::Src::R(is_not_infinity_temp, dxbc::Src::kXXXX),
              dxbc::Src::LU(static_cast<u32>(1) << 31));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::R(is_not_infinity_temp, dxbc::Src::kXXXX));
      PopSystemTemp();
    } break;
    case AluScalarOpcode::kRcp:
      EmitScalarEstimate(alu::ScalarEstimateOp::kRcp, operand_0_a);
      break;
    case AluScalarOpcode::kRsq:
      EmitScalarEstimate(alu::ScalarEstimateOp::kRsq, operand_0_a);
      break;

    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
      if (instr.scalar_opcode == AluScalarOpcode::kMaxAsf) {
        a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), operand_0_a);
      } else {
        a_.OpAdd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), operand_0_a, dxbc::Src::LF(0.5f));
        a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                     dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      }
      a_.OpMax(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(-256.0f));
      a_.OpMin(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(255.0f));
      a_.OpFToI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      if (instr.scalar_operands[0].components[0] == instr.scalar_operands[0].components[1]) {
        a_.OpMov(ps_dest, operand_0_a);
      } else {
        // Shader Model 3 NaN behavior (`a >= b ? a : b`, not fmax).
        a_.OpGE(ps_dest, operand_0_a, operand_0_b);
        a_.OpMovC(ps_dest, ps_src, operand_0_a, operand_0_b);
      }
      break;

    case AluScalarOpcode::kSubs:
      EmitALUAdd(ps_dest, operand_0_a, -operand_0_b);
      break;
    case AluScalarOpcode::kSubsPrev:
      EmitALUAdd(ps_dest, operand_0_a, -ps_src);
      break;

    case AluScalarOpcode::kSetpEq:
      predicate_written = true;
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpNe:
      predicate_written = true;
      a_.OpNE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpGt:
      predicate_written = true;
      a_.OpLT(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), dxbc::Src::LF(0.0f), operand_0_a);
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpGe:
      predicate_written = true;
      a_.OpGE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpInv:
      predicate_written = true;
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, ps_src, dxbc::Src::LF(1.0f), operand_0_a);
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a, dxbc::Src::LF(1.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), ps_src);
      break;
    case AluScalarOpcode::kSetpPop:
      predicate_written = true;
      EmitALUAdd(ps_dest, operand_0_a, dxbc::Src::LF(-1.0f));
      a_.OpGE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), dxbc::Src::LF(0.0f), ps_src);
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), ps_src);
      break;
    case AluScalarOpcode::kSetpClr:
      predicate_written = true;
      a_.OpMov(ps_dest, dxbc::Src::LF(FLT_MAX));
      a_.OpMov(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), dxbc::Src::LU(0));
      break;
    case AluScalarOpcode::kSetpRstr:
      predicate_written = true;
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), operand_0_a);
      break;

    case AluScalarOpcode::kKillsEq:
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsGt:
      a_.OpLT(ps_dest, dxbc::Src::LF(0.0f), operand_0_a);
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsGe:
      a_.OpGE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsNe:
      a_.OpNE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsOne:
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(1.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;

    case AluScalarOpcode::kSqrt:
      EmitScalarEstimate(alu::ScalarEstimateOp::kSqrt, operand_0_a);
      break;

    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      EmitALUMultiply(ps_dest, operand_0_a, operand_1);
      if (!(instr.scalar_operands[0].GetIdenticalComponents(instr.scalar_operands[1]) & 0b0001)) {
        // Shader Model 3 gives +-0 or denormal * anything = +0.
        u32 is_zero_temp = PushSystemTemp();
        a_.OpMin(dxbc::Dest::R(is_zero_temp, 0b0001), operand_0_a.Abs(), operand_1.Abs());
        // min need not flush denormals, but eq does.
        a_.OpEq(dxbc::Dest::R(is_zero_temp, 0b0001), dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(0.0f));
        a_.OpMovC(ps_dest, dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX), dxbc::Src::LF(0.0f),
                  ps_src);
        PopSystemTemp();
      }
      break;
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
      EmitALUAdd(ps_dest, operand_0_a, operand_1);
      break;
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      EmitALUAdd(ps_dest, operand_0_a, -operand_1);
      break;

    case AluScalarOpcode::kSin:
      a_.OpSinCos(ps_dest, dxbc::Dest::Null(), operand_0_a);
      break;
    case AluScalarOpcode::kCos:
      a_.OpSinCos(dxbc::Dest::Null(), ps_dest, operand_0_a);
      break;

    default:
      REX_UNHANDLED_CASE(instr.scalar_opcode);
      EmitTranslationError("Unknown ALU scalar operation");
      a_.OpMov(ps_dest, dxbc::Src::LF(0.0f));
  }

  PopSystemTemp(operand_temps);
}

void DXBCShaderTranslator::ProcessALUInstruction(const ParsedALUInstruction& instr,
                                                 u8 memexport_em_potentially_written_before) {
  if (instr.IsNop()) {
    return;
  }

  if (emit_source_map_) {
    instruction_disassembly_buffer_.Reset();
    instr.Disassemble(&instruction_disassembly_buffer_);
  }
  UpdateInstructionPredicationAndEmitDisassembly(instr.is_predicated, instr.predicate_condition);

  const u32 instruction_address = GetCurrentInstructionAddress();
  bool predicate_written_vector = false;
  u32 vector_result_swizzle = dxbc::Src::kXYZW;
  alu_result_rounding_sensitive_ =
      GetCurrentShader().IsAluVectorResultRoundingSensitive(instruction_address);
  ProcessVectorAluOperation(instr, memexport_em_potentially_written_before, vector_result_swizzle,
                            predicate_written_vector);
  bool predicate_written_scalar = false;
  alu_result_rounding_sensitive_ =
      GetCurrentShader().IsAluScalarResultRoundingSensitive(instruction_address);
  ProcessScalarAluOperation(instr, memexport_em_potentially_written_before,
                            predicate_written_scalar);
  alu_result_rounding_sensitive_ = false;

  StoreResult(instr.vector_and_constant_result,
              dxbc::Src::R(system_temp_result_, vector_result_swizzle),
              CanStoreMemExportAddress(instr));
  StoreResult(instr.scalar_result, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX),
              CanStoreScalarMemExportAddress());

  if (predicate_written_vector || predicate_written_scalar) {
    cf_exec_predicate_written_ = true;
    CloseInstructionPredication();
  }
}

}  // namespace rex::gpu
