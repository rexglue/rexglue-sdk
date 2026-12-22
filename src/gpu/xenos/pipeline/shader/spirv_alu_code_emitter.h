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
 * @modified    Rien Gupta, 2026 - The code emitter of the SPIR-V shader translator
 */

#pragma once

#include <array>
#include <vector>

#include <SPIRV/GLSL.std.450.h>

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"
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
      case alu::IntOp::kMultiplyHigh: {
        const spv::Id product = builder_.createBinOp(
            spv::OpUMulExtended, builder_.makeStructResultType(type_uint_, type_uint_), a, b);
        return builder_.createCompositeExtract(product, type_uint_, 1);
      }
      case alu::IntOp::kMin:
        return builder_.CreateBinBuiltinCall(type_uint_, translator_.ext_inst_glsl_std_450_,
                                             GLSLstd450UMin, a, b);
      case alu::IntOp::kMax:
        return builder_.CreateBinBuiltinCall(type_uint_, translator_.ext_inst_glsl_std_450_,
                                             GLSLstd450UMax, a, b);
      case alu::IntOp::kSignedShiftRight:
        return builder_.createBinOp(spv::OpShiftRightArithmetic, type_uint_, a, b);
      case alu::IntOp::kSignedMax:
        return builder_.CreateBinBuiltinCall(type_uint_, translator_.ext_inst_glsl_std_450_,
                                             GLSLstd450SMax, a, b);
    }
    return spv::NoResult;
  }
  /** The low 32 bits of the unsigned product. */
  Value MultiplyLow(Value a, Value b) {
    return builder_.createBinOp(spv::OpIMul, type_uint_, a, b);
  }
  Value Compare(alu::IntCompare op, Value a, Value b) {
    switch (op) {
      case alu::IntCompare::kEqual:
        return builder_.createBinOp(spv::OpIEqual, type_bool_, a, b);
      case alu::IntCompare::kNotEqual:
        return builder_.createBinOp(spv::OpINotEqual, type_bool_, a, b);
      case alu::IntCompare::kLess:
        return builder_.createBinOp(spv::OpULessThan, type_bool_, a, b);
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
  /** The bits of a float or a float vector. */
  Value Bits(spv::Id value) { return builder_.createUnaryOp(spv::OpBitcast, type_uint_, value); }
  spv::Id FromBits(Value bits) { return builder_.createUnaryOp(spv::OpBitcast, type_float_, bits); }
  Value Logical(alu::BoolOp op, Value a, Value b) {
    switch (op) {
      case alu::BoolOp::kAnd:
        return builder_.createBinOp(spv::OpLogicalAnd, type_bool_, a, b);
      case alu::BoolOp::kOr:
        return builder_.createBinOp(spv::OpLogicalOr, type_bool_, a, b);
    }
    return spv::NoResult;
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
