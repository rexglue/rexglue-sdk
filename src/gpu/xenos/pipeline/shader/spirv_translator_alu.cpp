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
#include <numbers>
#include <span>
#include <vector>

#include <SPIRV/GLSL.std.450.h>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/spirv_alu_code_emitter.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include <rex/bit.h>

namespace rex::gpu {

spv::Id SPIRVShaderTranslator::ZeroIfAnyOperandIsZero(spv::Id value, spv::Id operand_0_abs,
                                                      spv::Id operand_1_abs) {
  if (StepsTowardZero()) {
    // ALUMultiply already did it.
    return value;
  }
  StartNewBlockIfTerminated();
  int num_components = builder_->getNumComponents(value);
  REX_ASSERT(builder_->getNumComponents(operand_0_abs) == num_components);
  REX_ASSERT(builder_->getNumComponents(operand_1_abs) == num_components);
  return builder_->createTriOp(
      spv::OpSelect, type_float,
      builder_->createBinOp(spv::OpFOrdEqual, type_bool_vectors[num_components - 1],
                            builder_->CreateBinBuiltinCall(type_float_vectors[num_components - 1],
                                                           ext_inst_glsl_std_450_, GLSLstd450NMin,
                                                           operand_0_abs, operand_1_abs),
                            const_float_vectors_0[num_components - 1]),
      const_float_vectors_0[num_components - 1], value);
}

spv::Id SPIRVShaderTranslator::ALUAdd(spv::Id a, spv::Id b) {
  if (!StepsTowardZero()) {
    return builder_->CreateNoContractionBinOp(spv::OpFAdd, builder_->getTypeId(a), a, b);
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(a)));
  return emitter.FromBits(alu::SumCodeEmitter(emitter).Add(emitter.Bits(a), emitter.Bits(b)));
}

spv::Id SPIRVShaderTranslator::ALUSubtract(spv::Id a, spv::Id b) {
  if (!StepsTowardZero()) {
    return builder_->CreateNoContractionBinOp(spv::OpFSub, builder_->getTypeId(a), a, b);
  }
  return ALUAdd(a, ALUNegate(b));
}

spv::Id SPIRVShaderTranslator::ALUNegate(spv::Id value) {
  if (!StepsTowardZero()) {
    return builder_->CreateNoContractionUnaryOp(spv::OpFNegate, builder_->getTypeId(value), value);
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(value)));
  return emitter.FromBits(
      emitter.Int(alu::IntOp::kXor, emitter.Bits(value), emitter.Constant(UINT32_C(0x80000000))));
}

spv::Id SPIRVShaderTranslator::ALUAbsolute(spv::Id value) {
  if (!StepsTowardZero()) {
    return builder_->CreateUnaryBuiltinCall(builder_->getTypeId(value), ext_inst_glsl_std_450_,
                                            GLSLstd450FAbs, value);
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(value)));
  return emitter.FromBits(
      emitter.Int(alu::IntOp::kAnd, emitter.Bits(value), emitter.Constant(0x7FFFFFFF)));
}

spv::Id SPIRVShaderTranslator::ALUCompare(spv::Op op, spv::Id a, spv::Id b) {
  const u32 component_count = static_cast<u32>(builder_->getNumComponents(a));
  if (StepsTowardZero()) {
    ALUCodeEmitter emitter(*this, component_count);
    for (spv::Id* operand : {&a, &b}) {
      if (!builder_->isConstant(*operand)) {
        *operand = emitter.FromBits(alu::EmitFlushDenormal(emitter, emitter.Bits(*operand)));
      }
    }
  }
  return builder_->createBinOp(op, type_bool_vectors[component_count - 1], a, b);
}

spv::Id SPIRVShaderTranslator::ALUFraction(spv::Id value) {
  if (StepsTowardZero()) {
    return ALUSubtract(value, ALUFloor(value));
  }
  return builder_->CreateUnaryBuiltinCall(builder_->getTypeId(value), ext_inst_glsl_std_450_,
                                          GLSLstd450Fract, value);
}

spv::Id SPIRVShaderTranslator::ALUTruncate(spv::Id value) {
  const spv::Id host_result = builder_->CreateUnaryBuiltinCall(
      builder_->getTypeId(value), ext_inst_glsl_std_450_, GLSLstd450Trunc, value);
  if (!StepsTowardZero()) {
    return host_result;
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(value)));
  return emitter.FromBits(
      alu::EmitRoundToInteger(emitter, emitter.Bits(value), emitter.Bits(host_result)));
}

spv::Id SPIRVShaderTranslator::ALUFloor(spv::Id value) {
  const spv::Id host_result = builder_->CreateUnaryBuiltinCall(
      builder_->getTypeId(value), ext_inst_glsl_std_450_, GLSLstd450Floor, value);
  if (!StepsTowardZero()) {
    return host_result;
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(value)));
  return emitter.FromBits(
      alu::EmitRoundToInteger(emitter, emitter.Bits(value), emitter.Bits(host_result)));
}

spv::Id SPIRVShaderTranslator::ALUSaturate(spv::Id value) {
  const u32 component_count = static_cast<u32>(builder_->getNumComponents(value));
  if (!StepsTowardZero()) {
    return builder_->CreateTriBuiltinCall(
        type_float_vectors[component_count - 1], ext_inst_glsl_std_450_, GLSLstd450NClamp, value,
        const_float_vectors_0[component_count - 1], const_float_vectors_1[component_count - 1]);
  }
  ALUCodeEmitter emitter(*this, component_count);
  return emitter.FromBits(alu::EmitSaturate(emitter, emitter.Bits(value)));
}

