/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>

#include <SPIRV/GLSL.std.450.h>

#include <rex/assert.h>
#include "xenos/shader/alu_flush_code.h"
#include "xenos/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/spirv_alu_code_emitter.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include <rex/bit.h>

namespace rex::gpu {

namespace {

GLSLstd450 GetVectorBuiltin(xenos::ucode::ALUVectorOpcode opcode) {
  switch (opcode) {
    case xenos::ucode::ALUVectorOpcode::kFrc:
      return GLSLstd450Fract;
    case xenos::ucode::ALUVectorOpcode::kTrunc:
      return GLSLstd450Trunc;
    case xenos::ucode::ALUVectorOpcode::kFloor:
      return GLSLstd450Floor;
    default:
      return GLSLstd450Bad;
  }
}

GLSLstd450 GetScalarBuiltin(xenos::ucode::ALUScalarOpcode opcode) {
  switch (opcode) {
    case xenos::ucode::ALUScalarOpcode::kFrcs:
      return GLSLstd450Fract;
    case xenos::ucode::ALUScalarOpcode::kTruncs:
      return GLSLstd450Trunc;
    case xenos::ucode::ALUScalarOpcode::kFloors:
      return GLSLstd450Floor;
    case xenos::ucode::ALUScalarOpcode::kExp:
      return GLSLstd450Exp2;
    case xenos::ucode::ALUScalarOpcode::kLog:
      return GLSLstd450Log2;
    case xenos::ucode::ALUScalarOpcode::kRsq:
      return GLSLstd450InverseSqrt;
    case xenos::ucode::ALUScalarOpcode::kSqrt:
      return GLSLstd450Sqrt;
    case xenos::ucode::ALUScalarOpcode::kSin:
      return GLSLstd450Sin;
    case xenos::ucode::ALUScalarOpcode::kCos:
      return GLSLstd450Cos;
    default:
      return GLSLstd450Bad;
  }
}

}  // namespace

spv::Id SPIRVShaderTranslator::ZeroIfAnyOperandIsZero(spv::Id value, spv::Id operand_0_abs,
                                                      spv::Id operand_1_abs) {
  StartNewBlockIfTerminated();
  u32 num_components = builder_->getNumComponents(value);
  REX_ASSERT(builder_->getNumComponents(operand_0_abs) == num_components);
  REX_ASSERT(builder_->getNumComponents(operand_1_abs) == num_components);
  return builder_->createTriOp(
      spv::Op::OpSelect, type_float,
      builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool_vectors[num_components - 1],
                            builder_->CreateBinBuiltinCall(type_float_vectors[num_components - 1],
                                                           ext_inst_glsl_std_450_, GLSLstd450NMin,
                                                           operand_0_abs, operand_1_abs),
                            const_float_vectors_0[num_components - 1]),
      const_float_vectors_0[num_components - 1], value);
}

spv::Id SPIRVShaderTranslator::ALUAdd(spv::Id a, spv::Id b) {
  if (!UsesExactMath()) {
    return builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, builder_->getTypeId(a), a, b);
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(a)));
  return emitter.FromBits(alu::SumCodeEmitter(emitter).Add(emitter.Bits(a), emitter.Bits(b)));
}

spv::Id SPIRVShaderTranslator::ALUSubtract(spv::Id a, spv::Id b) {
  if (!UsesExactMath()) {
    return builder_->CreateNoContractionBinOp(spv::Op::OpFSub, builder_->getTypeId(a), a, b);
  }
  // Flips the sign of a NaN too, as the console does.
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(b)));
  return ALUAdd(a, emitter.FromBits(emitter.Int(alu::IntOp::kXor, emitter.Bits(b),
                                                emitter.Constant(UINT32_C(0x80000000)))));
}

spv::Id SPIRVShaderTranslator::ALUMultiply(spv::Id a, spv::Id b) {
  if (!UsesExactMath()) {
    return builder_->CreateNoContractionBinOp(spv::Op::OpFMul, builder_->getTypeId(a), a, b);
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(a)));
  return emitter.FromBits(alu::SumCodeEmitter(emitter).Multiply(emitter.Bits(a), emitter.Bits(b)));
}

spv::Id SPIRVShaderTranslator::ALUMultiplyAdd(spv::Id a, spv::Id b, spv::Id c) {
  REX_ASSERT(UsesExactMath());
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(a)));
  return emitter.FromBits(
      alu::SumCodeEmitter(emitter).MultiplyAdd(emitter.Bits(a), emitter.Bits(b), emitter.Bits(c)));
}

spv::Id SPIRVShaderTranslator::ALUFlushCompareOperand(spv::Id value) {
  if (!UsesExactMath() || builder_->isConstant(value)) {
    return value;
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(value)));
  return emitter.FromBits(alu::FlushCodeEmitter(emitter).Flush(emitter.Bits(value)));
}

spv::Id SPIRVShaderTranslator::ALUCompare(spv::Op op, spv::Id a, spv::Id b) {
  const u32 component_count = static_cast<u32>(builder_->getNumComponents(a));
  const spv::Id compare_a = ALUFlushCompareOperand(a);
  const spv::Id compare_b = ALUFlushCompareOperand(b);
  return builder_->createBinOp(op, type_bool_vectors[component_count - 1], compare_a, compare_b);
}

void SPIRVShaderTranslator::KillPixel(spv::Id condition,
                                      u8 memexport_em_potentially_written_before) {
  if (!IsPixelShader()) {
    return;
  }
  SPIRVBuilder::IfBuilder kill_if(condition, spv::SelectionControlMask::MaskNone, *builder_);
  {
    ExportToMemory(memexport_em_potentially_written_before);
    if (var_main_kill_pixel_ != spv::NoResult) {
      builder_->createStore(builder_->makeBoolConstant(true), var_main_kill_pixel_);
    }
    if (features_.demote_to_helper_invocation) {
      builder_->createNoResultOp(spv::Op::OpDemoteToHelperInvocationEXT);
    }
  }
  kill_if.MakeEndIf();
}

