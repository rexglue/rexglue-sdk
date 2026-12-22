/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <span>

#include <rex/assert.h>
#include "xenos/shader/alu_precision.h"
#include "xenos/shader/interpreter.h"
#include "xenos/shader/vertex_fetch_code.h"
#include "xenos/physical_memory.h"
#include <rex/xenos/register.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/math.h>
#include <rex/types.h>

namespace rex::gpu {

void ShaderInterpreter::Execute() {
  state_.Reset();

  const u32* bool_constants =
      &register_file_[std::to_underlying(xenos::Register::SHADER_CONSTANT_BOOL_000_031)];

  bool exec_ended = false;
  u32 cf_index_next = 1;
  for (u32 cf_index = 0; !exec_ended; cf_index = cf_index_next) {
    cf_index_next = cf_index + 1;

    const u32* cf_pair = &ucode_[size_t{3} * (cf_index >> 1)];
    xenos::ucode::ControlFlowInstruction cf_instr;
    if (cf_index & 1) {
      cf_instr.dword_0 = (cf_pair[1] >> 16) | (cf_pair[2] << 16);
      cf_instr.dword_1 = cf_pair[2] >> 16;
    } else {
      cf_instr.dword_0 = cf_pair[0];
      cf_instr.dword_1 = cf_pair[1] & 0xFFFF;
    }

    xenos::ucode::ControlFlowOpcode cf_opcode = cf_instr.GetOpcode();
    switch (cf_opcode) {
      case xenos::ucode::ControlFlowOpcode::kNop: {
      } break;

      case xenos::ucode::ControlFlowOpcode::kExec:
      case xenos::ucode::ControlFlowOpcode::kExecEnd:
      case xenos::ucode::ControlFlowOpcode::kCondExec:
      case xenos::ucode::ControlFlowOpcode::kCondExecEnd:
      case xenos::ucode::ControlFlowOpcode::kCondExecPred:
      case xenos::ucode::ControlFlowOpcode::kCondExecPredEnd:
      case xenos::ucode::ControlFlowOpcode::kCondExecPredClean:
      case xenos::ucode::ControlFlowOpcode::kCondExecPredCleanEnd: {
        xenos::ucode::ControlFlowExecInstruction cf_exec =
            std::bit_cast<xenos::ucode::ControlFlowExecInstruction>(cf_instr);

        switch (cf_opcode) {
          case xenos::ucode::ControlFlowOpcode::kCondExec:
          case xenos::ucode::ControlFlowOpcode::kCondExecEnd:
          case xenos::ucode::ControlFlowOpcode::kCondExecPredClean:
          case xenos::ucode::ControlFlowOpcode::kCondExecPredCleanEnd: {
            const xenos::ucode::ControlFlowCondExecInstruction cf_cond_exec =
                std::bit_cast<xenos::ucode::ControlFlowCondExecInstruction>(cf_exec);
            u32 bool_address = cf_cond_exec.GetBoolAddress();
            if (cf_cond_exec.GetCondition() !=
                ((bool_constants[bool_address >> 5] & (UINT32_C(1) << (bool_address & 31))) != 0)) {
              continue;
            }
          } break;
          case xenos::ucode::ControlFlowOpcode::kCondExecPred:
          case xenos::ucode::ControlFlowOpcode::kCondExecPredEnd: {
            const xenos::ucode::ControlFlowCondExecPredInstruction cf_cond_exec_pred =
                *reinterpret_cast<const xenos::ucode::ControlFlowCondExecPredInstruction*>(
                    &cf_exec);
            if (cf_cond_exec_pred.GetCondition() != state_.predicate) {
              continue;
            }
          } break;
          default:
            break;
        }

        for (u32 exec_index = 0; exec_index < cf_exec.GetCount(); ++exec_index) {
          const u32* exec_instruction = &ucode_[size_t{3} * (cf_exec.GetAddress() + exec_index)];
          if ((cf_exec.GetSequence() >> (exec_index << 1)) & 0b01) {
            const xenos::ucode::FetchInstruction& fetch_instr =
                *reinterpret_cast<const xenos::ucode::FetchInstruction*>(exec_instruction);
            if (fetch_instr.IsPredicated() &&
                fetch_instr.GetPredicateCondition() != state_.predicate) {
              continue;
            }
            if (fetch_instr.GetOpcode() == xenos::ucode::FetchOpcode::kVertexFetch) {
              ExecuteVertexFetchInstruction(fetch_instr.GetVertexFetch());
            } else {
              f32 zero_result[4] = {};
              StoreFetchResult(fetch_instr.GetDest(), fetch_instr.IsDestRelative(),
                               fetch_instr.GetDestSwizzle(), zero_result);
            }
          } else {
            const xenos::ucode::AluInstruction& alu_instr =
                *reinterpret_cast<const xenos::ucode::AluInstruction*>(exec_instruction);
            if (alu_instr.IsPredicated() && alu_instr.GetPredicateCondition() != state_.predicate) {
              continue;
            }
            ExecuteALUInstruction(alu_instr);
          }
        }

        if (xenos::ucode::IsControlFlowOpcodeEnd(cf_opcode)) {
          exec_ended = true;
        }
      } break;

      case xenos::ucode::ControlFlowOpcode::kLoopStart: {
        xenos::ucode::ControlFlowLoopStartInstruction cf_loop_start =
            std::bit_cast<xenos::ucode::ControlFlowLoopStartInstruction>(cf_instr);
        REX_ASSERT(state_.loop_stack_depth < 4);
        if (state_.loop_stack_depth >= 4) {
          cf_index_next = cf_loop_start.GetAddress();
          continue;
        }
        auto loop_constant = register_file_.Get<xenos::LoopConstant>(
            std::to_underlying(xenos::Register::SHADER_CONSTANT_LOOP_00) +
            cf_loop_start.GetLoopID());
        state_.loop_constants[state_.loop_stack_depth] = loop_constant;
        u32& loop_iterator_ref = state_.loop_iterators[state_.loop_stack_depth];
        if (!cf_loop_start.IsRepeat()) {
          loop_iterator_ref = 0;
        }
        if (loop_iterator_ref >= loop_constant.count) {
          cf_index_next = cf_loop_start.GetAddress();
          continue;
        }
        ++state_.loop_stack_depth;
      } break;

      case xenos::ucode::ControlFlowOpcode::kLoopEnd: {
        REX_ASSERT(state_.loop_stack_depth != 0);
        if (!state_.loop_stack_depth) {
          continue;
        }
        xenos::ucode::ControlFlowLoopEndInstruction cf_loop_end =
            std::bit_cast<xenos::ucode::ControlFlowLoopEndInstruction>(cf_instr);
        xenos::LoopConstant loop_constant = state_.loop_constants[state_.loop_stack_depth - 1];
        REX_ASSERT(loop_constant.value ==
                   register_file_[std::to_underlying(xenos::Register::SHADER_CONSTANT_LOOP_00) +
                                  cf_loop_end.GetLoopID()]);
        u32 loop_iterator = ++state_.loop_iterators[state_.loop_stack_depth - 1];
        if (loop_iterator < loop_constant.count &&
            (!cf_loop_end.IsPredicatedBreak() || cf_loop_end.GetCondition() != state_.predicate)) {
          cf_index_next = cf_loop_end.GetAddress();
          continue;
        }
        --state_.loop_stack_depth;
      } break;

      case xenos::ucode::ControlFlowOpcode::kCondCall: {
        REX_ASSERT(state_.call_stack_depth < 4);
        if (state_.call_stack_depth >= 4) {
          continue;
        }
        const xenos::ucode::ControlFlowCondCallInstruction cf_cond_call =
            std::bit_cast<xenos::ucode::ControlFlowCondCallInstruction>(cf_instr);
        if (!cf_cond_call.IsUnconditional()) {
          if (cf_cond_call.IsPredicated()) {
            if (cf_cond_call.GetCondition() != state_.predicate) {
              continue;
            }
          } else {
            u32 bool_address = cf_cond_call.GetBoolAddress();
            if (cf_cond_call.GetCondition() !=
                ((bool_constants[bool_address >> 5] & (UINT32_C(1) << (bool_address & 31))) != 0)) {
              continue;
            }
          }
        }
        state_.call_return_addresses[state_.call_stack_depth++] = cf_index + 1;
        cf_index_next = cf_cond_call.GetAddress();
      } break;

      case xenos::ucode::ControlFlowOpcode::kReturn: {
        // Skipping a return outside a function call is well defined, so no stack depth assertion.
        if (!state_.call_stack_depth) {
          continue;
        }
        cf_index_next = state_.call_return_addresses[--state_.call_stack_depth];
      } break;

      case xenos::ucode::ControlFlowOpcode::kCondJmp: {
        const xenos::ucode::ControlFlowCondJmpInstruction cf_cond_jmp =
            std::bit_cast<xenos::ucode::ControlFlowCondJmpInstruction>(cf_instr);
        if (!cf_cond_jmp.IsUnconditional()) {
          if (cf_cond_jmp.IsPredicated()) {
            if (cf_cond_jmp.GetCondition() != state_.predicate) {
              continue;
            }
          } else {
            u32 bool_address = cf_cond_jmp.GetBoolAddress();
            if (cf_cond_jmp.GetCondition() !=
                ((bool_constants[bool_address >> 5] & (UINT32_C(1) << (bool_address & 31))) != 0)) {
              continue;
            }
          }
        }
        cf_index_next = cf_cond_jmp.GetAddress();
      } break;

      case xenos::ucode::ControlFlowOpcode::kAlloc: {
        if (export_sink_) {
          const auto cf_alloc = std::bit_cast<xenos::ucode::ControlFlowAllocInstruction>(cf_instr);
          export_sink_->AllocExport(cf_alloc.GetAllocType(), cf_alloc.GetSize());
        }
      } break;

      case xenos::ucode::ControlFlowOpcode::kMarkVSFetchDone: {
      } break;

      default:
        REX_UNHANDLED_CASE(cf_opcode);
    }
  }
}

const std::array<f32, 4> ShaderInterpreter::GetFloatConstant(u32 address, bool is_relative,
                                                             bool relative_address_is_a0) const {
  i32 index = static_cast<i32>(address);
  if (is_relative) {
    index += relative_address_is_a0 ? state_.address_register : state_.GetLoopAddress();
  }
  auto base_and_size_minus_1 = register_file_.Get<xenos::reg::SQ_VS_CONST>(
      shader_type_ == xenos::ShaderType::kVertex ? xenos::Register::SQ_VS_CONST
                                                 : xenos::Register::SQ_PS_CONST);
  if (static_cast<u32>(index) > base_and_size_minus_1.size) {
    // The console reads the first constant of the whole file, of the vertex shader.
    index = 0;
  } else {
    index += base_and_size_minus_1.base;
  }
  if (index >= 512) {
    return std::array<f32, 4>();
  }
  std::array<f32, 4> value;
  std::memcpy(
      value.data(),
      &register_file_[std::to_underlying(xenos::Register::SHADER_CONSTANT_000_X) + 4 * index],
      sizeof(f32) * 4);
  return value;
}

bool ShaderInterpreter::MulsPrev2Multiplies(f32 previous_scalar, f32 b) {
  return std::isgreater(previous_scalar, -FLT_MAX) && std::isgreater(b, 0.0f);
}

f32 ShaderInterpreter::CubeMajorAxisTimes2(f32 major_axis) {
  if (std::isnan(major_axis)) {
    return major_axis;
  }
  if (major_axis == 0.0f) {
    return 0.0f;
  }
  const f32 doubled = major_axis * 2.0f;
  if (std::isinf(doubled) && !std::isinf(major_axis)) {
    return major_axis < 0.0f ? -FLT_MAX : FLT_MAX;
  }
  return doubled;
}

f32 ShaderInterpreter::ReduceFloatPrecision(f32 value, u32 mantissa_bits) {
  REX_ASSERT(mantissa_bits > 0 && mantissa_bits < 23);
  const u32 value_bits = std::bit_cast<u32>(value);
  if ((value_bits & 0x7F800000u) == 0x7F800000u) {
    return value;
  }
  const u32 truncate_bits = 23 - mantissa_bits;
  const u32 discarded_mask = (u32{1} << truncate_bits) - 1;
  const u32 truncated_bits = value_bits & ~discarded_mask;
  u32 rounded_bits = truncated_bits + (u32{1} << truncate_bits);
  if ((rounded_bits & 0x7F800000u) == 0x7F800000u) {
    rounded_bits = truncated_bits;
  }
  const u32 round_bit = u32{1} << (truncate_bits - 1);
  return std::bit_cast<f32>((value_bits & discarded_mask) >= round_bit ? rounded_bits
                                                                       : truncated_bits);
}

f32 ShaderInterpreter::AluAdd(f32 a, f32 b) const {
  if (shader_type_ != xenos::ShaderType::kVertex) {
    return a + b;
  }
  return std::bit_cast<f32>(alu::AddBits(std::bit_cast<u32>(a), std::bit_cast<u32>(b)));
}

f32 ShaderInterpreter::AluSubtract(f32 a, f32 b) const {
  if (shader_type_ != xenos::ShaderType::kVertex) {
    return a - b;
  }
  // Flips the sign of a NaN too, as the console does.
  return AluAdd(a, std::bit_cast<f32>(std::bit_cast<u32>(b) ^ UINT32_C(0x80000000)));
}

f32 ShaderInterpreter::AluMultiply(f32 a, f32 b) const {
  if (shader_type_ != xenos::ShaderType::kVertex) {
    // Direct3D 9 gives +0 for 0 or denormal * anything.
    return a != 0.0f && b != 0.0f ? a * b : 0.0f;
  }
  return std::bit_cast<f32>(alu::MultiplyBits(std::bit_cast<u32>(a), std::bit_cast<u32>(b)));
}

f32 ShaderInterpreter::AluMultiplyAdd(f32 a, f32 b, f32 c) const {
  if (shader_type_ != xenos::ShaderType::kVertex) {
    // +0 + -0 is +0, so always add.
    return AluMultiply(a, b) + c;
  }
  return std::bit_cast<f32>(
      alu::MultiplyAddBits(std::bit_cast<u32>(a), std::bit_cast<u32>(b), std::bit_cast<u32>(c)));
}

f32 ShaderInterpreter::AluDot(std::span<const f32> a, std::span<const f32> b, f32 addend) const {
  REX_ASSERT(shader_type_ == xenos::ShaderType::kVertex && a.size() == b.size() && a.size() <= 4);
  std::array<u32, 4> a_bits{}, b_bits{};
  for (size_t i = 0; i < a.size(); ++i) {
    a_bits[i] = std::bit_cast<u32>(a[i]);
    b_bits[i] = std::bit_cast<u32>(b[i]);
  }
  return std::bit_cast<f32>(alu::DotBits(std::span<const u32>(a_bits).first(a.size()),
                                         std::span<const u32>(b_bits).first(a.size()),
                                         std::bit_cast<u32>(addend)));
}

void ShaderInterpreter::ExecuteALUInstruction(xenos::ucode::AluInstruction instr) {
  f32 vector_result[4] = {};
  i32 address_register = state_.address_register;
  xenos::ucode::AluVectorOpcode vector_opcode = instr.GetVectorOpcode();
  const xenos::ucode::AluVectorOpcodeTraits& vector_opcode_info =
      xenos::ucode::GetAluVectorOpcodeTraits(vector_opcode);
  u32 vector_result_write_mask = instr.GetVectorOpResultWriteMask();
  if (vector_result_write_mask || vector_opcode_info.changed_state) {
    f32 vector_operands[3][4];
    // Operands for selections. Vertex shaders return the bits of the source, as the console does,
    // and compare the flushed operands.
    f32 vector_select_operands[3][4];
    for (u32 i = 0; i < 3; ++i) {
      if (!vector_opcode_info.operand_components_used[i]) {
        continue;
      }
      const f32* vector_src_ptr;
      u32 vector_src_register = instr.GetSrcReg(1 + i);
      bool vector_src_absolute = false;
      std::array<f32, 4> vector_src_float_constant;
      if (instr.IsSrcTemp(1 + i)) {
        vector_src_ptr =
            GetTempRegister(xenos::ucode::AluInstruction::GetSrcTempReg(vector_src_register),
                            xenos::ucode::AluInstruction::IsSrcTempRelative(vector_src_register));
        vector_src_absolute =
            xenos::ucode::AluInstruction::IsSrcTempValueAbsolute(vector_src_register);
      } else {
        vector_src_float_constant =
            GetFloatConstant(vector_src_register, instr.IsSrcConstAddressed(1 + i),
                             instr.IsConstAddressRegisterRelative());
        vector_src_ptr = vector_src_float_constant.data();
      }
      u32 vector_src_absolute_mask = ~(static_cast<u32>(vector_src_absolute) << 31);
      u32 vector_src_negate_bit = static_cast<u32>(instr.IsSrcNegated(1 + i)) << 31;
      u32 vector_src_swizzle = instr.GetSrcSwizzle(1 + i);
      for (u32 j = 0; j < 4; ++j) {
        const f32 vector_src_component = std::bit_cast<f32>(
            (std::bit_cast<u32>(
                 vector_src_ptr[xenos::ucode::AluInstruction::GetSwizzledComponentIndex(
                     vector_src_swizzle, j)]) &
             vector_src_absolute_mask) ^
            vector_src_negate_bit);
        vector_operands[i][j] = FlushDenormal(vector_src_component);
        vector_select_operands[i][j] = shader_type_ == xenos::ShaderType::kVertex
                                           ? vector_src_component
                                           : vector_operands[i][j];
      }
    }

    bool replicate_vector_result_x = false;
    switch (vector_opcode) {
      case xenos::ucode::AluVectorOpcode::kAdd: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = AluAdd(vector_operands[0][i], vector_operands[1][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kMul: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = AluMultiply(vector_operands[0][i], vector_operands[1][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kMax: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::isgreaterequal(vector_operands[0][i], vector_operands[1][i])
                                 ? vector_select_operands[0][i]
                                 : vector_select_operands[1][i];
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kMin: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::isless(vector_operands[0][i], vector_operands[1][i])
                                 ? vector_select_operands[0][i]
                                 : vector_select_operands[1][i];
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kSeq: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = static_cast<f32>(vector_operands[0][i] == vector_operands[1][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kSgt: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] =
              static_cast<f32>(std::isgreater(vector_operands[0][i], vector_operands[1][i]));
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kSge: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] =
              static_cast<f32>(std::isgreaterequal(vector_operands[0][i], vector_operands[1][i]));
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kSne: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = static_cast<f32>(vector_operands[0][i] != vector_operands[1][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kFrc: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = vector_operands[0][i] - std::floor(vector_operands[0][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kTrunc: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::trunc(vector_operands[0][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kFloor: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::floor(vector_operands[0][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kMad: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] =
              AluMultiplyAdd(vector_operands[0][i], vector_operands[1][i], vector_operands[2][i]);
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kCndEq: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = vector_operands[0][i] == 0.0f ? vector_select_operands[1][i]
                                                           : vector_select_operands[2][i];
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kCndGe: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::isgreaterequal(vector_operands[0][i], 0.0f)
                                 ? vector_select_operands[1][i]
                                 : vector_select_operands[2][i];
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kCndGt: {
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::isgreater(vector_operands[0][i], 0.0f)
                                 ? vector_select_operands[1][i]
                                 : vector_select_operands[2][i];
        }
      } break;
      case xenos::ucode::AluVectorOpcode::kDp4: {
        if (shader_type_ == xenos::ShaderType::kVertex) {
          vector_result[0] = AluDot(vector_operands[0], vector_operands[1], 0.0f);
          replicate_vector_result_x = true;
          break;
        }
        vector_result[0] = 0.0f;
        for (u32 i = 0; i < 4; ++i) {
          // Direct3D 9 gives +0 for 0 or denormal * anything, and +0 + -0 is +0, so always add.
          vector_result[0] += (vector_operands[0][i] != 0.0f && vector_operands[1][i] != 0.0f)
                                  ? vector_operands[0][i] * vector_operands[1][i]
                                  : 0.0f;
        }
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kDp3: {
        if (shader_type_ == xenos::ShaderType::kVertex) {
          vector_result[0] = AluDot(std::span<const f32>(vector_operands[0]).first(3),
                                    std::span<const f32>(vector_operands[1]).first(3), 0.0f);
          replicate_vector_result_x = true;
          break;
        }
        vector_result[0] = 0.0f;
        for (u32 i = 0; i < 3; ++i) {
          // Direct3D 9 gives +0 for 0 or denormal * anything, and +0 + -0 is +0, so always add.
          vector_result[0] += (vector_operands[0][i] != 0.0f && vector_operands[1][i] != 0.0f)
                                  ? vector_operands[0][i] * vector_operands[1][i]
                                  : 0.0f;
        }
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kDp2Add: {
        if (shader_type_ == xenos::ShaderType::kVertex) {
          vector_result[0] =
              AluDot(std::span<const f32>(vector_operands[0]).first(2),
                     std::span<const f32>(vector_operands[1]).first(2), vector_operands[2][0]);
          replicate_vector_result_x = true;
          break;
        }
        // Add even for zero operands because +0 + -0 must be +0.
        vector_result[0] = 0.0f;
        for (u32 i = 0; i < 2; ++i) {
          // Direct3D 9 gives +0 for 0 or denormal * anything.
          vector_result[0] += (vector_operands[0][i] != 0.0f && vector_operands[1][i] != 0.0f)
                                  ? vector_operands[0][i] * vector_operands[1][i]
                                  : 0.0f;
        }
        vector_result[0] += vector_operands[2][0];
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kCube: {
        // Operand [0] is .z_xy.
        f32 x = vector_operands[0][2];
        f32 y = vector_operands[0][3];
        f32 z = vector_operands[0][0];
        f32 x_abs = std::abs(x), y_abs = std::abs(y), z_abs = std::abs(z);
        // Result is T coordinate, S coordinate, 2 * major axis, face ID.
        if (z_abs >= x_abs && z_abs >= y_abs) {
          bool z_negative = std::isless(z, 0.0f);
          vector_result[0] = -y;
          vector_result[1] = z_negative ? -x : x;
          vector_result[2] = z;
          vector_result[3] = z_negative ? 5.0f : 4.0f;
        } else if (y_abs >= x_abs) {
          bool y_negative = std::isless(y, 0.0f);
          vector_result[0] = y_negative ? -z : z;
          vector_result[1] = x;
          vector_result[2] = y;
          vector_result[3] = y_negative ? 3.0f : 2.0f;
        } else {
          bool x_negative = std::isless(x, 0.0f);
          vector_result[0] = -y;
          vector_result[1] = x_negative ? z : -z;
          vector_result[2] = x;
          vector_result[3] = x_negative ? 1.0f : 0.0f;
        }
        vector_result[2] = CubeMajorAxisTimes2(vector_result[2]);
      } break;
      case xenos::ucode::AluVectorOpcode::kMax4: {
        if (std::isgreaterequal(vector_operands[0][0], vector_operands[0][1]) &&
            std::isgreaterequal(vector_operands[0][0], vector_operands[0][2]) &&
            std::isgreaterequal(vector_operands[0][0], vector_operands[0][3])) {
          vector_result[0] = vector_operands[0][0];
        } else if (std::isgreaterequal(vector_operands[0][1], vector_operands[0][2]) &&
                   std::isgreaterequal(vector_operands[0][1], vector_operands[0][3])) {
          vector_result[0] = vector_operands[0][1];
        } else if (std::isgreaterequal(vector_operands[0][2], vector_operands[0][3])) {
          vector_result[0] = vector_operands[0][2];
        } else {
          vector_result[0] = vector_operands[0][3];
        }
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kSetpEqPush: {
        state_.predicate = vector_operands[0][3] == 0.0f && vector_operands[1][3] == 0.0f;
        vector_result[0] = (vector_operands[0][0] == 0.0f && vector_operands[1][0] == 0.0f)
                               ? 0.0f
                               : vector_operands[0][0] + 1.0f;
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kSetpNePush: {
        state_.predicate = vector_operands[0][3] == 0.0f && vector_operands[1][3] != 0.0f;
        vector_result[0] = (vector_operands[0][0] == 0.0f && vector_operands[1][0] != 0.0f)
                               ? 0.0f
                               : vector_operands[0][0] + 1.0f;
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kSetpGtPush: {
        state_.predicate =
            vector_operands[0][3] == 0.0f && std::isgreater(vector_operands[1][3], 0.0f);
        vector_result[0] =
            (vector_operands[0][0] == 0.0f && std::isgreater(vector_operands[1][0], 0.0f))
                ? 0.0f
                : vector_operands[0][0] + 1.0f;
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kSetpGePush: {
        state_.predicate =
            vector_operands[0][3] == 0.0f && std::isgreaterequal(vector_operands[1][3], 0.0f);
        vector_result[0] =
            (vector_operands[0][0] == 0.0f && std::isgreaterequal(vector_operands[1][0], 0.0f))
                ? 0.0f
                : vector_operands[0][0] + 1.0f;
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kKillEq: {
        vector_result[0] = static_cast<f32>(vector_operands[0][0] == vector_operands[1][0] ||
                                            vector_operands[0][1] == vector_operands[1][1] ||
                                            vector_operands[0][2] == vector_operands[1][2] ||
                                            vector_operands[0][3] == vector_operands[1][3]);
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kKillGt: {
        vector_result[0] =
            static_cast<f32>(std::isgreater(vector_operands[0][0], vector_operands[1][0]) ||
                             std::isgreater(vector_operands[0][1], vector_operands[1][1]) ||
                             std::isgreater(vector_operands[0][2], vector_operands[1][2]) ||
                             std::isgreater(vector_operands[0][3], vector_operands[1][3]));
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kKillGe: {
        vector_result[0] =
            static_cast<f32>(std::isgreaterequal(vector_operands[0][0], vector_operands[1][0]) ||
                             std::isgreaterequal(vector_operands[0][1], vector_operands[1][1]) ||
                             std::isgreaterequal(vector_operands[0][2], vector_operands[1][2]) ||
                             std::isgreaterequal(vector_operands[0][3], vector_operands[1][3]));
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kKillNe: {
        vector_result[0] = static_cast<f32>(vector_operands[0][0] != vector_operands[1][0] ||
                                            vector_operands[0][1] != vector_operands[1][1] ||
                                            vector_operands[0][2] != vector_operands[1][2] ||
                                            vector_operands[0][3] != vector_operands[1][3]);
        replicate_vector_result_x = true;
      } break;
      case xenos::ucode::AluVectorOpcode::kDst: {
        vector_result[0] = 1.0f;
        // Direct3D 9 gives +0 for 0 or denormal * anything.
        vector_result[1] = (vector_operands[0][1] != 0.0f && vector_operands[1][1] != 0.0f)
                               ? vector_operands[0][1] * vector_operands[1][1]
                               : 0.0f;
        vector_result[2] = vector_operands[0][2];
        vector_result[3] = vector_operands[1][3];
      } break;
      case xenos::ucode::AluVectorOpcode::kMaxA: {
        address_register = static_cast<i32>(
            std::floor(rex::clamp_float(vector_operands[0][3], -256.0f, 256.0f) + 0.5f));
        for (u32 i = 0; i < 4; ++i) {
          vector_result[i] = std::isgreaterequal(vector_operands[0][i], vector_operands[1][i])
                                 ? vector_select_operands[0][i]
                                 : vector_select_operands[1][i];
        }
      } break;
      default: {
        REX_UNHANDLED_CASE(vector_opcode);
      }
    }
    if (replicate_vector_result_x) {
      for (u32 i = 1; i < 4; ++i) {
        vector_result[i] = vector_result[0];
      }
    }
  }

  xenos::ucode::AluScalarOpcode scalar_opcode = instr.GetScalarOpcode();
  const xenos::ucode::AluScalarOpcodeTraits& scalar_opcode_info =
      xenos::ucode::GetAluScalarOpcodeTraits(scalar_opcode);
  f32 scalar_operands[2];
  // As vector_select_operands.
  f32 scalar_select_operands[2];
  u32 scalar_operand_component_count = 0;
  bool scalar_src_absolute = false;
  switch (scalar_opcode_info.operand_count) {
    case 1: {
      // r#/c#.w or r#/c#.wx.
      const f32* scalar_src_ptr;
      u32 scalar_src_register = instr.GetSrcReg(3);
      std::array<f32, 4> scalar_src_float_constant;
      if (instr.IsSrcTemp(3)) {
        scalar_src_ptr =
            GetTempRegister(xenos::ucode::AluInstruction::GetSrcTempReg(scalar_src_register),
                            xenos::ucode::AluInstruction::IsSrcTempRelative(scalar_src_register));
        scalar_src_absolute =
            xenos::ucode::AluInstruction::IsSrcTempValueAbsolute(scalar_src_register);
      } else {
        scalar_src_float_constant =
            GetFloatConstant(scalar_src_register, instr.IsSrcConstAddressed(3),
                             instr.IsConstAddressRegisterRelative());
        scalar_src_ptr = scalar_src_float_constant.data();
      }
      u32 scalar_src_swizzle = instr.GetSrcSwizzle(3);
      scalar_operand_component_count = scalar_opcode_info.single_operand_is_two_component ? 2 : 1;
      for (u32 i = 0; i < scalar_operand_component_count; ++i) {
        scalar_operands[i] = scalar_src_ptr[xenos::ucode::AluInstruction::GetSwizzledComponentIndex(
            scalar_src_swizzle, (3 + i) & 3)];
      }
    } break;
    case 2: {
      scalar_operand_component_count = 2;
      scalar_src_absolute = instr.HasAbsConstants();
      u32 scalar_src_swizzle = instr.GetSrcSwizzle(3);
      // c#.w.
      scalar_operands[0] = GetFloatConstant(instr.GetSrcReg(3), instr.IsSrcConstAddressed(3),
                                            instr.IsConstAddressRegisterRelative())
          [xenos::ucode::AluInstruction::GetSwizzledComponentIndex(scalar_src_swizzle, 3)];
      // r#.x.
      scalar_operands[1] = GetTempRegister(
          instr.GetScalarConstRegOpSrcTempReg(),
          false)[xenos::ucode::AluInstruction::GetSwizzledComponentIndex(scalar_src_swizzle, 0)];
    } break;
    default:
      break;
  }
  // The scalar operands are read with the a0 from before the instruction.
  state_.address_register = address_register;
  if (scalar_operand_component_count) {
    u32 scalar_src_absolute_mask = ~(static_cast<u32>(scalar_src_absolute) << 31);
    u32 scalar_src_negate_bit = static_cast<u32>(instr.IsSrcNegated(3)) << 31;
    for (u32 i = 0; i < scalar_operand_component_count; ++i) {
      const f32 scalar_operand =
          std::bit_cast<f32>((std::bit_cast<u32>(scalar_operands[i]) & scalar_src_absolute_mask) ^
                             scalar_src_negate_bit);
      scalar_operands[i] = FlushDenormal(scalar_operand);
      scalar_select_operands[i] =
          shader_type_ == xenos::ShaderType::kVertex ? scalar_operand : scalar_operands[i];
    }
  }
  const bool vector_predicate = state_.predicate;
  switch (scalar_opcode) {
    case xenos::ucode::AluScalarOpcode::kAdds:
    case xenos::ucode::AluScalarOpcode::kAddsc0:
    case xenos::ucode::AluScalarOpcode::kAddsc1: {
      state_.previous_scalar = AluAdd(scalar_operands[0], scalar_operands[1]);
    } break;
    case xenos::ucode::AluScalarOpcode::kAddsPrev: {
      state_.previous_scalar = AluAdd(scalar_operands[0], state_.previous_scalar);
    } break;
    case xenos::ucode::AluScalarOpcode::kMuls:
    case xenos::ucode::AluScalarOpcode::kMulsc0:
    case xenos::ucode::AluScalarOpcode::kMulsc1: {
      state_.previous_scalar = AluMultiply(scalar_operands[0], scalar_operands[1]);
    } break;
    case xenos::ucode::AluScalarOpcode::kMulsPrev: {
      state_.previous_scalar = AluMultiply(scalar_operands[0], state_.previous_scalar);
    } break;
    case xenos::ucode::AluScalarOpcode::kMulsPrev2: {
      if (!MulsPrev2Multiplies(state_.previous_scalar, scalar_operands[1])) {
        state_.previous_scalar = -FLT_MAX;
      } else {
        state_.previous_scalar = AluMultiply(scalar_operands[0], state_.previous_scalar);
      }
    } break;
    case xenos::ucode::AluScalarOpcode::kMaxs: {
      state_.previous_scalar = std::isgreaterequal(scalar_operands[0], scalar_operands[1])
                                   ? scalar_select_operands[0]
                                   : scalar_select_operands[1];
    } break;
    case xenos::ucode::AluScalarOpcode::kMins: {
      state_.previous_scalar = std::isless(scalar_operands[0], scalar_operands[1])
                                   ? scalar_select_operands[0]
                                   : scalar_select_operands[1];
    } break;
    case xenos::ucode::AluScalarOpcode::kSeqs: {
      state_.previous_scalar = static_cast<f32>(scalar_operands[0] == 0.0f);
    } break;
    case xenos::ucode::AluScalarOpcode::kSgts: {
      state_.previous_scalar = static_cast<f32>(std::isgreater(scalar_operands[0], 0.0f));
    } break;
    case xenos::ucode::AluScalarOpcode::kSges: {
      state_.previous_scalar = static_cast<f32>(std::isgreaterequal(scalar_operands[0], 0.0f));
    } break;
    case xenos::ucode::AluScalarOpcode::kSnes: {
      state_.previous_scalar = static_cast<f32>(scalar_operands[0] != 0.0f);
    } break;
    case xenos::ucode::AluScalarOpcode::kFrcs: {
      state_.previous_scalar = scalar_operands[0] - std::floor(scalar_operands[0]);
    } break;
    case xenos::ucode::AluScalarOpcode::kTruncs: {
      state_.previous_scalar = std::trunc(scalar_operands[0]);
    } break;
    case xenos::ucode::AluScalarOpcode::kFloors: {
      state_.previous_scalar = std::floor(scalar_operands[0]);
    } break;
    case xenos::ucode::AluScalarOpcode::kExp: {
      state_.previous_scalar =
          ReduceFloatPrecision(std::exp2(scalar_operands[0]), kTranscendentalMantissaBits);
    } break;
    case xenos::ucode::AluScalarOpcode::kLogc: {
      state_.previous_scalar =
          ReduceFloatPrecision(std::log2(scalar_operands[0]), kTranscendentalMantissaBits);
      if (state_.previous_scalar == -INFINITY) {
        state_.previous_scalar = -FLT_MAX;
      }
    } break;
    case xenos::ucode::AluScalarOpcode::kLog: {
      state_.previous_scalar =
          ReduceFloatPrecision(std::log2(scalar_operands[0]), kTranscendentalMantissaBits);
    } break;
    case xenos::ucode::AluScalarOpcode::kRcpc: {
      state_.previous_scalar =
          ReduceFloatPrecision(1.0f / scalar_operands[0], kTranscendentalMantissaBits);
      if (state_.previous_scalar == -INFINITY) {
        state_.previous_scalar = -FLT_MAX;
      } else if (state_.previous_scalar == INFINITY) {
        state_.previous_scalar = FLT_MAX;
      }
    } break;
    case xenos::ucode::AluScalarOpcode::kRcpf: {
      state_.previous_scalar =
          ReduceFloatPrecision(1.0f / scalar_operands[0], kTranscendentalMantissaBits);
      if (state_.previous_scalar == -INFINITY) {
        state_.previous_scalar = -0.0f;
      } else if (state_.previous_scalar == INFINITY) {
        state_.previous_scalar = 0.0f;
      }
    } break;
    case xenos::ucode::AluScalarOpcode::kRcp: {
      state_.previous_scalar =
          ReduceFloatPrecision(1.0f / scalar_operands[0], kTranscendentalMantissaBits);
    } break;
    case xenos::ucode::AluScalarOpcode::kRsqc: {
      state_.previous_scalar =
          ReduceFloatPrecision(1.0f / std::sqrt(scalar_operands[0]), kTranscendentalMantissaBits);
      if (state_.previous_scalar == -INFINITY) {
        state_.previous_scalar = -FLT_MAX;
      } else if (state_.previous_scalar == INFINITY) {
        state_.previous_scalar = FLT_MAX;
      }
    } break;
    case xenos::ucode::AluScalarOpcode::kRsqf: {
      state_.previous_scalar =
          ReduceFloatPrecision(1.0f / std::sqrt(scalar_operands[0]), kTranscendentalMantissaBits);
      if (state_.previous_scalar == -INFINITY) {
        state_.previous_scalar = -0.0f;
      } else if (state_.previous_scalar == INFINITY) {
        state_.previous_scalar = 0.0f;
      }
    } break;
    case xenos::ucode::AluScalarOpcode::kRsq: {
      state_.previous_scalar =
          ReduceFloatPrecision(1.0f / std::sqrt(scalar_operands[0]), kTranscendentalMantissaBits);
    } break;
    case xenos::ucode::AluScalarOpcode::kMaxAs: {
      state_.address_register = static_cast<i32>(
          std::floor(rex::clamp_float(scalar_operands[0], -256.0f, 256.0f) + 0.5f));
      state_.previous_scalar = std::isgreaterequal(scalar_operands[0], scalar_operands[1])
                                   ? scalar_select_operands[0]
                                   : scalar_select_operands[1];
    } break;
    case xenos::ucode::AluScalarOpcode::kMaxAsf: {
      state_.address_register =
          static_cast<i32>(std::floor(rex::clamp_float(scalar_operands[0], -256.0f, 256.0f)));
      state_.previous_scalar = std::isgreaterequal(scalar_operands[0], scalar_operands[1])
                                   ? scalar_select_operands[0]
                                   : scalar_select_operands[1];
    } break;
    case xenos::ucode::AluScalarOpcode::kSubs:
    case xenos::ucode::AluScalarOpcode::kSubsc0:
    case xenos::ucode::AluScalarOpcode::kSubsc1: {
      state_.previous_scalar = AluSubtract(scalar_operands[0], scalar_operands[1]);
    } break;
    case xenos::ucode::AluScalarOpcode::kSubsPrev: {
      state_.previous_scalar = AluSubtract(scalar_operands[0], state_.previous_scalar);
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpEq: {
      state_.predicate = scalar_operands[0] == 0.0f;
      state_.previous_scalar = static_cast<f32>(!state_.predicate);
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpNe: {
      state_.predicate = scalar_operands[0] != 0.0f;
      state_.previous_scalar = static_cast<f32>(!state_.predicate);
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpGt: {
      state_.predicate = std::isgreater(scalar_operands[0], 0.0f);
      state_.previous_scalar = static_cast<f32>(!state_.predicate);
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpGe: {
      state_.predicate = std::isgreaterequal(scalar_operands[0], 0.0f);
      state_.previous_scalar = static_cast<f32>(!state_.predicate);
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpInv: {
      state_.predicate = scalar_operands[0] == 1.0f;
      state_.previous_scalar =
          state_.predicate ? 0.0f : (scalar_operands[0] == 0.0f ? 1.0f : scalar_operands[0]);
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpPop: {
      f32 new_counter = scalar_operands[0] - 1.0f;
      state_.predicate = std::islessequal(new_counter, 0.0f);
      state_.previous_scalar = state_.predicate ? 0.0f : new_counter;
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpClr: {
      state_.predicate = false;
      state_.previous_scalar = FLT_MAX;
    } break;
    case xenos::ucode::AluScalarOpcode::kSetpRstr: {
      state_.predicate = scalar_operands[0] == 0.0f;
      state_.previous_scalar = state_.predicate ? 0.0f : scalar_operands[0];
    } break;
    case xenos::ucode::AluScalarOpcode::kKillsEq: {
      state_.previous_scalar = static_cast<f32>(scalar_operands[0] == 0.0f);
    } break;
    case xenos::ucode::AluScalarOpcode::kKillsGt: {
      state_.previous_scalar = static_cast<f32>(std::isgreater(scalar_operands[0], 0.0f));
    } break;
    case xenos::ucode::AluScalarOpcode::kKillsGe: {
      state_.previous_scalar = static_cast<f32>(std::isgreaterequal(scalar_operands[0], 0.0f));
    } break;
    case xenos::ucode::AluScalarOpcode::kKillsNe: {
      state_.previous_scalar = static_cast<f32>(scalar_operands[0] != 0.0f);
    } break;
    case xenos::ucode::AluScalarOpcode::kKillsOne: {
      state_.previous_scalar = static_cast<f32>(scalar_operands[0] == 1.0f);
    } break;
    case xenos::ucode::AluScalarOpcode::kSqrt: {
      state_.previous_scalar =
          ReduceFloatPrecision(std::sqrt(scalar_operands[0]), kTranscendentalMantissaBits);
    } break;
    case xenos::ucode::AluScalarOpcode::kSin: {
      state_.previous_scalar = std::sin(scalar_operands[0]);
    } break;
    case xenos::ucode::AluScalarOpcode::kCos: {
      state_.previous_scalar = std::cos(scalar_operands[0]);
    } break;
    case xenos::ucode::AluScalarOpcode::kRetainPrev: {
    } break;
    default: {
      REX_UNHANDLED_CASE(scalar_opcode);
    }
  }
  // The predicate of the vector operation stays when both operations write one.
  if (vector_opcode_info.changed_state & scalar_opcode_info.changed_state &
      xenos::ucode::kAluOpChangedStatePredicate) {
    state_.predicate = vector_predicate;
  }

  if (instr.IsVectorClamped()) {
    for (u32 i = 0; i < 4; ++i) {
      vector_result[i] = rex::saturate(vector_result[i]);
    }
  }
  f32 scalar_result =
      instr.IsScalarClamped() ? rex::saturate(state_.previous_scalar) : state_.previous_scalar;

  u32 scalar_result_write_mask = instr.GetScalarOpResultWriteMask();
  if (instr.IsExport()) {
    if (export_sink_) {
      f32 export_value[4];
      u32 export_constant_1_mask = instr.GetConstant1WriteMask();
      u32 export_mask = vector_result_write_mask | scalar_result_write_mask |
                        instr.GetConstant0WriteMask() | export_constant_1_mask;
      for (u32 i = 0; i < 4; ++i) {
        u32 export_component_bit = UINT32_C(1) << i;
        f32 export_component = 0.0f;
        if (vector_result_write_mask & export_component_bit) {
          export_component = vector_result[i];
        } else if (scalar_result_write_mask & export_component_bit) {
          export_component = scalar_result;
        } else if (export_constant_1_mask & export_component_bit) {
          export_component = 1.0f;
        } else {
          export_component = 0.0f;
        }
        export_value[i] = export_component;
      }
      export_sink_->Export(static_cast<xenos::ucode::ExportRegister>(instr.GetVectorDest()),
                           export_value, export_mask);
    }
  } else {
    if (vector_result_write_mask) {
      f32* vector_dest = GetTempRegister(instr.GetVectorDest(), instr.IsVectorDestRelative());
      for (u32 i = 0; i < 4; ++i) {
        if (vector_result_write_mask & (UINT32_C(1) << i)) {
          vector_dest[i] = vector_result[i];
        }
      }
    }
    if (scalar_result_write_mask) {
      f32* scalar_dest = GetTempRegister(instr.GetScalarDest(), instr.IsScalarDestRelative());
      for (u32 i = 0; i < 4; ++i) {
        if (scalar_result_write_mask & (UINT32_C(1) << i)) {
          scalar_dest[i] = scalar_result;
        }
      }
    }
  }
}

void ShaderInterpreter::StoreFetchResult(u32 dest, bool is_dest_relative, u32 swizzle,
                                         const f32* value) {
  f32* dest_data = GetTempRegister(dest, is_dest_relative);
  for (u32 i = 0; i < 4; ++i) {
    xenos::ucode::FetchDestinationSwizzle component_swizzle =
        xenos::ucode::GetFetchDestinationComponentSwizzle(swizzle, i);
    switch (component_swizzle) {
      case xenos::ucode::FetchDestinationSwizzle::kX:
        dest_data[i] = value[0];
        break;
      case xenos::ucode::FetchDestinationSwizzle::kY:
        dest_data[i] = value[1];
        break;
      case xenos::ucode::FetchDestinationSwizzle::kZ:
        dest_data[i] = value[2];
        break;
      case xenos::ucode::FetchDestinationSwizzle::kW:
        dest_data[i] = value[3];
        break;
      case xenos::ucode::FetchDestinationSwizzle::k1:
        dest_data[i] = 1.0f;
        break;
      case xenos::ucode::FetchDestinationSwizzle::kKeep:
        break;
      default:
        // k0 or the invalid swizzle 6.
        REX_ASSERT(component_swizzle == xenos::ucode::FetchDestinationSwizzle::k0);
        dest_data[i] = 0.0f;
        break;
    }
  }
}

void ShaderInterpreter::ExecuteVertexFetchInstruction(xenos::ucode::VertexFetchInstruction instr) {
  if (!instr.IsMiniFetch()) {
    state_.vfetch_full_last = instr;
  }

  xenos::VertexFetch fetch_constant =
      register_file_.GetVertexFetch(state_.vfetch_full_last.GetFetchConstantIndex());
  // Masked like the host shaders, mirrors above 512 MB are physical memory too.
  const u32 buffer_base_dwords = ToPhysicalAddressDwords(fetch_constant.address);

  if (!instr.IsMiniFetch()) {
    // A negative index reads the first vertex.
    const f32 vertex_index =
        std::max(0.0f, std::floor(GetTempRegister(instr.GetSrcReg(),
                                                  instr.IsSrcRelative())[instr.GetSrcSwizzle()] +
                                  (instr.IsIndexRounded() ? 0.5f : 0.0f)));
    state_.vfetch_address_dwords =
        instr.GetStride() * static_cast<u32>(vertex_index) + buffer_base_dwords;
  }

  const xenos::VertexFormat format = xenos::GetVertexFormatReadAs(instr.GetDataFormat());
  const bool repeats_x =
      format == xenos::VertexFormat::k_10_11_11 || format == xenos::VertexFormat::k_11_11_10;
  const u32 component_count =
      repeats_x ? 4u : static_cast<u32>(xenos::GetVertexFormatComponentCount(format));
  u32 dest_swizzle = instr.GetDestSwizzle();
  u32 used_result_components = 0b0000;
  for (u32 i = 0; i < 4; ++i) {
    const u32 component = (dest_swizzle >> (3 * i)) & 0b111;
    if (component >= 4) {
      continue;
    }
    if (component >= component_count) {
      // Components that the format lacks are not written.
      dest_swizzle |= static_cast<u32>(xenos::ucode::FetchDestinationSwizzle::kKeep) << (3 * i);
    } else {
      used_result_components |= UINT32_C(1) << (repeats_x && component == 3 ? 0 : component);
    }
  }

  u32 result_bits[4] = {};
  const u32 needed_dwords = xenos::GetVertexFormatNeededWords(format, used_result_components);
  if (needed_dwords) {
    const u32* memory_dwords = GetPhysicalToEndForRead<u32>(physical_memory_, 0);
    if (!memory_dwords) {
      return;
    }
    const u32 last_offset =
        fetch_constant.is_size_ignored ? UINT32_MAX : std::max(fetch_constant.size, 1u) - 1;
    const bool repeats_last = !fetch_constant.outside_reads_zero && fetch_constant.size;
    u32 data[4] = {};
    for (u32 i = 0; i < 4; ++i) {
      if (!(needed_dwords & (UINT32_C(1) << i))) {
        continue;
      }
      const u32 offset = state_.vfetch_address_dwords - buffer_base_dwords +
                         static_cast<u32>(instr.GetOffset()) + i;
      if (offset <= last_offset || repeats_last) {
        // A buffer may run past the end of physical memory.
        data[i] = xenos::GPUSwap(memory_dwords[ToPhysicalAddressDwords(
                                     buffer_base_dwords + std::min(offset, last_offset))],
                                 fetch_constant.endian);
      }
    }

    u32 widths[4] = {}, offsets[4] = {};
    switch (format) {
      case xenos::VertexFormat::k_8_8_8_8:
        widths[0] = widths[1] = widths[2] = widths[3] = 8;
        offsets[1] = 8;
        offsets[2] = 16;
        offsets[3] = 24;
        data[1] = data[2] = data[3] = data[0];
        break;
      case xenos::VertexFormat::k_2_10_10_10:
        widths[0] = widths[1] = widths[2] = 10;
        widths[3] = 2;
        offsets[1] = 10;
        offsets[2] = 20;
        offsets[3] = 30;
        data[1] = data[2] = data[3] = data[0];
        break;
      case xenos::VertexFormat::k_10_11_11:
        widths[0] = widths[1] = 11;
        widths[2] = 10;
        offsets[1] = 11;
        offsets[2] = 22;
        data[1] = data[2] = data[0];
        break;
      case xenos::VertexFormat::k_11_11_10:
        widths[0] = 10;
        widths[1] = widths[2] = 11;
        offsets[1] = 10;
        offsets[2] = 21;
        data[1] = data[2] = data[0];
        break;
      case xenos::VertexFormat::k_16_16:
      case xenos::VertexFormat::k_16_16_16_16:
      case xenos::VertexFormat::k_16_16_FLOAT:
      case xenos::VertexFormat::k_16_16_16_16_FLOAT:
        widths[0] = widths[1] = widths[2] = widths[3] = 16;
        offsets[1] = offsets[3] = 16;
        data[2] = data[3] = data[1];
        data[1] = data[0];
        break;
      default:
        widths[0] = widths[1] = widths[2] = widths[3] = 32;
        break;
    }
    const bool is_float = format == xenos::VertexFormat::k_32_FLOAT ||
                          format == xenos::VertexFormat::k_32_32_FLOAT ||
                          format == xenos::VertexFormat::k_32_32_32_FLOAT ||
                          format == xenos::VertexFormat::k_32_32_32_32_FLOAT;
    const bool is_half = format == xenos::VertexFormat::k_16_16_FLOAT ||
                         format == xenos::VertexFormat::k_16_16_16_16_FLOAT;
    fetch::HostCodeEmitter emitter;
    for (u32 i = 0; i < 4; ++i) {
      if (!(used_result_components & (UINT32_C(1) << i))) {
        continue;
      }
      u32 bits = data[i];
      if (is_half) {
        bits =
            std::bit_cast<u32>(rex::xenos::HalfToFloat(static_cast<u16>(bits >> offsets[i]), true));
      } else if (!is_float) {
        const u32 shift_left = 32 - widths[i] - offsets[i];
        const u32 shift_right = 32 - widths[i];
        const u32 value =
            instr.IsSigned() ? static_cast<u32>(static_cast<i32>(bits << shift_left) >> shift_right)
                             : (bits << shift_left) >> shift_right;
        bits = std::bit_cast<u32>(
            fetch::FixedToFloat(value, widths[i], instr.IsSigned(), instr.IsNormalized()));
      }
      if (const i32 exp_adjust = instr.GetExpAdjust()) {
        bits = fetch::EmitVertexExponentBias(emitter, bits, exp_adjust);
      }
      result_bits[i] = bits;
    }
    if (repeats_x) {
      result_bits[3] = result_bits[0];
    }
  }

  f32 result[4];
  std::memcpy(result, result_bits, sizeof(result));
  StoreFetchResult(instr.GetDest(), instr.IsDestRelative(), dest_swizzle, result);
}

}  // namespace rex::gpu
