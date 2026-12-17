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
 * @modified    Rien Gupta, 2026 - Moved the code emitter of the SPIR-V shader translator here
 */

#pragma once

#include <array>
#include <iterator>
#include <vector>

#include <rex/assert.h>
#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"

namespace rex::gpu {

class SPIRVShaderTranslator::ALUCodeEmitter {
 public:
  using Value = spv::Id;

  explicit ALUCodeEmitter(SPIRVShaderTranslator& translator, u32 component_count = 1)
      : translator_(translator),
        builder_(*translator.builder_),
        component_count_(component_count),
        type_bool_(translator.type_bool_vectors[component_count - 1]),
        type_uint_(translator.type_uint_vectors[component_count - 1]),
        type_float_(translator.type_float_vectors[component_count - 1]) {}

  Value Constant(u32 value) { return Constants({value, value, value, value}); }
  /** One for each component. */
  Value Constants(const std::array<u32, 4>& values) {
    if (component_count_ == 1) {
      return builder_.makeUintConstant(values[0]);
    }
    std::vector<spv::Id> components;
    components.reserve(component_count_);
    for (u32 i = 0; i < component_count_; ++i) {
      components.push_back(builder_.makeUintConstant(values[i]));
    }
    return builder_.makeCompositeConstant(type_uint_, components);
  }
  Value Int(alu::IntOp op, Value a, Value b) {
    switch (op) {
      case alu::IntOp::kAnd:
        return builder_.createBinOp(spv::OpBitwiseAnd, type_uint_, a, b);
      case alu::IntOp::kOr:
        return builder_.createBinOp(spv::OpBitwiseOr, type_uint_, a, b);
      case alu::IntOp::kXor:
        return builder_.createBinOp(spv::OpBitwiseXor, type_uint_, a, b);
      case alu::IntOp::kShiftLeft:
        return builder_.createBinOp(spv::OpShiftLeftLogical, type_uint_, a, b);
      case alu::IntOp::kShiftRight:
        return builder_.createBinOp(spv::OpShiftRightLogical, type_uint_, a, b);
      case alu::IntOp::kAdd:
        return builder_.createBinOp(spv::OpIAdd, type_uint_, a, b);
      case alu::IntOp::kSubtract:
        return builder_.createBinOp(spv::OpISub, type_uint_, a, b);
      case alu::IntOp::kMultiply:
        return builder_.createBinOp(spv::OpIMul, type_uint_, a, b);
      case alu::IntOp::kMin:
        return builder_.CreateBinBuiltinCall(type_uint_, translator_.ext_inst_glsl_std_450_,
                                             GLSLstd450UMin, a, b);
      case alu::IntOp::kMax:
        return builder_.CreateBinBuiltinCall(type_uint_, translator_.ext_inst_glsl_std_450_,
                                             GLSLstd450UMax, a, b);
      case alu::IntOp::kSignedMax:
        return builder_.CreateBinBuiltinCall(type_uint_, translator_.ext_inst_glsl_std_450_,
                                             GLSLstd450SMax, a, b);
    }
    return spv::NoResult;
  }
  Value Compare(alu::IntCompare op, Value a, Value b) {
    switch (op) {
      case alu::IntCompare::kEqual:
        return builder_.createBinOp(spv::OpIEqual, type_bool_, a, b);
      case alu::IntCompare::kNotEqual:
        return builder_.createBinOp(spv::OpINotEqual, type_bool_, a, b);
      case alu::IntCompare::kLess:
        return builder_.createBinOp(spv::OpULessThan, type_bool_, a, b);
      case alu::IntCompare::kGreaterEqual:
        return builder_.createBinOp(spv::OpUGreaterThanEqual, type_bool_, a, b);
      case alu::IntCompare::kGreater:
        return builder_.createBinOp(spv::OpUGreaterThan, type_bool_, a, b);
      case alu::IntCompare::kSignedGreaterEqual:
        return builder_.createBinOp(spv::OpSGreaterThanEqual, type_bool_, a, b);
    }
    return spv::NoResult;
  }
  Value Select(Value condition, Value if_true, Value if_false) {
    return builder_.createTriOp(spv::OpSelect, builder_.getTypeId(if_true), condition, if_true,
                                if_false);
  }
  Value HighestBit(Value value) {
    return builder_.createUnaryOp(
        spv::OpBitcast, type_uint_,
        builder_.CreateUnaryBuiltinCall(translator_.type_int_vectors[component_count_ - 1],
                                        translator_.ext_inst_glsl_std_450_, GLSLstd450FindUMsb,
                                        value));
  }
  std::array<Value, 4> Coefficients(alu::ScalarEstimateOp op, Value segment) {
    static constexpr const char* kNames[] = {"xe_var_rcp_coefficients", "xe_var_rsq_coefficients",
                                             "xe_var_sqrt_coefficients", "xe_var_exp_coefficients",
                                             "xe_var_log_coefficients"};
    const alu::ScalarEstimate& estimate = alu::GetScalarEstimate(op);
    spv::Id& var_coefficients =
        translator_.var_main_estimate_coefficients_[static_cast<size_t>(op)];
    if (var_coefficients == spv::NoResult) {
      std::vector<spv::Id> rows;
      rows.reserve(std::size(estimate.coefficients));
      std::vector<spv::Id> row;
      for (const auto& row_coefficients : estimate.coefficients) {
        row.clear();
        for (u32 coefficient : row_coefficients) {
          row.push_back(builder_.makeUintConstant(coefficient));
        }
        rows.push_back(builder_.makeCompositeConstant(translator_.type_uint4, row));
      }
      spv::Id type_coefficients = builder_.makeArrayType(
          translator_.type_uint4, builder_.makeUintConstant(static_cast<u32>(rows.size())), 0);
      var_coefficients = builder_.createVariable(
          spv::NoPrecision, spv::StorageClassFunction, type_coefficients,
          kNames[static_cast<size_t>(op)], builder_.makeCompositeConstant(type_coefficients, rows));
    }
    std::vector<spv::Id> indexes{segment};
    spv::Id row = builder_.createLoad(
        builder_.createAccessChain(spv::StorageClassFunction, var_coefficients, indexes),
        spv::NoPrecision);
    std::array<Value, 4> coefficients;
    for (u32 i = 0; i < 4; ++i) {
      coefficients[i] = builder_.createCompositeExtract(row, translator_.type_uint, i);
    }
    return coefficients;
  }