void SPIRVShaderTranslator::ProcessALUInstruction(const ParsedALUInstruction& instr,
                                                  u8 memexport_em_potentially_written_before) {
  if (instr.IsNop()) {
    return;
  }

  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);

  if (instr.ScalarRequiresPreviousAddressRegister()) {
    StartNewBlockIfTerminated();
    previous_address_register_ = builder_->createLoad(var_main_address_register_, spv::NoPrecision);
  }

  bool predicate_written_vector = false;
  spv::Id vector_result = ProcessVectorALUOperation(instr, memexport_em_potentially_written_before,
                                                    predicate_written_vector);

  const spv::Id vector_predicate = instr.BothOperationsWritePredicate()
                                       ? builder_->createLoad(var_main_predicate_, spv::NoPrecision)
                                       : spv::NoResult;
  bool predicate_written_scalar = false;
  spv::Id scalar_result = ProcessScalarALUOperation(instr, memexport_em_potentially_written_before,
                                                    predicate_written_scalar);
  if (vector_predicate != spv::NoResult) {
    builder_->createStore(vector_predicate, var_main_predicate_);
  }
  if (scalar_result != spv::NoResult) {
    StartNewBlockIfTerminated();
    builder_->createStore(scalar_result, var_main_previous_scalar_);
  } else {
    if (instr.scalar_result.GetUsedWriteMask()) {
      StartNewBlockIfTerminated();
      scalar_result = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
    }
  }
  previous_address_register_ = spv::NoResult;

  const u32 em_index = instr.vector_and_constant_result.storage_index;
  const spv::Id em_pointer =
      instr.first_write_components && ((memexport_em_potentially_written_before >> em_index) & 1)
          ? var_main_memexport_data_[em_index]
          : spv::NoResult;
  spv::Id previous_em = spv::NoResult;
  spv::Id is_em_written = spv::NoResult;
  if (em_pointer != spv::NoResult) {
    StartNewBlockIfTerminated();
    previous_em = builder_->createLoad(em_pointer, spv::NoPrecision);
    is_em_written = builder_->createBinOp(
        spv::Op::OpINotEqual, type_bool,
        builder_->createBinOp(
            spv::Op::OpBitwiseAnd, type_uint,
            builder_->createLoad(var_main_memexport_data_written_, spv::NoPrecision),
            builder_->makeUintConstant(UINT32_C(1) << em_index)),
        const_uint_0_);
  }
  StoreResult(instr.vector_and_constant_result, vector_result, true);
  StoreResult(instr.scalar_result, scalar_result, true);
  if (em_pointer != spv::NoResult) {
    id_vector_temp_.clear();
    for (u32 i = 0; i < 4; ++i) {
      id_vector_temp_.push_back((instr.first_write_components >> i) & 1
                                    ? is_em_written
                                    : builder_->makeBoolConstant(false));
    }
    builder_->createStore(
        builder_->createTriOp(spv::Op::OpSelect, type_float4,
                              builder_->createCompositeConstruct(type_bool4, id_vector_temp_),
                              previous_em, builder_->createLoad(em_pointer, spv::NoPrecision)),
        em_pointer);
  }

  if (predicate_written_vector || predicate_written_scalar) {
    cf_exec_predicate_written_ = true;
    CloseInstructionPredication();
  }
}

