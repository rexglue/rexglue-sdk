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
#include <span>
#include <utility>

#include <rex/assert.h>
#include "xenos/shader/alu_flush_code.h"
#include "xenos/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/dxbc_alu_code_emitter.h"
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

void DXBCShaderTranslator::EmitALUAdd(const dxbc::Dest& dest, const dxbc::Src& a,
                                      const dxbc::Src& b) {
  if (!UsesExactMath()) {
    a_.OpAdd(dest, a, b);
    return;
  }
  ALUCodeEmitter emitter(*this, dest.write_mask);
  a_.OpMov(dest, alu::SumCodeEmitter(emitter).Add(emitter.Bits(a), emitter.Bits(b)));
}

void DXBCShaderTranslator::EmitALUMultiply(const dxbc::Dest& dest, const dxbc::Src& a,
                                           const dxbc::Src& b) {
  if (!UsesExactMath()) {
    a_.OpMul(dest, a, b);
    return;
  }
  ALUCodeEmitter emitter(*this, dest.write_mask);
  a_.OpMov(dest, alu::SumCodeEmitter(emitter).Multiply(emitter.Bits(a), emitter.Bits(b)));
}

dxbc::Src DXBCShaderTranslator::ALUFlushCompareOperand(ALUCodeEmitter& emitter,
                                                       const dxbc::Src& operand) {
  if (!UsesExactMath() || operand.type == dxbc::OperandType::kImmediate32) {
    return operand;
  }
  return alu::FlushCodeEmitter(emitter).Flush(emitter.Bits(operand));
}