  /** The bits of a float or a float vector. */
  Value Bits(spv::Id value) { return builder_.createUnaryOp(spv::OpBitcast, type_uint_, value); }
  spv::Id FromBits(Value bits) { return builder_.createUnaryOp(spv::OpBitcast, type_float_, bits); }
  Value FloatConstant(f32 value) {
    spv::Id scalar = builder_.makeFloatConstant(value);
    if (component_count_ == 1) {
      return scalar;
    }
    std::vector<spv::Id> components(component_count_, scalar);
    return builder_.makeCompositeConstant(type_float_, components);
  }
  Value Float(alu::FloatOp op, Value a, Value b) {
    switch (op) {
      case alu::FloatOp::kAdd:
        return builder_.CreateNoContractionBinOp(spv::OpFAdd, type_float_, a, b);
      case alu::FloatOp::kSubtract:
        return builder_.CreateNoContractionBinOp(spv::OpFSub, type_float_, a, b);
      case alu::FloatOp::kMultiply:
        return builder_.CreateNoContractionBinOp(spv::OpFMul, type_float_, a, b);
    }
    return spv::NoResult;
  }
  Value Absolute(Value a) {
    return builder_.CreateUnaryBuiltinCall(type_float_, translator_.ext_inst_glsl_std_450_,
                                           GLSLstd450FAbs, a);
  }
  Value Compare(alu::FloatCompare op, Value a, Value b) {
    switch (op) {
      case alu::FloatCompare::kEqual:
        return builder_.createBinOp(spv::OpFOrdEqual, type_bool_, a, b);
      case alu::FloatCompare::kNotEqual:
        return builder_.createBinOp(spv::OpFOrdNotEqual, type_bool_, a, b);
      case alu::FloatCompare::kLess:
        return builder_.createBinOp(spv::OpFOrdLessThan, type_bool_, a, b);
    }
    return spv::NoResult;
  }
  Value Logical(alu::BoolOp op, Value a, Value b) {
    switch (op) {
      case alu::BoolOp::kAnd:
        return builder_.createBinOp(spv::OpLogicalAnd, type_bool_, a, b);
      case alu::BoolOp::kOr:
        return builder_.createBinOp(spv::OpLogicalOr, type_bool_, a, b);
      case alu::BoolOp::kNotEqual:
        return builder_.createBinOp(spv::OpLogicalNotEqual, type_bool_, a, b);
    }
    return spv::NoResult;
  }
  Value StepDown(Value a) {
    const spv::Id one = Constant(1);
    return builder_.createUnaryOp(
        spv::OpBitcast, type_float_,
        builder_.createBinOp(spv::OpISub, type_uint_,
                             builder_.createUnaryOp(spv::OpBitcast, type_uint_, a), one));
  }

 private:
  SPIRVShaderTranslator& translator_;
  SPIRVBuilder& builder_;
  u32 component_count_;
  spv::Id type_bool_;
  spv::Id type_uint_;
  spv::Id type_float_;
};

}  // namespace rex::gpu