spv::Id SPIRVShaderTranslator::ProcessVectorALUOperation(const ParsedALUInstruction& instr,
                                                         u8 memexport_em_potentially_written_before,
                                                         bool& predicate_written) {
  predicate_written = false;

  u32 used_result_components = instr.vector_and_constant_result.GetUsedResultComponents();
  if (!used_result_components &&
      !xenos::ucode::GetALUVectorOpcodeTraits(instr.vector_opcode).changed_state) {
    return spv::NoResult;
  }
  u32 used_result_component_count = rex::BitCount(used_result_components);

  u32 operand_count;
  if (instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kCube) {
    operand_count = 1;
  } else {
    operand_count = instr.vector_operand_count;
  }
  spv::Id operand_storage[3] = {};
  for (u32 i = 0; i < operand_count; ++i) {
    operand_storage[i] = LoadOperandStorage(instr.vector_operands[i]);
  }
  spv::Id result_type = used_result_component_count
                            ? type_float_vectors[used_result_component_count - 1]
                            : spv::NoType;

  StartNewBlockIfTerminated();

  static const spv::Op kOps[] = {
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFOrdLessThan,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFUnordNotEqual,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFUnordNotEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFUnordNotEqual,
      spv::Op::OpNop,
      spv::Op::OpFOrdGreaterThanEqual,
  };

  switch (instr.vector_opcode) {
    case xenos::ucode::ALUVectorOpcode::kAdd: {
      return ALUAdd(GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                         used_result_components),
                    GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                                         used_result_components));
    }
    case xenos::ucode::ALUVectorOpcode::kMul:
    case xenos::ucode::ALUVectorOpcode::kMad: {
      spv::Id multiplicands[2];
      for (u32 i = 0; i < 2; ++i) {
        multiplicands[i] = GetOperandComponents(operand_storage[i], instr.vector_operands[i],
                                                used_result_components);
      }
      if (UsesExactMath() && instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kMad) {
        return ALUMultiplyAdd(multiplicands[0], multiplicands[1],
                              GetOperandComponents(operand_storage[2], instr.vector_operands[2],
                                                   used_result_components));
      }
      spv::Id result = ALUMultiply(multiplicands[0], multiplicands[1]);
      u32 multiplicands_different =
          used_result_components &
          ~instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]);
      if (multiplicands_different) {
        spv::Id different_operands[2] = {multiplicands[0], multiplicands[1]};
        spv::Id different_result = result;
        u32 different_count = rex::BitCount(multiplicands_different);
        spv::Id different_type = type_float_vectors[different_count - 1];
        if (multiplicands_different != used_result_components) {
          uint_vector_temp_.clear();
          u32 components_remaining = used_result_components;
          for (u32 i = 0; i < used_result_component_count; ++i) {
            u32 component;
            rex::bit_scan_forward(components_remaining, &component);
            components_remaining &= ~(static_cast<u32>(1) << component);
            if (multiplicands_different & (1 << component)) {
              uint_vector_temp_.push_back(i);
            }
          }
          REX_ASSERT(uint_vector_temp_.size() == different_count);
          if (different_count > 1) {
            for (u32 i = 0; i < 2; ++i) {
              different_operands[i] = builder_->createRvalueSwizzle(
                  spv::NoPrecision, different_type, different_operands[i], uint_vector_temp_);
            }
            different_result = builder_->createRvalueSwizzle(spv::NoPrecision, different_type,
                                                             different_result, uint_vector_temp_);
          } else {
            for (u32 i = 0; i < 2; ++i) {
              different_operands[i] = builder_->createCompositeExtract(
                  different_operands[i], different_type, uint_vector_temp_[0]);
            }
            different_result = builder_->createCompositeExtract(different_result, different_type,
                                                                uint_vector_temp_[0]);
          }
        }
        for (u32 i = 0; i < 2; ++i) {
          different_operands[i] =
              GetAbsoluteOperand(different_operands[i], instr.vector_operands[i]);
        }
        spv::Id different_zero = builder_->createBinOp(
            spv::Op::OpFOrdEqual, type_bool_vectors[different_count - 1],
            builder_->CreateBinBuiltinCall(different_type, ext_inst_glsl_std_450_, GLSLstd450NMin,
                                           different_operands[0], different_operands[1]),
            const_float_vectors_0[different_count - 1]);
        different_result =
            builder_->createTriOp(spv::Op::OpSelect, different_type, different_zero,
                                  const_float_vectors_0[different_count - 1], different_result);
        if (multiplicands_different != used_result_components) {
          if (different_count > 1) {
            std::unique_ptr<spv::Instruction> shuffle_op = std::make_unique<spv::Instruction>(
                builder_->getUniqueId(), result_type, spv::Op::OpVectorShuffle);
            shuffle_op->addIdOperand(result);
            shuffle_op->addIdOperand(different_result);
            u32 components_remaining = used_result_components;
            unsigned int different_shuffle_index = used_result_component_count;
            for (u32 i = 0; i < used_result_component_count; ++i) {
              u32 component;
              rex::bit_scan_forward(components_remaining, &component);
              components_remaining &= ~(static_cast<u32>(1) << component);
              shuffle_op->addImmediateOperand(
                  (multiplicands_different & (1 << component)) ? different_shuffle_index++ : i);
            }
            result = shuffle_op->getResultId();
            builder_->getBuildPoint()->addInstruction(std::move(shuffle_op));
          } else {
            result = builder_->createCompositeInsert(
                different_result, result, result_type,
                rex::BitCount(used_result_components & (multiplicands_different - 1)));
          }
        } else {
          result = different_result;
        }
      }
      if (instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kMad) {
        result = ALUAdd(result, GetOperandComponents(operand_storage[2], instr.vector_operands[2],
                                                     used_result_components));
      }
      return result;
    }

    case xenos::ucode::ALUVectorOpcode::kMax:
    case xenos::ucode::ALUVectorOpcode::kMin:
    case xenos::ucode::ALUVectorOpcode::kMaxA: {
      bool is_maxa = instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kMaxA;
      spv::Id operand_0 =
          GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                               used_result_components | (is_maxa ? 0b1000 : 0b0000));
      spv::Id maxa_operand_0_w = spv::NoResult;
      if (is_maxa) {
        u32 operand_0_num_components = builder_->getNumComponents(operand_0);
        if (operand_0_num_components > 1) {
          maxa_operand_0_w =
              builder_->createCompositeExtract(operand_0, type_float, operand_0_num_components - 1);
        } else {
          maxa_operand_0_w = operand_0;
        }
        builder_->createStore(
            builder_->createUnaryOp(
                spv::Op::OpConvertFToS, type_int,
                builder_->CreateTriBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                    builder_->CreateUnaryBuiltinCall(
                        type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                        builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float,
                                                           maxa_operand_0_w,
                                                           builder_->makeFloatConstant(0.5f))),
                    builder_->makeFloatConstant(-256.0f), builder_->makeFloatConstant(256.0f))),
            var_main_address_register_);
      }
      if (!used_result_components) {
        return spv::NoResult;
      }
      u32 identical = instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) &
                      used_result_components;
      spv::Id operand_0_per_component;
      if (is_maxa && !(used_result_components & 0b1000) &&
          (identical == used_result_components || !identical)) {
        if (used_result_component_count > 1) {
          uint_vector_temp_.clear();
          for (unsigned int i = 0; i < used_result_component_count; ++i) {
            uint_vector_temp_.push_back(i);
          }
          operand_0_per_component = builder_->createRvalueSwizzle(
              spv::NoPrecision, type_float_vectors[used_result_component_count - 1], operand_0,
              uint_vector_temp_);
        } else {
          operand_0_per_component = builder_->createCompositeExtract(operand_0, type_float, 0);
        }
      } else {
        operand_0_per_component = operand_0;
      }
      if (identical == used_result_components) {
        REX_ASSERT(static_cast<u32>(builder_->getNumComponents(operand_0_per_component)) ==
                   used_result_component_count);
        return operand_0_per_component;
      }
      spv::Id operand_1 = GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                                               used_result_components);
      spv::Op op = kOps[static_cast<size_t>(instr.vector_opcode)];
      if (!identical) {
        REX_ASSERT(static_cast<u32>(builder_->getNumComponents(operand_0_per_component)) ==
                   used_result_component_count);
        return builder_->createTriOp(spv::Op::OpSelect, result_type,
                                     ALUCompare(op, operand_0_per_component, operand_1),
                                     operand_0_per_component, operand_1);
      }
      REX_ASSERT(used_result_component_count > 1);
      id_vector_temp_.clear();
      u32 components_remaining = used_result_components;
      for (u32 i = 0; i < used_result_component_count; ++i) {
        spv::Id result_component =
            ((used_result_components & 0b1000) && i + 1 >= used_result_component_count &&
             maxa_operand_0_w != spv::NoResult)
                ? maxa_operand_0_w
                : builder_->createCompositeExtract(operand_0, type_float, i);
        u32 component_index;
        rex::bit_scan_forward(components_remaining, &component_index);
        components_remaining &= ~(static_cast<u32>(1) << component_index);
        if (!(identical & (1 << component_index))) {
          spv::Id operand_1_component = builder_->createCompositeExtract(operand_1, type_float, i);
          result_component = builder_->createTriOp(
              spv::Op::OpSelect, type_float, ALUCompare(op, result_component, operand_1_component),
              result_component, operand_1_component);
        }
        id_vector_temp_.push_back(result_component);
      }
      return builder_->createCompositeConstruct(result_type, id_vector_temp_);
    }

    case xenos::ucode::ALUVectorOpcode::kSeq:
    case xenos::ucode::ALUVectorOpcode::kSgt:
    case xenos::ucode::ALUVectorOpcode::kSge:
    case xenos::ucode::ALUVectorOpcode::kSne:
      return builder_->createTriOp(
          spv::Op::OpSelect, result_type,
          ALUCompare(kOps[static_cast<size_t>(instr.vector_opcode)],
                     GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                          used_result_components),
                     GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                                          used_result_components)),
          const_float_vectors_1[used_result_component_count - 1],
          const_float_vectors_0[used_result_component_count - 1]);

    case xenos::ucode::ALUVectorOpcode::kFrc:
    case xenos::ucode::ALUVectorOpcode::kTrunc:
    case xenos::ucode::ALUVectorOpcode::kFloor: {
      spv::Id operand = GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                             used_result_components);
      if (instr.vector_opcode != xenos::ucode::ALUVectorOpcode::kTrunc) {
        operand = ALUFlushCompareOperand(operand);
      }
      return builder_->CreateUnaryBuiltinCall(result_type, ext_inst_glsl_std_450_,
                                              GetVectorBuiltin(instr.vector_opcode), operand);
    }

    case xenos::ucode::ALUVectorOpcode::kCndEq:
    case xenos::ucode::ALUVectorOpcode::kCndGe:
    case xenos::ucode::ALUVectorOpcode::kCndGt:
      return builder_->createTriOp(
          spv::Op::OpSelect, result_type,
          ALUCompare(kOps[static_cast<size_t>(instr.vector_opcode)],
                     GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                          used_result_components),
                     const_float_vectors_0[used_result_component_count - 1]),
          GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                               used_result_components),
          GetOperandComponents(operand_storage[2], instr.vector_operands[2],
                               used_result_components));

    case xenos::ucode::ALUVectorOpcode::kDp4:
    case xenos::ucode::ALUVectorOpcode::kDp3:
    case xenos::ucode::ALUVectorOpcode::kDp2Add: {
      u32 component_count;
      if (instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kDp2Add) {
        component_count = 2;
      } else if (instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kDp3) {
        component_count = 3;
      } else {
        component_count = 4;
      }
      u32 component_mask = (1 << component_count) - 1;
      spv::Id operands[2];
      for (u32 i = 0; i < 2; ++i) {
        operands[i] =
            GetOperandComponents(operand_storage[i], instr.vector_operands[i], component_mask);
      }
      if (UsesExactMath()) {
        ALUCodeEmitter emitter(*this);
        std::array<spv::Id, 4> operand_bits[2];
        for (u32 i = 0; i < 2; ++i) {
          for (u32 j = 0; j < component_count; ++j) {
            operand_bits[i][j] =
                emitter.Bits(builder_->createCompositeExtract(operands[i], type_float, j));
          }
        }
        spv::Id addend_bits = spv::NoResult;
        if (instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kDp2Add) {
          addend_bits = emitter.Bits(
              GetOperandComponents(operand_storage[2], instr.vector_operands[2], 0b0001));
        }
        return emitter.FromBits(alu::SumCodeEmitter(emitter).Dot(
            std::span(operand_bits[0]).first(component_count),
            std::span(operand_bits[1]).first(component_count),
            addend_bits != spv::NoResult ? &addend_bits : nullptr));
      }
      u32 different = component_mask &
                      ~instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]);
      spv::Id result = spv::NoResult;
      for (u32 i = 0; i < component_count; ++i) {
        spv::Id operand_components[2];
        for (unsigned int j = 0; j < 2; ++j) {
          operand_components[j] = builder_->createCompositeExtract(operands[j], type_float, i);
        }
        spv::Id product = builder_->CreateNoContractionBinOp(
            spv::Op::OpFMul, type_float, operand_components[0], operand_components[1]);
        if (different & (1 << i)) {
          product = ZeroIfAnyOperandIsZero(
              product, GetAbsoluteOperand(operand_components[0], instr.vector_operands[0]),
              GetAbsoluteOperand(operand_components[1], instr.vector_operands[1]));
        }
        if (!i) {
          result = product;
          continue;
        }
        result = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, result, product);
      }
      if (instr.vector_opcode == xenos::ucode::ALUVectorOpcode::kDp2Add) {
        result = builder_->CreateNoContractionBinOp(
            spv::Op::OpFAdd, type_float, result,
            GetOperandComponents(operand_storage[2], instr.vector_operands[2], 0b0001));
      }
      return result;
    }

    case xenos::ucode::ALUVectorOpcode::kCube: {
      spv::Id operand_vector =
          GetOperandComponents(operand_storage[0], instr.vector_operands[0], 0b1101);
      spv::Id operand[3];
      for (unsigned int i = 0; i < 3; ++i) {
        operand[i] = builder_->createCompositeExtract(operand_vector, type_float, (i + 1) % 3);
      }
      // The compares read the flushed components, the results take the components as they are.
      spv::Id operand_compare[3];
      const spv::Id operand_vector_compare = ALUFlushCompareOperand(operand_vector);
      for (unsigned int i = 0; i < 3; ++i) {
        operand_compare[i] =
            operand_vector_compare != operand_vector
                ? builder_->createCompositeExtract(operand_vector_compare, type_float, (i + 1) % 3)
                : operand[i];
      }
      spv::Id operand_abs[3];
      if (!instr.vector_operands[0].is_absolute_value || instr.vector_operands[0].is_negated) {
        for (unsigned int i = 0; i < 3; ++i) {
          operand_abs[i] = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                            GLSLstd450FAbs, operand_compare[i]);
        }
      } else {
        for (unsigned int i = 0; i < 3; ++i) {
          operand_abs[i] = operand_compare[i];
        }
      }
      spv::Id operand_neg[3] = {};
      if (used_result_components & 0b0001) {
        operand_neg[1] =
            builder_->CreateNoContractionUnaryOp(spv::Op::OpFNegate, type_float, operand[1]);
      }
      if (used_result_components & 0b0010) {
        operand_neg[0] =
            builder_->CreateNoContractionUnaryOp(spv::Op::OpFNegate, type_float, operand[0]);
      }
      if (used_result_components & 0b0011) {
        operand_neg[2] =
            builder_->CreateNoContractionUnaryOp(spv::Op::OpFNegate, type_float, operand[2]);
      }

      spv::Id ma_z_result[4] = {}, ma_yx_result[4] = {};

      SPIRVBuilder::IfBuilder ma_z_if(
          builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool,
                                builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, type_bool,
                                                      operand_abs[2], operand_abs[0]),
                                builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, type_bool,
                                                      operand_abs[2], operand_abs[1])),
          spv::SelectionControlMask::MaskNone, *builder_);
      {
        ma_z_result[0] = operand_neg[1];
        ma_z_result[2] = operand[2];
        if (used_result_components & 0b1010) {
          spv::Id z_is_neg = builder_->createBinOp(spv::Op::OpFOrdLessThan, type_bool,
                                                   operand_compare[2], const_float_0);
          if (used_result_components & 0b0010) {
            ma_z_result[1] = builder_->createTriOp(spv::Op::OpSelect, type_float, z_is_neg,
                                                   operand_neg[0], operand[0]);
          }
          if (used_result_components & 0b1000) {
            ma_z_result[3] = builder_->createTriOp(spv::Op::OpSelect, type_float, z_is_neg,
                                                   builder_->makeFloatConstant(5.0f),
                                                   builder_->makeFloatConstant(4.0f));
          }
        }
      }
      ma_z_if.MakeBeginElse();
      {
        spv::Id ma_y_result[4] = {}, ma_x_result[4] = {};

        SPIRVBuilder::IfBuilder ma_y_if(
            builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, type_bool, operand_abs[1],
                                  operand_abs[0]),
            spv::SelectionControlMask::MaskNone, *builder_);
        {
          ma_y_result[1] = operand[0];
          ma_y_result[2] = operand[1];
          if (used_result_components & 0b1001) {
            spv::Id y_is_neg = builder_->createBinOp(spv::Op::OpFOrdLessThan, type_bool,
                                                     operand_compare[1], const_float_0);
            if (used_result_components & 0b0001) {
              ma_y_result[0] = builder_->createTriOp(spv::Op::OpSelect, type_float, y_is_neg,
                                                     operand_neg[2], operand[2]);
            }
            if (used_result_components & 0b1000) {
              ma_y_result[3] = builder_->createTriOp(spv::Op::OpSelect, type_float, y_is_neg,
                                                     builder_->makeFloatConstant(3.0f),
                                                     builder_->makeFloatConstant(2.0f));
            }
          }
        }
        ma_y_if.MakeBeginElse();
        {
          ma_x_result[0] = operand_neg[1];
          ma_x_result[2] = operand[0];
          if (used_result_components & 0b1010) {
            spv::Id x_is_neg = builder_->createBinOp(spv::Op::OpFOrdLessThan, type_bool,
                                                     operand_compare[0], const_float_0);
            if (used_result_components & 0b0010) {
              ma_x_result[1] = builder_->createTriOp(spv::Op::OpSelect, type_float, x_is_neg,
                                                     operand[2], operand_neg[2]);
            }
            if (used_result_components & 0b1000) {
              ma_x_result[3] = builder_->createTriOp(spv::Op::OpSelect, type_float, x_is_neg,
                                                     const_float_1, const_float_0);
            }
          }
        }
        ma_y_if.MakeEndIf();

        for (u32 i = 0; i < 4; ++i) {
          if (!(used_result_components & (1 << i))) {
            continue;
          }
          ma_yx_result[i] = ma_y_if.CreateMergePhi(ma_y_result[i], ma_x_result[i]);
        }
      }
      ma_z_if.MakeEndIf();

      id_vector_temp_.clear();
      for (u32 i = 0; i < 4; ++i) {
        if (!(used_result_components & (1 << i))) {
          continue;
        }
        id_vector_temp_.push_back(ma_z_if.CreateMergePhi(ma_z_result[i], ma_yx_result[i]));
      }
      REX_ASSERT(id_vector_temp_.size() == used_result_component_count);
      if (used_result_components & 0b0100) {
        // Like mul: a zero gives +0, an overflow the largest finite value of its sign, and a NaN
        // keeps its bits.
        spv::Id& ma2 = id_vector_temp_[rex::BitCount(used_result_components & ((1 << 2) - 1))];
        spv::Id ma = ma2;
        ma2 = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                 builder_->makeFloatConstant(2.0f), ma);
        ma2 = builder_->createTriOp(
            spv::Op::OpSelect, type_float,
            builder_->createBinOp(
                spv::Op::OpLogicalAnd, type_bool,
                builder_->createUnaryOp(spv::Op::OpIsInf, type_bool, ma2),
                builder_->createUnaryOp(spv::Op::OpLogicalNot, type_bool,
                                        builder_->createUnaryOp(spv::Op::OpIsInf, type_bool, ma))),
            builder_->createTriOp(
                spv::Op::OpSelect, type_float,
                builder_->createBinOp(spv::Op::OpFOrdLessThan, type_bool, ma, const_float_0),
                builder_->makeFloatConstant(-FLT_MAX), builder_->makeFloatConstant(FLT_MAX)),
            ma2);
        ma2 = builder_->createTriOp(
            spv::Op::OpSelect, type_float,
            builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, ma, const_float_0),
            const_float_0, ma2);
        ma2 = builder_->createTriOp(spv::Op::OpSelect, type_float,
                                    builder_->createUnaryOp(spv::Op::OpIsNan, type_bool, ma), ma,
                                    ma2);
      }
      if (used_result_component_count == 1) {
        return id_vector_temp_[0];
      }
      return builder_->createCompositeConstruct(type_float_vectors[used_result_component_count - 1],
                                                id_vector_temp_);
    }

    case xenos::ucode::ALUVectorOpcode::kMax4: {
      u32 components_remaining = 0b0000;
      for (u32 i = 0; i < 4; ++i) {
        SwizzleSource swizzle_source = instr.vector_operands[0].GetComponent(i);
        REX_ASSERT(swizzle_source >= SwizzleSource::kX && swizzle_source <= SwizzleSource::kW);
        components_remaining |=
            1 << (static_cast<u32>(swizzle_source) - std::to_underlying(SwizzleSource::kX));
      }
      REX_ASSERT(components_remaining != 0);
      spv::Id operand = ALUFlushCompareOperand(
          ApplyOperandModifiers(operand_storage[0], instr.vector_operands[0]));
      u32 component;
      rex::bit_scan_forward(components_remaining, &component);
      components_remaining &= ~(static_cast<u32>(1) << component);
      spv::Id result = builder_->createCompositeExtract(operand, type_float,
                                                        static_cast<unsigned int>(component));
      while (rex::bit_scan_forward(components_remaining, &component)) {
        components_remaining &= ~(static_cast<u32>(1) << component);
        const spv::Id next = builder_->createCompositeExtract(operand, type_float,
                                                              static_cast<unsigned int>(component));
        if (UsesExactMath()) {
          result = builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                  GLSLstd450NMax, result, next);
          continue;
        }
        result = builder_->createTriOp(
            spv::Op::OpSelect, type_float,
            builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, type_bool, result, next), result,
            next);
      }
      return result;
    }

    case xenos::ucode::ALUVectorOpcode::kSetpEqPush:
    case xenos::ucode::ALUVectorOpcode::kSetpNePush:
    case xenos::ucode::ALUVectorOpcode::kSetpGtPush:
    case xenos::ucode::ALUVectorOpcode::kSetpGePush: {
      spv::Id operands[2];
      spv::Id operands_compare[2];
      spv::Id operands_w[2];
      for (u32 i = 0; i < 2; ++i) {
        operands[i] = GetOperandComponents(operand_storage[i], instr.vector_operands[i],
                                           used_result_components ? 0b1001 : 0b1000);
        operands_compare[i] = ALUFlushCompareOperand(operands[i]);
        if (used_result_components) {
          operands_w[i] = builder_->createCompositeExtract(operands_compare[i], type_float, 1);
        } else {
          operands_w[i] = operands_compare[i];
        }
      }
      spv::Op op = kOps[static_cast<size_t>(instr.vector_opcode)];
      builder_->createStore(
          builder_->createBinOp(
              spv::Op::OpLogicalAnd, type_bool,
              builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, operands_w[0], const_float_0),
              builder_->createBinOp(op, type_bool, operands_w[1], const_float_0)),
          var_main_predicate_);
      predicate_written = true;
      if (!used_result_components) {
        return spv::NoResult;
      }
      spv::Id operands_x[2];
      for (u32 i = 0; i < 2; ++i) {
        operands_x[i] = builder_->createCompositeExtract(operands_compare[i], type_float, 0);
      }
      spv::Id condition = builder_->createBinOp(
          spv::Op::OpLogicalAnd, type_bool,
          builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, operands_x[0], const_float_0),
          builder_->createBinOp(op, type_bool, operands_x[1], const_float_0));
      spv::Id operand_0_x = operands_compare[0] != operands[0]
                                ? builder_->createCompositeExtract(operands[0], type_float, 0)
                                : operands_x[0];
      return builder_->CreateNoContractionBinOp(
          spv::Op::OpFAdd, type_float,
          builder_->createTriOp(spv::Op::OpSelect, type_float, condition,
                                builder_->makeFloatConstant(-1.0f), operand_0_x),
          const_float_1);
    }

    case xenos::ucode::ALUVectorOpcode::kKillEq:
    case xenos::ucode::ALUVectorOpcode::kKillGt:
    case xenos::ucode::ALUVectorOpcode::kKillGe:
    case xenos::ucode::ALUVectorOpcode::kKillNe: {
      spv::Id condition = builder_->createUnaryOp(
          spv::Op::OpAny, type_bool,
          ALUCompare(kOps[static_cast<size_t>(instr.vector_opcode)],
                     GetOperandComponents(operand_storage[0], instr.vector_operands[0], 0b1111),
                     GetOperandComponents(operand_storage[1], instr.vector_operands[1], 0b1111)));
      KillPixel(condition, memexport_em_potentially_written_before);
      return builder_->createTriOp(spv::Op::OpSelect, type_float, condition, const_float_1,
                                   const_float_0);
    }

    case xenos::ucode::ALUVectorOpcode::kDst: {
      spv::Id operands[2] = {};
      if (used_result_components & 0b0110) {
        operands[0] = GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                           used_result_components & 0b0110);
      }
      if (used_result_components & 0b1010) {
        operands[1] = GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                                           used_result_components & 0b1010);
      }
      spv::Id result_y = spv::NoResult;
      if (used_result_components & 0b0010) {
        spv::Id operands_y[2];
        operands_y[0] = (used_result_components & 0b0100)
                            ? builder_->createCompositeExtract(operands[0], type_float, 0)
                            : operands[0];
        operands_y[1] = (used_result_components & 0b1000)
                            ? builder_->createCompositeExtract(operands[1], type_float, 0)
                            : operands[1];
        result_y = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, operands_y[0],
                                                      operands_y[1]);
        if (!(instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]) & 0b0010)) {
          result_y = ZeroIfAnyOperandIsZero(
              result_y, GetAbsoluteOperand(operands_y[0], instr.vector_operands[0]),
              GetAbsoluteOperand(operands_y[1], instr.vector_operands[1]));
        }
      }
      id_vector_temp_.clear();
      if (used_result_components & 0b0001) {
        id_vector_temp_.push_back(const_float_1);
      }
      if (used_result_components & 0b0010) {
        id_vector_temp_.push_back(result_y);
      }
      if (used_result_components & 0b0100) {
        id_vector_temp_.push_back((used_result_components & 0b0010)
                                      ? builder_->createCompositeExtract(operands[0], type_float, 1)
                                      : operands[0]);
      }
      if (used_result_components & 0b1000) {
        id_vector_temp_.push_back((used_result_components & 0b0010)
                                      ? builder_->createCompositeExtract(operands[1], type_float, 1)
                                      : operands[1]);
      }
      REX_ASSERT(id_vector_temp_.size() == used_result_component_count);
      if (used_result_component_count == 1) {
        return id_vector_temp_[0];
      }
      return builder_->createCompositeConstruct(type_float_vectors[used_result_component_count - 1],
                                                id_vector_temp_);
    }
  }

  REX_UNHANDLED_CASE(instr.vector_opcode);
  EmitTranslationError("Unknown ALU vector operation");
  return spv::NoResult;
}