void DXBCShaderTranslator::ProcessVectorALUOperation(const ParsedALUInstruction& instr,
                                                     u8 memexport_em_potentially_written_before,
                                                     u32& result_swizzle, bool& predicate_written) {
  result_swizzle = dxbc::Src::kXYZW;
  predicate_written = false;

  u32 used_result_components = instr.vector_and_constant_result.GetUsedResultComponents();
  if (!used_result_components &&
      !xenos::ucode::GetALUVectorOpcodeTraits(instr.vector_opcode).changed_state) {
    return;
  }

  u32 operand_count;
  if (instr.vector_opcode == ALUVectorOpcode::kCube) {
    operand_count = 1;
  } else {
    operand_count = instr.vector_operand_count;
  }
  u32 operand_required_components[3];
  for (u32 i = 0; i < operand_count; ++i) {
    operand_required_components[i] = xenos::ucode::GetALUVectorOpRequiredSourceComponents(
        instr.vector_opcode, i + 1, used_result_components);
  }
  if (instr.vector_opcode == ALUVectorOpcode::kCube) {
    operand_required_components[0] &= 0b1101;
  }
  dxbc::Src operands[3]{dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f)};
  u32 operand_temps = 0;
  for (u32 i = 0; i < operand_count; ++i) {
    bool operand_temp_pushed = false;
    operands[i] =
        LoadOperand(instr.vector_operands[i], operand_required_components[i], operand_temp_pushed);
    operand_temps += static_cast<u32>(operand_temp_pushed);
  }
  // Every return from here on must PopSystemTemp(operand_temps).

  dxbc::Dest per_component_dest(dxbc::Dest::R(system_temp_result_, used_result_components));
  switch (instr.vector_opcode) {
    case ALUVectorOpcode::kAdd:
      EmitALUAdd(per_component_dest, operands[0], operands[1]);
      break;
    case ALUVectorOpcode::kMul:
    case ALUVectorOpcode::kMad: {
      if (UsesExactMath() && instr.vector_opcode == ALUVectorOpcode::kMad) {
        ALUCodeEmitter emitter(*this, used_result_components);
        a_.OpMov(per_component_dest, alu::SumCodeEmitter(emitter).MultiplyAdd(
                                         emitter.Bits(operands[0]), emitter.Bits(operands[1]),
                                         emitter.Bits(operands[2])));
        break;
      }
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
      if (instr.vector_opcode == ALUVectorOpcode::kMad) {
        EmitALUAdd(per_component_dest, dxbc::Src::R(system_temp_result_), operands[2]);
      }
    } break;

    case ALUVectorOpcode::kMax:
    case ALUVectorOpcode::kMin: {
      u32 identical = instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) &
                      used_result_components;
      u32 different = used_result_components & ~identical;
      if (different && !UsesExactMath()) {
        const dxbc::Dest dest = dxbc::Dest::R(system_temp_result_, different);
        if (instr.vector_opcode == ALUVectorOpcode::kMin) {
          a_.OpMin(dest, operands[0], operands[1]);
        } else {
          a_.OpMax(dest, operands[0], operands[1]);
        }
      } else if (different) {
        // Shader Model 3 NaN behavior (`a op b ? a : b`, not fmax/fmin).
        ALUCodeEmitter emitter(*this, different);
        const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
        const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
        if (instr.vector_opcode == ALUVectorOpcode::kMin) {
          a_.OpLT(dxbc::Dest::R(system_temp_result_, different), compare_0, compare_1);
        } else {
          a_.OpGE(dxbc::Dest::R(system_temp_result_, different), compare_0, compare_1);
        }
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, different), dxbc::Src::R(system_temp_result_),
                  operands[0], operands[1]);
      }
      if (identical) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, identical), operands[0]);
      }
    } break;

    case ALUVectorOpcode::kSeq: {
      ALUCodeEmitter emitter(*this, used_result_components);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpEq(per_component_dest, compare_0, compare_1);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
    } break;
    case ALUVectorOpcode::kSgt: {
      ALUCodeEmitter emitter(*this, used_result_components);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpLT(per_component_dest, compare_1, compare_0);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
    } break;
    case ALUVectorOpcode::kSge: {
      ALUCodeEmitter emitter(*this, used_result_components);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpGE(per_component_dest, compare_0, compare_1);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
    } break;
    case ALUVectorOpcode::kSne: {
      ALUCodeEmitter emitter(*this, used_result_components);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpNE(per_component_dest, compare_0, compare_1);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_), dxbc::Src::LF(1.0f));
    } break;

    case ALUVectorOpcode::kFrc: {
      ALUCodeEmitter emitter(*this, used_result_components);
      a_.OpFrc(per_component_dest, ALUFlushCompareOperand(emitter, operands[0]));
    } break;
    case ALUVectorOpcode::kTrunc:
      a_.OpRoundZ(per_component_dest, operands[0]);
      break;
    case ALUVectorOpcode::kFloor: {
      ALUCodeEmitter emitter(*this, used_result_components);
      a_.OpRoundNI(per_component_dest, ALUFlushCompareOperand(emitter, operands[0]));
    } break;

    case ALUVectorOpcode::kCndEq: {
      ALUCodeEmitter emitter(*this, used_result_components);
      a_.OpEq(per_component_dest, ALUFlushCompareOperand(emitter, operands[0]),
              dxbc::Src::LF(0.0f));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_), operands[1], operands[2]);
    } break;
    case ALUVectorOpcode::kCndGe: {
      ALUCodeEmitter emitter(*this, used_result_components);
      a_.OpGE(per_component_dest, ALUFlushCompareOperand(emitter, operands[0]),
              dxbc::Src::LF(0.0f));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_), operands[1], operands[2]);
    } break;
    case ALUVectorOpcode::kCndGt: {
      ALUCodeEmitter emitter(*this, used_result_components);
      a_.OpLT(per_component_dest, dxbc::Src::LF(0.0f),
              ALUFlushCompareOperand(emitter, operands[0]));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_), operands[1], operands[2]);
    } break;

    case ALUVectorOpcode::kDp4:
    case ALUVectorOpcode::kDp3:
    case ALUVectorOpcode::kDp2Add: {
      u32 component_count;
      if (instr.vector_opcode == ALUVectorOpcode::kDp2Add) {
        component_count = 2;
      } else if (instr.vector_opcode == ALUVectorOpcode::kDp3) {
        component_count = 3;
      } else {
        component_count = 4;
      }
      result_swizzle = dxbc::Src::kXXXX;
      if (UsesExactMath()) {
        ALUCodeEmitter emitter(*this, 0);
        std::array<dxbc::Src, 4> operand_bits[2] = {
            {dxbc::Src::LU(0), dxbc::Src::LU(0), dxbc::Src::LU(0), dxbc::Src::LU(0)},
            {dxbc::Src::LU(0), dxbc::Src::LU(0), dxbc::Src::LU(0), dxbc::Src::LU(0)}};
        for (u32 i = 0; i < 2; ++i) {
          for (u32 j = 0; j < component_count; ++j) {
            operand_bits[i][j] = emitter.Bits(operands[i].SelectFromSwizzled(j));
          }
        }
        const dxbc::Src addend_bits = emitter.Bits(operands[2].SelectFromSwizzled(0));
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001),
                 alu::SumCodeEmitter(emitter).Dot(
                     std::span(std::as_const(operand_bits[0])).first(component_count),
                     std::span(std::as_const(operand_bits[1])).first(component_count),
                     component_count == 2 ? &addend_bits : nullptr));
        break;
      }
      u32 different = static_cast<u32>((1 << component_count) - 1) &
                      ~instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]);
      for (u32 i = 0; i < component_count; ++i) {
        a_.OpMul(dxbc::Dest::R(system_temp_result_, i ? 0b0010 : 0b0001),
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
          a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
        }
      }
      if (component_count == 2) {
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 operands[2].SelectFromSwizzled(0));
      }
    } break;

    case ALUVectorOpcode::kCube: {
      // operands[0] is .z_xy, the result is T coordinate, S coordinate, 2 * major axis, face ID.
      constexpr u32 kCubeX = 2, kCubeY = 3, kCubeZ = 0;
      dxbc::Src cube_x_src(operands[0].SelectFromSwizzled(kCubeX));
      dxbc::Src cube_y_src(operands[0].SelectFromSwizzled(kCubeY));
      dxbc::Src cube_z_src(operands[0].SelectFromSwizzled(kCubeZ));
      // The compares read the flushed components, the results take the components as they are.
      ALUCodeEmitter emitter(*this, 0b1101);
      const dxbc::Src cube_compare = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src cube_x_compare = cube_compare.SelectFromSwizzled(kCubeX);
      const dxbc::Src cube_y_compare = cube_compare.SelectFromSwizzled(kCubeY);
      const dxbc::Src cube_z_compare = cube_compare.SelectFromSwizzled(kCubeZ);
      a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0011), cube_z_compare.Abs(),
              cube_compare.SwizzleSwizzled(kCubeX | (kCubeY << 2)).Abs());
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
          a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component), cube_z_compare,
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
        a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0001), cube_y_compare.Abs(),
                cube_x_compare.Abs());
        a_.OpIf(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
        {
          u32 ma_neg_component = (used_result_components & 0b1000) ? 3 : 0;
          if (used_result_components & 0b1001) {
            a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component), cube_y_compare,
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
            a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component), cube_x_compare,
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

    case ALUVectorOpcode::kMax4: {
      result_swizzle = dxbc::Src::kXXXX;
      // SM4 max is used, which replaces NaN with the non NaN component.
      u32 remaining_components = 0;
      for (u32 i = 0; i < 4; ++i) {
        remaining_components |= 1 << ((operands[0].swizzle >> (i * 2)) & 3);
      }
      ALUCodeEmitter emitter(*this, remaining_components);
      const dxbc::Src max4_operand =
          ALUFlushCompareOperand(emitter, operands[0].Swizzle(dxbc::Src::kXYZW));
      u32 unique_component_0;
      rex::bit_scan_forward(remaining_components, &unique_component_0);
      remaining_components &= ~static_cast<u32>(1 << unique_component_0);
      if (remaining_components) {
        u32 unique_component_1;
        rex::bit_scan_forward(remaining_components, &unique_component_1);
        remaining_components &= ~static_cast<u32>(1 << unique_component_1);
        a_.OpMax(dxbc::Dest::R(system_temp_result_, 0b0001),
                 max4_operand.Select(unique_component_0), max4_operand.Select(unique_component_1));
        while (remaining_components) {
          u32 unique_component;
          rex::bit_scan_forward(remaining_components, &unique_component);
          remaining_components &= ~static_cast<u32>(1 << unique_component);
          a_.OpMax(dxbc::Dest::R(system_temp_result_, 0b0001),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                   max4_operand.Select(unique_component));
        }
      } else {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001),
                 max4_operand.Select(unique_component_0));
      }
    } break;

    case ALUVectorOpcode::kSetpEqPush: {
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      const u32 mask_0 = used_result_components ? 0b0011 : 0b0010;
      const u32 mask_1 = used_result_components ? 0b1100 : 0b1000;
      ALUCodeEmitter emitter_0(*this, mask_0);
      const dxbc::Src compare_0 =
          ALUFlushCompareOperand(emitter_0, operands[0].SwizzleSwizzled(0b1100));
      ALUCodeEmitter emitter_1(*this, mask_1);
      const dxbc::Src compare_1 =
          ALUFlushCompareOperand(emitter_1, operands[1].SwizzleSwizzled(0b11000000));
      a_.OpEq(dxbc::Dest::R(system_temp_result_, mask_0), compare_0, dxbc::Src::LF(0.0f));
      a_.OpEq(dxbc::Dest::R(system_temp_result_, mask_1), compare_1, dxbc::Src::LF(0.0f));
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
    } break;
    case ALUVectorOpcode::kSetpNePush: {
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      const u32 mask_0 = used_result_components ? 0b0011 : 0b0010;
      const u32 mask_1 = used_result_components ? 0b1100 : 0b1000;
      ALUCodeEmitter emitter_0(*this, mask_0);
      const dxbc::Src compare_0 =
          ALUFlushCompareOperand(emitter_0, operands[0].SwizzleSwizzled(0b1100));
      ALUCodeEmitter emitter_1(*this, mask_1);
      const dxbc::Src compare_1 =
          ALUFlushCompareOperand(emitter_1, operands[1].SwizzleSwizzled(0b11000000));
      a_.OpEq(dxbc::Dest::R(system_temp_result_, mask_0), compare_0, dxbc::Src::LF(0.0f));
      a_.OpNE(dxbc::Dest::R(system_temp_result_, mask_1), compare_1, dxbc::Src::LF(0.0f));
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
    } break;
    case ALUVectorOpcode::kSetpGtPush: {
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      const u32 mask_0 = used_result_components ? 0b0011 : 0b0010;
      const u32 mask_1 = used_result_components ? 0b1100 : 0b1000;
      ALUCodeEmitter emitter_0(*this, mask_0);
      const dxbc::Src compare_0 =
          ALUFlushCompareOperand(emitter_0, operands[0].SwizzleSwizzled(0b1100));
      ALUCodeEmitter emitter_1(*this, mask_1);
      const dxbc::Src compare_1 =
          ALUFlushCompareOperand(emitter_1, operands[1].SwizzleSwizzled(0b11000000));
      a_.OpEq(dxbc::Dest::R(system_temp_result_, mask_0), compare_0, dxbc::Src::LF(0.0f));
      a_.OpLT(dxbc::Dest::R(system_temp_result_, mask_1), dxbc::Src::LF(0.0f), compare_1);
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
    } break;
    case ALUVectorOpcode::kSetpGePush: {
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      const u32 mask_0 = used_result_components ? 0b0011 : 0b0010;
      const u32 mask_1 = used_result_components ? 0b1100 : 0b1000;
      ALUCodeEmitter emitter_0(*this, mask_0);
      const dxbc::Src compare_0 =
          ALUFlushCompareOperand(emitter_0, operands[0].SwizzleSwizzled(0b1100));
      ALUCodeEmitter emitter_1(*this, mask_1);
      const dxbc::Src compare_1 =
          ALUFlushCompareOperand(emitter_1, operands[1].SwizzleSwizzled(0b11000000));
      a_.OpEq(dxbc::Dest::R(system_temp_result_, mask_0), compare_0, dxbc::Src::LF(0.0f));
      a_.OpGE(dxbc::Dest::R(system_temp_result_, mask_1), compare_1, dxbc::Src::LF(0.0f));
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
    } break;

    case ALUVectorOpcode::kKillEq: {
      result_swizzle = dxbc::Src::kXXXX;
      ALUCodeEmitter emitter(*this, 0b1111);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpEq(dxbc::Dest::R(system_temp_result_), compare_0, compare_1);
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
    } break;
    case ALUVectorOpcode::kKillGt: {
      result_swizzle = dxbc::Src::kXXXX;
      ALUCodeEmitter emitter(*this, 0b1111);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpLT(dxbc::Dest::R(system_temp_result_), compare_1, compare_0);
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
    } break;
    case ALUVectorOpcode::kKillGe: {
      result_swizzle = dxbc::Src::kXXXX;
      ALUCodeEmitter emitter(*this, 0b1111);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpGE(dxbc::Dest::R(system_temp_result_), compare_0, compare_1);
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
    } break;
    case ALUVectorOpcode::kKillNe: {
      result_swizzle = dxbc::Src::kXXXX;
      ALUCodeEmitter emitter(*this, 0b1111);
      const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
      const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
      a_.OpNE(dxbc::Dest::R(system_temp_result_), compare_0, compare_1);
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
    } break;

    case ALUVectorOpcode::kDst:
      if (used_result_components & 0b0001) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001), dxbc::Src::LF(1.0f));
      }
      if (used_result_components & 0b0010) {
        a_.OpMul(dxbc::Dest::R(system_temp_result_, 0b0010), operands[0].SelectFromSwizzled(1),
                 operands[1].SelectFromSwizzled(1));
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
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b1000), operands[1].SelectFromSwizzled(3));
      }
      break;

    case ALUVectorOpcode::kMaxA:
      a_.OpAdd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), operands[0].SelectFromSwizzled(3),
               dxbc::Src::LF(0.5f));
      a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                   dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      a_.OpMax(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(-256.0f));
      a_.OpMin(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(256.0f));
      a_.OpFToI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      if (used_result_components) {
        u32 identical = instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) &
                        used_result_components;
        u32 different = used_result_components & ~identical;
        if (different && !UsesExactMath()) {
          a_.OpMax(dxbc::Dest::R(system_temp_result_, different), operands[0], operands[1]);
        } else if (different) {
          // Shader Model 3 NaN behavior (`a >= b ? a : b`, not fmax).
          ALUCodeEmitter emitter(*this, different);
          const dxbc::Src compare_0 = ALUFlushCompareOperand(emitter, operands[0]);
          const dxbc::Src compare_1 = ALUFlushCompareOperand(emitter, operands[1]);
          a_.OpGE(dxbc::Dest::R(system_temp_result_, different), compare_0, compare_1);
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
  if (!UsesExactMath()) {
    return;
  }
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

void DXBCShaderTranslator::ProcessScalarALUOperation(const ParsedALUInstruction& instr,
                                                     u8 memexport_em_potentially_written_before,
                                                     bool& predicate_written) {
  predicate_written = false;

  if (instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kRetainPrev) {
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
    case ALUScalarOpcode::kAdds:
      EmitALUAdd(ps_dest, operand_0_a, operand_0_b);
      break;
    case ALUScalarOpcode::kAddsPrev:
      EmitALUAdd(ps_dest, operand_0_a, ps_src);
      break;
    case ALUScalarOpcode::kMuls:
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
    case ALUScalarOpcode::kMulsPrev:
    case ALUScalarOpcode::kMulsPrev2: {
      u32 test_temp = PushSystemTemp();
      if (instr.scalar_opcode == ALUScalarOpcode::kMulsPrev2) {
        // ps > -FLT_MAX and src0.b > 0: a NaN or -Inf ps or a NaN src0.b fails, a +Inf one passes.
        a_.OpLT(dxbc::Dest::R(test_temp, 0b0001), dxbc::Src::LF(-FLT_MAX), ps_src);
        {
          ALUCodeEmitter emitter(*this, 0);
          a_.OpLT(dxbc::Dest::R(test_temp, 0b0010), dxbc::Src::LF(0.0f),
                  ALUFlushCompareOperand(emitter, operand_0_b));
        }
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
      if (instr.scalar_opcode == ALUScalarOpcode::kMulsPrev2) {
        a_.OpElse();
        a_.OpMov(ps_dest, dxbc::Src::LF(-FLT_MAX));
        a_.OpEndIf();
      }
      PopSystemTemp();
    } break;

    case ALUScalarOpcode::kMaxs:
    case ALUScalarOpcode::kMins:
      if (instr.scalar_operands[0].components[0] == instr.scalar_operands[0].components[1]) {
        a_.OpMov(ps_dest, operand_0_a);
      } else if (!UsesExactMath()) {
        if (instr.scalar_opcode == ALUScalarOpcode::kMins) {
          a_.OpMin(ps_dest, operand_0_a, operand_0_b);
        } else {
          a_.OpMax(ps_dest, operand_0_a, operand_0_b);
        }
      } else {
        // Shader Model 3 NaN behavior (`a op b ? a : b`, not fmax/fmin).
        ALUCodeEmitter emitter(*this, 0);
        const dxbc::Src compare_a = ALUFlushCompareOperand(emitter, operand_0_a);
        const dxbc::Src compare_b = ALUFlushCompareOperand(emitter, operand_0_b);
        if (instr.scalar_opcode == ALUScalarOpcode::kMins) {
          a_.OpLT(ps_dest, compare_a, compare_b);
        } else {
          a_.OpGE(ps_dest, compare_a, compare_b);
        }
        a_.OpMovC(ps_dest, ps_src, operand_0_a, operand_0_b);
      }
      break;

    case ALUScalarOpcode::kSeqs: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpEq(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSgts: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpLT(ps_dest, dxbc::Src::LF(0.0f), ALUFlushCompareOperand(emitter, operand_0_a));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSges: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpGE(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSnes: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpNE(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;

    case ALUScalarOpcode::kFrcs: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpFrc(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a));
    } break;
    case ALUScalarOpcode::kTruncs:
      a_.OpRoundZ(ps_dest, operand_0_a);
      break;
    case ALUScalarOpcode::kFloors: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpRoundNI(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a));
    } break;

    case ALUScalarOpcode::kExp:
      a_.OpExp(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      break;
    case ALUScalarOpcode::kLogc: {
      a_.OpLog(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      u32 is_neg_infinity_temp = PushSystemTemp();
      a_.OpEq(dxbc::Dest::R(is_neg_infinity_temp, 0b0001), ps_src, dxbc::Src::LF(-INFINITY));
      a_.OpMovC(ps_dest, dxbc::Src::R(is_neg_infinity_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(-FLT_MAX), ps_src);
      PopSystemTemp();
    } break;
    case ALUScalarOpcode::kLog:
      a_.OpLog(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      break;
    case ALUScalarOpcode::kRcpc:
    case ALUScalarOpcode::kRsqc: {
      if (instr.scalar_opcode == ALUScalarOpcode::kRsqc) {
        a_.OpSqRt(ps_dest, operand_0_a);
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      } else {
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), operand_0_a);
      }
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      u32 is_infinity_temp = PushSystemTemp();
      a_.OpEq(dxbc::Dest::R(is_infinity_temp, 0b0001), ps_src.Abs(), dxbc::Src::LF(INFINITY));
      // Adding 0xFFFFFFFF turns +-Infinity (0x7F800000, 0xFF800000) into +-FLT_MAX.
      a_.OpIAdd(ps_dest, ps_src, dxbc::Src::R(is_infinity_temp, dxbc::Src::kXXXX));
      PopSystemTemp();
    } break;
    case ALUScalarOpcode::kRcpf:
    case ALUScalarOpcode::kRsqf: {
      if (instr.scalar_opcode == ALUScalarOpcode::kRsqf) {
        a_.OpSqRt(ps_dest, operand_0_a);
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      } else {
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), operand_0_a);
      }
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      u32 is_not_infinity_temp = PushSystemTemp();
      a_.OpNE(dxbc::Dest::R(is_not_infinity_temp, 0b0001), ps_src.Abs(), dxbc::Src::LF(INFINITY));
      a_.OpOr(dxbc::Dest::R(is_not_infinity_temp, 0b0001),
              dxbc::Src::R(is_not_infinity_temp, dxbc::Src::kXXXX),
              dxbc::Src::LU(static_cast<u32>(1) << 31));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::R(is_not_infinity_temp, dxbc::Src::kXXXX));
      PopSystemTemp();
    } break;
    case ALUScalarOpcode::kRcp:
      a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      break;
    case ALUScalarOpcode::kRsq:
      a_.OpSqRt(ps_dest, operand_0_a);
      a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      break;

    case ALUScalarOpcode::kMaxAs:
    case ALUScalarOpcode::kMaxAsf: {
      const bool identical =
          instr.scalar_operands[0].components[0] == instr.scalar_operands[0].components[1];
      ALUCodeEmitter emitter(*this, 0);
      dxbc::Src compare_a = operand_0_a;
      if (instr.scalar_opcode == ALUScalarOpcode::kMaxAsf || !identical) {
        compare_a = ALUFlushCompareOperand(emitter, operand_0_a);
      }
      if (instr.scalar_opcode == ALUScalarOpcode::kMaxAsf) {
        a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), compare_a);
      } else {
        a_.OpAdd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), operand_0_a, dxbc::Src::LF(0.5f));
        a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                     dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      }
      a_.OpMax(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(-256.0f));
      a_.OpMin(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW), dxbc::Src::LF(256.0f));
      a_.OpFToI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      if (identical) {
        a_.OpMov(ps_dest, operand_0_a);
      } else if (!UsesExactMath()) {
        a_.OpMax(ps_dest, operand_0_a, operand_0_b);
      } else {
        // Shader Model 3 NaN behavior (`a >= b ? a : b`, not fmax).
        a_.OpGE(ps_dest, compare_a, ALUFlushCompareOperand(emitter, operand_0_b));
        a_.OpMovC(ps_dest, ps_src, operand_0_a, operand_0_b);
      }
    } break;

    case ALUScalarOpcode::kSubs:
      EmitALUAdd(ps_dest, operand_0_a, -operand_0_b);
      break;
    case ALUScalarOpcode::kSubsPrev:
      EmitALUAdd(ps_dest, operand_0_a, -ps_src);
      break;

    case ALUScalarOpcode::kSetpEq: {
      predicate_written = true;
      ALUCodeEmitter emitter(*this, 0);
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
              ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSetpNe: {
      predicate_written = true;
      ALUCodeEmitter emitter(*this, 0);
      a_.OpNE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
              ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSetpGt: {
      predicate_written = true;
      ALUCodeEmitter emitter(*this, 0);
      a_.OpLT(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), dxbc::Src::LF(0.0f),
              ALUFlushCompareOperand(emitter, operand_0_a));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSetpGe: {
      predicate_written = true;
      ALUCodeEmitter emitter(*this, 0);
      a_.OpGE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
              ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kSetpInv: {
      predicate_written = true;
      ALUCodeEmitter emitter(*this, 0);
      const dxbc::Src compare_a = ALUFlushCompareOperand(emitter, operand_0_a);
      a_.OpEq(ps_dest, compare_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, ps_src, dxbc::Src::LF(1.0f), operand_0_a);
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), compare_a, dxbc::Src::LF(1.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), ps_src);
    } break;
    case ALUScalarOpcode::kSetpPop:
      predicate_written = true;
      a_.OpAdd(ps_dest, operand_0_a, dxbc::Src::LF(-1.0f));
      a_.OpGE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), dxbc::Src::LF(0.0f), ps_src);
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), ps_src);
      break;
    case ALUScalarOpcode::kSetpClr:
      predicate_written = true;
      a_.OpMov(ps_dest, dxbc::Src::LF(FLT_MAX));
      a_.OpMov(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), dxbc::Src::LU(0));
      break;
    case ALUScalarOpcode::kSetpRstr: {
      predicate_written = true;
      ALUCodeEmitter emitter(*this, 0);
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
              ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), operand_0_a);
    } break;

    case ALUScalarOpcode::kKillsEq: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpEq(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kKillsGt: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpLT(ps_dest, dxbc::Src::LF(0.0f), ALUFlushCompareOperand(emitter, operand_0_a));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kKillsGe: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpGE(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kKillsNe: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpNE(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;
    case ALUScalarOpcode::kKillsOne: {
      ALUCodeEmitter emitter(*this, 0);
      a_.OpEq(ps_dest, ALUFlushCompareOperand(emitter, operand_0_a), dxbc::Src::LF(1.0f));
      KillPixel(true, ps_src, memexport_em_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
    } break;

    case ALUScalarOpcode::kSqrt:
      a_.OpSqRt(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, kTranscendentalMantissaBits);
      break;

    case ALUScalarOpcode::kMulsc0:
    case ALUScalarOpcode::kMulsc1:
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
    case ALUScalarOpcode::kAddsc0:
    case ALUScalarOpcode::kAddsc1:
      EmitALUAdd(ps_dest, operand_0_a, operand_1);
      break;
    case ALUScalarOpcode::kSubsc0:
    case ALUScalarOpcode::kSubsc1:
      EmitALUAdd(ps_dest, operand_0_a, -operand_1);
      break;

    case ALUScalarOpcode::kSin:
      a_.OpSinCos(ps_dest, dxbc::Dest::Null(), operand_0_a);
      break;
    case ALUScalarOpcode::kCos:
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

  if (instr.ScalarRequiresPreviousAddressRegister()) {
    system_temp_previous_a0_ = PushSystemTemp();
    a_.OpMov(dxbc::Dest::R(*system_temp_previous_a0_, 0b0001),
             dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
  }

  bool predicate_written_vector = false;
  u32 vector_result_swizzle = dxbc::Src::kXYZW;
  ProcessVectorALUOperation(instr, memexport_em_potentially_written_before, vector_result_swizzle,
                            predicate_written_vector);
  const bool keep_vector_predicate = instr.BothOperationsWritePredicate();
  u32 vector_predicate_temp = UINT32_MAX;
  if (keep_vector_predicate) {
    vector_predicate_temp = PushSystemTemp();
    a_.OpMov(dxbc::Dest::R(vector_predicate_temp, 0b0001),
             dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ));
  }
  bool predicate_written_scalar = false;
  ProcessScalarALUOperation(instr, memexport_em_potentially_written_before,
                            predicate_written_scalar);
  if (keep_vector_predicate) {
    a_.OpMov(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
             dxbc::Src::R(vector_predicate_temp, dxbc::Src::kXXXX));
    PopSystemTemp();
  }
  if (system_temp_previous_a0_) {
    system_temp_previous_a0_.reset();
    PopSystemTemp();
  }

  const u32 em_index = instr.vector_and_constant_result.storage_index;
  const bool keep_em_components =
      instr.first_write_components && ((memexport_em_potentially_written_before >> em_index) & 1);
  u32 previous_em_temp = UINT32_MAX, em_written_temp = UINT32_MAX;
  if (keep_em_components) {
    previous_em_temp = PushSystemTemp();
    em_written_temp = PushSystemTemp();
    a_.OpMov(dxbc::Dest::R(previous_em_temp, instr.first_write_components),
             dxbc::Src::R(system_temps_memexport_data_[em_index]));
    a_.OpAnd(dxbc::Dest::R(em_written_temp, 0b0001),
             dxbc::Src::R(system_temp_memexport_enabled_and_em_written_, dxbc::Src::kYYYY),
             dxbc::Src::LU(UINT32_C(1) << em_index));
  }
  StoreResult(instr.vector_and_constant_result,
              dxbc::Src::R(system_temp_result_, vector_result_swizzle), true);
  StoreResult(instr.scalar_result, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX), true);
  if (keep_em_components) {
    const u32 em = system_temps_memexport_data_[em_index];
    a_.OpMovC(dxbc::Dest::R(em, instr.first_write_components),
              dxbc::Src::R(em_written_temp, dxbc::Src::kXXXX), dxbc::Src::R(previous_em_temp),
              dxbc::Src::R(em));
    PopSystemTemp(2);
  }

  if (predicate_written_vector || predicate_written_scalar) {
    cf_exec_predicate_written_ = true;
    CloseInstructionPredication();
  }
}

}  // namespace rex::gpu