spv::Id SPIRVShaderTranslator::ALUMultiply(spv::Id a, spv::Id b) {
  if (!StepsTowardZero()) {
    return builder_->CreateNoContractionBinOp(spv::OpFMul, builder_->getTypeId(a), a, b);
  }
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(a)));
  return emitter.FromBits(alu::SumCodeEmitter(emitter).Multiply(emitter.Bits(a), emitter.Bits(b)));
}

spv::Id SPIRVShaderTranslator::ALUMultiplyAdd(spv::Id a, spv::Id b, spv::Id c) {
  REX_ASSERT(StepsTowardZero());
  ALUCodeEmitter emitter(*this, static_cast<u32>(builder_->getNumComponents(a)));
  return emitter.FromBits(
      alu::SumCodeEmitter(emitter).MultiplyAdd(emitter.Bits(a), emitter.Bits(b), emitter.Bits(c)));
}

spv::Id SPIRVShaderTranslator::ScalarEstimate(alu::ScalarEstimateOp op, spv::Id value) {
  StartNewBlockIfTerminated();
  if (alu_precision_.exact_scalar_estimates && UsesALUPrecision()) {
    ALUCodeEmitter emitter(*this);
    return builder_->createUnaryOp(
        spv::OpBitcast, type_float,
        alu::EmitScalarEstimate(emitter, op,
                                builder_->createUnaryOp(spv::OpBitcast, type_uint, value)));
  }
  if (op == alu::ScalarEstimateOp::kSin || op == alu::ScalarEstimateOp::kCos) {
    // Angles beyond pi are pi.
    const spv::Id angle =
        builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, value,
                                       builder_->makeFloatConstant(-std::numbers::pi_v<f32>),
                                       builder_->makeFloatConstant(std::numbers::pi_v<f32>));
    return builder_->CreateUnaryBuiltinCall(
        type_float, ext_inst_glsl_std_450_,
        op == alu::ScalarEstimateOp::kCos ? GLSLstd450Cos : GLSLstd450Sin, angle);
  }
  spv::Id result;
  switch (op) {
    case alu::ScalarEstimateOp::kRcp:
      result = builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, const_float_1, value);
      break;
    case alu::ScalarEstimateOp::kRsq:
      result = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                GLSLstd450InverseSqrt, value);
      break;
    case alu::ScalarEstimateOp::kSqrt:
      result = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450Sqrt,
                                                value);
      break;
    case alu::ScalarEstimateOp::kExp:
      result = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2,
                                                value);
      break;
    default:
      result = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450Log2,
                                                value);
      break;
  }
  return ReduceFloatPrecision(result, kTranscendentalMantissaBits);
}