spv::Id SPIRVShaderTranslator::ReduceFloatPrecision(spv::Id value, u32 mantissa_bits) {
  // Round to nearest, halfway values away from zero, as Xenia canary 3a44f20 does. The exact
  // precision and midpoint rounding of Xenos are not known. Signed zero stays signed, and denormals
  // follow the host float controls.
  REX_ASSERT(mantissa_bits > 0 && mantissa_bits < 23);
  if (!UsesExactMath()) {
    return value;
  }
  StartNewBlockIfTerminated();
  spv::Id value_bits = builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, value);
  const u32 truncate_bits = 23 - mantissa_bits;
  // The sign, the exponent and the mantissa bits that are kept.
  const u32 truncate_mask = ~((u32{1} << truncate_bits) - 1);
  const u32 round_bit = u32{1} << (truncate_bits - 1);
  spv::Id truncated_bits = builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, value_bits,
                                                 builder_->makeUintConstant(truncate_mask));
  spv::Id discarded_bits = builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, value_bits,
                                                 builder_->makeUintConstant(~truncate_mask));
  spv::Id round_up = builder_->createBinOp(spv::Op::OpUGreaterThanEqual, type_bool, discarded_bits,
                                           builder_->makeUintConstant(round_bit));
  spv::Id rounded_up_bits =
      builder_->createBinOp(spv::Op::OpIAdd, type_uint, truncated_bits,
                            builder_->makeUintConstant(u32{1} << truncate_bits));
  spv::Id exponent_mask = builder_->makeUintConstant(0x7F800000u);
  spv::Id original_finite = builder_->createBinOp(
      spv::Op::OpINotEqual, type_bool,
      builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, value_bits, exponent_mask),
      exponent_mask);
  spv::Id rounded_infinite = builder_->createBinOp(
      spv::Op::OpIEqual, type_bool,
      builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, rounded_up_bits, exponent_mask),
      exponent_mask);
  // A finite result that would round to infinity keeps its truncated value.
  spv::Id safe_rounded_bits = builder_->createTriOp(
      spv::Op::OpSelect, type_uint,
      builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool, original_finite, rounded_infinite),
      truncated_bits, rounded_up_bits);
  spv::Id result_bits = builder_->createTriOp(spv::Op::OpSelect, type_uint, round_up,
                                              safe_rounded_bits, truncated_bits);
  // Infinity and NaN stay as the host gave them.
  result_bits =
      builder_->createTriOp(spv::Op::OpSelect, type_uint, original_finite, result_bits, value_bits);
  return builder_->createUnaryOp(spv::Op::OpBitcast, type_float, result_bits);
}