void SPIRVShaderTranslator::KillPixel(spv::Id condition,
                                      u8 memexport_em_potentially_written_before) {
  if (!IsPixelShader()) {
    return;
  }
  SPIRVBuilder::IfBuilder kill_if(condition, spv::SelectionControlMaskNone, *builder_);
  {
    ExportToMemory(memexport_em_potentially_written_before);
    if (var_main_kill_pixel_ != spv::NoResult) {
      builder_->createStore(builder_->makeBoolConstant(true), var_main_kill_pixel_);
    }
    if (features_.demote_to_helper_invocation) {
      builder_->createNoResultOp(spv::OpDemoteToHelperInvocationEXT);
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

  if (instr.ScalarNeedsPreviousAddressRegister()) {
    StartNewBlockIfTerminated();
    previous_address_register_ = builder_->createLoad(var_main_address_register_, spv::NoPrecision);
  }

  const u32 instruction_address = GetCurrentInstructionAddress();
  bool predicate_written_vector = false;
  alu_result_rounding_sensitive_ =
      GetCurrentShader().IsAluVectorResultRoundingSensitive(instruction_address);
  spv::Id vector_result = ProcessVectorALUOperation(instr, memexport_em_potentially_written_before,
                                                    predicate_written_vector);

  bool predicate_written_scalar = false;
  alu_result_rounding_sensitive_ =
      GetCurrentShader().IsAluScalarResultRoundingSensitive(instruction_address);
  spv::Id scalar_result = ProcessScalarALUOperation(instr, memexport_em_potentially_written_before,
                                                    predicate_written_scalar);
  // The result that the next instructions see as the previous one is saturated.
  const bool is_scalar_stored = scalar_result != spv::NoResult || instr.scalar_result.is_clamped;
  if (scalar_result == spv::NoResult &&
      (is_scalar_stored || instr.scalar_result.GetUsedWriteMask())) {
    StartNewBlockIfTerminated();
    scalar_result = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
  }
  if (is_scalar_stored) {
    StartNewBlockIfTerminated();
    if (instr.scalar_result.is_clamped) {
      scalar_result = ALUSaturate(scalar_result);
    }
    builder_->createStore(scalar_result, var_main_previous_scalar_);
  }
  alu_result_rounding_sensitive_ = false;
  previous_address_register_ = spv::NoResult;

  StoreResult(instr.vector_and_constant_result, vector_result, CanStoreMemExportAddress(instr));
  InstructionResult saturated_scalar_result = instr.scalar_result;
  saturated_scalar_result.is_clamped = false;
  StoreResult(saturated_scalar_result, scalar_result, CanStoreScalarMemExportAddress());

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
      !xenos::ucode::GetAluVectorOpcodeTraits(instr.vector_opcode).changed_state) {
    return spv::NoResult;
  }
  u32 used_result_component_count = rex::BitCount(used_result_components);

  spv::Id operand_storage[3] = {};
  for (u32 i = 0; i < instr.vector_operand_count; ++i) {
    operand_storage[i] = LoadOperandStorage(instr.vector_operands[i]);
  }
  spv::Id result_type = used_result_component_count
                            ? type_float_vectors[used_result_component_count - 1]
                            : spv::NoType;

  StartNewBlockIfTerminated();

  static const unsigned int kOps[] = {
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFOrdLessThan),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFUnordNotEqual),
      static_cast<unsigned int>(GLSLstd450Fract),
      static_cast<unsigned int>(GLSLstd450Trunc),
      static_cast<unsigned int>(GLSLstd450Floor),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFUnordNotEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFUnordNotEqual),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
  };

  switch (instr.vector_opcode) {
    case xenos::ucode::AluVectorOpcode::kAdd: {
      return ALUAdd(GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                         used_result_components),
                    GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                                         used_result_components));
    }
    case xenos::ucode::AluVectorOpcode::kMul:
    case xenos::ucode::AluVectorOpcode::kMad: {
      spv::Id multiplicands[2];
      for (u32 i = 0; i < 2; ++i) {
        multiplicands[i] = GetOperandComponents(operand_storage[i], instr.vector_operands[i],
                                                used_result_components);
      }
      if (StepsTowardZero() && instr.vector_opcode == xenos::ucode::AluVectorOpcode::kMad) {
        return ALUMultiplyAdd(multiplicands[0], multiplicands[1],
                              GetOperandComponents(operand_storage[2], instr.vector_operands[2],
                                                   used_result_components));
      }
      spv::Id result = ALUMultiply(multiplicands[0], multiplicands[1]);
      if (StepsTowardZero()) {
        return result;
      }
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
            spv::OpFOrdEqual, type_bool_vectors[different_count - 1],
            builder_->CreateBinBuiltinCall(different_type, ext_inst_glsl_std_450_, GLSLstd450NMin,
                                           different_operands[0], different_operands[1]),
            const_float_vectors_0[different_count - 1]);
        different_result =
            builder_->createTriOp(spv::OpSelect, different_type, different_zero,
                                  const_float_vectors_0[different_count - 1], different_result);
        if (multiplicands_different != used_result_components) {
          if (different_count > 1) {
            std::unique_ptr<spv::Instruction> shuffle_op = std::make_unique<spv::Instruction>(
                builder_->getUniqueId(), result_type, spv::OpVectorShuffle);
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
      if (instr.vector_opcode == xenos::ucode::AluVectorOpcode::kMad) {
        result = ALUAdd(result, GetOperandComponents(operand_storage[2], instr.vector_operands[2],
                                                     used_result_components));
      }
      return result;
    }

    case xenos::ucode::AluVectorOpcode::kMax:
    case xenos::ucode::AluVectorOpcode::kMin:
    case xenos::ucode::AluVectorOpcode::kMaxA: {
      bool is_maxa = instr.vector_opcode == xenos::ucode::AluVectorOpcode::kMaxA;
      spv::Id operand_0 =
          GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                               used_result_components | (is_maxa ? 0b1000 : 0b0000));
      spv::Id maxa_operand_0_w = spv::NoResult;
      if (is_maxa) {
        int operand_0_num_components = builder_->getNumComponents(operand_0);
        if (operand_0_num_components > 1) {
          maxa_operand_0_w = builder_->createCompositeExtract(
              operand_0, type_float, static_cast<unsigned int>(operand_0_num_components - 1));
        } else {
          maxa_operand_0_w = operand_0;
        }
        builder_->createStore(
            builder_->createUnaryOp(
                spv::OpConvertFToS, type_int,
                builder_->CreateTriBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                    builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                     GLSLstd450Floor,
                                                     builder_->CreateNoContractionBinOp(
                                                         spv::OpFAdd, type_float, maxa_operand_0_w,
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
      spv::Op op = static_cast<spv::Op>(kOps[static_cast<size_t>(instr.vector_opcode)]);
      if (!identical) {
        REX_ASSERT(static_cast<u32>(builder_->getNumComponents(operand_0_per_component)) ==
                   used_result_component_count);
        return builder_->createTriOp(spv::OpSelect, result_type,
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
              spv::OpSelect, type_float, ALUCompare(op, result_component, operand_1_component),
              result_component, operand_1_component);
        }
        id_vector_temp_.push_back(result_component);
      }
      return builder_->createCompositeConstruct(result_type, id_vector_temp_);
    }

    case xenos::ucode::AluVectorOpcode::kSeq:
    case xenos::ucode::AluVectorOpcode::kSgt:
    case xenos::ucode::AluVectorOpcode::kSge:
    case xenos::ucode::AluVectorOpcode::kSne:
      return builder_->createTriOp(
          spv::OpSelect, result_type,
          ALUCompare(static_cast<spv::Op>(kOps[static_cast<size_t>(instr.vector_opcode)]),
                     GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                          used_result_components),
                     GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                                          used_result_components)),
          const_float_vectors_1[used_result_component_count - 1],
          const_float_vectors_0[used_result_component_count - 1]);

    case xenos::ucode::AluVectorOpcode::kFrc:
      return ALUFraction(GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                              used_result_components));
    case xenos::ucode::AluVectorOpcode::kTrunc:
      return ALUTruncate(GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                              used_result_components));
    case xenos::ucode::AluVectorOpcode::kFloor:
      return ALUFloor(GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                           used_result_components));

    case xenos::ucode::AluVectorOpcode::kCndEq:
    case xenos::ucode::AluVectorOpcode::kCndGe:
    case xenos::ucode::AluVectorOpcode::kCndGt:
      return builder_->createTriOp(
          spv::OpSelect, result_type,
          ALUCompare(static_cast<spv::Op>(kOps[static_cast<size_t>(instr.vector_opcode)]),
                     GetOperandComponents(operand_storage[0], instr.vector_operands[0],
                                          used_result_components),
                     const_float_vectors_0[used_result_component_count - 1]),
          GetOperandComponents(operand_storage[1], instr.vector_operands[1],
                               used_result_components),
          GetOperandComponents(operand_storage[2], instr.vector_operands[2],
                               used_result_components));

    case xenos::ucode::AluVectorOpcode::kDp4:
    case xenos::ucode::AluVectorOpcode::kDp3:
    case xenos::ucode::AluVectorOpcode::kDp2Add: {
      u32 component_count;
      if (instr.vector_opcode == xenos::ucode::AluVectorOpcode::kDp2Add) {
        component_count = 2;
      } else if (instr.vector_opcode == xenos::ucode::AluVectorOpcode::kDp3) {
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
      u32 different = component_mask &
                      ~instr.vector_operands[0].GetIdenticalComponents(instr.vector_operands[1]);
      // Added from the last term to the first, like the console.
      spv::Id result = spv::NoResult;
      if (instr.vector_opcode == xenos::ucode::AluVectorOpcode::kDp2Add) {
        result = GetOperandComponents(operand_storage[2], instr.vector_operands[2], 0b0001);
      }
      if (StepsTowardZero()) {
        ALUCodeEmitter emitter(*this);
        std::array<spv::Id, 4> operand_bits[2];
        for (u32 i = 0; i < 2; ++i) {
          for (u32 j = 0; j < component_count; ++j) {
            operand_bits[i][j] =
                emitter.Bits(builder_->createCompositeExtract(operands[i], type_float, j));
          }
        }
        const spv::Id addend_bits =
            result != spv::NoResult ? emitter.Bits(result) : spv::Id(spv::NoResult);
        return emitter.FromBits(
            alu::SumCodeEmitter(emitter).Dot(std::span(operand_bits[0]).first(component_count),
                                             std::span(operand_bits[1]).first(component_count),
                                             result != spv::NoResult ? &addend_bits : nullptr));
      }
      for (u32 i = component_count; i-- > 0;) {
        spv::Id operand_components[2];
        for (unsigned int j = 0; j < 2; ++j) {
          operand_components[j] = builder_->createCompositeExtract(operands[j], type_float, i);
        }
        spv::Id product = ALUMultiply(operand_components[0], operand_components[1]);
        if (different & (1 << i)) {
          product = ZeroIfAnyOperandIsZero(
              product, GetAbsoluteOperand(operand_components[0], instr.vector_operands[0]),
              GetAbsoluteOperand(operand_components[1], instr.vector_operands[1]));
        }
        result = result != spv::NoResult ? ALUAdd(result, product) : product;
      }
      return result;
    }

    case xenos::ucode::AluVectorOpcode::kCube: {
      // The operands are usually .zzxy and .yxzz, and other swizzles read the same lanes.
      u32 needed_components[2];
      spv::Id operand_vectors[2];
      for (u32 i = 0; i < 2; ++i) {
        needed_components[i] = xenos::ucode::GetAluVectorOpNeededSourceComponents(
            instr.vector_opcode, i + 1, used_result_components);
        operand_vectors[i] = GetOperandComponents(operand_storage[i], instr.vector_operands[i],
                                                  needed_components[i]);
      }
      auto get_component = [&](u32 operand, u32 component) {
        if (builder_->getNumComponents(operand_vectors[operand]) == 1) {
          return operand_vectors[operand];
        }
        return builder_->createCompositeExtract(
            operand_vectors[operand], type_float,
            rex::BitCount(needed_components[operand] & ((UINT32_C(1) << component) - 1)));
      };
      // T for X, Y and Z as the major axis, S for them, and the major axis.
      spv::Id t_source[3] = {}, s_source[3] = {};
      if (used_result_components & 0b0001) {
        t_source[0] = t_source[2] = get_component(1, 0);
        t_source[1] = get_component(0, 0);
      }
      if (used_result_components & 0b0010) {
        s_source[0] = get_component(0, 1);
        s_source[1] = s_source[2] = get_component(1, 1);
      }
      const spv::Id major[3] = {get_component(0, 2), get_component(0, 3), get_component(1, 3)};
      spv::Id major_abs[3];
      for (u32 i = 0; i < 3; ++i) {
        major_abs[i] = ALUAbsolute(major[i]);
      }
      auto is_negative = [&](u32 axis) {
        return ALUCompare(spv::OpFOrdLessThan, major[axis], const_float_0);
      };

      spv::Id ma_z_result[4] = {}, ma_yx_result[4] = {};

      SPIRVBuilder::IfBuilder ma_z_if(
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool,
              ALUCompare(spv::OpFOrdGreaterThanEqual, major_abs[2], major_abs[0]),
              ALUCompare(spv::OpFOrdGreaterThanEqual, major_abs[2], major_abs[1])),
          spv::SelectionControlMaskNone, *builder_);
      {
        if (used_result_components & 0b0001) {
          ma_z_result[0] = ALUNegate(t_source[2]);
        }
        ma_z_result[2] = major[2];
        if (used_result_components & 0b1010) {
          spv::Id z_is_neg = is_negative(2);
          if (used_result_components & 0b0010) {
            ma_z_result[1] = builder_->createTriOp(spv::OpSelect, type_float, z_is_neg,
                                                   ALUNegate(s_source[2]), s_source[2]);
          }
          if (used_result_components & 0b1000) {
            ma_z_result[3] = builder_->createTriOp(spv::OpSelect, type_float, z_is_neg,
                                                   builder_->makeFloatConstant(5.0f),
                                                   builder_->makeFloatConstant(4.0f));
          }
        }
      }
      ma_z_if.MakeBeginElse();
      {
        spv::Id ma_y_result[4] = {}, ma_x_result[4] = {};

        SPIRVBuilder::IfBuilder ma_y_if(
            ALUCompare(spv::OpFOrdGreaterThanEqual, major_abs[1], major_abs[0]),
            spv::SelectionControlMaskNone, *builder_);
        {
          ma_y_result[1] = s_source[1];
          ma_y_result[2] = major[1];
          if (used_result_components & 0b1001) {
            spv::Id y_is_neg = is_negative(1);
            if (used_result_components & 0b0001) {
              ma_y_result[0] = builder_->createTriOp(spv::OpSelect, type_float, y_is_neg,
                                                     ALUNegate(t_source[1]), t_source[1]);
            }
            if (used_result_components & 0b1000) {
              ma_y_result[3] = builder_->createTriOp(spv::OpSelect, type_float, y_is_neg,
                                                     builder_->makeFloatConstant(3.0f),
                                                     builder_->makeFloatConstant(2.0f));
            }
          }
        }
        ma_y_if.MakeBeginElse();
        {
          if (used_result_components & 0b0001) {
            ma_x_result[0] = ALUNegate(t_source[0]);
          }
          ma_x_result[2] = major[0];
          if (used_result_components & 0b1010) {
            spv::Id x_is_neg = is_negative(0);
            if (used_result_components & 0b0010) {
              ma_x_result[1] = builder_->createTriOp(spv::OpSelect, type_float, x_is_neg,
                                                     s_source[0], ALUNegate(s_source[0]));
            }
            if (used_result_components & 0b1000) {
              ma_x_result[3] = builder_->createTriOp(spv::OpSelect, type_float, x_is_neg,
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
      if ((used_result_components & 0b0100) && StepsTowardZero()) {
        spv::Id& ma2 = id_vector_temp_[rex::BitCount(used_result_components & 0b0011)];
        ma2 = ALUMultiply(ma2, builder_->makeFloatConstant(2.0f));
      } else if (used_result_components & 0b0100) {
        // Like mul: a zero gives +0, an overflow the largest finite value of its sign, and a NaN
        // keeps its bits.
        spv::Id& ma2 = id_vector_temp_[rex::BitCount(used_result_components & ((1 << 2) - 1))];
        spv::Id ma = ma2;
        ma2 = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                 builder_->makeFloatConstant(2.0f), ma);
        ma2 = builder_->createTriOp(
            spv::OpSelect, type_float,
            builder_->createBinOp(
                spv::OpLogicalAnd, type_bool, builder_->createUnaryOp(spv::OpIsInf, type_bool, ma2),
                builder_->createUnaryOp(spv::OpLogicalNot, type_bool,
                                        builder_->createUnaryOp(spv::OpIsInf, type_bool, ma))),
            builder_->createTriOp(
                spv::OpSelect, type_float,
                builder_->createBinOp(spv::OpFOrdLessThan, type_bool, ma, const_float_0),
                builder_->makeFloatConstant(-FLT_MAX), builder_->makeFloatConstant(FLT_MAX)),
            ma2);
        ma2 = builder_->createTriOp(
            spv::OpSelect, type_float,
            builder_->createBinOp(spv::OpFOrdEqual, type_bool, ma, const_float_0), const_float_0,
            ma2);
        ma2 = builder_->createTriOp(spv::OpSelect, type_float,
                                    builder_->createUnaryOp(spv::OpIsNan, type_bool, ma), ma, ma2);
      }
      if (used_result_component_count == 1) {
        return id_vector_temp_[0];
      }
      return builder_->createCompositeConstruct(type_float_vectors[used_result_component_count - 1],
                                                id_vector_temp_);
    }

    case xenos::ucode::AluVectorOpcode::kMax4: {
      // W, then Z, Y and X in turn replacing it when greater than or equal. A NaN in W is the
      // result, NaNs in the other lanes are skipped, and the lowest of equal lanes wins. Lanes
      // repeating a component are still compared, as they may replace an equal value between them.
      spv::Id operand = GetOperandComponents(operand_storage[0], instr.vector_operands[0], 0b1111);
      spv::Id result = builder_->createCompositeExtract(operand, type_float, 3);
      for (unsigned int i = 3; i-- > 0;) {
        spv::Id lane = builder_->createCompositeExtract(operand, type_float, i);
        result = builder_->createTriOp(spv::OpSelect, type_float,
                                       ALUCompare(spv::OpFOrdGreaterThanEqual, lane, result), lane,
                                       result);
      }
      return result;
    }

    case xenos::ucode::AluVectorOpcode::kSetpEqPush:
    case xenos::ucode::AluVectorOpcode::kSetpNePush:
    case xenos::ucode::AluVectorOpcode::kSetpGtPush:
    case xenos::ucode::AluVectorOpcode::kSetpGePush: {
      spv::Id operands[2];
      spv::Id operands_w[2];
      for (u32 i = 0; i < 2; ++i) {
        operands[i] = GetOperandComponents(operand_storage[i], instr.vector_operands[i],
                                           used_result_components ? 0b1001 : 0b1000);
        if (used_result_components) {
          operands_w[i] = builder_->createCompositeExtract(operands[i], type_float, 1);
        } else {
          operands_w[i] = operands[i];
        }
      }
      spv::Op op = static_cast<spv::Op>(kOps[static_cast<size_t>(instr.vector_opcode)]);
      builder_->createStore(
          builder_->createBinOp(spv::OpLogicalAnd, type_bool,
                                ALUCompare(spv::OpFOrdEqual, operands_w[0], const_float_0),
                                ALUCompare(op, operands_w[1], const_float_0)),
          var_main_predicate_);
      predicate_written = true;
      if (!used_result_components) {
        return spv::NoResult;
      }
      spv::Id operands_x[2];
      for (u32 i = 0; i < 2; ++i) {
        operands_x[i] = builder_->createCompositeExtract(operands[i], type_float, 0);
      }
      spv::Id condition = builder_->createBinOp(
          spv::OpLogicalAnd, type_bool, ALUCompare(spv::OpFOrdEqual, operands_x[0], const_float_0),
          ALUCompare(op, operands_x[1], const_float_0));
      return ALUAdd(builder_->createTriOp(spv::OpSelect, type_float, condition,
                                          builder_->makeFloatConstant(-1.0f), operands_x[0]),
                    const_float_1);
    }

    case xenos::ucode::AluVectorOpcode::kKillEq:
    case xenos::ucode::AluVectorOpcode::kKillGt:
    case xenos::ucode::AluVectorOpcode::kKillGe:
    case xenos::ucode::AluVectorOpcode::kKillNe: {
      spv::Id condition = builder_->createUnaryOp(
          spv::OpAny, type_bool,
          ALUCompare(static_cast<spv::Op>(kOps[static_cast<size_t>(instr.vector_opcode)]),
                     GetOperandComponents(operand_storage[0], instr.vector_operands[0], 0b1111),
                     GetOperandComponents(operand_storage[1], instr.vector_operands[1], 0b1111)));
      KillPixel(condition, memexport_em_potentially_written_before);
      return builder_->createTriOp(spv::OpSelect, type_float, condition, const_float_1,
                                   const_float_0);
    }

    case xenos::ucode::AluVectorOpcode::kDst: {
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
        result_y = ALUMultiply(operands_y[0], operands_y[1]);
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
  StartNewBlockIfTerminated();
  spv::Id value_bits = builder_->createUnaryOp(spv::OpBitcast, type_uint, value);
  const u32 truncate_bits = 23 - mantissa_bits;
  // The sign, the exponent and the mantissa bits that are kept.
  const u32 truncate_mask = ~((u32{1} << truncate_bits) - 1);
  const u32 round_bit = u32{1} << (truncate_bits - 1);
  spv::Id truncated_bits = builder_->createBinOp(spv::OpBitwiseAnd, type_uint, value_bits,
                                                 builder_->makeUintConstant(truncate_mask));
  spv::Id discarded_bits = builder_->createBinOp(spv::OpBitwiseAnd, type_uint, value_bits,
                                                 builder_->makeUintConstant(~truncate_mask));
  spv::Id round_up = builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool, discarded_bits,
                                           builder_->makeUintConstant(round_bit));
  spv::Id rounded_up_bits = builder_->createBinOp(
      spv::OpIAdd, type_uint, truncated_bits, builder_->makeUintConstant(u32{1} << truncate_bits));
  spv::Id exponent_mask = builder_->makeUintConstant(0x7F800000u);
  spv::Id original_finite = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, value_bits, exponent_mask),
      exponent_mask);
  spv::Id rounded_infinite = builder_->createBinOp(
      spv::OpIEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, rounded_up_bits, exponent_mask),
      exponent_mask);
  // A finite result that would round to infinity keeps its truncated value.
  spv::Id safe_rounded_bits = builder_->createTriOp(
      spv::OpSelect, type_uint,
      builder_->createBinOp(spv::OpLogicalAnd, type_bool, original_finite, rounded_infinite),
      truncated_bits, rounded_up_bits);
  spv::Id result_bits =
      builder_->createTriOp(spv::OpSelect, type_uint, round_up, safe_rounded_bits, truncated_bits);
  // Infinity and NaN stay as the host gave them.
  result_bits =
      builder_->createTriOp(spv::OpSelect, type_uint, original_finite, result_bits, value_bits);
  return builder_->createUnaryOp(spv::OpBitcast, type_float, result_bits);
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

  static const unsigned int kOps[] = {
      static_cast<unsigned int>(spv::OpFAdd),
      static_cast<unsigned int>(spv::OpFAdd),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFOrdLessThan),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFUnordNotEqual),
      static_cast<unsigned int>(GLSLstd450Fract),
      static_cast<unsigned int>(GLSLstd450Trunc),
      static_cast<unsigned int>(GLSLstd450Floor),
      static_cast<unsigned int>(GLSLstd450Exp2),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(GLSLstd450Log2),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(GLSLstd450InverseSqrt),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFSub),
      static_cast<unsigned int>(spv::OpFSub),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFUnordNotEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(spv::OpFOrdGreaterThan),
      static_cast<unsigned int>(spv::OpFOrdGreaterThanEqual),
      static_cast<unsigned int>(spv::OpFUnordNotEqual),
      static_cast<unsigned int>(spv::OpFOrdEqual),
      static_cast<unsigned int>(GLSLstd450Sqrt),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpNop),
      static_cast<unsigned int>(spv::OpFAdd),
      static_cast<unsigned int>(spv::OpFAdd),
      static_cast<unsigned int>(spv::OpFSub),
      static_cast<unsigned int>(spv::OpFSub),
      static_cast<unsigned int>(GLSLstd450Sin),
      static_cast<unsigned int>(GLSLstd450Cos),
      static_cast<unsigned int>(spv::OpNop),
  };

  switch (instr.scalar_opcode) {
    case xenos::ucode::AluScalarOpcode::kAdds:
    case xenos::ucode::AluScalarOpcode::kSubs: {
      spv::Id a, b;
      GetOperandScalarXY(operand_storage[0], instr.scalar_operands[0], a, b);
      return instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kAdds ? ALUAdd(a, b)
                                                                         : ALUSubtract(a, b);
    }
    case xenos::ucode::AluScalarOpcode::kAddsPrev:
    case xenos::ucode::AluScalarOpcode::kSubsPrev: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id ps = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
      return instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kAddsPrev ? ALUAdd(a, ps)
                                                                             : ALUSubtract(a, ps);
    }
    case xenos::ucode::AluScalarOpcode::kMuls: {
      spv::Id a, b;
      GetOperandScalarXY(operand_storage[0], instr.scalar_operands[0], a, b);
      spv::Id result = ALUMultiply(a, b);
      if (a != b) {
        result = ZeroIfAnyOperandIsZero(result, GetAbsoluteOperand(a, instr.scalar_operands[0]),
                                        GetAbsoluteOperand(b, instr.scalar_operands[0]));
      }
      return result;
    }
    case xenos::ucode::AluScalarOpcode::kMulsPrev: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id ps = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
      spv::Id result = ALUMultiply(a, ps);
      return ZeroIfAnyOperandIsZero(
          result, GetAbsoluteOperand(a, instr.scalar_operands[0]),
          builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs, ps));
    }
    case xenos::ucode::AluScalarOpcode::kMulsPrev2: {
      // Compute the condition before OpSelectionMerge, which must be the penultimate instruction.
      spv::Id ps = builder_->createLoad(var_main_previous_scalar_, spv::NoPrecision);
      // ps > -FLT_MAX and src0.b > 0: a NaN or -Inf ps or a NaN src0.b fails, a +Inf one passes.
      spv::Id const_float_max_neg = builder_->makeFloatConstant(-FLT_MAX);
      spv::Id ps_abs =
          builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs, ps);
      spv::Id b = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0010);
      spv::Id condition = builder_->createBinOp(
          spv::OpLogicalAnd, type_bool,
          builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool, ps, const_float_max_neg),
          ALUCompare(spv::OpFOrdGreaterThan, b, const_float_0));
      SPIRVBuilder::IfBuilder multiply_if(condition, spv::SelectionControlMaskNone, *builder_);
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

    case xenos::ucode::AluScalarOpcode::kMaxs:
    case xenos::ucode::AluScalarOpcode::kMins:
    case xenos::ucode::AluScalarOpcode::kMaxAs:
    case xenos::ucode::AluScalarOpcode::kMaxAsf: {
      spv::Id a, b;
      GetOperandScalarXY(operand_storage[0], instr.scalar_operands[0], a, b);
      if (instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kMaxAs ||
          instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kMaxAsf) {
        spv::Id maxa_address;
        if (instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kMaxAs) {
          maxa_address = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, a,
                                                            builder_->makeFloatConstant(0.5f));
        } else {
          maxa_address = a;
        }
        builder_->createStore(
            builder_->createUnaryOp(
                spv::OpConvertFToS, type_int,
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
      return builder_->createTriOp(
          spv::OpSelect, type_float,
          ALUCompare(static_cast<spv::Op>(kOps[static_cast<size_t>(instr.scalar_opcode)]), a, b), a,
          b);
    }

    case xenos::ucode::AluScalarOpcode::kSeqs:
    case xenos::ucode::AluScalarOpcode::kSgts:
    case xenos::ucode::AluScalarOpcode::kSges:
    case xenos::ucode::AluScalarOpcode::kSnes:
      return builder_->createTriOp(
          spv::OpSelect, type_float,
          ALUCompare(static_cast<spv::Op>(kOps[static_cast<size_t>(instr.scalar_opcode)]),
                     GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
                     const_float_0),
          const_float_1, const_float_0);

    case xenos::ucode::AluScalarOpcode::kFrcs:
      return ALUFraction(
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kTruncs:
      return ALUTruncate(
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kFloors:
      return ALUFloor(GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kSin:
    case xenos::ucode::AluScalarOpcode::kCos:
      return ScalarEstimate(
          instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kCos ? alu::ScalarEstimateOp::kCos
                                                                     : alu::ScalarEstimateOp::kSin,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kExp:
      return ScalarEstimate(
          alu::ScalarEstimateOp::kExp,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kLog:
      return ScalarEstimate(
          alu::ScalarEstimateOp::kLog,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kRsq:
      return ScalarEstimate(
          alu::ScalarEstimateOp::kRsq,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kSqrt:
      return ScalarEstimate(
          alu::ScalarEstimateOp::kSqrt,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    case xenos::ucode::AluScalarOpcode::kLogc: {
      spv::Id result = ScalarEstimate(
          alu::ScalarEstimateOp::kLog,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      return builder_->createTriOp(spv::OpSelect, type_float,
                                   builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                         builder_->makeFloatConstant(-INFINITY)),
                                   builder_->makeFloatConstant(-FLT_MAX), result);
    }
    case xenos::ucode::AluScalarOpcode::kRcpc: {
      spv::Id result = ScalarEstimate(
          alu::ScalarEstimateOp::kRcp,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = builder_->createTriOp(spv::OpSelect, type_float,
                                     builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(-INFINITY)),
                                     builder_->makeFloatConstant(-FLT_MAX), result);
      return builder_->createTriOp(spv::OpSelect, type_float,
                                   builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                         builder_->makeFloatConstant(INFINITY)),
                                   builder_->makeFloatConstant(FLT_MAX), result);
    }
    case xenos::ucode::AluScalarOpcode::kRcpf: {
      spv::Id result = ScalarEstimate(
          alu::ScalarEstimateOp::kRcp,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = builder_->createTriOp(spv::OpSelect, type_float,
                                     builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(INFINITY)),
                                     const_float_0, result);
      // Cannot create -0.0f with makeFloatConstant (float comparison), use the bit pattern.
      result = builder_->createTriOp(spv::OpSelect, type_uint,
                                     builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(-INFINITY)),
                                     builder_->makeUintConstant(static_cast<u32>(INT32_MIN)),
                                     builder_->createUnaryOp(spv::OpBitcast, type_uint, result));
      return builder_->createUnaryOp(spv::OpBitcast, type_float, result);
    }
    case xenos::ucode::AluScalarOpcode::kRcp: {
      return ScalarEstimate(
          alu::ScalarEstimateOp::kRcp,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
    }
    case xenos::ucode::AluScalarOpcode::kRsqc: {
      spv::Id result = ScalarEstimate(
          alu::ScalarEstimateOp::kRsq,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = builder_->createTriOp(spv::OpSelect, type_float,
                                     builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(-INFINITY)),
                                     builder_->makeFloatConstant(-FLT_MAX), result);
      return builder_->createTriOp(spv::OpSelect, type_float,
                                   builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                         builder_->makeFloatConstant(INFINITY)),
                                   builder_->makeFloatConstant(FLT_MAX), result);
    }
    case xenos::ucode::AluScalarOpcode::kRsqf: {
      spv::Id result = ScalarEstimate(
          alu::ScalarEstimateOp::kRsq,
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001));
      result = builder_->createTriOp(spv::OpSelect, type_float,
                                     builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(INFINITY)),
                                     const_float_0, result);
      // Cannot create -0.0f with makeFloatConstant (float comparison), use the bit pattern.
      result = builder_->createTriOp(spv::OpSelect, type_uint,
                                     builder_->createBinOp(spv::OpFOrdEqual, type_bool, result,
                                                           builder_->makeFloatConstant(-INFINITY)),
                                     builder_->makeUintConstant(static_cast<u32>(INT32_MIN)),
                                     builder_->createUnaryOp(spv::OpBitcast, type_uint, result));
      return builder_->createUnaryOp(spv::OpBitcast, type_float, result);
    }

    case xenos::ucode::AluScalarOpcode::kSetpEq:
    case xenos::ucode::AluScalarOpcode::kSetpNe:
    case xenos::ucode::AluScalarOpcode::kSetpGt:
    case xenos::ucode::AluScalarOpcode::kSetpGe: {
      spv::Id predicate =
          ALUCompare(static_cast<spv::Op>(kOps[static_cast<size_t>(instr.scalar_opcode)]),
                     GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
                     const_float_0);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(spv::OpSelect, type_float, predicate, const_float_0,
                                   const_float_1);
    }
    case xenos::ucode::AluScalarOpcode::kSetpInv: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id predicate = builder_->createBinOp(spv::OpFOrdEqual, type_bool, a, const_float_1);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(
          spv::OpSelect, type_float, predicate, const_float_0,
          builder_->createTriOp(spv::OpSelect, type_float,
                                ALUCompare(spv::OpFOrdEqual, a, const_float_0), const_float_1, a));
    }
    case xenos::ucode::AluScalarOpcode::kSetpPop: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id a_minus_1 = ALUSubtract(a, const_float_1);
      // Compared before the subtraction: drivers turn a selection between 0 and the value compared
      // with it into a maximum, which may not keep the bits of a NaN.
      spv::Id predicate =
          builder_->createBinOp(spv::OpFOrdLessThanEqual, type_bool, a, const_float_1);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(spv::OpSelect, type_float, predicate, const_float_0, a_minus_1);
    }
    case xenos::ucode::AluScalarOpcode::kSetpClr:
      builder_->createStore(builder_->makeBoolConstant(false), var_main_predicate_);
      predicate_written = true;
      return builder_->makeFloatConstant(FLT_MAX);
    case xenos::ucode::AluScalarOpcode::kSetpRstr: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id predicate = ALUCompare(spv::OpFOrdEqual, a, const_float_0);
      builder_->createStore(predicate, var_main_predicate_);
      predicate_written = true;
      return builder_->createTriOp(spv::OpSelect, type_float, predicate, const_float_0, a);
    }

    case xenos::ucode::AluScalarOpcode::kKillsEq:
    case xenos::ucode::AluScalarOpcode::kKillsGt:
    case xenos::ucode::AluScalarOpcode::kKillsGe:
    case xenos::ucode::AluScalarOpcode::kKillsNe:
    case xenos::ucode::AluScalarOpcode::kKillsOne: {
      spv::Id condition = ALUCompare(
          static_cast<spv::Op>(kOps[static_cast<size_t>(instr.scalar_opcode)]),
          GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001),
          instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kKillsOne ? const_float_1
                                                                          : const_float_0);
      KillPixel(condition, memexport_em_potentially_written_before);
      return builder_->createTriOp(spv::OpSelect, type_float, condition, const_float_1,
                                   const_float_0);
    }

    case xenos::ucode::AluScalarOpcode::kMulsc0:
    case xenos::ucode::AluScalarOpcode::kMulsc1: {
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
    case xenos::ucode::AluScalarOpcode::kAddsc0:
    case xenos::ucode::AluScalarOpcode::kAddsc1:
    case xenos::ucode::AluScalarOpcode::kSubsc0:
    case xenos::ucode::AluScalarOpcode::kSubsc1: {
      spv::Id a = GetOperandComponents(operand_storage[0], instr.scalar_operands[0], 0b0001);
      spv::Id b = GetOperandComponents(operand_storage[1], instr.scalar_operands[1], 0b0001);
      return (instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kAddsc0 ||
              instr.scalar_opcode == xenos::ucode::AluScalarOpcode::kAddsc1)
                 ? ALUAdd(a, b)
                 : ALUSubtract(a, b);
    }

    case xenos::ucode::AluScalarOpcode::kRetainPrev:
      return spv::NoResult;
  }

  REX_UNHANDLED_CASE(instr.scalar_opcode);
  EmitTranslationError("Unknown ALU scalar operation");
  return spv::NoResult;
}

}  // namespace rex::gpu