spv::Id SPIRVShaderTranslator::ProcessScalarALUOperation(const ParsedALUInstruction& instr,
                                                         u8 memexport_em_potentially_written_before,
                                                         bool& predicate_written) {
  predicate_written = false;

  spv::Id operand_storage[2] = {};
  for (u32 i = 0; i < instr.scalar_operand_count; ++i) {
    operand_storage[i] = LoadOperandStorage(instr.scalar_operands[i]);
  }

  StartNewBlockIfTerminated();

  static const spv::Op kOps[] = {
      spv::Op::OpFAdd,
      spv::Op::OpFAdd,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFOrdLessThan,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFUnordNotEqual,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFSub,
      spv::Op::OpFSub,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFUnordNotEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFOrdEqual,
      spv::Op::OpFOrdGreaterThan,
      spv::Op::OpFOrdGreaterThanEqual,
      spv::Op::OpFUnordNotEqual,
      spv::Op::OpFOrdEqual,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpFAdd,
      spv::Op::OpFAdd,
      spv::Op::OpFSub,
      spv::Op::OpFSub,
      spv::Op::OpNop,
      spv::Op::OpNop,
      spv::Op::OpNop,
  };

  switch (instr.scalar_opcode) {
    case xenos::ucode::ALUScalarOpcode::kAdds:
    case xenos::ucode::ALUScalarOpcode::kSubs: {
      spv::Id a, b;
      GetOperandScalarXY(operand_storage[0], instr.scalar_operands[0], a, b);
      return instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kAdds ? ALUAdd(a, b)
                                                                         : ALUSubtract(a, b);
    }
    case xenos::ucode::ALUScalarOpcode::kAddsPrev:
    case xenos::ucode::ALUScalarOpcode::kSubsPrev: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id ps = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
      return instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kAddsPrev ? ALUAdd(a, ps)
                                                                             : ALUSubtract(a, ps);
    }
    case xenos::ucode::ALUScalarOpcode::kMuls: {
      spv::Id a, b;
      GetOperandScalarXY(operand_storage[0], instr.scalar_operands[0], a, b);
      spv::Id result = ALUMultiply(a, b);
      if (a != b) {
        result = ZeroIfAnyOperandIsZero(result, GetAbsoluteOperand(a, instr.scalar_operands[0]),
                                        GetAbsoluteOperand(b, instr.scalar_operands[0]));
      }
      return result;
    }
    case xenos::ucode::ALUScalarOpcode::kMulsPrev: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id ps = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
      spv::Id result = ALUMultiply(a, ps);
      return ZeroIfAnyOperandIsZero(
          result, GetAbsoluteOperand(a, instr.scalar_operands[0]),
          builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs, ps));
    }
    case xenos::ucode::ALUScalarOpcode::kMulsPrev2: {
      // Compute the condition before OpSelectionMerge, which must be the penultimate instruction.
      spv::Id ps = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
      // ps > -FLT_MAX and src0.b > 0: a NaN or -Inf ps or a NaN src0.b fails, a +Inf one passes.
      spv::Id const_float_max_neg = builder_->makeFloatConstant(-FLT_MAX);
      spv::Id ps_abs =
          builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs, ps);
      spv::Id b = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0010);
      spv::Id condition = builder_->createBinOp(
          spv::Op::OpLogicalAnd, type_bool,
          builder_->createBinOp(spv::Op::OpFOrdGreaterThan, type_bool, ps, const_float_max_neg),
          ALUCompare(spv::Op::OpFOrdGreaterThan, b, const_float_0));
      SPIRVBuilder::IfBuilder multiply_if(condition, spv::SelectionControlMask::MaskNone,
                                          *builder_);
      spv::Id product;
      {
        spv::Id a =
            instr.scalar_operands[0].GetComponent(0) != instr.scalar_operands[0].GetComponent(1)
                ? GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001)
                : b;
        product = ALUMultiply(a, ps);
        product = ZeroIfAnyOperandIsZero(product, GetAbsoluteOperand(a, instr.scalar_operands[0]),
                                         ps_abs);
      }
      multiply_if.MakeEndIf();
      return multiply_if.CreateMergePhi(product, const_float_max_neg);
    }

    case xenos::ucode::ALUScalarOpcode::kMaxs:
    case xenos::ucode::ALUScalarOpcode::kMins:
    case xenos::ucode::ALUScalarOpcode::kMaxAs:
    case xenos::ucode::ALUScalarOpcode::kMaxAsf: {
      spv::Id a, b;
      GetOperandScalarXY(operand_storage[0], instr.scalar_operands[0], a, b);
      spv::Id compare_a = spv::NoResult;
      if (instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kMaxAs ||
          instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kMaxAsf) {
        spv::Id maxa_address;
        if (instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kMaxAs) {
          maxa_address = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, a,
                                                            builder_->makeFloatConstant(0.5f));
        } else {
          compare_a = ALUFlushCompareOperand(a);
          maxa_address = compare_a;
        }
        builder_->createStore(
            builder_->createUnaryOp(
                spv::Op::OpConvertFToS, type_int,
                builder_->CreateTriBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                    builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                     GLSLstd450Floor, maxa_address),
                    builder_->makeFloatConstant(-256.0f), builder_->makeFloatConstant(256.0f))),
            var_main_address_register_);
      }
      if (a == b) {
        return a;
      }
      if (compare_a == spv::NoResult) {
        compare_a = ALUFlushCompareOperand(a);
      }
      const spv::Id compare_b = ALUFlushCompareOperand(b);
      return builder_->createTriOp(
          spv::Op::OpSelect, type_float,
          builder_->createBinOp(kOps[static_cast<size_t>(instr.scalar_opcode)], type_bool,
                                compare_a, compare_b),
          a, b);
    }

    case xenos::ucode::ALUScalarOpcode::kSeqs:
    case xenos::ucode::ALUScalarOpcode::kSgts:
    case xenos::ucode::ALUScalarOpcode::kSges:
    case xenos::ucode::ALUScalarOpcode::kSnes:
      return builder_->createTriOp(
          spv::Op::OpSelect, type_float,
          ALUCompare(kOps[static_cast<size_t>(instr.scalar_opcode)],
                     GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
                     const_float_0),
          const_float_1, const_float_0);

    case xenos::ucode::ALUScalarOpcode::kFrcs:
    case xenos::ucode::ALUScalarOpcode::kTruncs:
    case xenos::ucode::ALUScalarOpcode::kFloors:
    case xenos::ucode::ALUScalarOpcode::kSin:
    case xenos::ucode::ALUScalarOpcode::kCos: {
      spv::Id operand = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      if (instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kFrcs ||
          instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kFloors) {
        operand = ALUFlushCompareOperand(operand);
      }
      return builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                              GetScalarBuiltin(instr.scalar_opcode), operand);
    }
    case xenos::ucode::ALUScalarOpcode::kExp:
    case xenos::ucode::ALUScalarOpcode::kLog:
    case xenos::ucode::ALUScalarOpcode::kRsq:
    case xenos::ucode::ALUScalarOpcode::kSqrt:
      return ReduceFloatPrecision(
          builder_->CreateUnaryBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GetScalarBuiltin(instr.scalar_opcode),
              GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001)),
          kTranscendentalMantissaBits);
    case xenos::ucode::ALUScalarOpcode::kLogc: {
      spv::Id result = builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450Log2,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = ReduceFloatPrecision(result, kTranscendentalMantissaBits);
      return builder_->createTriOp(spv::Op::OpSelect, type_float,
                                   builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                         builder_->makeFloatConstant(-INFINITY)),
                                   builder_->makeFloatConstant(-FLT_MAX), result);
    }
    case xenos::ucode::ALUScalarOpcode::kRcpc: {
      spv::Id result = builder_->CreateNoContractionBinOp(
          spv::Op::OpFDiv, type_float, const_float_1,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = ReduceFloatPrecision(result, kTranscendentalMantissaBits);
      result = builder_->createTriOp(spv::Op::OpSelect, type_float,
                                     builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(-INFINITY)),
                                     builder_->makeFloatConstant(-FLT_MAX), result);
      return builder_->createTriOp(spv::Op::OpSelect, type_float,
                                   builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                         builder_->makeFloatConstant(INFINITY)),
                                   builder_->makeFloatConstant(FLT_MAX), result);
    }
    case xenos::ucode::ALUScalarOpcode::kRcpf: {
      spv::Id result = builder_->CreateNoContractionBinOp(
          spv::Op::OpFDiv, type_float, const_float_1,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = ReduceFloatPrecision(result, kTranscendentalMantissaBits);
      result = builder_->createTriOp(spv::Op::OpSelect, type_float,
                                     builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(INFINITY)),
                                     const_float_0, result);
      // Cannot create -0.0f with makeFloatConstant (float comparison), use the bit pattern.
      result =
          builder_->createTriOp(spv::Op::OpSelect, type_uint,
                                builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                      builder_->makeFloatConstant(-INFINITY)),
                                builder_->makeUintConstant(static_cast<u32>(INT32_MIN)),
                                builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, result));
      return builder_->createUnaryOp(spv::Op::OpBitcast, type_float, result);
    }
    case xenos::ucode::ALUScalarOpcode::kRcp: {
      return ReduceFloatPrecision(
          builder_->CreateNoContractionBinOp(
              spv::Op::OpFDiv, type_float, const_float_1,
              GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001)),
          kTranscendentalMantissaBits);
    }
    case xenos::ucode::ALUScalarOpcode::kRsqc: {
      spv::Id result = builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450InverseSqrt,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = ReduceFloatPrecision(result, kTranscendentalMantissaBits);
      result = builder_->createTriOp(spv::Op::OpSelect, type_float,
                                     builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(-INFINITY)),
                                     builder_->makeFloatConstant(-FLT_MAX), result);
      return builder_->createTriOp(spv::Op::OpSelect, type_float,
                                   builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                         builder_->makeFloatConstant(INFINITY)),
                                   builder_->makeFloatConstant(FLT_MAX), result);
    }
    case xenos::ucode::ALUScalarOpcode::kRsqf: {
      spv::Id result = builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450InverseSqrt,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = ReduceFloatPrecision(result, kTranscendentalMantissaBits);
      result = builder_->createTriOp(spv::Op::OpSelect, type_float,
                                     builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(INFINITY)),
                                     const_float_0, result);
      // Cannot create -0.0f with makeFloatConstant (float comparison), use the bit pattern.
      result =
          builder_->createTriOp(spv::Op::OpSelect, type_uint,
                                builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, result,
                                                      builder_->makeFloatConstant(-INFINITY)),
                                builder_->makeUintConstant(static_cast<u32>(INT32_MIN)),
                                builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, result));
      return builder_->createUnaryOp(spv::Op::OpBitcast, type_float, result);
    }

    case xenos::ucode::ALUScalarOpcode::kSetpEq:
    case xenos::ucode::ALUScalarOpcode::kSetpNe:
    case xenos::ucode::ALUScalarOpcode::kSetpGt:
    case xenos::ucode::ALUScalarOpcode::kSetpGe: {
      spv::Id predicate =
          ALUCompare(kOps[static_cast<size_t>(instr.scalar_opcode)],
                     GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
                     const_float_0);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(spv::Op::OpSelect, type_float, predicate, const_float_0,
                                   const_float_1);
    }
    case xenos::ucode::ALUScalarOpcode::kSetpInv: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      const spv::Id compare_a = ALUFlushCompareOperand(a);
      spv::Id predicate =
          builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, compare_a, const_float_1);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(
          spv::Op::OpSelect, type_float, predicate, const_float_0,
          builder_->createTriOp(
              spv::Op::OpSelect, type_float,
              builder_->createBinOp(spv::Op::OpFOrdEqual, type_bool, compare_a, const_float_0),
              const_float_1, a));
    }
    case xenos::ucode::ALUScalarOpcode::kSetpPop: {
      spv::Id a_minus_1 = builder_->CreateNoContractionBinOp(
          spv::Op::OpFSub, type_float,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
          const_float_1);
      spv::Id predicate =
          builder_->createBinOp(spv::Op::OpFOrdLessThanEqual, type_bool, a_minus_1, const_float_0);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(spv::Op::OpSelect, type_float, predicate, const_float_0,
                                   a_minus_1);
    }
    case xenos::ucode::ALUScalarOpcode::kSetpClr:
      builder_->createStore(builder_->makeBoolConstant(false), var_main_predicate_);
      predicate_written = true;
      return builder_->makeFloatConstant(FLT_MAX);
    case xenos::ucode::ALUScalarOpcode::kSetpRstr: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id predicate = ALUCompare(spv::Op::OpFOrdEqual, a, const_float_0);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(spv::Op::OpSelect, type_float, predicate, const_float_0, a);
    }

    case xenos::ucode::ALUScalarOpcode::kKillsEq:
    case xenos::ucode::ALUScalarOpcode::kKillsGt:
    case xenos::ucode::ALUScalarOpcode::kKillsGe:
    case xenos::ucode::ALUScalarOpcode::kKillsNe:
    case xenos::ucode::ALUScalarOpcode::kKillsOne: {
      spv::Id condition = ALUCompare(
          kOps[static_cast<size_t>(instr.scalar_opcode)],
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
          instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kKillsOne ? const_float_1
                                                                          : const_float_0);
      KillPixel(condition, memexport_em_potentially_written_before);
      return builder_->createTriOp(spv::Op::OpSelect, type_float, condition, const_float_1,
                                   const_float_0);
    }

    case xenos::ucode::ALUScalarOpcode::kMulsc0:
    case xenos::ucode::ALUScalarOpcode::kMulsc1: {
      spv::Id operand_0 =
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id operand_1 =
          GetOperandComponents(operand_storage[1], instr.scalar_operands[1], 0b0001);
      spv::Id result = ALUMultiply(operand_0, operand_1);
      if (!(instr.scalar_operands[0].GetIdenticalComponents(instr.scalar_operands[1]) & 0b0001)) {
        result =
            ZeroIfAnyOperandIsZero(result, GetAbsoluteOperand(operand_0, instr.scalar_operands[0]),
                                   GetAbsoluteOperand(operand_1, instr.scalar_operands[1]));
      }
      return result;
    }
    case xenos::ucode::ALUScalarOpcode::kAddsc0:
    case xenos::ucode::ALUScalarOpcode::kAddsc1:
    case xenos::ucode::ALUScalarOpcode::kSubsc0:
    case xenos::ucode::ALUScalarOpcode::kSubsc1: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id b = GetOperandComponents(operand_storage[1], instr.scalar_operands[1], 0b0001);
      return instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kAddsc0 ||
                     instr.scalar_opcode == xenos::ucode::ALUScalarOpcode::kAddsc1
                 ? ALUAdd(a, b)
                 : ALUSubtract(a, b);
    }

    case xenos::ucode::ALUScalarOpcode::kRetainPrev:
      return spv::NoResult;
  }

  REX_UNHANDLED_CASE(instr.scalar_opcode);
  EmitTranslationError("Unknown ALU scalar operation");
  return spv::NoResult;
}

}  // namespace rex::gpu
