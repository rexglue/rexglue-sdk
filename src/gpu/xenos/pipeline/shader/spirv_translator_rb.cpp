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

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include <SPIRV/GLSL.std.450.h>

#include <rex/assert.h>
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/render_target/float16_bits.h"
#include "gpu/xenos/pipeline/shader/float16_extended_range.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/host_render_target_color.h"
#include "gpu/xenos/interlock_fixed_blend.h"
#include "gpu/xenos/zpd_interlock_counter.h"
#include <rex/bit.h>

namespace rex::gpu {

spv::Id SPIRVShaderTranslator::PreClampedFloat32To7e3(SPIRVBuilder& builder, spv::Id f32_scalar,
                                                      spv::Id ext_inst_glsl_std_450) {
  spv::Id type_uint = builder.makeUintType(32);

  {
    spv::Id source_type = builder.getTypeId(f32_scalar);
    REX_ASSERT(builder.isScalarType(source_type));
    if (!builder.isUintType(source_type)) {
      f32_scalar = builder.createUnaryOp(spv::OpBitcast, type_uint, f32_scalar);
    }
  }

  spv::Id denormal_biased_f32;
  {
    spv::Instruction* denormal_insert_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    denormal_insert_instruction->addIdOperand(f32_scalar);
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(1));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(23));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(9));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_insert_instruction));
    denormal_biased_f32 = denormal_insert_instruction->getResultId();
  }
  // Shift overflow is undefined in SPIR-V, so clamp the shift amount.
  spv::Id denormal_biased_f32_shift_amount;
  {
    spv::Instruction* denormal_shift_amount_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpExtInst);
    denormal_shift_amount_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_shift_amount_instruction->addImmediateOperand(GLSLstd450UMin);
    denormal_shift_amount_instruction->addIdOperand(
        builder.createBinOp(spv::OpISub, type_uint, builder.makeUintConstant(125),
                            builder.createBinOp(spv::OpShiftRightLogical, type_uint, f32_scalar,
                                                builder.makeUintConstant(23))));
    denormal_shift_amount_instruction->addIdOperand(builder.makeUintConstant(24));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_shift_amount_instruction));
    denormal_biased_f32_shift_amount = denormal_shift_amount_instruction->getResultId();
  }
  denormal_biased_f32 = builder.createBinOp(spv::OpShiftRightLogical, type_uint,
                                            denormal_biased_f32, denormal_biased_f32_shift_amount);

  spv::Id normal_biased_f32 = builder.createBinOp(spv::OpISub, type_uint, f32_scalar,
                                                  builder.makeUintConstant(UINT32_C(124) << 23));

  spv::Id biased_f32 =
      builder.createTriOp(spv::OpSelect, type_uint,
                          builder.createBinOp(spv::OpULessThan, builder.makeBoolType(), f32_scalar,
                                              builder.makeUintConstant(0x3E800000)),
                          denormal_biased_f32, normal_biased_f32);

  return builder.createTriOp(
      spv::OpBitFieldUExtract, type_uint,
      builder.createBinOp(
          spv::OpIAdd, type_uint,
          builder.createBinOp(spv::OpIAdd, type_uint, biased_f32, builder.makeUintConstant(0x7FFF)),
          builder.createTriOp(spv::OpBitFieldUExtract, type_uint, biased_f32,
                              builder.makeUintConstant(16), builder.makeUintConstant(1))),
      builder.makeUintConstant(16), builder.makeUintConstant(10));
}

spv::Id SPIRVShaderTranslator::UnclampedFloat32To7e3(SPIRVBuilder& builder, spv::Id f32_scalar,
                                                     spv::Id ext_inst_glsl_std_450) {
  spv::Id type_float = builder.makeFloatType(32);

  {
    spv::Id source_type = builder.getTypeId(f32_scalar);
    REX_ASSERT(builder.isScalarType(source_type));
    if (!builder.isFloatType(source_type)) {
      f32_scalar = builder.createUnaryOp(spv::OpBitcast, type_float, f32_scalar);
    }
  }

  {
    spv::Instruction* clamp_instruction =
        new spv::Instruction(builder.getUniqueId(), type_float, spv::OpExtInst);
    clamp_instruction->addIdOperand(ext_inst_glsl_std_450);
    clamp_instruction->addImmediateOperand(GLSLstd450NClamp);
    clamp_instruction->addIdOperand(f32_scalar);
    clamp_instruction->addIdOperand(builder.makeFloatConstant(0.0f));
    clamp_instruction->addIdOperand(builder.makeFloatConstant(31.875f));
    builder.getBuildPoint()->addInstruction(std::unique_ptr<spv::Instruction>(clamp_instruction));
    f32_scalar = clamp_instruction->getResultId();
  }

  return PreClampedFloat32To7e3(builder, f32_scalar, ext_inst_glsl_std_450);
}

spv::Id SPIRVShaderTranslator::Float7e3To32(SPIRVBuilder& builder, spv::Id f10_uint_scalar,
                                            u32 f10_shift, bool result_as_uint,
                                            spv::Id ext_inst_glsl_std_450) {
  REX_ASSERT(builder.isUintType(builder.getTypeId(f10_uint_scalar)));
  REX_ASSERT(f10_shift <= (32 - 10));

  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_uint = builder.makeUintType(32);

  spv::Id f10_unbiased_exponent =
      builder.createTriOp(spv::OpBitFieldUExtract, type_uint, f10_uint_scalar,
                          builder.makeUintConstant(f10_shift + 7), builder.makeUintConstant(3));
  spv::Id f10_mantissa =
      builder.createTriOp(spv::OpBitFieldUExtract, type_uint, f10_uint_scalar,
                          builder.makeUintConstant(f10_shift), builder.makeUintConstant(7));

  spv::Id denormal_mantissa_msb;
  {
    spv::Instruction* denormal_mantissa_msb_instruction =
        new spv::Instruction(builder.getUniqueId(), type_int, spv::OpExtInst);
    denormal_mantissa_msb_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_mantissa_msb_instruction->addImmediateOperand(GLSLstd450FindUMsb);
    denormal_mantissa_msb_instruction->addIdOperand(f10_mantissa);
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_mantissa_msb_instruction));
    denormal_mantissa_msb = denormal_mantissa_msb_instruction->getResultId();
  }
  denormal_mantissa_msb = builder.createUnaryOp(spv::OpBitcast, type_uint, denormal_mantissa_msb);
  spv::Id denormal_f32_unbiased_exponent = builder.createBinOp(
      spv::OpISub, type_uint, denormal_mantissa_msb, builder.makeUintConstant(6));
  spv::Id denormal_f32_mantissa =
      builder.createBinOp(spv::OpShiftLeftLogical, type_uint, f10_mantissa,
                          builder.createBinOp(spv::OpISub, type_uint, builder.makeUintConstant(7),
                                              denormal_mantissa_msb));
  spv::Id f10_mantissa_is_nonzero =
      builder.createBinOp(spv::OpINotEqual, type_bool, f10_mantissa, builder.makeUintConstant(0));
  denormal_f32_unbiased_exponent = builder.createTriOp(
      spv::OpSelect, type_uint, f10_mantissa_is_nonzero, denormal_f32_unbiased_exponent,
      builder.makeUintConstant(static_cast<u32>(-124)));
  denormal_f32_mantissa = builder.createTriOp(spv::OpSelect, type_uint, f10_mantissa_is_nonzero,
                                              denormal_f32_mantissa, builder.makeUintConstant(0));

  spv::Id f10_is_normal = builder.createBinOp(spv::OpINotEqual, type_bool, f10_unbiased_exponent,
                                              builder.makeUintConstant(0));
  spv::Id f32_unbiased_exponent =
      builder.createTriOp(spv::OpSelect, type_uint, f10_is_normal, f10_unbiased_exponent,
                          denormal_f32_unbiased_exponent);
  spv::Id f32_mantissa = builder.createTriOp(spv::OpSelect, type_uint, f10_is_normal, f10_mantissa,
                                             denormal_f32_mantissa);

  spv::Id f32_shifted;
  {
    spv::Instruction* f32_insert_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    f32_insert_instruction->addIdOperand(f32_mantissa);
    f32_insert_instruction->addIdOperand(builder.createBinOp(
        spv::OpIAdd, type_uint, f32_unbiased_exponent, builder.makeUintConstant(124)));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(7));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(8));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(f32_insert_instruction));
    f32_shifted = f32_insert_instruction->getResultId();
  }
  spv::Id f32 = builder.createBinOp(spv::OpShiftLeftLogical, type_uint, f32_shifted,
                                    builder.makeUintConstant(23 - 7));

  if (!result_as_uint) {
    f32 = builder.createUnaryOp(spv::OpBitcast, builder.makeFloatType(32), f32);
  }

  return f32;
}

spv::Id SPIRVShaderTranslator::RoundFloat32x2ToFloat16(SPIRVBuilder& builder, spv::Id float2) {
  spv::Id type_bool2 = builder.makeVectorType(builder.makeBoolType(), 2);
  spv::Id type_uint2 = builder.makeVectorType(builder.makeUintType(32), 2);
  spv::Id type_float2 = builder.makeVectorType(builder.makeFloatType(32), 2);
  auto make_uint2_constant = [&](u32 value) {
    spv::Id component = builder.makeUintConstant(value);
    return builder.makeCompositeConstant(type_uint2, {component, component});
  };
  auto op = [&](spv::Op opcode, spv::Id type, spv::Id a, spv::Id b) {
    return builder.createBinOp(opcode, type, a, b);
  };
  spv::Id const_1 = make_uint2_constant(1);

  spv::Id bits = builder.createUnaryOp(spv::OpBitcast, type_uint2, float2);
  spv::Id sign = op(spv::OpBitwiseAnd, type_uint2, bits, make_uint2_constant(0x80000000u));
  spv::Id magnitude = op(spv::OpBitwiseAnd, type_uint2, bits, make_uint2_constant(0x7FFFFFFFu));

  // Normal float16: 10 mantissa bits, ties to even.
  spv::Id normal = op(
      spv::OpBitwiseAnd, type_uint2,
      op(spv::OpIAdd, type_uint2,
         op(spv::OpIAdd, type_uint2, magnitude, make_uint2_constant(0xFFFu)),
         op(spv::OpBitwiseAnd, type_uint2,
            op(spv::OpShiftRightLogical, type_uint2, magnitude, make_uint2_constant(13)), const_1)),
      make_uint2_constant(0xFFFFE000u));

  // Denormal float16: steps of 2^-24, ties to even.
  spv::Id mantissa =
      op(spv::OpBitwiseOr, type_uint2,
         op(spv::OpBitwiseAnd, type_uint2, magnitude, make_uint2_constant(0x7FFFFFu)),
         make_uint2_constant(0x800000u));
  spv::Id shift = op(spv::OpISub, type_uint2, make_uint2_constant(126),
                     op(spv::OpShiftRightLogical, type_uint2, magnitude, make_uint2_constant(23)));
  shift = builder.createTriOp(spv::OpSelect, type_uint2,
                              op(spv::OpULessThan, type_bool2, shift, make_uint2_constant(31)),
                              shift, make_uint2_constant(31));
  spv::Id steps = op(spv::OpShiftRightLogical, type_uint2, mantissa, shift);
  spv::Id remainder = op(spv::OpBitwiseAnd, type_uint2, mantissa,
                         op(spv::OpISub, type_uint2,
                            op(spv::OpShiftLeftLogical, type_uint2, const_1, shift), const_1));
  spv::Id half =
      op(spv::OpShiftLeftLogical, type_uint2, const_1, op(spv::OpISub, type_uint2, shift, const_1));
  steps = op(spv::OpIAdd, type_uint2, steps,
             builder.createTriOp(spv::OpSelect, type_uint2,
                                 op(spv::OpUGreaterThan, type_bool2,
                                    op(spv::OpIAdd, type_uint2, remainder,
                                       op(spv::OpBitwiseAnd, type_uint2, steps, const_1)),
                                    half),
                                 const_1, make_uint2_constant(0)));
  spv::Id step_size = builder.makeFloatConstant(1.0f / 16777216.0f);
  spv::Id denormal = builder.createUnaryOp(
      spv::OpBitcast, type_uint2,
      op(spv::OpFMul, type_float2, builder.createUnaryOp(spv::OpConvertUToF, type_float2, steps),
         builder.makeCompositeConstant(type_float2, {step_size, step_size})));

  spv::Id rounded = op(spv::OpBitwiseOr, type_uint2, sign,
                       builder.createTriOp(spv::OpSelect, type_uint2,
                                           op(spv::OpUGreaterThanEqual, type_bool2, magnitude,
                                              make_uint2_constant(0x38800000u)),
                                           normal, denormal));
  return builder.createUnaryOp(spv::OpBitcast, type_float2,
                               builder.createTriOp(spv::OpSelect, type_uint2,
                                                   op(spv::OpULessThan, type_bool2, magnitude,
                                                      make_uint2_constant(0x47800000u)),
                                                   rounded, bits));
}

spv::Id SPIRVShaderTranslator::Float32x2ToFloat16x2ExtendedRange(SPIRVBuilder& builder,
                                                                 spv::Id float2,
                                                                 spv::Id ext_inst_glsl_std_450) {
  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_bool2 = builder.makeVectorType(type_bool, 2);
  spv::Id type_uint = builder.makeUintType(32);
  spv::Id type_float2 = builder.makeVectorType(builder.makeFloatType(32), 2);
  auto make_float2_constant = [&](f32 value) {
    spv::Id component = builder.makeFloatConstant(value);
    return builder.makeCompositeConstant(type_float2, {component, component});
  };

  // No NaN in the Xenos float16.
  float2 = builder.createTriOp(spv::OpSelect, type_float2,
                               builder.createUnaryOp(spv::OpIsNan, type_bool2, float2),
                               make_float2_constant(0.0f), float2);
  spv::Id standard =
      builder.CreateUnaryBuiltinCall(type_uint, ext_inst_glsl_std_450, GLSLstd450PackHalf2x16,
                                     RoundFloat32x2ToFloat16(builder, float2));
  // Above the IEEE range, clamp, halve, convert and move up one exponent. The halved exponents are
  // 30 at most, so the addition never carries into the other half.
  spv::Id extended = builder.createBinOp(
      spv::OpIAdd, type_uint,
      builder.CreateUnaryBuiltinCall(
          type_uint, ext_inst_glsl_std_450, GLSLstd450PackHalf2x16,
          RoundFloat32x2ToFloat16(
              builder, builder.createBinOp(spv::OpFMul, type_float2,
                                           builder.CreateTriBuiltinCall(
                                               type_float2, ext_inst_glsl_std_450, GLSLstd450FClamp,
                                               float2, make_float2_constant(-float16::kExtendedMax),
                                               make_float2_constant(float16::kExtendedMax)),
                                           make_float2_constant(0.5f)))),
      builder.makeUintConstant(float16::kExponentOne * 0x00010001u));
  spv::Id overflow = builder.createBinOp(
      spv::OpFOrdGreaterThan, type_bool2,
      builder.CreateUnaryBuiltinCall(type_float2, ext_inst_glsl_std_450, GLSLstd450FAbs, float2),
      make_float2_constant(float16::kIeeeMax));
  spv::Id extended_mask = builder.createBinOp(
      spv::OpBitwiseOr, type_uint,
      builder.createTriOp(spv::OpSelect, type_uint,
                          builder.createCompositeExtract(overflow, type_bool, 0),
                          builder.makeUintConstant(0xFFFFu), builder.makeUintConstant(0)),
      builder.createTriOp(spv::OpSelect, type_uint,
                          builder.createCompositeExtract(overflow, type_bool, 1),
                          builder.makeUintConstant(0xFFFF0000u), builder.makeUintConstant(0)));
  return builder.createBinOp(
      spv::OpBitwiseOr, type_uint,
      builder.createBinOp(spv::OpBitwiseAnd, type_uint, extended, extended_mask),
      builder.createBinOp(spv::OpBitwiseAnd, type_uint, standard,
                          builder.createUnaryOp(spv::OpNot, type_uint, extended_mask)));
}

spv::Id SPIRVShaderTranslator::Float16x2ExtendedRangeToFloat32x2(SPIRVBuilder& builder,
                                                                 spv::Id packed_uint,
                                                                 spv::Id ext_inst_glsl_std_450) {
  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_uint = builder.makeUintType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float, 2);

  // Exponent 31 is finite. Move it down one exponent to convert, then double.
  spv::Id reduce[2];
  spv::Id scale[2];
  for (u32 i = 0; i < 2; ++i) {
    spv::Id exponent_mask = builder.makeUintConstant(float16::kExponentMask << (16 * i));
    spv::Id exponent_31 = builder.createBinOp(
        spv::OpIEqual, type_bool,
        builder.createBinOp(spv::OpBitwiseAnd, type_uint, packed_uint, exponent_mask),
        exponent_mask);
    reduce[i] = builder.createTriOp(spv::OpSelect, type_uint, exponent_31,
                                    builder.makeUintConstant(float16::kExponentOne << (16 * i)),
                                    builder.makeUintConstant(0));
    scale[i] =
        builder.createTriOp(spv::OpSelect, type_float, exponent_31, builder.makeFloatConstant(2.0f),
                            builder.makeFloatConstant(1.0f));
  }
  spv::Id unpacked = builder.CreateUnaryBuiltinCall(
      type_float2, ext_inst_glsl_std_450, GLSLstd450UnpackHalf2x16,
      builder.createBinOp(spv::OpISub, type_uint, packed_uint,
                          builder.createBinOp(spv::OpBitwiseOr, type_uint, reduce[0], reduce[1])));
  return builder.createBinOp(spv::OpFMul, type_float2, unpacked,
                             builder.createCompositeConstruct(type_float2, {scale[0], scale[1]}));
}

spv::Id SPIRVShaderTranslator::PreClampedDepthTo20e4(SPIRVBuilder& builder, spv::Id f32_scalar,
                                                     bool round_to_nearest_even,
                                                     bool remap_from_0_to_0_5,
                                                     spv::Id ext_inst_glsl_std_450) {
  u32 remap_bias = static_cast<u32>(remap_from_0_to_0_5);

  spv::Id type_uint = builder.makeUintType(32);

  {
    spv::Id source_type = builder.getTypeId(f32_scalar);
    REX_ASSERT(builder.isScalarType(source_type));
    if (!builder.isUintType(source_type)) {
      f32_scalar = builder.createUnaryOp(spv::OpBitcast, type_uint, f32_scalar);
    }
  }

  spv::Id denormal_biased_f32;
  {
    spv::Instruction* denormal_insert_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    denormal_insert_instruction->addIdOperand(f32_scalar);
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(1));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(23));
    denormal_insert_instruction->addIdOperand(builder.makeUintConstant(9));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_insert_instruction));
    denormal_biased_f32 = denormal_insert_instruction->getResultId();
  }
  // Shift overflow is undefined in SPIR-V, so clamp the shift amount.
  spv::Id denormal_biased_f32_shift_amount;
  {
    spv::Instruction* denormal_shift_amount_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpExtInst);
    denormal_shift_amount_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_shift_amount_instruction->addImmediateOperand(GLSLstd450UMin);
    denormal_shift_amount_instruction->addIdOperand(
        builder.createBinOp(spv::OpISub, type_uint, builder.makeUintConstant(113 - remap_bias),
                            builder.createBinOp(spv::OpShiftRightLogical, type_uint, f32_scalar,
                                                builder.makeUintConstant(23))));
    denormal_shift_amount_instruction->addIdOperand(builder.makeUintConstant(24));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_shift_amount_instruction));
    denormal_biased_f32_shift_amount = denormal_shift_amount_instruction->getResultId();
  }
  denormal_biased_f32 = builder.createBinOp(spv::OpShiftRightLogical, type_uint,
                                            denormal_biased_f32, denormal_biased_f32_shift_amount);

  spv::Id normal_biased_f32 =
      builder.createBinOp(spv::OpISub, type_uint, f32_scalar,
                          builder.makeUintConstant((UINT32_C(112) - remap_bias) << 23));

  spv::Id biased_f32 = builder.createTriOp(
      spv::OpSelect, type_uint,
      builder.createBinOp(spv::OpULessThan, builder.makeBoolType(), f32_scalar,
                          builder.makeUintConstant(0x38800000 - (remap_bias << 23))),
      denormal_biased_f32, normal_biased_f32);

  if (round_to_nearest_even) {
    biased_f32 = builder.createBinOp(
        spv::OpIAdd, type_uint,
        builder.createBinOp(spv::OpIAdd, type_uint, biased_f32, builder.makeUintConstant(3)),
        builder.createTriOp(spv::OpBitFieldUExtract, type_uint, biased_f32,
                            builder.makeUintConstant(3), builder.makeUintConstant(1)));
  }
  return builder.createTriOp(spv::OpBitFieldUExtract, type_uint, biased_f32,
                             builder.makeUintConstant(3), builder.makeUintConstant(24));
}

spv::Id SPIRVShaderTranslator::Depth20e4To32(SPIRVBuilder& builder, spv::Id f24_uint_scalar,
                                             u32 f24_shift, bool remap_to_0_to_0_5,
                                             bool result_as_uint, spv::Id ext_inst_glsl_std_450) {
  REX_ASSERT(builder.isUintType(builder.getTypeId(f24_uint_scalar)));
  REX_ASSERT(f24_shift <= (32 - 24));

  u32 remap_bias = static_cast<u32>(remap_to_0_to_0_5);

  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_uint = builder.makeUintType(32);

  spv::Id f24_unbiased_exponent =
      builder.createTriOp(spv::OpBitFieldUExtract, type_uint, f24_uint_scalar,
                          builder.makeUintConstant(f24_shift + 20), builder.makeUintConstant(4));
  spv::Id f24_mantissa =
      builder.createTriOp(spv::OpBitFieldUExtract, type_uint, f24_uint_scalar,
                          builder.makeUintConstant(f24_shift), builder.makeUintConstant(20));

  spv::Id denormal_mantissa_msb;
  {
    spv::Instruction* denormal_mantissa_msb_instruction =
        new spv::Instruction(builder.getUniqueId(), type_int, spv::OpExtInst);
    denormal_mantissa_msb_instruction->addIdOperand(ext_inst_glsl_std_450);
    denormal_mantissa_msb_instruction->addImmediateOperand(GLSLstd450FindUMsb);
    denormal_mantissa_msb_instruction->addIdOperand(f24_mantissa);
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(denormal_mantissa_msb_instruction));
    denormal_mantissa_msb = denormal_mantissa_msb_instruction->getResultId();
  }
  denormal_mantissa_msb = builder.createUnaryOp(spv::OpBitcast, type_uint, denormal_mantissa_msb);
  spv::Id denormal_f32_unbiased_exponent = builder.createBinOp(
      spv::OpISub, type_uint, denormal_mantissa_msb, builder.makeUintConstant(19));
  spv::Id denormal_f32_mantissa =
      builder.createBinOp(spv::OpShiftLeftLogical, type_uint, f24_mantissa,
                          builder.createBinOp(spv::OpISub, type_uint, builder.makeUintConstant(20),
                                              denormal_mantissa_msb));
  spv::Id f24_mantissa_is_nonzero =
      builder.createBinOp(spv::OpINotEqual, type_bool, f24_mantissa, builder.makeUintConstant(0));
  denormal_f32_unbiased_exponent = builder.createTriOp(
      spv::OpSelect, type_uint, f24_mantissa_is_nonzero, denormal_f32_unbiased_exponent,
      builder.makeUintConstant(static_cast<u32>(-static_cast<i32>(112 - remap_bias))));
  denormal_f32_mantissa = builder.createTriOp(spv::OpSelect, type_uint, f24_mantissa_is_nonzero,
                                              denormal_f32_mantissa, builder.makeUintConstant(0));

  spv::Id f24_is_normal = builder.createBinOp(spv::OpINotEqual, type_bool, f24_unbiased_exponent,
                                              builder.makeUintConstant(0));
  spv::Id f32_unbiased_exponent =
      builder.createTriOp(spv::OpSelect, type_uint, f24_is_normal, f24_unbiased_exponent,
                          denormal_f32_unbiased_exponent);
  spv::Id f32_mantissa = builder.createTriOp(spv::OpSelect, type_uint, f24_is_normal, f24_mantissa,
                                             denormal_f32_mantissa);

  spv::Id f32_shifted;
  {
    spv::Instruction* f32_insert_instruction =
        new spv::Instruction(builder.getUniqueId(), type_uint, spv::OpBitFieldInsert);
    f32_insert_instruction->addIdOperand(f32_mantissa);
    f32_insert_instruction->addIdOperand(builder.createBinOp(
        spv::OpIAdd, type_uint, f32_unbiased_exponent, builder.makeUintConstant(112 - remap_bias)));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(20));
    f32_insert_instruction->addIdOperand(builder.makeUintConstant(8));
    builder.getBuildPoint()->addInstruction(
        std::unique_ptr<spv::Instruction>(f32_insert_instruction));
    f32_shifted = f32_insert_instruction->getResultId();
  }
  spv::Id f32 = builder.createBinOp(spv::OpShiftLeftLogical, type_uint, f32_shifted,
                                    builder.makeUintConstant(23 - 20));

  if (!result_as_uint) {
    f32 = builder.createUnaryOp(spv::OpBitcast, builder.makeFloatType(32), f32);
  }

  return f32;
}

void SPIRVShaderTranslator::CompleteFragmentShaderInMain() {
  spv::Id msaa_samples = spv::NoResult;

  if (edram_fragment_shader_interlock_ && !FSIIsDepthStencilEarly()) {
    if (msaa_samples == spv::NoResult) {
      msaa_samples = FSIMSAASamples();
    }
    FSILoadSampleMask(msaa_samples);
  }

  bool fsi_pixel_potentially_killed = false;

  if (GetCurrentShader().DoesKillPixels()) {
    if (edram_fragment_shader_interlock_) {
      fsi_pixel_potentially_killed = true;
      if (!features_.demote_to_helper_invocation) {
        REX_ASSERT(var_main_kill_pixel_ != spv::NoResult);
        main_fsi_sample_mask_ = builder_->createTriOp(
            spv::OpSelect, type_uint, builder_->createLoad(var_main_kill_pixel_, spv::NoPrecision),
            const_uint_0_, main_fsi_sample_mask_);
      }
    } else {
      if (!features_.demote_to_helper_invocation) {
        REX_ASSERT(var_main_kill_pixel_ != spv::NoResult);
        SPIRVBuilder::IfBuilder kill_pixel_if(
            builder_->createLoad(var_main_kill_pixel_, spv::NoPrecision),
            spv::SelectionControlMaskNone, *builder_);
        builder_->createNoResultOp(spv::OpKill);
        kill_pixel_if.MakeEndIf(false);
      }
    }
  }

  u32 color_targets_written = GetCurrentShader().GetWritesColorTargets();

  if ((color_targets_written & 0b1) && !IsExecutionModeEarlyFragmentTests()) {
    spv::Id fsi_sample_mask_in_rt_0_alpha_tests = spv::NoResult;
    spv::Block* block_fsi_rt_0_alpha_tests_rt_written_head = nullptr;
    spv::Block* block_fsi_rt_0_alpha_tests_rt_written_merge = nullptr;
    if (!edram_fragment_shader_interlock_ && output_fragment_sample_mask_ != spv::NoResult) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      builder_->createStore(
          builder_->createUnaryOp(spv::OpBitcast, type_int, builder_->makeUintConstant(UINT32_MAX)),
          builder_->createAccessChain(spv::StorageClassOutput, output_fragment_sample_mask_,
                                      id_vector_temp_));
    }
    builder_->makeNewBlock();
    if (edram_fragment_shader_interlock_) {
      fsi_sample_mask_in_rt_0_alpha_tests = main_fsi_sample_mask_;
      spv::Id rt_0_written = builder_->createBinOp(
          spv::OpINotEqual, type_bool,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint,
                                builder_->createLoad(var_main_fsi_color_written_, spv::NoPrecision),
                                builder_->makeUintConstant(0b1)),
          const_uint_0_);
      block_fsi_rt_0_alpha_tests_rt_written_head = builder_->getBuildPoint();
      spv::Block& block_fsi_rt_0_alpha_tests_rt_written = builder_->makeNewBlock();
      block_fsi_rt_0_alpha_tests_rt_written_merge = &builder_->makeNewBlock();
      builder_->createSelectionMerge(block_fsi_rt_0_alpha_tests_rt_written_merge,
                                     spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> rt_0_written_branch_conditional_op =
            std::make_unique<spv::Instruction>(spv::OpBranchConditional);
        rt_0_written_branch_conditional_op->addIdOperand(rt_0_written);
        rt_0_written_branch_conditional_op->addIdOperand(
            block_fsi_rt_0_alpha_tests_rt_written.getId());
        rt_0_written_branch_conditional_op->addIdOperand(
            block_fsi_rt_0_alpha_tests_rt_written_merge->getId());
        rt_0_written_branch_conditional_op->addImmediateOperand(2);
        rt_0_written_branch_conditional_op->addImmediateOperand(1);
        builder_->getBuildPoint()->addInstruction(std::move(rt_0_written_branch_conditional_op));
      }
      block_fsi_rt_0_alpha_tests_rt_written.addPredecessor(
          block_fsi_rt_0_alpha_tests_rt_written_head);
      block_fsi_rt_0_alpha_tests_rt_written_merge->addPredecessor(
          block_fsi_rt_0_alpha_tests_rt_written_head);
      builder_->setBuildPoint(&block_fsi_rt_0_alpha_tests_rt_written);
    }

    spv::Id alpha_test_function = builder_->createTriOp(
        spv::OpBitFieldUExtract, type_uint, main_system_constant_flags_,
        builder_->makeUintConstant(kSysFlagAlphaPassIfLessShift), builder_->makeUintConstant(3));
    spv::Id fsi_sample_mask_before_alpha_test = fsi_sample_mask_in_rt_0_alpha_tests;
    SPIRVBuilder::IfBuilder if_alpha_test_function_is_non_always(
        builder_->createBinOp(
            spv::OpINotEqual, type_bool, alpha_test_function,
            builder_->makeUintConstant(std::to_underlying(xenos::CompareFunction::kAlways))),
        spv::SelectionControlDontFlattenMask, *builder_);
    {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(3));
      spv::Id alpha_test_alpha = builder_->createLoad(
          builder_->createAccessChain(edram_fragment_shader_interlock_ ? spv::StorageClassFunction
                                                                       : spv::StorageClassOutput,
                                      output_or_var_fragment_data_[0], id_vector_temp_),
          spv::NoPrecision);
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantAlphaTestReference));
      spv::Id alpha_test_reference = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      spv::Id alpha_test_result =
          AlphaTest(alpha_test_function, alpha_test_alpha, alpha_test_reference);
      if (edram_fragment_shader_interlock_ && !features_.demote_to_helper_invocation) {
        fsi_pixel_potentially_killed = true;
        fsi_sample_mask_in_rt_0_alpha_tests =
            builder_->createTriOp(spv::OpSelect, type_uint, alpha_test_result,
                                  fsi_sample_mask_in_rt_0_alpha_tests, const_uint_0_);
      } else {
        SPIRVBuilder::IfBuilder alpha_test_kill_if(
            builder_->createUnaryOp(spv::OpLogicalNot, type_bool, alpha_test_result),
            spv::SelectionControlDontFlattenMask, *builder_);
        bool branch_to_alpha_test_kill_merge = true;
        if (edram_fragment_shader_interlock_) {
          REX_ASSERT(features_.demote_to_helper_invocation);
          fsi_pixel_potentially_killed = true;
          builder_->addExtension("SPV_EXT_demote_to_helper_invocation");
          builder_->addCapability(spv::CapabilityDemoteToHelperInvocationEXT);
          builder_->createNoResultOp(spv::OpDemoteToHelperInvocationEXT);
        } else {
          builder_->createNoResultOp(spv::OpKill);
          branch_to_alpha_test_kill_merge = false;
        }
        alpha_test_kill_if.MakeEndIf(branch_to_alpha_test_kill_merge);
      }
    }
    if_alpha_test_function_is_non_always.MakeEndIf();
    if (edram_fragment_shader_interlock_ && !features_.demote_to_helper_invocation) {
      fsi_sample_mask_in_rt_0_alpha_tests = if_alpha_test_function_is_non_always.CreateMergePhi(
          fsi_sample_mask_in_rt_0_alpha_tests, fsi_sample_mask_before_alpha_test);
    }

    if (edram_fragment_shader_interlock_ || output_fragment_sample_mask_ != spv::NoResult) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantAlphaToMask));
      spv::Id alpha_to_mask = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      spv::Id fsi_sample_mask_before_alpha_to_coverage = fsi_sample_mask_in_rt_0_alpha_tests;
      SPIRVBuilder::IfBuilder if_alpha_to_coverage_enabled(
          builder_->createBinOp(spv::OpINotEqual, type_bool, alpha_to_mask, const_uint_0_),
          spv::SelectionControlDontFlattenMask, *builder_);
      {
        if (edram_fragment_shader_interlock_) {
          fsi_pixel_potentially_killed = true;
        }
        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(3));
        spv::Id alpha_to_coverage_alpha = builder_->createLoad(
            builder_->createAccessChain(edram_fragment_shader_interlock_ ? spv::StorageClassFunction
                                                                         : spv::StorageClassOutput,
                                        output_or_var_fragment_data_[0], id_vector_temp_),
            spv::NoPrecision);
        REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
        spv::Id const_uint_1 = builder_->makeUintConstant(1);
        spv::Id const_uint_2 = builder_->makeUintConstant(2);
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        spv::Id alpha_to_coverage_position_x = builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint,
            builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                            id_vector_temp_),
                spv::NoPrecision));
        id_vector_temp_.back() = builder_->makeIntConstant(1);
        spv::Id alpha_to_coverage_position_y = builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint,
            builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                            id_vector_temp_),
                spv::NoPrecision));
        // Every host pixel of a guest pixel takes that guest pixel's offset, other than in draws
        // at 1x.
        if (draw_resolution_scale_x_ > 1) {
          alpha_to_coverage_position_x = SelectResolutionScaleNative(
              type_uint, alpha_to_coverage_position_x,
              builder_->createBinOp(spv::OpUDiv, type_uint, alpha_to_coverage_position_x,
                                    builder_->makeUintConstant(draw_resolution_scale_x_)));
        }
        if (draw_resolution_scale_y_ > 1) {
          alpha_to_coverage_position_y = SelectResolutionScaleNative(
              type_uint, alpha_to_coverage_position_y,
              builder_->createBinOp(spv::OpUDiv, type_uint, alpha_to_coverage_position_y,
                                    builder_->makeUintConstant(draw_resolution_scale_y_)));
        }
        spv::Id alpha_to_coverage_offset = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint, alpha_to_mask,
            builder_->createBinOp(
                spv::OpShiftLeftLogical, type_uint,
                builder_->createBinOp(
                    spv::OpBitwiseOr, type_uint,
                    builder_->createBinOp(spv::OpBitwiseAnd, type_uint,
                                          alpha_to_coverage_position_x, const_uint_1),
                    builder_->createBinOp(
                        spv::OpShiftLeftLogical, type_uint,
                        builder_->createBinOp(spv::OpBitwiseAnd, type_uint,
                                              alpha_to_coverage_position_y, const_uint_1),
                        const_uint_1)),
                const_uint_1),
            const_uint_2);
        spv::Id alpha_to_coverage_offset_float =
            builder_->createUnaryOp(spv::OpConvertUToF, type_float, alpha_to_coverage_offset);
        auto alpha_to_coverage_apply_sample = [&](spv::Id sample_mask, u32 guest_sample_index,
                                                  u32 host_sample_index, f32 threshold_base,
                                                  f32 threshold_offset_scale) -> spv::Id {
          spv::Id sample_threshold = builder_->createBinOp(
              spv::OpFSub, type_float, builder_->makeFloatConstant(threshold_base),
              builder_->createBinOp(spv::OpFMul, type_float, alpha_to_coverage_offset_float,
                                    builder_->makeFloatConstant(threshold_offset_scale)));
          spv::Id sample_covered = builder_->createBinOp(spv::OpFOrdGreaterThanEqual, type_bool,
                                                         alpha_to_coverage_alpha, sample_threshold);
          if (edram_fragment_shader_interlock_) {
            return builder_->createTriOp(
                spv::OpSelect, type_uint, sample_covered, sample_mask,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint, sample_mask,
                    builder_->makeUintConstant(~((UINT32_C(1) << guest_sample_index) |
                                                 (UINT32_C(1) << (guest_sample_index + 4))))));
          }
          return builder_->createTriOp(
              spv::OpSelect, type_uint, sample_covered,
              builder_->createBinOp(spv::OpBitwiseOr, type_uint, sample_mask,
                                    builder_->makeUintConstant(UINT32_C(1) << host_sample_index)),
              sample_mask);
        };
        auto alpha_to_coverage_1x = [&](spv::Id sample_mask) -> spv::Id {
          return alpha_to_coverage_apply_sample(sample_mask, 0, 0, 1.0f, 1.0f / 4.0f);
        };
        auto alpha_to_coverage_2x = [&](spv::Id sample_mask) -> spv::Id {
          u32 host_sample_0 = 0;
          u32 host_sample_1 = 1;
          if (!edram_fragment_shader_interlock_) {
            if (native_2x_msaa_with_attachments_) {
              host_sample_0 = 1;
              host_sample_1 = 0;
            } else {
              host_sample_0 = 0;
              host_sample_1 = 3;
            }
          }
          sample_mask =
              alpha_to_coverage_apply_sample(sample_mask, 0, host_sample_0, 0.5f, 1.0f / 8.0f);
          return alpha_to_coverage_apply_sample(sample_mask, 1, host_sample_1, 1.0f, 1.0f / 8.0f);
        };
        auto alpha_to_coverage_4x = [&](spv::Id sample_mask) -> spv::Id {
          u32 host_sample_0 = 0;
          u32 host_sample_1 = 1;
          u32 host_sample_2 = 2;
          u32 host_sample_3 = 3;
          if (!edram_fragment_shader_interlock_) {
            host_sample_0 = 0;
            host_sample_1 = 2;
            host_sample_2 = 1;
            host_sample_3 = 3;
          }
          // The thresholds rise in sample order.
          sample_mask =
              alpha_to_coverage_apply_sample(sample_mask, 0, host_sample_0, 0.25f, 1.0f / 16.0f);
          sample_mask =
              alpha_to_coverage_apply_sample(sample_mask, 1, host_sample_1, 0.5f, 1.0f / 16.0f);
          sample_mask =
              alpha_to_coverage_apply_sample(sample_mask, 2, host_sample_2, 0.75f, 1.0f / 16.0f);
          return alpha_to_coverage_apply_sample(sample_mask, 3, host_sample_3, 1.0f, 1.0f / 16.0f);
        };
        spv::Id alpha_to_coverage_mask =
            edram_fragment_shader_interlock_ ? fsi_sample_mask_in_rt_0_alpha_tests : const_uint_0_;
        std::optional<xenos::MSAASamples> baked_msaa_samples = FSIBakedMSAASamples();
        if (baked_msaa_samples) {
          switch (*baked_msaa_samples) {
            case xenos::MSAASamples::k1X:
              alpha_to_coverage_mask = alpha_to_coverage_1x(alpha_to_coverage_mask);
              break;
            case xenos::MSAASamples::k2X:
              alpha_to_coverage_mask = alpha_to_coverage_2x(alpha_to_coverage_mask);
              break;
            default:
              alpha_to_coverage_mask = alpha_to_coverage_4x(alpha_to_coverage_mask);
              break;
          }
        } else {
          if (msaa_samples == spv::NoResult) {
            msaa_samples = FSIMSAASamples();
          }
          spv::Block& block_alpha_to_coverage_msaa_head = *builder_->getBuildPoint();
          spv::Block& block_alpha_to_coverage_msaa_1x = builder_->makeNewBlock();
          spv::Block& block_alpha_to_coverage_msaa_2x = builder_->makeNewBlock();
          spv::Block& block_alpha_to_coverage_msaa_4x = builder_->makeNewBlock();
          spv::Block& block_alpha_to_coverage_msaa_merge = builder_->makeNewBlock();
          builder_->createSelectionMerge(&block_alpha_to_coverage_msaa_merge,
                                         spv::SelectionControlDontFlattenMask);
          {
            std::unique_ptr<spv::Instruction> alpha_to_coverage_msaa_switch_op =
                std::make_unique<spv::Instruction>(spv::OpSwitch);
            alpha_to_coverage_msaa_switch_op->addIdOperand(msaa_samples);
            alpha_to_coverage_msaa_switch_op->addIdOperand(block_alpha_to_coverage_msaa_1x.getId());
            alpha_to_coverage_msaa_switch_op->addImmediateOperand(
                static_cast<i32>(xenos::MSAASamples::k2X));
            alpha_to_coverage_msaa_switch_op->addIdOperand(block_alpha_to_coverage_msaa_2x.getId());
            alpha_to_coverage_msaa_switch_op->addImmediateOperand(
                static_cast<i32>(xenos::MSAASamples::k4X));
            alpha_to_coverage_msaa_switch_op->addIdOperand(block_alpha_to_coverage_msaa_4x.getId());
            builder_->getBuildPoint()->addInstruction(std::move(alpha_to_coverage_msaa_switch_op));
          }
          block_alpha_to_coverage_msaa_1x.addPredecessor(&block_alpha_to_coverage_msaa_head);
          block_alpha_to_coverage_msaa_2x.addPredecessor(&block_alpha_to_coverage_msaa_head);
          block_alpha_to_coverage_msaa_4x.addPredecessor(&block_alpha_to_coverage_msaa_head);
          builder_->setBuildPoint(&block_alpha_to_coverage_msaa_1x);
          spv::Id alpha_to_coverage_mask_1x = alpha_to_coverage_1x(alpha_to_coverage_mask);
          builder_->createBranch(&block_alpha_to_coverage_msaa_merge);
          builder_->setBuildPoint(&block_alpha_to_coverage_msaa_2x);
          spv::Id alpha_to_coverage_mask_2x = alpha_to_coverage_2x(alpha_to_coverage_mask);
          builder_->createBranch(&block_alpha_to_coverage_msaa_merge);
          builder_->setBuildPoint(&block_alpha_to_coverage_msaa_4x);
          spv::Id alpha_to_coverage_mask_4x = alpha_to_coverage_4x(alpha_to_coverage_mask);
          builder_->createBranch(&block_alpha_to_coverage_msaa_merge);
          builder_->setBuildPoint(&block_alpha_to_coverage_msaa_merge);
          id_vector_temp_.clear();
          id_vector_temp_.reserve(size_t{2} * 3);
          id_vector_temp_.push_back(alpha_to_coverage_mask_1x);
          id_vector_temp_.push_back(block_alpha_to_coverage_msaa_1x.getId());
          id_vector_temp_.push_back(alpha_to_coverage_mask_2x);
          id_vector_temp_.push_back(block_alpha_to_coverage_msaa_2x.getId());
          id_vector_temp_.push_back(alpha_to_coverage_mask_4x);
          id_vector_temp_.push_back(block_alpha_to_coverage_msaa_4x.getId());
          alpha_to_coverage_mask = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
        }
        if (edram_fragment_shader_interlock_) {
          fsi_sample_mask_in_rt_0_alpha_tests = alpha_to_coverage_mask;
        } else {
          SPIRVBuilder::IfBuilder alpha_to_coverage_kill_if(
              builder_->createBinOp(spv::OpIEqual, type_bool, alpha_to_coverage_mask,
                                    const_uint_0_),
              spv::SelectionControlDontFlattenMask, *builder_);
          builder_->createNoResultOp(spv::OpKill);
          alpha_to_coverage_kill_if.MakeEndIf(false);
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          builder_->createStore(
              builder_->createUnaryOp(spv::OpBitcast, type_int, alpha_to_coverage_mask),
              builder_->createAccessChain(spv::StorageClassOutput, output_fragment_sample_mask_,
                                          id_vector_temp_));
        }
      }
      if_alpha_to_coverage_enabled.MakeEndIf();
      if (edram_fragment_shader_interlock_) {
        fsi_sample_mask_in_rt_0_alpha_tests = if_alpha_to_coverage_enabled.CreateMergePhi(
            fsi_sample_mask_in_rt_0_alpha_tests, fsi_sample_mask_before_alpha_to_coverage);
      }
    }

    if (edram_fragment_shader_interlock_) {
      builder_->createBranch(block_fsi_rt_0_alpha_tests_rt_written_merge);
      spv::Block& block_fsi_rt_0_alpha_tests_rt_written_end = *builder_->getBuildPoint();
      builder_->setBuildPoint(block_fsi_rt_0_alpha_tests_rt_written_merge);
      id_vector_temp_.clear();
      id_vector_temp_.push_back(fsi_sample_mask_in_rt_0_alpha_tests);
      id_vector_temp_.push_back(block_fsi_rt_0_alpha_tests_rt_written_end.getId());
      id_vector_temp_.push_back(main_fsi_sample_mask_);
      id_vector_temp_.push_back(block_fsi_rt_0_alpha_tests_rt_written_head->getId());
      main_fsi_sample_mask_ = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
    }
  }

  spv::Block* block_fsi_if_after_kill = nullptr;
  spv::Block* block_fsi_if_after_kill_merge = nullptr;

  spv::Block* block_fsi_if_after_depth_stencil = nullptr;
  spv::Block* block_fsi_if_after_depth_stencil_merge = nullptr;

  if (edram_fragment_shader_interlock_) {
    if (!FSIIsDepthStencilEarly()) {
      if (msaa_samples == spv::NoResult) {
        msaa_samples = FSIMSAASamples();
      }
      FSILoadEDRAMOffsets(msaa_samples);
      // Before the kill check, so a killed pixel also enters the interlock it leaves at the end.
      builder_->createNoResultOp(spv::OpBeginInvocationInterlockEXT);
    }

    if (fsi_pixel_potentially_killed) {
      if (features_.demote_to_helper_invocation) {
        id_vector_temp_.clear();
        main_fsi_sample_mask_ = builder_->createTriOp(
            spv::OpSelect, type_uint,
            builder_->createOp(spv::OpIsHelperInvocationEXT, type_bool, id_vector_temp_),
            const_uint_0_, main_fsi_sample_mask_);
      }
      // Compute the condition before OpSelectionMerge, which must be the penultimate instruction.
      spv::Id pixel_not_killed =
          builder_->createBinOp(spv::OpINotEqual, type_bool, main_fsi_sample_mask_, const_uint_0_);
      block_fsi_if_after_kill = &builder_->makeNewBlock();
      block_fsi_if_after_kill_merge = &builder_->makeNewBlock();
      builder_->createSelectionMerge(block_fsi_if_after_kill_merge,
                                     spv::SelectionControlDontFlattenMask);
      builder_->createConditionalBranch(pixel_not_killed, block_fsi_if_after_kill,
                                        block_fsi_if_after_kill_merge);
      builder_->setBuildPoint(block_fsi_if_after_kill);
    }

    spv::Id color_write_depth_stencil_condition = spv::NoResult;
    if (FSIIsDepthStencilEarly()) {
      for (u32 i = 0; i < FSISampleLoopCount(); ++i) {
        spv::Id sample_late_depth_stencil_write_needed = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_fsi_sample_mask_,
                                  builder_->makeUintConstant(static_cast<u32>(1) << (4 + i))),
            const_uint_0_);
        SPIRVBuilder::IfBuilder if_sample_late_depth_stencil_write_needed(
            sample_late_depth_stencil_write_needed, spv::SelectionControlDontFlattenMask,
            *builder_);
        spv::Id depth_stencil_sample_address = FSIAddSampleOffset(main_fsi_address_depth_, i);
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(depth_stencil_sample_address);
        builder_->createStore(main_fsi_late_write_depth_stencil_[i],
                              builder_->createAccessChain(features_.spirv_version >= spv::Spv_1_3
                                                              ? spv::StorageClassStorageBuffer
                                                              : spv::StorageClassUniform,
                                                          buffer_edram_, id_vector_temp_));
        if_sample_late_depth_stencil_write_needed.MakeEndIf();
      }
      if (color_targets_written) {
        color_write_depth_stencil_condition = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_fsi_sample_mask_,
                                  builder_->makeUintConstant((static_cast<u32>(1) << 4) - 1)),
            const_uint_0_);
      }
    } else {
      if (!FSIIsDepthStencilOff()) {
        FSIDepthStencilTest(msaa_samples,
                            fsi_pixel_potentially_killed || (color_targets_written & 0b1));
      }
      if (color_targets_written) {
        color_write_depth_stencil_condition = builder_->createBinOp(
            spv::OpINotEqual, type_bool, main_fsi_sample_mask_, const_uint_0_);
      }
    }

    if (interlock_zpd_counter_) {
      FSICountZpdSamples();
    }

    if (color_write_depth_stencil_condition != spv::NoResult) {
      block_fsi_if_after_depth_stencil = &builder_->makeNewBlock();
      block_fsi_if_after_depth_stencil_merge = &builder_->makeNewBlock();
      builder_->createSelectionMerge(block_fsi_if_after_depth_stencil_merge,
                                     spv::SelectionControlDontFlattenMask);
      builder_->createConditionalBranch(color_write_depth_stencil_condition,
                                        block_fsi_if_after_depth_stencil,
                                        block_fsi_if_after_depth_stencil_merge);
      builder_->setBuildPoint(block_fsi_if_after_depth_stencil);
    }
  }

  if (color_targets_written) {
    spv::Id fsi_color_targets_written = spv::NoResult;
    spv::Id fsi_const_int_1 = spv::NoResult;
    spv::Id fsi_const_edram_size_dwords = spv::NoResult;
    spv::Id fsi_samples_covered[4] = {};
    if (edram_fragment_shader_interlock_) {
      fsi_color_targets_written =
          builder_->createLoad(var_main_fsi_color_written_, spv::NoPrecision);
      fsi_const_int_1 = builder_->makeIntConstant(1);
      u32 tile_width = xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x_;
      u32 tile_height = xenos::kEDRAMTileHeightSamples * draw_resolution_scale_y_;
      fsi_const_edram_size_dwords =
          builder_->makeUintConstant(tile_width * tile_height * xenos::kEDRAMTileCount);
      for (u32 i = 0; i < FSISampleLoopCount(); ++i) {
        fsi_samples_covered[i] = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_fsi_sample_mask_,
                                  builder_->makeUintConstant(static_cast<u32>(1) << i)),
            const_uint_0_);
      }
    }
    u32 color_targets_remaining = color_targets_written;
    u32 color_target_index;
    while (rex::bit_scan_forward(color_targets_remaining, &color_target_index)) {
      color_targets_remaining &= ~(UINT32_C(1) << color_target_index);
      spv::Id color_variable = output_or_var_fragment_data_[color_target_index];
      spv::Id color_unbiased = builder_->createLoad(color_variable, spv::NoPrecision);

      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantColorExpBias));
      id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<i32>(color_target_index)));
      spv::Id color_exp_bias = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      spv::Id color;
      if (fixed16_remap_per_channel_ && !edram_fragment_shader_interlock_) {
        // The alpha has its own scale.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantColorAlphaExpBias));
        id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<i32>(color_target_index)));
        spv::Id alpha_exp_bias = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        id_vector_temp_.clear();
        id_vector_temp_.resize(3, color_exp_bias);
        id_vector_temp_.push_back(alpha_exp_bias);
        color = builder_->CreateNoContractionBinOp(
            spv::OpFMul, type_float4, color_unbiased,
            builder_->createCompositeConstruct(type_float4, id_vector_temp_));
      } else {
        color = builder_->CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float4,
                                                   color_unbiased, color_exp_bias);
      }

      if (edram_fragment_shader_interlock_) {
        spv::Id fsi_color_written = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint, fsi_color_targets_written,
                builder_->makeUintConstant(static_cast<u32>(1) << color_target_index)),
            const_uint_0_);
        SPIRVBuilder::IfBuilder if_fsi_color_written(
            fsi_color_written, spv::SelectionControlDontFlattenMask, *builder_, 2, 1);

        // Per render target uint2 arrays are passed as uint4 arrays for std140 element alignment.
        spv::Id rt_uint2_index_array =
            builder_->makeIntConstant(static_cast<int>(color_target_index >> 1));
        spv::Id rt_uint2_index_element[] = {
            builder_->makeIntConstant(static_cast<int>((color_target_index & 1) << 1)),
            builder_->makeIntConstant(static_cast<int>(((color_target_index & 1) << 1) + 1)),
        };

        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMRTKeepMask));
        id_vector_temp_.push_back(rt_uint2_index_array);
        id_vector_temp_.push_back(rt_uint2_index_element[0]);
        spv::Id rt_keep_mask[2];
        rt_keep_mask[0] = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        id_vector_temp_.back() = rt_uint2_index_element[1];
        rt_keep_mask[1] = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);

        spv::Id const_uint32_max = builder_->makeUintConstant(UINT32_MAX);
        spv::Id rt_write_mask_not_empty = builder_->createBinOp(
            spv::OpLogicalOr, type_bool,
            builder_->createBinOp(spv::OpINotEqual, type_bool, rt_keep_mask[0], const_uint32_max),
            builder_->createBinOp(spv::OpINotEqual, type_bool, rt_keep_mask[1], const_uint32_max));
        SPIRVBuilder::IfBuilder if_rt_write_mask_not_empty(
            rt_write_mask_not_empty, spv::SelectionControlDontFlattenMask, *builder_);

        spv::Id const_int_rt_index =
            builder_->makeIntConstant(static_cast<int>(color_target_index));

        const std::optional<xenos::ColorRenderTargetFormat> rt_baked_format =
            FSIBakedRTFormat(color_target_index);
        spv::Id rt_format_with_flags;
        if (rt_baked_format) {
          rt_format_with_flags = builder_->makeUintConstant(
              RenderTargetCache::AddPSIColorFormatFlags(*rt_baked_format));
        } else {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMRTFormatFlags));
          id_vector_temp_.push_back(const_int_rt_index);
          rt_format_with_flags = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
        }
        auto rt_has_format_flag = [&](u32 flag) -> spv::Id {
          if (rt_baked_format) {
            return builder_->makeBoolConstant(
                (RenderTargetCache::AddPSIColorFormatFlags(*rt_baked_format) & flag) != 0);
          }
          return builder_->createBinOp(
              spv::OpINotEqual, type_bool,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, rt_format_with_flags,
                                    builder_->makeUintConstant(flag)),
              const_uint_0_);
        };

        constexpr u32 kFixedPointFlags = RenderTargetCache::kPSIColorFormatFlagFixedPointColor |
                                         RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha;
        if (!rt_baked_format) {
          color =
              ReplaceNaNWithInfinity(color, color_unbiased, rt_has_format_flag(kFixedPointFlags));
        } else if (RenderTargetCache::AddPSIColorFormatFlags(*rt_baked_format) & kFixedPointFlags) {
          color = ReplaceNaNWithInfinity(color, color_unbiased, spv::NoResult);
        }

        spv::Id rt_is_64bpp = rt_has_format_flag(RenderTargetCache::kPSIColorFormatFlag64bpp);
        // Known at translation time for a baked format.
        std::optional<bool> rt_baked_64bpp;
        if (rt_baked_format) {
          rt_baked_64bpp = (RenderTargetCache::AddPSIColorFormatFlags(*rt_baked_format) &
                            RenderTargetCache::kPSIColorFormatFlag64bpp) != 0;
        }
        spv::Id rt_sample_offset_is_64bpp =
            rt_baked_64bpp && !*rt_baked_64bpp ? spv::NoResult : rt_is_64bpp;

        id_vector_temp_.clear();
        id_vector_temp_.push_back(
            builder_->makeIntConstant(kSystemConstantEDRAMRTBaseDwordsScaled));
        id_vector_temp_.push_back(const_int_rt_index);
        // EDRAM addresses wrap modulo the EDRAM size on the Xenos.
        spv::Id rt_sample_0_address = builder_->createUnaryOp(
            spv::OpBitcast, type_int,
            builder_->createBinOp(
                spv::OpUMod, type_uint,
                builder_->createBinOp(
                    spv::OpIAdd, type_uint,
                    builder_->createLoad(
                        builder_->createAccessChain(spv::StorageClassUniform,
                                                    uniform_system_constants_, id_vector_temp_),
                        spv::NoPrecision),
                    rt_baked_64bpp
                        ? (*rt_baked_64bpp ? main_fsi_offset_64bpp_ : main_fsi_offset_32bpp_)
                        : builder_->createTriOp(spv::OpSelect, type_uint, rt_is_64bpp,
                                                main_fsi_offset_64bpp_, main_fsi_offset_32bpp_)),
                fsi_const_edram_size_dwords));

        std::optional<SPIRVBuilder::IfBuilder> if_rt_blend_enabled;
        if (!FSIIsRTBlendingOff()) {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(
              builder_->makeIntConstant(kSystemConstantEDRAMRTBlendFactorsOps));
          id_vector_temp_.push_back(const_int_rt_index);
          spv::Id rt_blend_factors_equations = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);

          spv::Id rt_blend_enabled =
              builder_->createBinOp(spv::OpINotEqual, type_bool, rt_blend_factors_equations,
                                    builder_->makeUintConstant(draw_state::kBlendControlNoBlend));
          if_rt_blend_enabled.emplace(rt_blend_enabled, spv::SelectionControlDontFlattenMask,
                                      *builder_);
          // The FSIBlendsInFixed10 formats blend in 10-bit integers, the others in floats.
          const bool rt_baked_fixed10 = rt_baked_format && FSIBlendsInFixed10(*rt_baked_format);
          spv::Id rt_is_fixed10 = spv::NoResult;
          if (!rt_baked_format && interlock_fixed_point_blend_) {
            for (xenos::ColorRenderTargetFormat format :
                 {xenos::ColorRenderTargetFormat::k_8_8_8_8,
                  xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
                  xenos::ColorRenderTargetFormat::k_2_10_10_10,
                  xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10}) {
              spv::Id is_format = builder_->createBinOp(
                  spv::OpIEqual, type_bool, rt_format_with_flags,
                  builder_->makeUintConstant(RenderTargetCache::AddPSIColorFormatFlags(format)));
              rt_is_fixed10 =
                  rt_is_fixed10 != spv::NoResult
                      ? builder_->createBinOp(spv::OpLogicalOr, type_bool, rt_is_fixed10, is_format)
                      : is_format;
            }
          }
          spv::Id rt_color_is_fixed_point = spv::NoResult;
          spv::Id rt_alpha_is_fixed_point = spv::NoResult;
          spv::Id rt_clamp_color_min = spv::NoResult;
          spv::Id rt_clamp_alpha_min = spv::NoResult;
          spv::Id rt_clamp_color_max = spv::NoResult;
          spv::Id rt_clamp_alpha_max = spv::NoResult;
          if (!rt_baked_fixed10) {
            rt_color_is_fixed_point =
                rt_has_format_flag(RenderTargetCache::kPSIColorFormatFlagFixedPointColor);
            rt_alpha_is_fixed_point =
                rt_has_format_flag(RenderTargetCache::kPSIColorFormatFlagFixedPointAlpha);
            id_vector_temp_.clear();
            id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMRTClamp));
            id_vector_temp_.push_back(const_int_rt_index);
            spv::Id rt_clamp = builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                            id_vector_temp_),
                spv::NoPrecision);
            rt_clamp_color_min = builder_->smearScalar(
                spv::NoPrecision, builder_->createCompositeExtract(rt_clamp, type_float, 0),
                type_float3);
            rt_clamp_alpha_min = builder_->createCompositeExtract(rt_clamp, type_float, 1);
            rt_clamp_color_max = builder_->smearScalar(
                spv::NoPrecision, builder_->createCompositeExtract(rt_clamp, type_float, 2),
                type_float3);
            rt_clamp_alpha_max = builder_->createCompositeExtract(rt_clamp, type_float, 3);
          }

          spv::Id blend_factor_width = builder_->makeUintConstant(5);
          spv::Id blend_equation_width = builder_->makeUintConstant(3);
          spv::Id rt_color_source_factor =
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, rt_blend_factors_equations,
                                    const_uint_0_, blend_factor_width);
          spv::Id rt_color_equation =
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, rt_blend_factors_equations,
                                    blend_factor_width, blend_equation_width);
          spv::Id rt_color_dest_factor =
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, rt_blend_factors_equations,
                                    builder_->makeUintConstant(8), blend_factor_width);
          spv::Id rt_alpha_source_factor =
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, rt_blend_factors_equations,
                                    builder_->makeUintConstant(16), blend_factor_width);
          spv::Id rt_alpha_equation =
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, rt_blend_factors_equations,
                                    builder_->makeUintConstant(21), blend_equation_width);
          spv::Id rt_alpha_dest_factor =
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, rt_blend_factors_equations,
                                    builder_->makeUintConstant(24), blend_factor_width);

          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMBlendConstant));
          spv::Id blend_constant_unclamped = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
          spv::Id blend_constant_color_clamped = spv::NoResult;
          spv::Id blend_constant_alpha_clamped = spv::NoResult;
          spv::Id source_color_clamped = spv::NoResult;
          spv::Id source_alpha_clamped = spv::NoResult;
          if (!rt_baked_fixed10) {
            uint_vector_temp_.clear();
            uint_vector_temp_.push_back(0);
            uint_vector_temp_.push_back(1);
            uint_vector_temp_.push_back(2);
            spv::Id blend_constant_color_unclamped = builder_->createRvalueSwizzle(
                spv::NoPrecision, type_float3, blend_constant_unclamped, uint_vector_temp_);
            blend_constant_color_clamped = FSIFlushNaNAndClampForBlending(
                blend_constant_color_unclamped, rt_color_is_fixed_point, rt_clamp_color_min,
                rt_clamp_color_max);
            blend_constant_alpha_clamped = FSIFlushNaNAndClampForBlending(
                builder_->createCompositeExtract(blend_constant_unclamped, type_float, 3),
                rt_alpha_is_fixed_point, rt_clamp_alpha_min, rt_clamp_alpha_max);

            uint_vector_temp_.clear();
            uint_vector_temp_.push_back(0);
            uint_vector_temp_.push_back(1);
            uint_vector_temp_.push_back(2);
            spv::Id source_color_unclamped = builder_->createRvalueSwizzle(
                spv::NoPrecision, type_float3, color, uint_vector_temp_);
            source_color_clamped =
                FSIFlushNaNAndClampForBlending(source_color_unclamped, rt_color_is_fixed_point,
                                               rt_clamp_color_min, rt_clamp_color_max);
            source_alpha_clamped = FSIFlushNaNAndClampForBlending(
                builder_->createCompositeExtract(color, type_float, 3), rt_alpha_is_fixed_point,
                rt_clamp_alpha_min, rt_clamp_alpha_max);
          }

          // The 10-bit source and constant, the same for every sample.
          spv::Id source_fixed10 = spv::NoResult;
          spv::Id constant_fixed10 = spv::NoResult;
          if (rt_baked_fixed10) {
            source_fixed10 = FSISourceToFixed10(color, *rt_baked_format);
            constant_fixed10 = FSIFloatToUnorm(blend_constant_unclamped, 10);
          } else if (rt_is_fixed10 != spv::NoResult) {
            SPIRVBuilder::IfBuilder if_fixed10(rt_is_fixed10, spv::SelectionControlDontFlattenMask,
                                               *builder_);
            spv::Id source_fixed10_converted = FSIFixed10FormatSwitch(
                rt_format_with_flags, type_uint4, [&](xenos::ColorRenderTargetFormat format) {
                  return FSISourceToFixed10(color, format);
                });
            spv::Id constant_fixed10_converted = FSIFloatToUnorm(blend_constant_unclamped, 10);
            if_fixed10.MakeEndIf();
            source_fixed10 = if_fixed10.CreateMergePhi(source_fixed10_converted, const_uint4_0_);
            constant_fixed10 =
                if_fixed10.CreateMergePhi(constant_fixed10_converted, const_uint4_0_);
          }

          std::array<spv::Id, 2> rt_replace_mask;
          for (u32 i = 0; i < 2; ++i) {
            rt_replace_mask[i] = builder_->createUnaryOp(spv::OpNot, type_uint, rt_keep_mask[i]);
          }

          for (u32 i = 0; i < FSISampleLoopCount(); ++i) {
            SPIRVBuilder::IfBuilder if_sample_covered(
                fsi_samples_covered[i], spv::SelectionControlDontFlattenMask, *builder_);

            spv::Id rt_sample_address =
                FSIAddSampleOffset(rt_sample_0_address, i, rt_sample_offset_is_64bpp);
            id_vector_temp_.clear();
            id_vector_temp_.push_back(const_int_0_);
            id_vector_temp_.push_back(rt_sample_address);
            spv::Id rt_access_chain_0 = builder_->createAccessChain(
                features_.spirv_version >= spv::Spv_1_3 ? spv::StorageClassStorageBuffer
                                                        : spv::StorageClassUniform,
                buffer_edram_, id_vector_temp_);
            id_vector_temp_.back() =
                builder_->createBinOp(spv::OpIAdd, type_int, rt_sample_address, fsi_const_int_1);
            spv::Id rt_access_chain_1 = builder_->createAccessChain(
                features_.spirv_version >= spv::Spv_1_3 ? spv::StorageClassStorageBuffer
                                                        : spv::StorageClassUniform,
                buffer_edram_, id_vector_temp_);

            std::array<spv::Id, 2> dest_packed;
            dest_packed[0] = builder_->createLoad(rt_access_chain_0, spv::NoPrecision);
            if (rt_baked_64bpp) {
              dest_packed[1] = *rt_baked_64bpp
                                   ? builder_->createLoad(rt_access_chain_1, spv::NoPrecision)
                                   : const_uint_0_;
            } else {
              SPIRVBuilder::IfBuilder if_64bpp(rt_is_64bpp, spv::SelectionControlDontFlattenMask,
                                               *builder_);
              spv::Id dest_packed_64bpp_high =
                  builder_->createLoad(rt_access_chain_1, spv::NoPrecision);
              if_64bpp.MakeEndIf();
              dest_packed[1] = if_64bpp.CreateMergePhi(dest_packed_64bpp_high, const_uint_0_);
            }
            std::array<spv::Id, 2> result_packed;
            if (rt_baked_fixed10) {
              result_packed[0] = FSIPackFixed10(
                  FSIBlendFixed10(source_fixed10,
                                  FSIUnpackToFixed10(dest_packed[0], *rt_baked_format),
                                  constant_fixed10, rt_color_equation, rt_color_source_factor,
                                  rt_color_dest_factor, rt_alpha_equation, rt_alpha_source_factor,
                                  rt_alpha_dest_factor),
                  *rt_baked_format);
              result_packed[1] = const_uint_0_;
            } else {
              std::optional<SPIRVBuilder::IfBuilder> if_fixed10;
              spv::Id result_fixed10_packed = spv::NoResult;
              if (rt_is_fixed10 != spv::NoResult) {
                if_fixed10.emplace(rt_is_fixed10, spv::SelectionControlDontFlattenMask, *builder_);
                spv::Id dest_fixed10 = FSIFixed10FormatSwitch(
                    rt_format_with_flags, type_uint4, [&](xenos::ColorRenderTargetFormat format) {
                      return FSIUnpackToFixed10(dest_packed[0], format);
                    });
                spv::Id result_fixed10 = FSIBlendFixed10(
                    source_fixed10, dest_fixed10, constant_fixed10, rt_color_equation,
                    rt_color_source_factor, rt_color_dest_factor, rt_alpha_equation,
                    rt_alpha_source_factor, rt_alpha_dest_factor);
                result_fixed10_packed = FSIFixed10FormatSwitch(
                    rt_format_with_flags, type_uint, [&](xenos::ColorRenderTargetFormat format) {
                      return FSIPackFixed10(result_fixed10, format);
                    });
                if_fixed10->MakeBeginElse();
              }
              std::array<spv::Id, 4> dest_unpacked =
                  FSIUnpackColor(dest_packed, rt_format_with_flags, rt_baked_format);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(dest_unpacked[0]);
              id_vector_temp_.push_back(dest_unpacked[1]);
              id_vector_temp_.push_back(dest_unpacked[2]);
              spv::Id dest_color = builder_->createCompositeConstruct(type_float3, id_vector_temp_);

              spv::Id result_color = FSIBlendColorOrAlphaWithUnclampedResult(
                  rt_color_is_fixed_point, rt_clamp_color_min, rt_clamp_color_max,
                  source_color_clamped, source_alpha_clamped, dest_color, dest_unpacked[3],
                  blend_constant_color_clamped, blend_constant_alpha_clamped, rt_color_equation,
                  rt_color_source_factor, rt_color_dest_factor);
              spv::Id result_alpha = FSIBlendColorOrAlphaWithUnclampedResult(
                  rt_alpha_is_fixed_point, rt_clamp_alpha_min, rt_clamp_alpha_max, spv::NoResult,
                  source_alpha_clamped, spv::NoResult, dest_unpacked[3], spv::NoResult,
                  blend_constant_alpha_clamped, rt_alpha_equation, rt_alpha_source_factor,
                  rt_alpha_dest_factor);

              // Vectors can be concatenated by createCompositeConstruct despite its assertion.
              spv::Id result_float4;
              {
                std::unique_ptr<spv::Instruction> result_composite_construct_op =
                    std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float4,
                                                       spv::OpCompositeConstruct);
                result_composite_construct_op->addIdOperand(result_color);
                result_composite_construct_op->addIdOperand(result_alpha);
                result_float4 = result_composite_construct_op->getResultId();
                builder_->getBuildPoint()->addInstruction(std::move(result_composite_construct_op));
              }
              result_packed =
                  FSIClampAndPackColor(result_float4, rt_format_with_flags, rt_baked_format);
              if (if_fixed10) {
                if_fixed10->MakeEndIf();
                result_packed[0] =
                    if_fixed10->CreateMergePhi(result_fixed10_packed, result_packed[0]);
                result_packed[1] = if_fixed10->CreateMergePhi(const_uint_0_, result_packed[1]);
              }
            }
            builder_->createStore(
                builder_->createBinOp(spv::OpBitwiseOr, type_uint,
                                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint,
                                                            dest_packed[0], rt_keep_mask[0]),
                                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint,
                                                            result_packed[0], rt_replace_mask[0])),
                rt_access_chain_0);
            auto store_high = [&]() {
              builder_->createStore(
                  builder_->createBinOp(
                      spv::OpBitwiseOr, type_uint,
                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, dest_packed[1],
                                            rt_keep_mask[1]),
                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, result_packed[1],
                                            rt_replace_mask[1])),
                  rt_access_chain_1);
            };
            if (rt_baked_64bpp) {
              if (*rt_baked_64bpp) {
                store_high();
              }
            } else {
              SPIRVBuilder::IfBuilder if_64bpp(rt_is_64bpp, spv::SelectionControlDontFlattenMask,
                                               *builder_);
              store_high();
              if_64bpp.MakeEndIf();
            }

            if_sample_covered.MakeEndIf();
          }
          if_rt_blend_enabled->MakeBeginElse();
        }
        {
          std::array<spv::Id, 2> color_packed =
              FSIClampAndPackColor(color, rt_format_with_flags, rt_baked_format);

          spv::Id rt_keep_mask_not_empty = builder_->createBinOp(
              spv::OpLogicalOr, type_bool,
              builder_->createBinOp(spv::OpINotEqual, type_bool, rt_keep_mask[0], const_uint_0_),
              builder_->createBinOp(spv::OpINotEqual, type_bool, rt_keep_mask[1], const_uint_0_));

          SPIRVBuilder::IfBuilder if_rt_keep_mask_not_empty(
              rt_keep_mask_not_empty, spv::SelectionControlDontFlattenMask, *builder_);
          {
            std::array<spv::Id, 2> color_packed_masked;
            for (u32 i = 0; i < 2; ++i) {
              color_packed_masked[i] = builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint, color_packed[i],
                  builder_->createUnaryOp(spv::OpNot, type_uint, rt_keep_mask[i]));
            }
            for (u32 i = 0; i < FSISampleLoopCount(); ++i) {
              SPIRVBuilder::IfBuilder if_sample_covered(
                  fsi_samples_covered[i], spv::SelectionControlDontFlattenMask, *builder_);
              spv::Id rt_sample_address =
                  FSIAddSampleOffset(rt_sample_0_address, i, rt_sample_offset_is_64bpp);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(const_int_0_);
              id_vector_temp_.push_back(rt_sample_address);
              spv::Id rt_access_chain_0 = builder_->createAccessChain(
                  features_.spirv_version >= spv::Spv_1_3 ? spv::StorageClassStorageBuffer
                                                          : spv::StorageClassUniform,
                  buffer_edram_, id_vector_temp_);
              builder_->createStore(
                  builder_->createBinOp(
                      spv::OpBitwiseOr, type_uint,
                      builder_->createBinOp(
                          spv::OpBitwiseAnd, type_uint,
                          builder_->createLoad(rt_access_chain_0, spv::NoPrecision),
                          rt_keep_mask[0]),
                      color_packed_masked[0]),
                  rt_access_chain_0);
              auto store_high = [&]() {
                id_vector_temp_.back() = builder_->createBinOp(spv::OpIAdd, type_int,
                                                               rt_sample_address, fsi_const_int_1);
                spv::Id rt_access_chain_1 = builder_->createAccessChain(
                    features_.spirv_version >= spv::Spv_1_3 ? spv::StorageClassStorageBuffer
                                                            : spv::StorageClassUniform,
                    buffer_edram_, id_vector_temp_);
                builder_->createStore(
                    builder_->createBinOp(
                        spv::OpBitwiseOr, type_uint,
                        builder_->createBinOp(
                            spv::OpBitwiseAnd, type_uint,
                            builder_->createLoad(rt_access_chain_1, spv::NoPrecision),
                            rt_keep_mask[1]),
                        color_packed_masked[1]),
                    rt_access_chain_1);
              };
              if (rt_baked_64bpp) {
                if (*rt_baked_64bpp) {
                  store_high();
                }
              } else {
                SPIRVBuilder::IfBuilder if_64bpp(rt_is_64bpp, spv::SelectionControlDontFlattenMask,
                                                 *builder_);
                store_high();
                if_64bpp.MakeEndIf();
              }
              if_sample_covered.MakeEndIf();
            }
          }
          if_rt_keep_mask_not_empty.MakeBeginElse();
          {
            for (u32 i = 0; i < FSISampleLoopCount(); ++i) {
              SPIRVBuilder::IfBuilder if_sample_covered(
                  fsi_samples_covered[i], spv::SelectionControlDontFlattenMask, *builder_);
              spv::Id rt_sample_address =
                  FSIAddSampleOffset(rt_sample_0_address, i, rt_sample_offset_is_64bpp);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(const_int_0_);
              id_vector_temp_.push_back(rt_sample_address);
              builder_->createStore(color_packed[0], builder_->createAccessChain(
                                                         features_.spirv_version >= spv::Spv_1_3
                                                             ? spv::StorageClassStorageBuffer
                                                             : spv::StorageClassUniform,
                                                         buffer_edram_, id_vector_temp_));
              auto store_high = [&]() {
                id_vector_temp_.back() = builder_->createBinOp(
                    spv::OpIAdd, type_int, id_vector_temp_.back(), fsi_const_int_1);
                builder_->createStore(color_packed[1], builder_->createAccessChain(
                                                           features_.spirv_version >= spv::Spv_1_3
                                                               ? spv::StorageClassStorageBuffer
                                                               : spv::StorageClassUniform,
                                                           buffer_edram_, id_vector_temp_));
              };
              if (rt_baked_64bpp) {
                if (*rt_baked_64bpp) {
                  store_high();
                }
              } else {
                SPIRVBuilder::IfBuilder if_64bpp(rt_is_64bpp, spv::SelectionControlDontFlattenMask,
                                                 *builder_);
                store_high();
                if_64bpp.MakeEndIf();
              }
              if_sample_covered.MakeEndIf();
            }
          }
          if_rt_keep_mask_not_empty.MakeEndIf();
        }
        if (if_rt_blend_enabled) {
          if_rt_blend_enabled->MakeEndIf();
        }

        if_rt_write_mask_not_empty.MakeEndIf();
        if_fsi_color_written.MakeEndIf();
      } else {
        if (host_render_target_exact_color_) {
          color = ConvertHostRenderTargetColor(color, color_unbiased, color_exp_bias,
                                               color_target_index);
        }
        uint_vector_temp_.clear();
        uint_vector_temp_.push_back(0);
        uint_vector_temp_.push_back(1);
        uint_vector_temp_.push_back(2);
        spv::Id color_rgb =
            builder_->createRvalueSwizzle(spv::NoPrecision, type_float3, color, uint_vector_temp_);
        spv::Id is_gamma = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                builder_->makeUintConstant(kSysFlagConvertColor0ToGamma << color_target_index)),
            const_uint_0_);
        SPIRVBuilder::IfBuilder if_gamma(is_gamma, spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id color_rgb_gamma = LinearToPWLGamma(color_rgb, false);
        if_gamma.MakeEndIf();
        color_rgb = if_gamma.CreateMergePhi(color_rgb_gamma, color_rgb);
        {
          std::unique_ptr<spv::Instruction> color_rgba_shuffle_op =
              std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float4,
                                                 spv::OpVectorShuffle);
          color_rgba_shuffle_op->addIdOperand(color_rgb);
          color_rgba_shuffle_op->addIdOperand(color);
          color_rgba_shuffle_op->addImmediateOperand(0);
          color_rgba_shuffle_op->addImmediateOperand(1);
          color_rgba_shuffle_op->addImmediateOperand(2);
          color_rgba_shuffle_op->addImmediateOperand(3 + 3);
          color = color_rgba_shuffle_op->getResultId();
          builder_->getBuildPoint()->addInstruction(std::move(color_rgba_shuffle_op));
        }

        if (color_target_index == 0 && output_fragment_data_rt0_blend_source_ != spv::NoResult) {
          // The blend factors take the source without the 16-bit fixed remap in the exponent bias.
          spv::Id remap_undo =
              builder_->makeFloatConstant(fixed16::GetHostRemapUndo(fixed16_s5_10_));
          spv::Id blend_source;
          if (fixed16_remap_per_channel_) {
            // Only needed with the color remapped, while the alpha may not be.
            blend_source = builder_->CreateNoContractionBinOp(
                spv::OpVectorTimesScalar, type_float4, color_unbiased,
                builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, color_exp_bias,
                                                   remap_undo));
          } else {
            blend_source = builder_->CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float4,
                                                              color, remap_undo);
          }
          builder_->createStore(blend_source, output_fragment_data_rt0_blend_source_);
        }

        const Modification::PixelShaderModification pixel_modification =
            GetSPIRVShaderModification().pixel;
        const bool premultiply_color =
            (pixel_modification.premultiply_color_by_source_alpha >> color_target_index) & 1;
        const bool premultiply_alpha =
            (pixel_modification.premultiply_alpha_by_source_alpha >> color_target_index) & 1;
        if (premultiply_color || premultiply_alpha) {
          spv::Id source_alpha = builder_->createCompositeExtract(color, type_float, 3);
          if ((pixel_modification.premultiply_source_alpha_fixed16_scaled >> color_target_index) &
              1) {
            // The guest factor is the alpha before the 16-bit fixed remap.
            source_alpha = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float, source_alpha,
                builder_->makeFloatConstant(fixed16::GetHostRemapUndo(fixed16_s5_10_)));
          }
          if (premultiply_color) {
            color = builder_->createCompositeInsert(
                builder_->CreateNoContractionBinOp(
                    spv::OpFMul, type_float, builder_->createCompositeExtract(color, type_float, 0),
                    source_alpha),
                color, type_float4, 0);
            color = builder_->createCompositeInsert(
                builder_->CreateNoContractionBinOp(
                    spv::OpFMul, type_float, builder_->createCompositeExtract(color, type_float, 1),
                    source_alpha),
                color, type_float4, 1);
            color = builder_->createCompositeInsert(
                builder_->CreateNoContractionBinOp(
                    spv::OpFMul, type_float, builder_->createCompositeExtract(color, type_float, 2),
                    source_alpha),
                color, type_float4, 2);
          }
          if (premultiply_alpha) {
            color = builder_->createCompositeInsert(
                builder_->CreateNoContractionBinOp(
                    spv::OpFMul, type_float, builder_->createCompositeExtract(color, type_float, 3),
                    source_alpha),
                color, type_float4, 3);
          }
        }

        if (float16_render_target_bits_) {
          // A 16-bit float target drawn through its 16-bit unorm view takes the float16 bits
          // divided by 65535, which the view stores exactly.
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantColorFloat16Bits));
          spv::Id is_float16_bits = builder_->createBinOp(
              spv::OpINotEqual, type_bool,
              builder_->createBinOp(
                  spv::OpBitwiseAnd, type_uint,
                  builder_->createLoad(
                      builder_->createAccessChain(spv::StorageClassUniform,
                                                  uniform_system_constants_, id_vector_temp_),
                      spv::NoPrecision),
                  builder_->makeUintConstant(UINT32_C(1) << color_target_index)),
              const_uint_0_);
          SPIRVBuilder::IfBuilder if_float16_bits(is_float16_bits,
                                                  spv::SelectionControlDontFlattenMask, *builder_);
          spv::Id color_float16_bits;
          {
            const std::array<spv::Id, 2> packed = PackColorFloat16(color);
            spv::Id const_uint_16 = builder_->makeUintConstant(16);
            id_vector_temp_.clear();
            for (u32 i = 0; i < 2; ++i) {
              id_vector_temp_.push_back(builder_->createTriOp(
                  spv::OpBitFieldUExtract, type_uint, packed[i], const_uint_0_, const_uint_16));
              id_vector_temp_.push_back(builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                                              packed[i], const_uint_16));
            }
            spv::Id bits = builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
            id_vector_temp_.clear();
            id_vector_temp_.resize(4, builder_->makeFloatConstant(float16_bits::kUnorm16Scale));
            color_float16_bits = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float4,
                builder_->createUnaryOp(spv::OpConvertUToF, type_float4, bits),
                builder_->makeCompositeConstant(type_float4, id_vector_temp_));
          }
          if_float16_bits.MakeEndIf();
          color = if_float16_bits.CreateMergePhi(color_float16_bits, color);
        }

        builder_->createStore(color, color_variable);
      }
    }
  }

  if (!edram_fragment_shader_interlock_ && output_fragment_depth_ != spv::NoResult) {
    Modification::DepthStencilMode depth_stencil_mode =
        GetSPIRVShaderModification().pixel.depth_stencil_mode;
    if (depth_stencil_mode == Modification::DepthStencilMode::kFloat24Truncating ||
        depth_stencil_mode == Modification::DepthStencilMode::kFloat24Rounding) {
      spv::Id depth;
      if (GetCurrentShader().IsDepthWritten()) {
        depth = builder_->createLoad(output_fragment_depth_, spv::NoPrecision);
      } else {
        REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(2));
        depth = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                        id_vector_temp_),
            spv::NoPrecision);
        if (IsSampleRate()) {
          REX_ASSERT(input_sample_id_ != spv::NoResult);
          builder_->createLoad(input_sample_id_, spv::NoPrecision);
        }
        depth = builder_->CreateTriBuiltinCall(
            type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
            builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, depth,
                                               builder_->makeFloatConstant(2.0f)),
            const_float_0, const_float_1);
      }
      spv::Id depth_float24 = SPIRVShaderTranslator::PreClampedDepthTo20e4(
          *builder_, depth, depth_stencil_mode == Modification::DepthStencilMode::kFloat24Rounding,
          false, ext_inst_glsl_std_450_);
      depth = SPIRVShaderTranslator::Depth20e4To32(*builder_, depth_float24, 0, true, false,
                                                   ext_inst_glsl_std_450_);
      builder_->createStore(depth, output_fragment_depth_);
    } else if (GetCurrentShader().IsDepthWritten()) {
      // Float24 oDepth is scaled 0...1 to host 0...0.5, viewport scaling skips oDepth.
      spv::Id depth = builder_->createLoad(output_fragment_depth_, spv::NoPrecision);
      spv::Id depth_is_float24 = builder_->createBinOp(
          spv::OpINotEqual, type_bool,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                                builder_->makeUintConstant(kSysFlagDepthFloat24)),
          const_uint_0_);
      builder_->createStore(builder_->createTriOp(spv::OpSelect, type_float, depth_is_float24,
                                                  builder_->CreateNoContractionBinOp(
                                                      spv::OpFMul, type_float, depth,
                                                      builder_->makeFloatConstant(0.5f)),
                                                  depth),
                            output_fragment_depth_);
    }
  }

  if (edram_fragment_shader_interlock_) {
    if (block_fsi_if_after_depth_stencil_merge) {
      builder_->createBranch(block_fsi_if_after_depth_stencil_merge);
      builder_->setBuildPoint(block_fsi_if_after_depth_stencil_merge);
    }

    if (block_fsi_if_after_kill_merge) {
      builder_->createBranch(block_fsi_if_after_kill_merge);
      builder_->setBuildPoint(block_fsi_if_after_kill_merge);
    }

    if (FSIIsDepthStencilEarly()) {
      builder_->createBranch(main_fsi_early_depth_stencil_execute_quad_merge_);
      builder_->setBuildPoint(main_fsi_early_depth_stencil_execute_quad_merge_);
    }

    builder_->createNoResultOp(spv::OpEndInvocationInterlockEXT);
    if (interlock_zpd_counter_) {
      FSIAddZpdSamples();
    }
  }
}

void SPIRVShaderTranslator::SetInterlockPixelModification(
    Modification& modification,
    const draw_state::InterlockPixelShaderSpecialization& specialization) {
  modification.pixel_interlock.depth_stencil_off =
      static_cast<u32>(specialization.depth_stencil_disabled);
  modification.pixel_interlock.msaa_samples =
      EncodeInterlockMSAASamples(specialization.msaa_samples);
  modification.pixel_interlock.no_rt_blending = static_cast<u32>(specialization.no_blend);
  const auto& formats = specialization.color_formats;
  modification.pixel_interlock.rt_formats_baked =
      static_cast<u32>(formats[0] || formats[1] || formats[2] || formats[3]);
  modification.pixel_interlock.rt0_format =
      std::to_underlying(formats[0].value_or(xenos::ColorRenderTargetFormat::k_8_8_8_8));
  modification.pixel_interlock.rt1_format =
      std::to_underlying(formats[1].value_or(xenos::ColorRenderTargetFormat::k_8_8_8_8));
  modification.pixel_interlock.rt2_format =
      std::to_underlying(formats[2].value_or(xenos::ColorRenderTargetFormat::k_8_8_8_8));
  modification.pixel_interlock.rt3_format =
      std::to_underlying(formats[3].value_or(xenos::ColorRenderTargetFormat::k_8_8_8_8));
}

spv::Id SPIRVShaderTranslator::LoadMSAASamplesFromFlags() {
  return builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, main_system_constant_flags_,
                               builder_->makeUintConstant(kSysFlagMSAASamplesShift),
                               builder_->makeUintConstant(2));
}

spv::Id SPIRVShaderTranslator::AlphaTest(spv::Id function, spv::Id alpha, spv::Id reference) {
  const spv::Id const_magnitude_mask = builder_->makeUintConstant(0x7FFFFFFF);
  const spv::Id const_less = builder_->makeUintConstant(0b001);
  const spv::Id const_equal = builder_->makeUintConstant(0b010);
  const spv::Id const_greater = builder_->makeUintConstant(0b100);
  std::array<spv::Id, 2> bits;
  std::array<spv::Id, 2> magnitude;
  for (u32 i = 0; i < 2; ++i) {
    bits[i] = builder_->createUnaryOp(spv::OpBitcast, type_uint, i ? reference : alpha);
    magnitude[i] =
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint, bits[i], const_magnitude_mask);
  }
  const spv::Id ordered = builder_->createBinOp(
      spv::OpULessThanEqual, type_bool,
      builder_->CreateBinBuiltinCall(type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
                                     magnitude[0], magnitude[1]),
      builder_->makeUintConstant(0x7F800000));
  const spv::Id equal = builder_->createBinOp(
      spv::OpLogicalOr, type_bool,
      builder_->createBinOp(spv::OpIEqual, type_bool, bits[0], bits[1]),
      builder_->createBinOp(
          spv::OpIEqual, type_bool,
          builder_->createBinOp(spv::OpBitwiseOr, type_uint, magnitude[0], magnitude[1]),
          const_uint_0_));
  const spv::Id less = builder_->createBinOp(
      spv::OpLogicalOr, type_bool,
      builder_->createBinOp(spv::OpSLessThan, type_bool, bits[0], bits[1]),
      builder_->createBinOp(spv::OpSLessThan, type_bool,
                            builder_->createBinOp(spv::OpBitwiseAnd, type_uint, bits[0], bits[1]),
                            const_uint_0_));
  const spv::Id relation = builder_->createTriOp(
      spv::OpSelect, type_uint, equal, const_equal,
      builder_->createTriOp(spv::OpSelect, type_uint, less, const_less, const_greater));
  return builder_->createTriOp(
      spv::OpSelect, type_bool, ordered,
      builder_->createBinOp(spv::OpINotEqual, type_bool,
                            builder_->createBinOp(spv::OpBitwiseAnd, type_uint, function, relation),
                            const_uint_0_),
      builder_->createBinOp(
          spv::OpIEqual, type_bool, function,
          builder_->makeUintConstant(std::to_underlying(xenos::CompareFunction::kNotEqual))));
}

void SPIRVShaderTranslator::FSILoadSampleMask(spv::Id msaa_samples) {
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id const_uint_2 = builder_->makeUintConstant(2);

  REX_ASSERT(input_sample_mask_ != spv::NoResult);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  spv::Id input_sample_mask_value = builder_->createUnaryOp(
      spv::OpBitcast, type_uint,
      builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassInput, input_sample_mask_, id_vector_temp_),
          spv::NoPrecision));

  auto sample_mask_2x = [&]() -> spv::Id {
    if (native_2x_msaa_no_attachments_) {
      return builder_->createBinOp(
          spv::OpShiftRightLogical, type_uint,
          builder_->createUnaryOp(spv::OpBitReverse, type_uint, input_sample_mask_value),
          builder_->makeUintConstant(32 - 2));
    }
    return builder_->CreateQuadOp(
        spv::OpBitFieldInsert, type_uint, input_sample_mask_value,
        builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, input_sample_mask_value,
                              builder_->makeUintConstant(3), const_uint_1),
        const_uint_1, builder_->makeUintConstant(32 - 1));
  };
  auto sample_mask_4x = [&]() -> spv::Id {
    return builder_->CreateQuadOp(
        spv::OpBitFieldInsert, type_uint, input_sample_mask_value,
        builder_->createBinOp(
            spv::OpShiftRightLogical, type_uint,
            builder_->createUnaryOp(spv::OpBitReverse, type_uint, input_sample_mask_value),
            builder_->makeUintConstant(32 - 1 - 2)),
        const_uint_1, const_uint_2);
  };

  if (std::optional<xenos::MSAASamples> baked_msaa_samples = FSIBakedMSAASamples()) {
    switch (*baked_msaa_samples) {
      case xenos::MSAASamples::k1X:
        main_fsi_sample_mask_ = input_sample_mask_value;
        break;
      case xenos::MSAASamples::k2X:
        main_fsi_sample_mask_ = sample_mask_2x();
        break;
      default:
        main_fsi_sample_mask_ = sample_mask_4x();
        break;
    }
    return;
  }

  spv::Block& block_msaa_head = *builder_->getBuildPoint();
  spv::Block& block_msaa_1x = builder_->makeNewBlock();
  spv::Block& block_msaa_2x = builder_->makeNewBlock();
  spv::Block& block_msaa_4x = builder_->makeNewBlock();
  spv::Block& block_msaa_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_msaa_merge, spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> msaa_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    msaa_switch_op->addIdOperand(msaa_samples);
    msaa_switch_op->addIdOperand(block_msaa_1x.getId());
    msaa_switch_op->addImmediateOperand(static_cast<i32>(xenos::MSAASamples::k2X));
    msaa_switch_op->addIdOperand(block_msaa_2x.getId());
    msaa_switch_op->addImmediateOperand(static_cast<i32>(xenos::MSAASamples::k4X));
    msaa_switch_op->addIdOperand(block_msaa_4x.getId());
    builder_->getBuildPoint()->addInstruction(std::move(msaa_switch_op));
  }
  block_msaa_1x.addPredecessor(&block_msaa_head);
  block_msaa_2x.addPredecessor(&block_msaa_head);
  block_msaa_4x.addPredecessor(&block_msaa_head);

  builder_->setBuildPoint(&block_msaa_1x);
  builder_->createBranch(&block_msaa_merge);

  builder_->setBuildPoint(&block_msaa_2x);
  spv::Id msaa_2x_sample_mask = sample_mask_2x();
  builder_->createBranch(&block_msaa_merge);

  builder_->setBuildPoint(&block_msaa_4x);
  spv::Id msaa_4x_sample_mask = sample_mask_4x();
  builder_->createBranch(&block_msaa_merge);

  builder_->setBuildPoint(&block_msaa_merge);
  id_vector_temp_.clear();
  id_vector_temp_.reserve(size_t{2} * 3);
  id_vector_temp_.push_back(input_sample_mask_value);
  id_vector_temp_.push_back(block_msaa_1x.getId());
  id_vector_temp_.push_back(msaa_2x_sample_mask);
  id_vector_temp_.push_back(block_msaa_2x.getId());
  id_vector_temp_.push_back(msaa_4x_sample_mask);
  id_vector_temp_.push_back(block_msaa_4x.getId());
  main_fsi_sample_mask_ = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
}

void SPIRVShaderTranslator::FSILoadEDRAMOffsets(spv::Id msaa_samples) {
  REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
  std::optional<xenos::MSAASamples> baked_msaa_samples = FSIBakedMSAASamples();
  spv::Id axes_have_two_msaa_samples[2];
  spv::Id sample_coordinates[2];
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  for (u32 i = 0; i < 2; ++i) {
    xenos::MSAASamples two_samples_min = i ? xenos::MSAASamples::k2X : xenos::MSAASamples::k4X;
    spv::Id axis_has_two_msaa_samples =
        baked_msaa_samples ? builder_->makeBoolConstant(*baked_msaa_samples >= two_samples_min)
                           : builder_->createBinOp(
                                 spv::OpUGreaterThanEqual, type_bool, msaa_samples,
                                 builder_->makeUintConstant(std::to_underlying(two_samples_min)));
    axes_have_two_msaa_samples[i] = axis_has_two_msaa_samples;
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<i32>(i)));
    sample_coordinates[i] = builder_->createBinOp(
        spv::OpShiftLeftLogical, type_uint,
        builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint,
            builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                            id_vector_temp_),
                spv::NoPrecision)),
        builder_->createTriOp(spv::OpSelect, type_uint, axis_has_two_msaa_samples, const_uint_1,
                              const_uint_0_));
  }

  u32 tile_width = xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x_;
  spv::Id const_tile_half_width = builder_->makeUintConstant(tile_width >> 1);
  u32 tile_height = xenos::kEDRAMTileHeightSamples * draw_resolution_scale_y_;
  spv::Id const_tile_height = builder_->makeUintConstant(tile_height);
  spv::Id tile_half_index[2], tile_half_sample_coordinates[2];
  for (u32 i = 0; i < 2; ++i) {
    spv::Id sample_x_or_y = sample_coordinates[i];
    spv::Id tile_half_width_or_height = i ? const_tile_height : const_tile_half_width;
    tile_half_index[i] =
        builder_->createBinOp(spv::OpUDiv, type_uint, sample_x_or_y, tile_half_width_or_height);
    tile_half_sample_coordinates[i] =
        builder_->createBinOp(spv::OpUMod, type_uint, sample_x_or_y, tile_half_width_or_height);
  }

  spv::Id const_tile_width = builder_->makeUintConstant(tile_width);
  spv::Id row_offset_in_tile_at_32bpp = builder_->createBinOp(
      spv::OpIMul, type_uint, tile_half_sample_coordinates[1], const_tile_width);

  id_vector_temp_.clear();
  id_vector_temp_.push_back(
      builder_->makeIntConstant(kSystemConstantEDRAM32bppTilePitchDwordsScaled));
  spv::Id tile_row_offset_at_32bpp = builder_->createBinOp(
      spv::OpIMul, type_uint,
      builder_->createLoad(builder_->createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants_, id_vector_temp_),
                           spv::NoPrecision),
      tile_half_index[1]);

  u32 tile_size = tile_width * tile_height;
  spv::Id const_tile_size = builder_->makeUintConstant(tile_size);

  spv::Id offset_in_first_tile_half_at_32bpp = builder_->createBinOp(
      spv::OpIAdd, type_uint,
      builder_->createBinOp(
          spv::OpIAdd, type_uint, tile_row_offset_at_32bpp,
          builder_->createBinOp(
              spv::OpIAdd, type_uint,
              builder_->createBinOp(spv::OpIMul, type_uint, const_tile_size,
                                    builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                                          tile_half_index[0], const_uint_1)),
              row_offset_in_tile_at_32bpp)),
      tile_half_sample_coordinates[0]);

  spv::Id is_second_tile_half = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, tile_half_index[0], const_uint_1),
      const_uint_0_);

  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMDepthBaseDwordsScaled));
  main_fsi_address_depth_ = builder_->createBinOp(
      spv::OpUMod, type_uint,
      builder_->createBinOp(
          spv::OpIAdd, type_uint,
          builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision),
          builder_->createBinOp(spv::OpIAdd, type_uint, offset_in_first_tile_half_at_32bpp,
                                builder_->createTriOp(spv::OpSelect, type_uint, is_second_tile_half,
                                                      const_uint_0_, const_tile_half_width))),
      builder_->makeUintConstant(tile_size * xenos::kEDRAMTileCount));

  if (GetCurrentShader().GetWritesColorTargets()) {
    main_fsi_offset_32bpp_ =
        builder_->createBinOp(spv::OpIAdd, type_uint, offset_in_first_tile_half_at_32bpp,
                              builder_->createTriOp(spv::OpSelect, type_uint, is_second_tile_half,
                                                    const_tile_half_width, const_uint_0_));

    main_fsi_offset_64bpp_ = builder_->createBinOp(
        spv::OpIAdd, type_uint,
        builder_->createBinOp(
            spv::OpIAdd, type_uint,
            builder_->createBinOp(spv::OpShiftLeftLogical, type_uint, tile_row_offset_at_32bpp,
                                  const_uint_1),
            builder_->createBinOp(
                spv::OpIAdd, type_uint,
                builder_->createBinOp(spv::OpIMul, type_uint, const_tile_size, tile_half_index[0]),
                row_offset_in_tile_at_32bpp)),
        builder_->createBinOp(spv::OpShiftLeftLogical, type_uint, tile_half_sample_coordinates[0],
                              const_uint_1));
  }
}

spv::Id SPIRVShaderTranslator::FSIAddSampleOffset(spv::Id sample_0_address, u32 sample_index,
                                                  spv::Id is_64bpp) {
  if (!sample_index) {
    return sample_0_address;
  }
  spv::Id sample_offset;
  u32 tile_width = xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x_;
  if (sample_index == 1) {
    sample_offset = builder_->makeIntConstant(static_cast<int>(tile_width));
  } else {
    spv::Id sample_offset_32bpp = builder_->makeIntConstant(
        static_cast<int>(tile_width * (sample_index & 1) + (sample_index >> 1)));
    if (is_64bpp != spv::NoResult) {
      sample_offset = builder_->createTriOp(
          spv::OpSelect, type_int, is_64bpp,
          builder_->makeIntConstant(
              static_cast<int>(tile_width * (sample_index & 1) + 2 * (sample_index >> 1))),
          sample_offset_32bpp);
    } else {
      sample_offset = sample_offset_32bpp;
    }
  }
  return builder_->createBinOp(spv::OpIAdd, type_int, sample_0_address, sample_offset);
}

void SPIRVShaderTranslator::FSILoadLateDepthAndSlope() {
  if (FSIIsDepthStencilEarly() || FSIIsDepthStencilOff() || GetCurrentShader().IsDepthWritten()) {
    return;
  }
  REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(2));
  main_fsi_late_depth_unbiased_ = builder_->createLoad(
      builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                  id_vector_temp_),
      spv::NoPrecision);
  builder_->addCapability(spv::CapabilityDerivativeControl);
  main_fsi_late_depth_dxy_[0] =
      builder_->createUnaryOp(spv::OpDPdxCoarse, type_float, main_fsi_late_depth_unbiased_);
  main_fsi_late_depth_dxy_[1] =
      builder_->createUnaryOp(spv::OpDPdyCoarse, type_float, main_fsi_late_depth_unbiased_);
}

void SPIRVShaderTranslator::FSIDepthStencilTest(spv::Id msaa_samples,
                                                bool sample_mask_potentially_narrowed_previously) {
  bool is_early = FSIIsDepthStencilEarly();
  bool shader_writes_depth = GetCurrentShader().IsDepthWritten();
  bool implicit_early_z_write_allowed = GetCurrentShader().IsImplicitEarlyZWriteAllowed();
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id const_uint_8 = builder_->makeUintConstant(8);

  spv::Id depth_stencil_enabled = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagFSIDepthStencil)),
      const_uint_0_);
  SPIRVBuilder::IfBuilder if_depth_stencil_enabled(depth_stencil_enabled,
                                                   spv::SelectionControlDontFlattenMask, *builder_);

  spv::Id center_depth32_unbiased;
  std::array<spv::Id, 2> depth_dxy = {const_float_0, const_float_0};
  if (shader_writes_depth) {
    REX_ASSERT(var_main_fragment_depth_ != spv::NoResult);
    center_depth32_unbiased = builder_->createLoad(var_main_fragment_depth_, spv::NoPrecision);
  } else if (!is_early) {
    // The late test may be in the branch on a pixel not killed, so use the start's derivatives.
    REX_ASSERT(main_fsi_late_depth_unbiased_ != spv::NoResult);
    center_depth32_unbiased = main_fsi_late_depth_unbiased_;
    depth_dxy = main_fsi_late_depth_dxy_;
  } else {
    REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(2));
    center_depth32_unbiased = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                    id_vector_temp_),
        spv::NoPrecision);
    builder_->addCapability(spv::CapabilityDerivativeControl);
    depth_dxy[0] = builder_->createUnaryOp(spv::OpDPdxCoarse, type_float, center_depth32_unbiased);
    depth_dxy[1] = builder_->createUnaryOp(spv::OpDPdyCoarse, type_float, center_depth32_unbiased);
  }

  spv::Block* block_any_sample_covered_head = nullptr;
  spv::Block* block_any_sample_covered = nullptr;
  spv::Block* block_any_sample_covered_merge = nullptr;
  if (sample_mask_potentially_narrowed_previously) {
    spv::Id any_sample_covered =
        builder_->createBinOp(spv::OpINotEqual, type_bool, main_fsi_sample_mask_, const_uint_0_);
    block_any_sample_covered_head = builder_->getBuildPoint();
    block_any_sample_covered = &builder_->makeNewBlock();
    block_any_sample_covered_merge = &builder_->makeNewBlock();
    builder_->createSelectionMerge(block_any_sample_covered_merge,
                                   spv::SelectionControlDontFlattenMask);
    builder_->createConditionalBranch(any_sample_covered, block_any_sample_covered,
                                      block_any_sample_covered_merge);
    builder_->setBuildPoint(block_any_sample_covered);
  }

  std::optional<xenos::MSAASamples> baked_msaa_samples = FSIBakedMSAASamples();
  auto msaa_at_least = [&](xenos::MSAASamples min_samples) -> spv::Id {
    if (baked_msaa_samples) {
      return builder_->makeBoolConstant(*baked_msaa_samples >= min_samples);
    }
    return builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool, msaa_samples,
                                 builder_->makeUintConstant(std::to_underlying(min_samples)));
  };
  spv::Id msaa_is_2x_4x = msaa_at_least(xenos::MSAASamples::k2X);
  spv::Id msaa_is_4x = msaa_at_least(xenos::MSAASamples::k4X);
  const u32 sample_count = FSISampleLoopCount();
  spv::Id depth_is_float24 = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagDepthFloat24)),
      const_uint_0_);
  spv::Id depth_pass_if_less = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagFSIDepthPassIfLess)),
      const_uint_0_);
  spv::Id depth_pass_if_equal = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagFSIDepthPassIfEqual)),
      const_uint_0_);
  spv::Id depth_pass_if_greater = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagFSIDepthPassIfGreater)),
      const_uint_0_);
  spv::Id depth_write = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagFSIDepthWrite)),
      const_uint_0_);
  spv::Id stencil_enabled = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                            builder_->makeUintConstant(kSysFlagFSIStencilTest)),
      const_uint_0_);
  spv::Id early_write =
      (is_early && implicit_early_z_write_allowed)
          ? builder_->createBinOp(
                spv::OpINotEqual, type_bool,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_uint, main_system_constant_flags_,
                    builder_->makeUintConstant(kSysFlagFSIDepthStencilEarlyWrite)),
                const_uint_0_)
          : spv::NoResult;
  spv::Id not_early_write = (is_early && implicit_early_z_write_allowed)
                                ? builder_->createUnaryOp(spv::OpLogicalNot, type_bool, early_write)
                                : spv::NoResult;
  REX_ASSERT(input_front_facing_ != spv::NoResult);
  spv::Id front_facing = builder_->createLoad(input_front_facing_, spv::NoPrecision);
  spv::Id poly_offset_scale, poly_offset_offset, stencil_parameters;
  {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMPolyOffsetFrontScale));
    spv::Id poly_offset_front_scale = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMPolyOffsetBackScale));
    spv::Id poly_offset_back_scale = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
    poly_offset_scale = builder_->createTriOp(spv::OpSelect, type_float, front_facing,
                                              poly_offset_front_scale, poly_offset_back_scale);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMPolyOffsetFrontOffset));
    spv::Id poly_offset_front_offset = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMPolyOffsetBackOffset));
    spv::Id poly_offset_back_offset = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
    poly_offset_offset = builder_->createTriOp(spv::OpSelect, type_float, front_facing,
                                               poly_offset_front_offset, poly_offset_back_offset);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMStencilFront));
    spv::Id stencil_parameters_front = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantEDRAMStencilBack));
    spv::Id stencil_parameters_back = builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
    stencil_parameters =
        builder_->createTriOp(spv::OpSelect, type_uint2,
                              builder_->smearScalar(spv::NoPrecision, front_facing, type_bool2),
                              stencil_parameters_front, stencil_parameters_back);
  }
  spv::Id stencil_reference_masks =
      builder_->createCompositeExtract(stencil_parameters, type_uint, 0);
  spv::Id stencil_reference = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint, stencil_reference_masks, const_uint_0_, const_uint_8);
  spv::Id stencil_read_mask = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint, stencil_reference_masks, const_uint_8, const_uint_8);
  spv::Id stencil_reference_read_masked =
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, stencil_reference, stencil_read_mask);
  spv::Id stencil_write_mask =
      builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, stencil_reference_masks,
                            builder_->makeUintConstant(16), const_uint_8);
  spv::Id stencil_write_keep_mask =
      builder_->createUnaryOp(spv::OpNot, type_uint, stencil_write_mask);
  spv::Id stencil_func_ops = builder_->createCompositeExtract(stencil_parameters, type_uint, 1);
  spv::Id stencil_pass_if_less = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, stencil_func_ops,
                            builder_->makeUintConstant(static_cast<u32>(1) << 0)),
      const_uint_0_);
  spv::Id stencil_pass_if_equal = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, stencil_func_ops,
                            builder_->makeUintConstant(static_cast<u32>(1) << 1)),
      const_uint_0_);
  spv::Id stencil_pass_if_greater = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, stencil_func_ops,
                            builder_->makeUintConstant(static_cast<u32>(1) << 2)),
      const_uint_0_);

  spv::Id center_depth32_biased = center_depth32_unbiased;
  if (!shader_writes_depth) {
    std::array<spv::Id, 2> depth_dxy_abs;
    for (u32 i = 0; i < 2; ++i) {
      depth_dxy_abs[i] = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                          GLSLstd450FAbs, depth_dxy[i]);
    }
    spv::Id depth_max_slope = builder_->CreateBinBuiltinCall(
        type_float, ext_inst_glsl_std_450_, GLSLstd450FMax, depth_dxy_abs[0], depth_dxy_abs[1]);
    spv::Id slope_scaled_poly_offset = builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float, poly_offset_scale, depth_max_slope);
    spv::Id poly_offset = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float, slope_scaled_poly_offset, poly_offset_offset);
    center_depth32_biased = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float, center_depth32_unbiased, poly_offset);
  }

  spv::Id new_sample_mask = main_fsi_sample_mask_;
  std::array<spv::Id, 4> late_write_depth_stencil;
  late_write_depth_stencil.fill(const_uint_0_);
  for (u32 i = 0; i < sample_count; ++i) {
    spv::Id sample_covered = builder_->createBinOp(
        spv::OpINotEqual, type_bool,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint, new_sample_mask,
                              builder_->makeUintConstant(static_cast<u32>(1) << i)),
        const_uint_0_);
    SPIRVBuilder::IfBuilder if_sample_covered(sample_covered, spv::SelectionControlDontFlattenMask,
                                              *builder_);

    spv::Id sample_address = FSIAddSampleOffset(main_fsi_address_depth_, i);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(sample_address);
    spv::Id sample_access_chain = builder_->createAccessChain(
        features_.spirv_version >= spv::Spv_1_3 ? spv::StorageClassStorageBuffer
                                                : spv::StorageClassUniform,
        buffer_edram_, id_vector_temp_);
    spv::Id old_depth_stencil = builder_->createLoad(sample_access_chain, spv::NoPrecision);

    spv::Id sample_depth32;
    if (shader_writes_depth) {
      sample_depth32 =
          builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                                         center_depth32_biased, const_float_0, const_float_1);
    } else {
      std::array<spv::Id, 2> sample_location;
      const i8(&sample_location_4x)[2] = draw_state::GetInterlockSamplePosition(
          interlock_xenos_sample_positions_, true, native_2x_msaa_no_attachments_, i);
      for (u32 j = 0; j < 2; ++j) {
        sample_location[j] =
            builder_->makeFloatConstant(static_cast<f32>(sample_location_4x[j]) * (1.0f / 16.0f));
      }
      if (i < 2) {
        const i8(&sample_location_2x)[2] = draw_state::GetInterlockSamplePosition(
            interlock_xenos_sample_positions_, false, native_2x_msaa_no_attachments_, i);
        for (u32 j = 0; j < 2; ++j) {
          sample_location[j] =
              builder_->createTriOp(spv::OpSelect, type_float, msaa_is_4x, sample_location[j],
                                    builder_->makeFloatConstant(
                                        static_cast<f32>(sample_location_2x[j]) * (1.0f / 16.0f)));
          if (!i) {
            sample_location[j] = builder_->createTriOp(spv::OpSelect, type_float, msaa_is_2x_4x,
                                                       sample_location[j], const_float_0);
          }
        }
      }
      std::array<spv::Id, 2> sample_depth_dxy;
      for (u32 j = 0; j < 2; ++j) {
        sample_depth_dxy[j] = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                                 sample_location[j], depth_dxy[j]);
      }
      sample_depth32 = builder_->CreateTriBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
          builder_->CreateNoContractionBinOp(
              spv::OpFAdd, type_float, center_depth32_biased,
              builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, sample_depth_dxy[0],
                                                 sample_depth_dxy[1])),
          const_float_0, const_float_1);
    }

    SPIRVBuilder::IfBuilder depth_format_if(depth_is_float24, spv::SelectionControlDontFlattenMask,
                                            *builder_);
    spv::Id sample_depth_float24 = SPIRVShaderTranslator::PreClampedDepthTo20e4(
        *builder_, sample_depth32, true, false, ext_inst_glsl_std_450_);
    depth_format_if.MakeBeginElse();
    spv::Id sample_depth_unorm24 =
        builder_->createUnaryOp(spv::OpConvertFToU, type_uint,
                                builder_->CreateUnaryBuiltinCall(
                                    type_float, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
                                    builder_->CreateNoContractionBinOp(
                                        spv::OpFMul, type_float, sample_depth32,
                                        builder_->makeFloatConstant(static_cast<f32>(0xFFFFFF)))));
    depth_format_if.MakeEndIf();
    spv::Id sample_depth24 =
        depth_format_if.CreateMergePhi(sample_depth_float24, sample_depth_unorm24);

    spv::Id old_depth =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint, old_depth_stencil, const_uint_8);
    spv::Id depth_passed = builder_->createBinOp(
        spv::OpLogicalAnd, type_bool, depth_pass_if_less,
        builder_->createBinOp(spv::OpULessThan, type_bool, sample_depth24, old_depth));
    depth_passed = builder_->createBinOp(
        spv::OpLogicalOr, type_bool, depth_passed,
        builder_->createBinOp(
            spv::OpLogicalAnd, type_bool, depth_pass_if_equal,
            builder_->createBinOp(spv::OpIEqual, type_bool, sample_depth24, old_depth)));
    depth_passed = builder_->createBinOp(
        spv::OpLogicalOr, type_bool, depth_passed,
        builder_->createBinOp(
            spv::OpLogicalAnd, type_bool, depth_pass_if_greater,
            builder_->createBinOp(spv::OpUGreaterThan, type_bool, sample_depth24, old_depth)));

    SPIRVBuilder::IfBuilder stencil_if(stencil_enabled, spv::SelectionControlDontFlattenMask,
                                       *builder_);
    spv::Id stencil_passed_if_enabled;
    spv::Id new_stencil_and_old_depth_if_stencil_enabled;
    {
      spv::Id old_stencil_read_masked =
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint, old_depth_stencil, stencil_read_mask);
      stencil_passed_if_enabled = builder_->createBinOp(
          spv::OpLogicalAnd, type_bool, stencil_pass_if_less,
          builder_->createBinOp(spv::OpULessThan, type_bool, stencil_reference_read_masked,
                                old_stencil_read_masked));
      stencil_passed_if_enabled = builder_->createBinOp(
          spv::OpLogicalOr, type_bool, stencil_passed_if_enabled,
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool, stencil_pass_if_equal,
              builder_->createBinOp(spv::OpIEqual, type_bool, stencil_reference_read_masked,
                                    old_stencil_read_masked)));
      stencil_passed_if_enabled = builder_->createBinOp(
          spv::OpLogicalOr, type_bool, stencil_passed_if_enabled,
          builder_->createBinOp(
              spv::OpLogicalAnd, type_bool, stencil_pass_if_greater,
              builder_->createBinOp(spv::OpUGreaterThan, type_bool, stencil_reference_read_masked,
                                    old_stencil_read_masked)));
      spv::Id stencil_op = builder_->createTriOp(
          spv::OpBitFieldUExtract, type_uint, stencil_func_ops,
          builder_->createTriOp(
              spv::OpSelect, type_uint, stencil_passed_if_enabled,
              builder_->createTriOp(spv::OpSelect, type_uint, depth_passed,
                                    builder_->makeUintConstant(6), builder_->makeUintConstant(9)),
              builder_->makeUintConstant(3)),
          builder_->makeUintConstant(3));
      spv::Block& block_stencil_op_head = *builder_->getBuildPoint();
      spv::Block& block_stencil_op_keep = builder_->makeNewBlock();
      spv::Block& block_stencil_op_zero = builder_->makeNewBlock();
      spv::Block& block_stencil_op_replace = builder_->makeNewBlock();
      spv::Block& block_stencil_op_increment_clamp = builder_->makeNewBlock();
      spv::Block& block_stencil_op_decrement_clamp = builder_->makeNewBlock();
      spv::Block& block_stencil_op_invert = builder_->makeNewBlock();
      spv::Block& block_stencil_op_increment_wrap = builder_->makeNewBlock();
      spv::Block& block_stencil_op_decrement_wrap = builder_->makeNewBlock();
      spv::Block& block_stencil_op_merge = builder_->makeNewBlock();
      builder_->createSelectionMerge(&block_stencil_op_merge, spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> stencil_op_switch_op =
            std::make_unique<spv::Instruction>(spv::OpSwitch);
        stencil_op_switch_op->addIdOperand(stencil_op);
        stencil_op_switch_op->addIdOperand(block_stencil_op_keep.getId());
        stencil_op_switch_op->addImmediateOperand(static_cast<i32>(xenos::StencilOp::kZero));
        stencil_op_switch_op->addIdOperand(block_stencil_op_zero.getId());
        stencil_op_switch_op->addImmediateOperand(static_cast<i32>(xenos::StencilOp::kReplace));
        stencil_op_switch_op->addIdOperand(block_stencil_op_replace.getId());
        stencil_op_switch_op->addImmediateOperand(
            static_cast<i32>(xenos::StencilOp::kIncrementClamp));
        stencil_op_switch_op->addIdOperand(block_stencil_op_increment_clamp.getId());
        stencil_op_switch_op->addImmediateOperand(
            static_cast<i32>(xenos::StencilOp::kDecrementClamp));
        stencil_op_switch_op->addIdOperand(block_stencil_op_decrement_clamp.getId());
        stencil_op_switch_op->addImmediateOperand(static_cast<i32>(xenos::StencilOp::kInvert));
        stencil_op_switch_op->addIdOperand(block_stencil_op_invert.getId());
        stencil_op_switch_op->addImmediateOperand(
            static_cast<i32>(xenos::StencilOp::kIncrementWrap));
        stencil_op_switch_op->addIdOperand(block_stencil_op_increment_wrap.getId());
        stencil_op_switch_op->addImmediateOperand(
            static_cast<i32>(xenos::StencilOp::kDecrementWrap));
        stencil_op_switch_op->addIdOperand(block_stencil_op_decrement_wrap.getId());
        builder_->getBuildPoint()->addInstruction(std::move(stencil_op_switch_op));
      }
      block_stencil_op_keep.addPredecessor(&block_stencil_op_head);
      block_stencil_op_zero.addPredecessor(&block_stencil_op_head);
      block_stencil_op_replace.addPredecessor(&block_stencil_op_head);
      block_stencil_op_increment_clamp.addPredecessor(&block_stencil_op_head);
      block_stencil_op_decrement_clamp.addPredecessor(&block_stencil_op_head);
      block_stencil_op_invert.addPredecessor(&block_stencil_op_head);
      block_stencil_op_increment_wrap.addPredecessor(&block_stencil_op_head);
      block_stencil_op_decrement_wrap.addPredecessor(&block_stencil_op_head);
      builder_->setBuildPoint(&block_stencil_op_keep);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_zero);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_replace);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_increment_clamp);
      spv::Id new_stencil_in_low_bits_increment_clamp = builder_->createBinOp(
          spv::OpIAdd, type_uint,
          builder_->CreateBinBuiltinCall(
              type_uint, ext_inst_glsl_std_450_, GLSLstd450UMin,
              builder_->makeUintConstant(UINT8_MAX - 1),
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, old_depth_stencil,
                                    builder_->makeUintConstant(UINT8_MAX))),
          const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_decrement_clamp);
      spv::Id new_stencil_in_low_bits_decrement_clamp = builder_->createBinOp(
          spv::OpISub, type_uint,
          builder_->CreateBinBuiltinCall(
              type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax, const_uint_1,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, old_depth_stencil,
                                    builder_->makeUintConstant(UINT8_MAX))),
          const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_invert);
      spv::Id new_stencil_in_low_bits_invert =
          builder_->createUnaryOp(spv::OpNot, type_uint, old_depth_stencil);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_increment_wrap);
      spv::Id new_stencil_in_low_bits_increment_wrap =
          builder_->createBinOp(spv::OpIAdd, type_uint, old_depth_stencil, const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_decrement_wrap);
      spv::Id new_stencil_in_low_bits_decrement_wrap =
          builder_->createBinOp(spv::OpISub, type_uint, old_depth_stencil, const_uint_1);
      builder_->createBranch(&block_stencil_op_merge);
      builder_->setBuildPoint(&block_stencil_op_merge);
      id_vector_temp_.clear();
      id_vector_temp_.reserve(size_t{2} * 8);
      id_vector_temp_.push_back(old_depth_stencil);
      id_vector_temp_.push_back(block_stencil_op_keep.getId());
      id_vector_temp_.push_back(const_uint_0_);
      id_vector_temp_.push_back(block_stencil_op_zero.getId());
      id_vector_temp_.push_back(stencil_reference);
      id_vector_temp_.push_back(block_stencil_op_replace.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_increment_clamp);
      id_vector_temp_.push_back(block_stencil_op_increment_clamp.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_decrement_clamp);
      id_vector_temp_.push_back(block_stencil_op_decrement_clamp.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_invert);
      id_vector_temp_.push_back(block_stencil_op_invert.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_increment_wrap);
      id_vector_temp_.push_back(block_stencil_op_increment_wrap.getId());
      id_vector_temp_.push_back(new_stencil_in_low_bits_decrement_wrap);
      id_vector_temp_.push_back(block_stencil_op_decrement_wrap.getId());
      spv::Id new_stencil_in_low_bits_if_enabled =
          builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
      new_stencil_and_old_depth_if_stencil_enabled = builder_->createBinOp(
          spv::OpBitwiseOr, type_uint,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint, old_depth_stencil,
                                stencil_write_keep_mask),
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint, new_stencil_in_low_bits_if_enabled,
                                stencil_write_mask));
    }
    stencil_if.MakeEndIf();
    spv::Id stencil_passed =
        stencil_if.CreateMergePhi(stencil_passed_if_enabled, builder_->makeBoolConstant(true));
    spv::Id new_stencil_and_old_depth =
        stencil_if.CreateMergePhi(new_stencil_and_old_depth_if_stencil_enabled, old_depth_stencil);

    spv::Id depth_stencil_passed =
        builder_->createBinOp(spv::OpLogicalAnd, type_bool, depth_passed, stencil_passed);
    spv::Id new_sample_mask_after_sample = builder_->createTriOp(
        spv::OpSelect, type_uint, depth_stencil_passed, new_sample_mask,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint, new_sample_mask,
                              builder_->makeUintConstant(~(static_cast<u32>(1) << i))));

    spv::Id new_stencil_and_unconditional_new_depth =
        builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, new_stencil_and_old_depth,
                               sample_depth24, const_uint_8, builder_->makeUintConstant(24));
    spv::Id new_depth_stencil = builder_->createTriOp(
        spv::OpSelect, type_uint,
        builder_->createBinOp(spv::OpLogicalAnd, type_bool, depth_stencil_passed, depth_write),
        new_stencil_and_unconditional_new_depth, new_stencil_and_old_depth);

    spv::Id new_depth_stencil_different =
        builder_->createBinOp(spv::OpINotEqual, type_bool, new_depth_stencil, old_depth_stencil);
    spv::Id new_depth_stencil_write_condition = spv::NoResult;
    if (is_early) {
      if (implicit_early_z_write_allowed) {
        new_sample_mask_after_sample = builder_->createTriOp(
            spv::OpSelect, type_uint,
            builder_->createBinOp(spv::OpLogicalAnd, type_bool, new_depth_stencil_different,
                                  not_early_write),
            builder_->createBinOp(spv::OpBitwiseOr, type_uint, new_sample_mask_after_sample,
                                  builder_->makeUintConstant(static_cast<u32>(1) << (4 + i))),
            new_sample_mask_after_sample);
        new_depth_stencil_write_condition = builder_->createBinOp(
            spv::OpLogicalAnd, type_bool, new_depth_stencil_different, early_write);
      } else {
        new_sample_mask_after_sample = builder_->createTriOp(
            spv::OpSelect, type_uint, new_depth_stencil_different,
            builder_->createBinOp(spv::OpBitwiseOr, type_uint, new_sample_mask_after_sample,
                                  builder_->makeUintConstant(static_cast<u32>(1) << (4 + i))),
            new_sample_mask_after_sample);
      }
    } else {
      new_depth_stencil_write_condition = new_depth_stencil_different;
    }
    if (new_depth_stencil_write_condition != spv::NoResult) {
      SPIRVBuilder::IfBuilder new_depth_stencil_write_if(
          new_depth_stencil_write_condition, spv::SelectionControlDontFlattenMask, *builder_);
      builder_->createStore(new_depth_stencil, sample_access_chain);
      new_depth_stencil_write_if.MakeEndIf();
    }

    if_sample_covered.MakeEndIf();
    new_sample_mask =
        if_sample_covered.CreateMergePhi(new_sample_mask_after_sample, new_sample_mask);
    if (is_early) {
      late_write_depth_stencil[i] =
          if_sample_covered.CreateMergePhi(new_depth_stencil, const_uint_0_);
    }
  }

  if (block_any_sample_covered_merge) {
    builder_->createBranch(block_any_sample_covered_merge);
    spv::Block& block_any_sample_covered_end = *builder_->getBuildPoint();
    builder_->setBuildPoint(block_any_sample_covered_merge);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(new_sample_mask);
    id_vector_temp_.push_back(block_any_sample_covered_end.getId());
    id_vector_temp_.push_back(main_fsi_sample_mask_);
    id_vector_temp_.push_back(block_any_sample_covered_head->getId());
    new_sample_mask = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
    if (is_early) {
      for (u32 i = 0; i < sample_count; ++i) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(late_write_depth_stencil[i]);
        id_vector_temp_.push_back(block_any_sample_covered_end.getId());
        id_vector_temp_.push_back(const_uint_0_);
        id_vector_temp_.push_back(block_any_sample_covered_head->getId());
        late_write_depth_stencil[i] = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
      }
    }
  }
  if_depth_stencil_enabled.MakeEndIf();
  main_fsi_sample_mask_ =
      if_depth_stencil_enabled.CreateMergePhi(new_sample_mask, main_fsi_sample_mask_);
  if (is_early) {
    main_fsi_late_write_depth_stencil_.fill(const_uint_0_);
    for (u32 i = 0; i < sample_count; ++i) {
      main_fsi_late_write_depth_stencil_[i] =
          if_depth_stencil_enabled.CreateMergePhi(late_write_depth_stencil[i], const_uint_0_);
    }
  }
}

std::array<spv::Id, 2> SPIRVShaderTranslator::FSIClampAndPackColor(
    spv::Id color_float4, spv::Id format_with_flags,
    std::optional<xenos::ColorRenderTargetFormat> format) {
  spv::Id unorm_round_offset_float = builder_->makeFloatConstant(0.5f);
  id_vector_temp_.clear();
  id_vector_temp_.resize(4, unorm_round_offset_float);
  spv::Id unorm_round_offset_float4 = builder_->makeCompositeConstant(type_float4, id_vector_temp_);

  auto pack_8_8_8_8 = [&]() -> spv::Id {
    if (interlock_fixed_point_blend_) {
      return FSIPackUnitColor(color_float4, xenos::ColorRenderTargetFormat::k_8_8_8_8);
    }
    spv::Id color_scaled = builder_->CreateNoContractionBinOp(
        spv::OpVectorTimesScalar, type_float4,
        builder_->CreateTriBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                                       color_float4, const_float4_0, const_float4_1),
        builder_->makeFloatConstant(255.0f));
    spv::Id color_offset = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float4, color_scaled, unorm_round_offset_float4);
    spv::Id color_uint4 = builder_->createUnaryOp(spv::OpConvertFToU, type_uint4, color_offset);
    spv::Id packed = builder_->createCompositeExtract(color_uint4, type_uint, 0);
    spv::Id component_width = builder_->makeUintConstant(8);
    for (u32 i = 1; i < 4; ++i) {
      packed = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed,
                                      builder_->createCompositeExtract(color_uint4, type_uint, i),
                                      builder_->makeUintConstant(8 * i), component_width);
    }
    return packed;
  };

  auto pack_8_8_8_8_gamma = [&]() -> spv::Id {
    if (interlock_fixed_point_blend_) {
      return FSIPackUnitColor(color_float4, xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA);
    }
    uint_vector_temp_.clear();
    uint_vector_temp_.push_back(0);
    uint_vector_temp_.push_back(1);
    uint_vector_temp_.push_back(2);
    spv::Id color_rgb = builder_->createRvalueSwizzle(spv::NoPrecision, type_float3, color_float4,
                                                      uint_vector_temp_);
    spv::Id rgb_gamma = LinearToPWLGamma(color_rgb, false);
    spv::Id alpha_clamped = builder_->CreateTriBuiltinCall(
        type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
        builder_->createCompositeExtract(color_float4, type_float, 3), const_float_0,
        const_float_1);
    // Vectors can be concatenated by createCompositeConstruct despite its assertion.
    spv::Id color_gamma;
    {
      std::unique_ptr<spv::Instruction> color_gamma_composite_construct_op =
          std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float4,
                                             spv::OpCompositeConstruct);
      color_gamma_composite_construct_op->addIdOperand(rgb_gamma);
      color_gamma_composite_construct_op->addIdOperand(alpha_clamped);
      color_gamma = color_gamma_composite_construct_op->getResultId();
      builder_->getBuildPoint()->addInstruction(std::move(color_gamma_composite_construct_op));
    }
    spv::Id color_scaled = builder_->CreateNoContractionBinOp(
        spv::OpVectorTimesScalar, type_float4, color_gamma, builder_->makeFloatConstant(255.0f));
    spv::Id color_offset = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float4, color_scaled, unorm_round_offset_float4);
    spv::Id color_uint4 = builder_->createUnaryOp(spv::OpConvertFToU, type_uint4, color_offset);
    spv::Id packed = builder_->createCompositeExtract(color_uint4, type_uint, 0);
    spv::Id component_width = builder_->makeUintConstant(8);
    for (u32 i = 1; i < 4; ++i) {
      packed = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed,
                                      builder_->createCompositeExtract(color_uint4, type_uint, i),
                                      builder_->makeUintConstant(8 * i), component_width);
    }
    return packed;
  };

  auto pack_2_10_10_10 = [&]() -> spv::Id {
    if (interlock_fixed_point_blend_) {
      return FSIPackUnitColor(color_float4, xenos::ColorRenderTargetFormat::k_2_10_10_10);
    }
    spv::Id color_clamped =
        builder_->CreateTriBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                                       color_float4, const_float4_0, const_float4_1);
    id_vector_temp_.clear();
    id_vector_temp_.resize(3, builder_->makeFloatConstant(1023.0f));
    id_vector_temp_.push_back(builder_->makeFloatConstant(3.0f));
    spv::Id color_scaled = builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float4, color_clamped,
        builder_->makeCompositeConstant(type_float4, id_vector_temp_));
    spv::Id color_offset = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float4, color_scaled, unorm_round_offset_float4);
    spv::Id color_uint4 = builder_->createUnaryOp(spv::OpConvertFToU, type_uint4, color_offset);
    spv::Id packed = builder_->createCompositeExtract(color_uint4, type_uint, 0);
    spv::Id rgb_width = builder_->makeUintConstant(10);
    spv::Id alpha_width = builder_->makeUintConstant(2);
    for (u32 i = 1; i < 4; ++i) {
      packed = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed,
                                      builder_->createCompositeExtract(color_uint4, type_uint, i),
                                      builder_->makeUintConstant(10 * i),
                                      i == 3 ? alpha_width : rgb_width);
    }
    return packed;
  };

  auto pack_2_10_10_10_float = [&]() -> spv::Id {
    std::array<spv::Id, 4> color_components;
    for (u32 i = 0; i < 3; ++i) {
      color_components[i] = UnclampedFloat32To7e3(
          *builder_, builder_->createCompositeExtract(color_float4, type_float, i),
          ext_inst_glsl_std_450_);
    }
    spv::Id alpha_scaled = builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float,
        builder_->CreateTriBuiltinCall(
            type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
            builder_->createCompositeExtract(color_float4, type_float, 3), const_float_0,
            const_float_1),
        builder_->makeFloatConstant(3.0f));
    spv::Id alpha_offset = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, alpha_scaled,
                                                              unorm_round_offset_float);
    color_components[3] = builder_->createUnaryOp(spv::OpConvertFToU, type_uint, alpha_offset);
    spv::Id packed = color_components[0];
    spv::Id rgb_width = builder_->makeUintConstant(10);
    for (u32 i = 1; i < 3; ++i) {
      packed = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed, color_components[i],
                                      builder_->makeUintConstant(10 * i), rgb_width);
    }
    return builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed, color_components[3],
                                  builder_->makeUintConstant(30), builder_->makeUintConstant(2));
  };

  auto pack_16 = [&]() -> std::array<spv::Id, 2> {
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, builder_->makeFloatConstant(fixed16::kMin));
    spv::Id const_float4_min = builder_->makeCompositeConstant(type_float4, id_vector_temp_);
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, builder_->makeFloatConstant(fixed16::GetMax(fixed16_s5_10_)));
    spv::Id const_float4_max = builder_->makeCompositeConstant(type_float4, id_vector_temp_);
    id_vector_temp_.clear();
    spv::Id color_scaled = builder_->CreateNoContractionBinOp(
        spv::OpVectorTimesScalar, type_float4,
        builder_->CreateTriBuiltinCall(
            type_float4, ext_inst_glsl_std_450_, GLSLstd450FClamp,
            builder_->createTriOp(spv::OpSelect, type_float4,
                                  builder_->createUnaryOp(spv::OpIsNan, type_bool4, color_float4),
                                  const_float4_0, color_float4),
            const_float4_min, const_float4_max),
        builder_->makeFloatConstant(fixed16_s5_10_ ? fixed16::kS5Point10Scale
                                                   : fixed16::kUnitScale));
    spv::Id color_offset;
    if (fixed16_s5_10_) {
      // Rounded half up, so -0.5 packs to 0, and -32 to 0x8000.
      color_offset = builder_->CreateUnaryBuiltinCall(
          type_float4, ext_inst_glsl_std_450_, GLSLstd450Floor,
          builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float4, color_scaled,
                                             unorm_round_offset_float4));
    } else {
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, builder_->makeFloatConstant(-0.5f));
      spv::Id unorm_round_offset_negative_float4 =
          builder_->makeCompositeConstant(type_float4, id_vector_temp_);
      color_offset = builder_->CreateNoContractionBinOp(
          spv::OpFAdd, type_float4, color_scaled,
          builder_->createTriOp(
              spv::OpSelect, type_float4,
              builder_->createBinOp(spv::OpFOrdLessThan, type_bool4, color_scaled, const_float4_0),
              unorm_round_offset_negative_float4, unorm_round_offset_float4));
    }
    spv::Id color_uint4 = builder_->createUnaryOp(
        spv::OpBitcast, type_uint4,
        builder_->createUnaryOp(spv::OpConvertFToS, type_int4, color_offset));
    spv::Id component_offset_width = builder_->makeUintConstant(16);
    std::array<spv::Id, 2> packed;
    for (u32 i = 0; i < 2; ++i) {
      packed[i] = builder_->CreateQuadOp(
          spv::OpBitFieldInsert, type_uint,
          builder_->createCompositeExtract(color_uint4, type_uint, 2 * i),
          builder_->createCompositeExtract(color_uint4, type_uint, 2 * i + 1),
          component_offset_width, component_offset_width);
    }
    return packed;
  };

  auto pack_16_float = [&]() -> std::array<spv::Id, 2> { return PackColorFloat16(color_float4); };

  auto pack_32_float = [&]() -> std::array<spv::Id, 2> {
    std::array<spv::Id, 2> packed;
    for (u32 i = 0; i < 2; ++i) {
      packed[i] = builder_->createUnaryOp(
          spv::OpBitcast, type_uint, builder_->createCompositeExtract(color_float4, type_float, i));
    }
    return packed;
  };

  if (format) {
    switch (*format) {
      case xenos::ColorRenderTargetFormat::k_8_8_8_8:
        return {pack_8_8_8_8(), const_uint_0_};
      case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
        return {pack_8_8_8_8_gamma(), const_uint_0_};
      case xenos::ColorRenderTargetFormat::k_2_10_10_10:
        return {pack_2_10_10_10(), const_uint_0_};
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
        return {interlock_fixed_point_blend_ ? FSIPackUnitColor(color_float4, *format)
                                             : pack_2_10_10_10(),
                const_uint_0_};
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
        return {pack_2_10_10_10_float(), const_uint_0_};
      case xenos::ColorRenderTargetFormat::k_16_16:
      case xenos::ColorRenderTargetFormat::k_16_16_16_16:
        return pack_16();
      case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
        return pack_16_float();
      default:
        return pack_32_float();
    }
  }

  spv::Block& block_format_head = *builder_->getBuildPoint();
  spv::Block& block_format_8_8_8_8 = builder_->makeNewBlock();
  spv::Block& block_format_8_8_8_8_gamma = builder_->makeNewBlock();
  spv::Block& block_format_2_10_10_10 = builder_->makeNewBlock();
  // AS_10_10_10_10 converts its alpha differently with the fixed point blend.
  spv::Block& block_format_2_10_10_10_as_10_10_10_10 =
      interlock_fixed_point_blend_ ? builder_->makeNewBlock() : block_format_2_10_10_10;
  spv::Block& block_format_2_10_10_10_float = builder_->makeNewBlock();
  spv::Block& block_format_16 = builder_->makeNewBlock();
  spv::Block& block_format_16_float = builder_->makeNewBlock();
  spv::Block& block_format_32_float = builder_->makeNewBlock();
  spv::Block& block_format_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_format_merge, spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> format_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    format_switch_op->addIdOperand(format_with_flags);
    format_switch_op->addIdOperand(block_format_32_float.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_8_8_8_8)));
    format_switch_op->addIdOperand(block_format_8_8_8_8.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA)));
    format_switch_op->addIdOperand(block_format_8_8_8_8_gamma.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_2_10_10_10)));
    format_switch_op->addIdOperand(block_format_2_10_10_10.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10)));
    format_switch_op->addIdOperand(block_format_2_10_10_10_as_10_10_10_10.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT)));
    format_switch_op->addIdOperand(block_format_2_10_10_10_float.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat ::k_2_10_10_10_FLOAT_AS_16_16_16_16)));
    format_switch_op->addIdOperand(block_format_2_10_10_10_float.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_16_16)));
    format_switch_op->addIdOperand(block_format_16.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_16_16_16_16)));
    format_switch_op->addIdOperand(block_format_16.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_16_16_FLOAT)));
    format_switch_op->addIdOperand(block_format_16_float.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT)));
    format_switch_op->addIdOperand(block_format_16_float.getId());
    builder_->getBuildPoint()->addInstruction(std::move(format_switch_op));
  }
  block_format_8_8_8_8.addPredecessor(&block_format_head);
  block_format_8_8_8_8_gamma.addPredecessor(&block_format_head);
  block_format_2_10_10_10.addPredecessor(&block_format_head);
  if (interlock_fixed_point_blend_) {
    block_format_2_10_10_10_as_10_10_10_10.addPredecessor(&block_format_head);
  }
  block_format_2_10_10_10_float.addPredecessor(&block_format_head);
  block_format_16.addPredecessor(&block_format_head);
  block_format_16_float.addPredecessor(&block_format_head);
  block_format_32_float.addPredecessor(&block_format_head);

  builder_->setBuildPoint(&block_format_8_8_8_8);
  spv::Id packed_8_8_8_8 = pack_8_8_8_8();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_8_8_8_8_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_8_8_8_8_gamma);
  spv::Id packed_8_8_8_8_gamma = pack_8_8_8_8_gamma();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_8_8_8_8_gamma_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_2_10_10_10);
  spv::Id packed_2_10_10_10 = pack_2_10_10_10();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_2_10_10_10_end = *builder_->getBuildPoint();

  spv::Id packed_2_10_10_10_as_10_10_10_10 = spv::NoResult;
  spv::Block* block_format_2_10_10_10_as_10_10_10_10_end = nullptr;
  if (interlock_fixed_point_blend_) {
    builder_->setBuildPoint(&block_format_2_10_10_10_as_10_10_10_10);
    packed_2_10_10_10_as_10_10_10_10 =
        FSIPackUnitColor(color_float4, xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10);
    builder_->createBranch(&block_format_merge);
    block_format_2_10_10_10_as_10_10_10_10_end = builder_->getBuildPoint();
  }

  builder_->setBuildPoint(&block_format_2_10_10_10_float);
  spv::Id packed_2_10_10_10_float = pack_2_10_10_10_float();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_2_10_10_10_float_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_16);
  std::array<spv::Id, 2> packed_16 = pack_16();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_16_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_16_float);
  std::array<spv::Id, 2> packed_16_float = pack_16_float();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_16_float_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_32_float);
  std::array<spv::Id, 2> packed_32_float = pack_32_float();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_32_float_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_merge);
  std::array<spv::Id, 2> packed;
  id_vector_temp_.reserve(size_t{2} * 8);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(packed_8_8_8_8);
  id_vector_temp_.push_back(block_format_8_8_8_8_end.getId());
  id_vector_temp_.push_back(packed_8_8_8_8_gamma);
  id_vector_temp_.push_back(block_format_8_8_8_8_gamma_end.getId());
  id_vector_temp_.push_back(packed_2_10_10_10);
  id_vector_temp_.push_back(block_format_2_10_10_10_end.getId());
  if (block_format_2_10_10_10_as_10_10_10_10_end) {
    id_vector_temp_.push_back(packed_2_10_10_10_as_10_10_10_10);
    id_vector_temp_.push_back(block_format_2_10_10_10_as_10_10_10_10_end->getId());
  }
  id_vector_temp_.push_back(packed_2_10_10_10_float);
  id_vector_temp_.push_back(block_format_2_10_10_10_float_end.getId());
  id_vector_temp_.push_back(packed_16[0]);
  id_vector_temp_.push_back(block_format_16_end.getId());
  id_vector_temp_.push_back(packed_16_float[0]);
  id_vector_temp_.push_back(block_format_16_float_end.getId());
  id_vector_temp_.push_back(packed_32_float[0]);
  id_vector_temp_.push_back(block_format_32_float_end.getId());
  packed[0] = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_uint_0_);
  id_vector_temp_.push_back(block_format_8_8_8_8_end.getId());
  id_vector_temp_.push_back(const_uint_0_);
  id_vector_temp_.push_back(block_format_8_8_8_8_gamma_end.getId());
  id_vector_temp_.push_back(const_uint_0_);
  id_vector_temp_.push_back(block_format_2_10_10_10_end.getId());
  if (block_format_2_10_10_10_as_10_10_10_10_end) {
    id_vector_temp_.push_back(const_uint_0_);
    id_vector_temp_.push_back(block_format_2_10_10_10_as_10_10_10_10_end->getId());
  }
  id_vector_temp_.push_back(const_uint_0_);
  id_vector_temp_.push_back(block_format_2_10_10_10_float_end.getId());
  id_vector_temp_.push_back(packed_16[1]);
  id_vector_temp_.push_back(block_format_16_end.getId());
  id_vector_temp_.push_back(packed_16_float[1]);
  id_vector_temp_.push_back(block_format_16_float_end.getId());
  id_vector_temp_.push_back(packed_32_float[1]);
  id_vector_temp_.push_back(block_format_32_float_end.getId());
  packed[1] = builder_->createOp(spv::OpPhi, type_uint, id_vector_temp_);
  return packed;
}

std::array<spv::Id, 2> SPIRVShaderTranslator::PackColorFloat16(spv::Id color_float4) {
  std::array<spv::Id, 2> packed;
  if (float16_extended_range_render_targets_) {
    // The conversion flushes NaN to 0 and clamps.
    for (u32 i = 0; i < 2; ++i) {
      uint_vector_temp_.clear();
      uint_vector_temp_.push_back(2 * i);
      uint_vector_temp_.push_back(2 * i + 1);
      packed[i] = Float32x2ToFloat16x2ExtendedRange(
          *builder_,
          builder_->createRvalueSwizzle(spv::NoPrecision, type_float2, color_float4,
                                        uint_vector_temp_),
          ext_inst_glsl_std_450_);
    }
    return packed;
  }
  id_vector_temp_.clear();
  id_vector_temp_.resize(4, builder_->makeFloatConstant(-65504.0f));
  spv::Id const_float4_minus_float16_max =
      builder_->makeCompositeConstant(type_float4, id_vector_temp_);
  id_vector_temp_.clear();
  id_vector_temp_.resize(4, builder_->makeFloatConstant(65504.0f));
  spv::Id const_float4_float16_max = builder_->makeCompositeConstant(type_float4, id_vector_temp_);
  spv::Id color_clamped = builder_->CreateTriBuiltinCall(
      type_float4, ext_inst_glsl_std_450_, GLSLstd450FClamp,
      builder_->createTriOp(spv::OpSelect, type_float4,
                            builder_->createUnaryOp(spv::OpIsNan, type_bool4, color_float4),
                            const_float4_0, color_float4),
      const_float4_minus_float16_max, const_float4_float16_max);
  for (u32 i = 0; i < 2; ++i) {
    uint_vector_temp_.clear();
    uint_vector_temp_.push_back(2 * i);
    uint_vector_temp_.push_back(2 * i + 1);
    packed[i] = builder_->CreateUnaryBuiltinCall(
        type_uint, ext_inst_glsl_std_450_, GLSLstd450PackHalf2x16,
        RoundFloat32x2ToFloat16(
            *builder_, builder_->createRvalueSwizzle(spv::NoPrecision, type_float2, color_clamped,
                                                     uint_vector_temp_)));
  }
  return packed;
}

std::array<spv::Id, 4> SPIRVShaderTranslator::FSIUnpackColor(
    std::array<spv::Id, 2> color_packed, spv::Id format_with_flags,
    std::optional<xenos::ColorRenderTargetFormat> format) {
  auto unpack_8_8_8_8 = [&](bool gamma) -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> unpacked;
    spv::Id component_width = builder_->makeUintConstant(8);
    spv::Id component_scale = builder_->makeFloatConstant(1.0f / 255.0f);
    for (u32 j = 0; j < 4; ++j) {
      spv::Id component = builder_->CreateNoContractionBinOp(
          spv::OpFMul, type_float,
          builder_->createUnaryOp(
              spv::OpConvertUToF, type_float,
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, color_packed[0],
                                    builder_->makeUintConstant(8 * j), component_width)),
          component_scale);
      if (gamma && j <= 2) {
        component = PWLGammaToLinear(component, true);
      }
      unpacked[j] = component;
    }
    return unpacked;
  };

  auto unpack_2_10_10_10 = [&]() -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> unpacked;
    spv::Id rgb_width = builder_->makeUintConstant(10);
    spv::Id alpha_width = builder_->makeUintConstant(2);
    spv::Id rgb_scale = builder_->makeFloatConstant(1.0f / 1023.0f);
    spv::Id alpha_scale = builder_->makeFloatConstant(1.0f / 3.0f);
    for (u32 i = 0; i < 4; ++i) {
      unpacked[i] = builder_->CreateNoContractionBinOp(
          spv::OpFMul, type_float,
          builder_->createUnaryOp(
              spv::OpConvertUToF, type_float,
              builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, color_packed[0],
                                    builder_->makeUintConstant(10 * i),
                                    i == 3 ? alpha_width : rgb_width)),
          i == 3 ? alpha_scale : rgb_scale);
    }
    return unpacked;
  };

  auto unpack_2_10_10_10_float = [&]() -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> unpacked;
    spv::Id rgb_width = builder_->makeUintConstant(10);
    for (u32 i = 0; i < 3; ++i) {
      unpacked[i] =
          Float7e3To32(*builder_,
                       builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, color_packed[0],
                                             builder_->makeUintConstant(10 * i), rgb_width),
                       0, false, ext_inst_glsl_std_450_);
    }
    unpacked[3] = builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float,
        builder_->createUnaryOp(
            spv::OpConvertUToF, type_float,
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, color_packed[0],
                                  builder_->makeUintConstant(30), builder_->makeUintConstant(2))),
        builder_->makeFloatConstant(1.0f / 3.0f));
    return unpacked;
  };

  auto unpack_16 = [&](bool is_64bpp) -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> unpacked = {const_float_0, const_float_0, const_float_0, const_float_1};
    spv::Id component_width = builder_->makeUintConstant(16);
    spv::Id component_scale = builder_->makeFloatConstant(
        fixed16_s5_10_ ? 1.0f / fixed16::kS5Point10Scale : 32.0f / 32767.0f);
    // Only -32768 is below the range, and only without s5.10.
    spv::Id component_min =
        fixed16_s5_10_ ? spv::NoResult : builder_->makeFloatConstant(fixed16::kMin);
    std::array<spv::Id, 2> color_packed_signed;
    for (u32 j = 0; j <= static_cast<u32>(is_64bpp); ++j) {
      color_packed_signed[j] = builder_->createUnaryOp(spv::OpBitcast, type_int, color_packed[j]);
    }
    for (u32 j = 0; j < (is_64bpp ? 4u : 2u); ++j) {
      spv::Id component = builder_->CreateNoContractionBinOp(
          spv::OpFMul, type_float,
          builder_->createUnaryOp(
              spv::OpConvertSToF, type_float,
              builder_->createTriOp(spv::OpBitFieldSExtract, type_int, color_packed_signed[j >> 1],
                                    builder_->makeUintConstant(16 * (j & 1)), component_width)),
          component_scale);
      if (component_min != spv::NoResult) {
        component = builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                   GLSLstd450FMax, component_min, component);
      }
      unpacked[j] = component;
    }
    return unpacked;
  };

  auto unpack_16_float = [&](bool is_64bpp) -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> unpacked = {const_float_0, const_float_0, const_float_0, const_float_1};
    for (u32 j = 0; j <= static_cast<u32>(is_64bpp); ++j) {
      spv::Id components_float2 =
          float16_extended_range_render_targets_
              ? Float16x2ExtendedRangeToFloat32x2(*builder_, color_packed[j],
                                                  ext_inst_glsl_std_450_)
              : builder_->CreateUnaryBuiltinCall(type_float2, ext_inst_glsl_std_450_,
                                                 GLSLstd450UnpackHalf2x16, color_packed[j]);
      for (u32 k = 0; k < 2; ++k) {
        unpacked[2 * j + k] = builder_->createCompositeExtract(components_float2, type_float, k);
      }
    }
    return unpacked;
  };

  auto unpack_32_float = [&](bool is_64bpp) -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> unpacked = {const_float_0, const_float_0, const_float_0, const_float_1};
    for (u32 j = 0; j <= static_cast<u32>(is_64bpp); ++j) {
      unpacked[j] = builder_->createUnaryOp(spv::OpBitcast, type_float, color_packed[j]);
    }
    return unpacked;
  };

  if (format) {
    switch (*format) {
      case xenos::ColorRenderTargetFormat::k_8_8_8_8:
        return unpack_8_8_8_8(false);
      case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
        return unpack_8_8_8_8(true);
      case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
        return unpack_2_10_10_10();
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
      case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
        return unpack_2_10_10_10_float();
      case xenos::ColorRenderTargetFormat::k_16_16:
        return unpack_16(false);
      case xenos::ColorRenderTargetFormat::k_16_16_16_16:
        return unpack_16(true);
      case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
        return unpack_16_float(false);
      case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
        return unpack_16_float(true);
      case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
        return unpack_32_float(true);
      default:
        return unpack_32_float(false);
    }
  }

  spv::Block& block_format_head = *builder_->getBuildPoint();
  spv::Block& block_format_8_8_8_8 = builder_->makeNewBlock();
  spv::Block& block_format_8_8_8_8_gamma = builder_->makeNewBlock();
  spv::Block& block_format_2_10_10_10 = builder_->makeNewBlock();
  spv::Block& block_format_2_10_10_10_float = builder_->makeNewBlock();
  spv::Block& block_format_16_16 = builder_->makeNewBlock();
  spv::Block& block_format_16_16_16_16 = builder_->makeNewBlock();
  spv::Block& block_format_16_16_float = builder_->makeNewBlock();
  spv::Block& block_format_16_16_16_16_float = builder_->makeNewBlock();
  spv::Block& block_format_32_float = builder_->makeNewBlock();
  spv::Block& block_format_32_32_float = builder_->makeNewBlock();
  spv::Block& block_format_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_format_merge, spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> format_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    format_switch_op->addIdOperand(format_with_flags);
    format_switch_op->addIdOperand(block_format_32_float.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_8_8_8_8)));
    format_switch_op->addIdOperand(block_format_8_8_8_8.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA)));
    format_switch_op->addIdOperand(block_format_8_8_8_8_gamma.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_2_10_10_10)));
    format_switch_op->addIdOperand(block_format_2_10_10_10.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10)));
    format_switch_op->addIdOperand(block_format_2_10_10_10.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT)));
    format_switch_op->addIdOperand(block_format_2_10_10_10_float.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat ::k_2_10_10_10_FLOAT_AS_16_16_16_16)));
    format_switch_op->addIdOperand(block_format_2_10_10_10_float.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_16_16)));
    format_switch_op->addIdOperand(block_format_16_16.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_16_16_16_16)));
    format_switch_op->addIdOperand(block_format_16_16_16_16.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_16_16_FLOAT)));
    format_switch_op->addIdOperand(block_format_16_16_float.getId());
    format_switch_op->addImmediateOperand(
        static_cast<i32>(RenderTargetCache::AddPSIColorFormatFlags(
            xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT)));
    format_switch_op->addIdOperand(block_format_16_16_16_16_float.getId());
    format_switch_op->addImmediateOperand(static_cast<i32>(
        RenderTargetCache::AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat::k_32_32_FLOAT)));
    format_switch_op->addIdOperand(block_format_32_32_float.getId());
    builder_->getBuildPoint()->addInstruction(std::move(format_switch_op));
  }
  block_format_8_8_8_8.addPredecessor(&block_format_head);
  block_format_8_8_8_8_gamma.addPredecessor(&block_format_head);
  block_format_2_10_10_10.addPredecessor(&block_format_head);
  block_format_2_10_10_10_float.addPredecessor(&block_format_head);
  block_format_16_16.addPredecessor(&block_format_head);
  block_format_16_16_16_16.addPredecessor(&block_format_head);
  block_format_16_16_float.addPredecessor(&block_format_head);
  block_format_16_16_16_16_float.addPredecessor(&block_format_head);
  block_format_32_float.addPredecessor(&block_format_head);
  block_format_32_32_float.addPredecessor(&block_format_head);

  std::array<std::array<spv::Id, 4>, 2> unpacked_8_8_8_8_and_gamma;
  std::array<spv::Block*, 2> block_format_8_8_8_8_and_gamma_end;
  for (u32 i = 0; i < 2; ++i) {
    builder_->setBuildPoint(i ? &block_format_8_8_8_8_gamma : &block_format_8_8_8_8);
    unpacked_8_8_8_8_and_gamma[i] = unpack_8_8_8_8(i != 0);
    builder_->createBranch(&block_format_merge);
    block_format_8_8_8_8_and_gamma_end[i] = builder_->getBuildPoint();
  }

  builder_->setBuildPoint(&block_format_2_10_10_10);
  std::array<spv::Id, 4> unpacked_2_10_10_10 = unpack_2_10_10_10();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_2_10_10_10_end = *builder_->getBuildPoint();

  builder_->setBuildPoint(&block_format_2_10_10_10_float);
  std::array<spv::Id, 4> unpacked_2_10_10_10_float = unpack_2_10_10_10_float();
  builder_->createBranch(&block_format_merge);
  spv::Block& block_format_2_10_10_10_float_end = *builder_->getBuildPoint();

  std::array<std::array<spv::Id, 4>, 2> unpacked_16;
  std::array<spv::Block*, 2> block_format_16_end;
  for (u32 i = 0; i < 2; ++i) {
    builder_->setBuildPoint(i ? &block_format_16_16_16_16 : &block_format_16_16);
    unpacked_16[i] = unpack_16(i != 0);
    builder_->createBranch(&block_format_merge);
    block_format_16_end[i] = builder_->getBuildPoint();
  }

  std::array<std::array<spv::Id, 4>, 2> unpacked_16_float;
  std::array<spv::Block*, 2> block_format_16_float_end;
  for (u32 i = 0; i < 2; ++i) {
    builder_->setBuildPoint(i ? &block_format_16_16_16_16_float : &block_format_16_16_float);
    unpacked_16_float[i] = unpack_16_float(i != 0);
    builder_->createBranch(&block_format_merge);
    block_format_16_float_end[i] = builder_->getBuildPoint();
  }

  std::array<std::array<spv::Id, 4>, 2> unpacked_32_float;
  std::array<spv::Block*, 2> block_format_32_float_end;
  for (u32 i = 0; i < 2; ++i) {
    builder_->setBuildPoint(i ? &block_format_32_32_float : &block_format_32_float);
    unpacked_32_float[i] = unpack_32_float(i != 0);
    builder_->createBranch(&block_format_merge);
    block_format_32_float_end[i] = builder_->getBuildPoint();
  }

  builder_->setBuildPoint(&block_format_merge);
  std::array<spv::Id, 4> unpacked;
  id_vector_temp_.reserve(size_t{2} * 10);
  for (u32 i = 0; i < 4; ++i) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(unpacked_8_8_8_8_and_gamma[0][i]);
    id_vector_temp_.push_back(block_format_8_8_8_8_and_gamma_end[0]->getId());
    id_vector_temp_.push_back(unpacked_8_8_8_8_and_gamma[1][i]);
    id_vector_temp_.push_back(block_format_8_8_8_8_and_gamma_end[1]->getId());
    id_vector_temp_.push_back(unpacked_2_10_10_10[i]);
    id_vector_temp_.push_back(block_format_2_10_10_10_end.getId());
    id_vector_temp_.push_back(unpacked_2_10_10_10_float[i]);
    id_vector_temp_.push_back(block_format_2_10_10_10_float_end.getId());
    id_vector_temp_.push_back(unpacked_16[0][i]);
    id_vector_temp_.push_back(block_format_16_end[0]->getId());
    id_vector_temp_.push_back(unpacked_16[1][i]);
    id_vector_temp_.push_back(block_format_16_end[1]->getId());
    id_vector_temp_.push_back(unpacked_16_float[0][i]);
    id_vector_temp_.push_back(block_format_16_float_end[0]->getId());
    id_vector_temp_.push_back(unpacked_16_float[1][i]);
    id_vector_temp_.push_back(block_format_16_float_end[1]->getId());
    id_vector_temp_.push_back(unpacked_32_float[0][i]);
    id_vector_temp_.push_back(block_format_32_float_end[0]->getId());
    id_vector_temp_.push_back(unpacked_32_float[1][i]);
    id_vector_temp_.push_back(block_format_32_float_end[1]->getId());
    unpacked[i] = builder_->createOp(spv::OpPhi, type_float, id_vector_temp_);
  }
  return unpacked;
}

spv::Id SPIRVShaderTranslator::FSIFlushNaNAndClampForBlending(spv::Id color_or_alpha,
                                                              spv::Id is_fixed_point,
                                                              spv::Id min_value,
                                                              spv::Id max_value) {
  spv::Id color_or_alpha_type = builder_->getTypeId(color_or_alpha);
  u32 component_count = static_cast<u32>(builder_->getNumTypeConstituents(color_or_alpha_type));
  REX_ASSERT(builder_->isScalarType(color_or_alpha_type) ||
             builder_->isVectorType(color_or_alpha_type));
  REX_ASSERT(builder_->isFloatType(builder_->getScalarTypeId(color_or_alpha_type)));
  REX_ASSERT(builder_->getTypeId(min_value) == color_or_alpha_type);
  REX_ASSERT(builder_->getTypeId(max_value) == color_or_alpha_type);

  SPIRVBuilder::IfBuilder if_fixed_point(is_fixed_point, spv::SelectionControlDontFlattenMask,
                                         *builder_);
  spv::Id color_or_alpha_clamped;
  {
    color_or_alpha_clamped = builder_->CreateTriBuiltinCall(
        color_or_alpha_type, ext_inst_glsl_std_450_, GLSLstd450FClamp,
        builder_->createTriOp(
            spv::OpSelect, color_or_alpha_type,
            builder_->createUnaryOp(spv::OpIsNan, type_bool_vectors[component_count - 1],
                                    color_or_alpha),
            const_float_vectors_0[component_count - 1], color_or_alpha),
        min_value, max_value);
  }
  if_fixed_point.MakeEndIf();

  return if_fixed_point.CreateMergePhi(color_or_alpha_clamped, color_or_alpha);
}

spv::Id SPIRVShaderTranslator::FSIApplyColorBlendFactor(
    spv::Id value, spv::Id is_fixed_point, spv::Id clamp_min_value, spv::Id clamp_max_value,
    spv::Id factor, spv::Id source_color, spv::Id source_alpha, spv::Id dest_color,
    spv::Id dest_alpha, spv::Id constant_color, spv::Id constant_alpha) {
  // Compute the condition before OpSelectionMerge, which must be the penultimate instruction.
  SPIRVBuilder::IfBuilder factor_not_zero_if(
      builder_->createBinOp(
          spv::OpINotEqual, type_bool, factor,
          builder_->makeUintConstant(std::to_underlying(xenos::BlendFactor::kZero))),
      spv::SelectionControlDontFlattenMask, *builder_);

  spv::Block& block_factor_head = *builder_->getBuildPoint();
  spv::Block& block_factor_one = builder_->makeNewBlock();
  std::array<spv::Block*, 3> color_factor_blocks;
  std::array<spv::Block*, 3> one_minus_color_factor_blocks;
  std::array<spv::Block*, 3> alpha_factor_blocks;
  std::array<spv::Block*, 3> one_minus_alpha_factor_blocks;
  color_factor_blocks[0] = &builder_->makeNewBlock();
  one_minus_color_factor_blocks[0] = &builder_->makeNewBlock();
  alpha_factor_blocks[0] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[0] = &builder_->makeNewBlock();
  color_factor_blocks[1] = &builder_->makeNewBlock();
  one_minus_color_factor_blocks[1] = &builder_->makeNewBlock();
  alpha_factor_blocks[1] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[1] = &builder_->makeNewBlock();
  color_factor_blocks[2] = &builder_->makeNewBlock();
  one_minus_color_factor_blocks[2] = &builder_->makeNewBlock();
  alpha_factor_blocks[2] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[2] = &builder_->makeNewBlock();
  spv::Block& block_factor_source_alpha_saturate = builder_->makeNewBlock();
  spv::Block& block_factor_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_factor_merge, spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> factor_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    factor_switch_op->addIdOperand(factor);
    factor_switch_op->addIdOperand(block_factor_one.getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kSrcColor));
    factor_switch_op->addIdOperand(color_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusSrcColor));
    factor_switch_op->addIdOperand(one_minus_color_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kSrcAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusSrcAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kDstColor));
    factor_switch_op->addIdOperand(color_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusDstColor));
    factor_switch_op->addIdOperand(one_minus_color_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kDstAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusDstAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kConstantColor));
    factor_switch_op->addIdOperand(color_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        static_cast<i32>(xenos::BlendFactor::kOneMinusConstantColor));
    factor_switch_op->addIdOperand(one_minus_color_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kConstantAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        static_cast<i32>(xenos::BlendFactor::kOneMinusConstantAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kSrcAlphaSaturate));
    factor_switch_op->addIdOperand(block_factor_source_alpha_saturate.getId());
    builder_->getBuildPoint()->addInstruction(std::move(factor_switch_op));
  }
  block_factor_one.addPredecessor(&block_factor_head);
  for (u32 i = 0; i < 3; ++i) {
    color_factor_blocks[i]->addPredecessor(&block_factor_head);
    one_minus_color_factor_blocks[i]->addPredecessor(&block_factor_head);
    alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
    one_minus_alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
  }
  block_factor_source_alpha_saturate.addPredecessor(&block_factor_head);

  builder_->setBuildPoint(&block_factor_one);
  builder_->createBranch(&block_factor_merge);

  std::array<spv::Id, 3> color_factors = {
      source_color,
      dest_color,
      constant_color,
  };
  std::array<spv::Id, 3> alpha_factors = {
      source_alpha,
      dest_alpha,
      constant_alpha,
  };
  std::array<spv::Id, 3> color_factor_results;
  std::array<spv::Id, 3> one_minus_color_factor_results;
  std::array<spv::Id, 3> alpha_factor_results;
  std::array<spv::Id, 3> one_minus_alpha_factor_results;
  for (u32 i = 0; i < 3; ++i) {
    spv::Id color_factor = color_factors[i];
    spv::Id alpha_factor = alpha_factors[i];

    {
      builder_->setBuildPoint(color_factor_blocks[i]);
      color_factor_results[i] =
          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float3, value, color_factor);
      builder_->createBranch(&block_factor_merge);
    }

    {
      builder_->setBuildPoint(one_minus_color_factor_blocks[i]);
      one_minus_color_factor_results[i] = builder_->CreateNoContractionBinOp(
          spv::OpFMul, type_float3, value,
          builder_->CreateNoContractionBinOp(spv::OpFSub, type_float3, const_float3_1,
                                             color_factor));
      builder_->createBranch(&block_factor_merge);
    }

    {
      builder_->setBuildPoint(alpha_factor_blocks[i]);
      alpha_factor_results[i] = builder_->CreateNoContractionBinOp(
          spv::OpVectorTimesScalar, type_float3, value, alpha_factor);
      builder_->createBranch(&block_factor_merge);
    }

    {
      builder_->setBuildPoint(one_minus_alpha_factor_blocks[i]);
      one_minus_alpha_factor_results[i] = builder_->CreateNoContractionBinOp(
          spv::OpVectorTimesScalar, type_float3, value,
          builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, const_float_1, alpha_factor));
      builder_->createBranch(&block_factor_merge);
    }
  }

  spv::Id result_source_alpha_saturate;
  {
    builder_->setBuildPoint(&block_factor_source_alpha_saturate);
    result_source_alpha_saturate = builder_->CreateNoContractionBinOp(
        spv::OpVectorTimesScalar, type_float3, value,
        builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NMin,
                                       source_alpha,
                                       builder_->CreateNoContractionBinOp(
                                           spv::OpFSub, type_float, const_float_1, dest_alpha)));
    builder_->createBranch(&block_factor_merge);
  }

  builder_->setBuildPoint(&block_factor_merge);
  id_vector_temp_.clear();
  id_vector_temp_.reserve(size_t{2} * 14);
  id_vector_temp_.push_back(value);
  id_vector_temp_.push_back(block_factor_one.getId());
  for (u32 i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(color_factor_results[i]);
    id_vector_temp_.push_back(color_factor_blocks[i]->getId());
    id_vector_temp_.push_back(one_minus_color_factor_results[i]);
    id_vector_temp_.push_back(one_minus_color_factor_blocks[i]->getId());
    id_vector_temp_.push_back(alpha_factor_results[i]);
    id_vector_temp_.push_back(alpha_factor_blocks[i]->getId());
    id_vector_temp_.push_back(one_minus_alpha_factor_results[i]);
    id_vector_temp_.push_back(one_minus_alpha_factor_blocks[i]->getId());
  }
  id_vector_temp_.push_back(result_source_alpha_saturate);
  id_vector_temp_.push_back(block_factor_source_alpha_saturate.getId());
  spv::Id result_unclamped = builder_->createOp(spv::OpPhi, type_float3, id_vector_temp_);
  spv::Id result = FSIFlushNaNAndClampForBlending(result_unclamped, is_fixed_point, clamp_min_value,
                                                  clamp_max_value);

  factor_not_zero_if.MakeEndIf();

  return factor_not_zero_if.CreateMergePhi(result, const_float3_0);
}

spv::Id SPIRVShaderTranslator::FSIApplyAlphaBlendFactor(spv::Id value, spv::Id is_fixed_point,
                                                        spv::Id clamp_min_value,
                                                        spv::Id clamp_max_value, spv::Id factor,
                                                        spv::Id source_alpha, spv::Id dest_alpha,
                                                        spv::Id constant_alpha) {
  // Compute the condition before OpSelectionMerge, which must be the penultimate instruction.
  SPIRVBuilder::IfBuilder factor_not_zero_if(
      builder_->createBinOp(
          spv::OpINotEqual, type_bool, factor,
          builder_->makeUintConstant(std::to_underlying(xenos::BlendFactor::kZero))),
      spv::SelectionControlDontFlattenMask, *builder_);

  spv::Block& block_factor_head = *builder_->getBuildPoint();
  spv::Block& block_factor_one = builder_->makeNewBlock();
  std::array<spv::Block*, 3> alpha_factor_blocks;
  std::array<spv::Block*, 3> one_minus_alpha_factor_blocks;
  alpha_factor_blocks[0] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[0] = &builder_->makeNewBlock();
  alpha_factor_blocks[1] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[1] = &builder_->makeNewBlock();
  alpha_factor_blocks[2] = &builder_->makeNewBlock();
  one_minus_alpha_factor_blocks[2] = &builder_->makeNewBlock();
  spv::Block& block_factor_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_factor_merge, spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> factor_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    // The alpha factor of kSrcAlphaSaturate is 1.
    factor_switch_op->addIdOperand(factor);
    factor_switch_op->addIdOperand(block_factor_one.getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kSrcColor));
    factor_switch_op->addIdOperand(alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusSrcColor));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kSrcAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusSrcAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[0]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kDstColor));
    factor_switch_op->addIdOperand(alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusDstColor));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kDstAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kOneMinusDstAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[1]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kConstantColor));
    factor_switch_op->addIdOperand(alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        static_cast<i32>(xenos::BlendFactor::kOneMinusConstantColor));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendFactor::kConstantAlpha));
    factor_switch_op->addIdOperand(alpha_factor_blocks[2]->getId());
    factor_switch_op->addImmediateOperand(
        static_cast<i32>(xenos::BlendFactor::kOneMinusConstantAlpha));
    factor_switch_op->addIdOperand(one_minus_alpha_factor_blocks[2]->getId());
    builder_->getBuildPoint()->addInstruction(std::move(factor_switch_op));
  }
  block_factor_one.addPredecessor(&block_factor_head);
  for (u32 i = 0; i < 3; ++i) {
    alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
    one_minus_alpha_factor_blocks[i]->addPredecessor(&block_factor_head);
  }

  builder_->setBuildPoint(&block_factor_one);
  builder_->createBranch(&block_factor_merge);

  std::array<spv::Id, 3> alpha_factors = {
      source_alpha,
      dest_alpha,
      constant_alpha,
  };
  std::array<spv::Id, 3> alpha_factor_results;
  std::array<spv::Id, 3> one_minus_alpha_factor_results;
  for (u32 i = 0; i < 3; ++i) {
    spv::Id alpha_factor = alpha_factors[i];

    {
      builder_->setBuildPoint(alpha_factor_blocks[i]);
      alpha_factor_results[i] =
          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, value, alpha_factor);
      builder_->createBranch(&block_factor_merge);
    }

    {
      builder_->setBuildPoint(one_minus_alpha_factor_blocks[i]);
      one_minus_alpha_factor_results[i] = builder_->CreateNoContractionBinOp(
          spv::OpFMul, type_float, value,
          builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, const_float_1, alpha_factor));
      builder_->createBranch(&block_factor_merge);
    }
  }

  builder_->setBuildPoint(&block_factor_merge);
  id_vector_temp_.clear();
  id_vector_temp_.reserve(size_t{2} * 7);
  id_vector_temp_.push_back(value);
  id_vector_temp_.push_back(block_factor_one.getId());
  for (u32 i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(alpha_factor_results[i]);
    id_vector_temp_.push_back(alpha_factor_blocks[i]->getId());
    id_vector_temp_.push_back(one_minus_alpha_factor_results[i]);
    id_vector_temp_.push_back(one_minus_alpha_factor_blocks[i]->getId());
  }
  spv::Id result_unclamped = builder_->createOp(spv::OpPhi, type_float, id_vector_temp_);
  spv::Id result = FSIFlushNaNAndClampForBlending(result_unclamped, is_fixed_point, clamp_min_value,
                                                  clamp_max_value);

  factor_not_zero_if.MakeEndIf();

  return factor_not_zero_if.CreateMergePhi(result, const_float_0);
}

spv::Id SPIRVShaderTranslator::FSIBlendColorOrAlphaWithUnclampedResult(
    spv::Id is_fixed_point, spv::Id clamp_min_value, spv::Id clamp_max_value,
    spv::Id source_color_clamped, spv::Id source_alpha_clamped, spv::Id dest_color,
    spv::Id dest_alpha, spv::Id constant_color_clamped, spv::Id constant_alpha_clamped,
    spv::Id equation, spv::Id source_factor, spv::Id dest_factor) {
  bool is_alpha = source_color_clamped == spv::NoResult;
  REX_ASSERT(
      !(!is_alpha && (dest_color == spv::NoResult || constant_color_clamped == spv::NoResult)));
  REX_ASSERT(
      !(is_alpha && (dest_color != spv::NoResult || constant_color_clamped != spv::NoResult)));
  spv::Id value_type = is_alpha ? type_float : type_float3;

  // The factors apply to MIN and MAX as well.
  spv::Id term_source, term_dest;
  if (is_alpha) {
    term_source = FSIApplyAlphaBlendFactor(source_alpha_clamped, is_fixed_point, clamp_min_value,
                                           clamp_max_value, source_factor, source_alpha_clamped,
                                           dest_alpha, constant_alpha_clamped);
    term_dest = FSIApplyAlphaBlendFactor(dest_alpha, is_fixed_point, clamp_min_value,
                                         clamp_max_value, dest_factor, source_alpha_clamped,
                                         dest_alpha, constant_alpha_clamped);
  } else {
    term_source = FSIApplyColorBlendFactor(source_color_clamped, is_fixed_point, clamp_min_value,
                                           clamp_max_value, source_factor, source_color_clamped,
                                           source_alpha_clamped, dest_color, dest_alpha,
                                           constant_color_clamped, constant_alpha_clamped);
    term_dest = FSIApplyColorBlendFactor(dest_color, is_fixed_point, clamp_min_value,
                                         clamp_max_value, dest_factor, source_color_clamped,
                                         source_alpha_clamped, dest_color, dest_alpha,
                                         constant_color_clamped, constant_alpha_clamped);
  }

  spv::Block& block_equation_head = *builder_->getBuildPoint();
  spv::Block& block_equation_add = builder_->makeNewBlock();
  spv::Block& block_equation_subtract = builder_->makeNewBlock();
  spv::Block& block_equation_reverse_subtract = builder_->makeNewBlock();
  spv::Block& block_equation_min = builder_->makeNewBlock();
  spv::Block& block_equation_max = builder_->makeNewBlock();
  spv::Block& block_equation_merge = builder_->makeNewBlock();
  builder_->createSelectionMerge(&block_equation_merge, spv::SelectionControlDontFlattenMask);
  {
    std::unique_ptr<spv::Instruction> equation_switch_op =
        std::make_unique<spv::Instruction>(spv::OpSwitch);
    equation_switch_op->addIdOperand(equation);
    equation_switch_op->addIdOperand(block_equation_add.getId());
    equation_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendOp::kSubtract));
    equation_switch_op->addIdOperand(block_equation_subtract.getId());
    equation_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendOp::kRevSubtract));
    equation_switch_op->addIdOperand(block_equation_reverse_subtract.getId());
    equation_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendOp::kMin));
    equation_switch_op->addIdOperand(block_equation_min.getId());
    equation_switch_op->addImmediateOperand(static_cast<i32>(xenos::BlendOp::kMax));
    equation_switch_op->addIdOperand(block_equation_max.getId());
    builder_->getBuildPoint()->addInstruction(std::move(equation_switch_op));
  }
  block_equation_add.addPredecessor(&block_equation_head);
  block_equation_subtract.addPredecessor(&block_equation_head);
  block_equation_reverse_subtract.addPredecessor(&block_equation_head);
  block_equation_min.addPredecessor(&block_equation_head);
  block_equation_max.addPredecessor(&block_equation_head);

  builder_->setBuildPoint(&block_equation_add);
  spv::Id result_add =
      builder_->CreateNoContractionBinOp(spv::OpFAdd, value_type, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  builder_->setBuildPoint(&block_equation_subtract);
  spv::Id result_subtract =
      builder_->CreateNoContractionBinOp(spv::OpFSub, value_type, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  builder_->setBuildPoint(&block_equation_reverse_subtract);
  spv::Id result_reverse_subtract =
      builder_->CreateNoContractionBinOp(spv::OpFSub, value_type, term_dest, term_source);
  builder_->createBranch(&block_equation_merge);

  builder_->setBuildPoint(&block_equation_min);
  spv::Id result_min = builder_->CreateBinBuiltinCall(value_type, ext_inst_glsl_std_450_,
                                                      GLSLstd450FMin, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  builder_->setBuildPoint(&block_equation_max);
  spv::Id result_max = builder_->CreateBinBuiltinCall(value_type, ext_inst_glsl_std_450_,
                                                      GLSLstd450FMax, term_source, term_dest);
  builder_->createBranch(&block_equation_merge);

  builder_->setBuildPoint(&block_equation_merge);
  id_vector_temp_.clear();
  id_vector_temp_.reserve(size_t{2} * 5);
  id_vector_temp_.push_back(result_add);
  id_vector_temp_.push_back(block_equation_add.getId());
  id_vector_temp_.push_back(result_subtract);
  id_vector_temp_.push_back(block_equation_subtract.getId());
  id_vector_temp_.push_back(result_reverse_subtract);
  id_vector_temp_.push_back(block_equation_reverse_subtract.getId());
  id_vector_temp_.push_back(result_min);
  id_vector_temp_.push_back(block_equation_min.getId());
  id_vector_temp_.push_back(result_max);
  id_vector_temp_.push_back(block_equation_max.getId());
  return builder_->createOp(spv::OpPhi, value_type, id_vector_temp_);
}

spv::Id SPIRVShaderTranslator::ReplaceNaNWithInfinity(spv::Id color, spv::Id color_unbiased,
                                                      spv::Id condition) {
  spv::Id is_nan = builder_->createUnaryOp(spv::OpIsNan, type_bool4, color_unbiased);
  if (condition != spv::NoResult) {
    is_nan = builder_->createBinOp(spv::OpLogicalAnd, type_bool4, is_nan,
                                   builder_->smearScalar(spv::NoPrecision, condition, type_bool4));
  }
  // The sign is the console's only with its arithmetic. Otherwise all NaNs are like those that the
  // console generates, which are negative.
  const spv::Id infinity_bits =
      StepsTowardZero() ? builder_->createBinOp(
                              spv::OpBitwiseAnd, type_uint4,
                              builder_->createUnaryOp(spv::OpBitcast, type_uint4, color_unbiased),
                              builder_->SmearUintConstant(0xFF800000, type_uint4))
                        : builder_->SmearUintConstant(0xFF800000, type_uint4);
  const spv::Id infinity = builder_->createUnaryOp(spv::OpBitcast, type_float4, infinity_bits);
  return builder_->createTriOp(spv::OpSelect, type_float4, is_nan, infinity, color);
}

spv::Id SPIRVShaderTranslator::RoundToFloat16(spv::Id color) {
  auto make_float4 = [this](f32 value) {
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, builder_->makeFloatConstant(value));
    return builder_->makeCompositeConstant(type_float4, id_vector_temp_);
  };
  auto uint_op = [this](spv::Op op, spv::Id value, u32 constant) {
    return builder_->createBinOp(op, type_uint4, value,
                                 builder_->SmearUintConstant(constant, type_uint4));
  };
  spv::Id magnitude = builder_->CreateBinBuiltinCall(
      type_float4, ext_inst_glsl_std_450_, GLSLstd450FMin,
      builder_->CreateUnaryBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FAbs, color),
      make_float4(float16::kIeeeMax));
  spv::Id magnitude_bits = builder_->createUnaryOp(spv::OpBitcast, type_uint4, magnitude);
  // From 2^-14, 13 bits are rounded away.
  spv::Id normal = builder_->createUnaryOp(
      spv::OpBitcast, type_float4,
      uint_op(
          spv::OpBitwiseAnd,
          builder_->createBinOp(
              spv::OpIAdd, type_uint4, uint_op(spv::OpIAdd, magnitude_bits, 0xFFF),
              uint_op(spv::OpBitwiseAnd, uint_op(spv::OpShiftRightLogical, magnitude_bits, 13), 1)),
          ~u32{0x1FFF}));
  // Below, the last bit is 2^-24 in a denormal float16, as in a float32 from 0.5.
  spv::Id denormal = builder_->CreateNoContractionBinOp(
      spv::OpFMul, type_float4,
      builder_->createUnaryOp(spv::OpConvertUToF, type_float4,
                              uint_op(spv::OpISub,
                                      builder_->createUnaryOp(spv::OpBitcast, type_uint4,
                                                              builder_->CreateNoContractionBinOp(
                                                                  spv::OpFAdd, type_float4,
                                                                  magnitude, make_float4(0.5f))),
                                      0x3F000000)),
      make_float4(0x1p-24f));
  spv::Id rounded = builder_->createTriOp(
      spv::OpSelect, type_float4,
      builder_->createBinOp(spv::OpULessThan, type_bool4, magnitude_bits,
                            builder_->SmearUintConstant(0x38800000, type_uint4)),
      denormal, normal);
  rounded = builder_->createUnaryOp(
      spv::OpBitcast, type_float4,
      builder_->createBinOp(
          spv::OpBitwiseOr, type_uint4,
          builder_->createUnaryOp(spv::OpBitcast, type_uint4, rounded),
          uint_op(spv::OpBitwiseAnd, builder_->createUnaryOp(spv::OpBitcast, type_uint4, color),
                  0x80000000)));
  return builder_->createTriOp(spv::OpSelect, type_float4,
                               builder_->createUnaryOp(spv::OpIsNan, type_bool4, color),
                               const_float4_0, rounded);
}

spv::Id SPIRVShaderTranslator::ConvertHostRenderTargetColor(spv::Id color, spv::Id color_unbiased,
                                                            spv::Id color_exp_bias,
                                                            u32 color_target_index) {
  auto make_float4 = [this](f32 value) {
    id_vector_temp_.clear();
    id_vector_temp_.resize(4, builder_->makeFloatConstant(value));
    return builder_->makeCompositeConstant(type_float4, id_vector_temp_);
  };
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantColorConversion));
  id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<i32>(color_target_index)));
  spv::Id unorm_max_packed =
      builder_->createLoad(builder_->createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants_, id_vector_temp_),
                           spv::NoPrecision);
  SPIRVBuilder::IfBuilder if_converted(
      builder_->createBinOp(spv::OpINotEqual, type_bool, unorm_max_packed, const_uint_0_),
      spv::SelectionControlDontFlattenMask, *builder_);
  auto has_flag = [&](u32 flag) {
    return builder_->createBinOp(
        spv::OpINotEqual, type_bool,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint, unorm_max_packed,
                              builder_->makeUintConstant(flag)),
        const_uint_0_);
  };
  SPIRVBuilder::IfBuilder if_float16(has_flag(host_render_target_color::kFloat16),
                                     spv::SelectionControlDontFlattenMask, *builder_);
  spv::Id color_float16;
  { color_float16 = RoundToFloat16(color); }
  if_float16.MakeBeginElse();
  // Without 10 fraction bits, the host converts 16-bit fixed colors.
  std::optional<SPIRVBuilder::IfBuilder> if_fixed16;
  spv::Id color_fixed16 = spv::NoResult;
  if (fixed16_s5_10_) {
    if_fixed16.emplace(has_flag(host_render_target_color::kFixed16),
                       spv::SelectionControlDontFlattenMask, *builder_);
    // The scale is the exact power of 2 times 1024.
    spv::Id color_scaled = builder_->CreateNoContractionBinOp(
        spv::OpVectorTimesScalar, type_float4, color_unbiased,
        builder_->CreateNoContractionBinOp(
            spv::OpFMul, type_float, color_exp_bias,
            builder_->makeFloatConstant(host_render_target_color::kFixed16Scale)));
    color_fixed16 = builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float4,
        builder_->CreateUnaryBuiltinCall(
            type_float4, ext_inst_glsl_std_450_, GLSLstd450Floor,
            builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float4, color_scaled,
                                               make_float4(0.5f))),
        make_float4(1.0f / host_render_target_color::kFixed16Scale));
    color_fixed16 = ReplaceNaNWithInfinity(color_fixed16, color_unbiased, spv::NoResult);
    if_fixed16->MakeBeginElse();
  }
  spv::Id color_unorm;
  {
    spv::Id unorm_max_rgb = builder_->createBinOp(spv::OpBitwiseAnd, type_uint, unorm_max_packed,
                                                  builder_->makeUintConstant(0xFFFF));
    spv::Id unorm_max_alpha = builder_->createBinOp(
        spv::OpShiftRightLogical, type_uint, unorm_max_packed, builder_->makeUintConstant(16));
    id_vector_temp_.clear();
    id_vector_temp_.resize(3, unorm_max_rgb);
    id_vector_temp_.push_back(unorm_max_alpha);
    spv::Id unorm_max = builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
    spv::Id color_clamped =
        builder_->CreateTriBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FClamp,
                                       ReplaceNaNWithInfinity(color, color_unbiased, spv::NoResult),
                                       const_float4_0, const_float4_1);
    // t is the clamped color truncated to 23 fraction bits, rounded as floor(t * max / 2^23 + 1/2).
    spv::Id color_fixed = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint4,
        builder_->CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float4, color_clamped,
                                           builder_->makeFloatConstant(8388608.0f)));
    spv::Id color_unorm_uint = builder_->createBinOp(
        spv::OpShiftRightLogical, type_uint4,
        builder_->createBinOp(
            spv::OpIAdd, type_uint4,
            builder_->createBinOp(
                spv::OpIMul, type_uint4,
                builder_->createBinOp(spv::OpShiftRightLogical, type_uint4, color_fixed,
                                      builder_->SmearUintConstant(11, type_uint4)),
                unorm_max),
            builder_->createBinOp(
                spv::OpShiftRightLogical, type_uint4,
                builder_->createBinOp(
                    spv::OpIAdd, type_uint4,
                    builder_->createBinOp(
                        spv::OpIMul, type_uint4,
                        builder_->createBinOp(spv::OpBitwiseAnd, type_uint4, color_fixed,
                                              builder_->SmearUintConstant(0x7FF, type_uint4)),
                        unorm_max),
                    builder_->SmearUintConstant(UINT32_C(1) << 22, type_uint4)),
                builder_->SmearUintConstant(11, type_uint4))),
        builder_->SmearUintConstant(12, type_uint4));
    // The unorm value times the reciprocal of the maximum, which the host converts back exactly.
    spv::Id unorm_max_reciprocal = builder_->createTriOp(
        spv::OpSelect, type_float4,
        builder_->createBinOp(spv::OpIEqual, type_bool4, unorm_max,
                              builder_->SmearUintConstant(255, type_uint4)),
        make_float4(1.0f / 255.0f),
        builder_->createTriOp(spv::OpSelect, type_float4,
                              builder_->createBinOp(spv::OpIEqual, type_bool4, unorm_max,
                                                    builder_->SmearUintConstant(1023, type_uint4)),
                              make_float4(1.0f / 1023.0f), make_float4(1.0f / 3.0f)));
    color_unorm = builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float4,
        builder_->createUnaryOp(spv::OpConvertUToF, type_float4, color_unorm_uint),
        unorm_max_reciprocal);
  }
  if (if_fixed16) {
    if_fixed16->MakeEndIf();
    color_unorm = if_fixed16->CreateMergePhi(color_fixed16, color_unorm);
  }
  if_float16.MakeEndIf();
  const spv::Id color_converted = if_float16.CreateMergePhi(color_float16, color_unorm);
  if_converted.MakeEndIf();
  return if_converted.CreateMergePhi(color_converted, color);
}

void SPIRVShaderTranslator::FSICountZpdSamples() {
  REX_ASSERT(var_main_fsi_zpd_samples_ != spv::NoResult);
  // Bits 0:3 are the samples that passed, 4:7 the deferred depth and stencil writes.
  builder_->createStore(
      builder_->createBinOp(
          spv::OpIAdd, type_uint, builder_->createLoad(var_main_fsi_zpd_samples_, spv::NoPrecision),
          builder_->createUnaryOp(
              spv::OpBitCount, type_uint,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, main_fsi_sample_mask_,
                                    builder_->makeUintConstant((UINT32_C(1) << 4) - 1)))),
      var_main_fsi_zpd_samples_);
}

void SPIRVShaderTranslator::FSIAddZpdSamples() {
  REX_ASSERT(var_main_fsi_zpd_samples_ != spv::NoResult && buffer_zpd_counter_ != spv::NoResult);
  REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
  spv::Id sample_count = builder_->createLoad(var_main_fsi_zpd_samples_, spv::NoPrecision);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantZpdCounterIndex));
  spv::Id counter_index =
      builder_->createLoad(builder_->createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants_, id_vector_temp_),
                           spv::NoPrecision);
  SPIRVBuilder::IfBuilder if_samples_counted(
      builder_->createBinOp(
          spv::OpLogicalAnd, type_bool,
          builder_->createBinOp(spv::OpINotEqual, type_bool, counter_index,
                                builder_->makeUintConstant(zpd_interlock_counter::kNoSlot)),
          builder_->createBinOp(spv::OpINotEqual, type_bool, sample_count, const_uint_0_)),
      spv::SelectionControlDontFlattenMask, *builder_);
  // The copy of the pixel's position in a 4x4 tile.
  spv::Id const_uint_3 = builder_->makeUintConstant(3);
  auto tile_coordinate = [&](i32 component) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(component));
    return builder_->createBinOp(
        spv::OpBitwiseAnd, type_uint,
        builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint,
            builder_->createLoad(
                builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                            id_vector_temp_),
                spv::NoPrecision)),
        const_uint_3);
  };
  spv::Id copy_index = builder_->createBinOp(
      spv::OpBitwiseOr, type_uint, tile_coordinate(0),
      builder_->createBinOp(spv::OpShiftLeftLogical, type_uint, tile_coordinate(1),
                            builder_->makeUintConstant(2)));
  spv::Id counter_word = builder_->createBinOp(
      spv::OpIAdd, type_uint,
      builder_->createBinOp(spv::OpIMul, type_uint, counter_index,
                            builder_->makeUintConstant(zpd_interlock_counter::kSlotWords)),
      builder_->createBinOp(spv::OpIMul, type_uint, copy_index,
                            builder_->makeUintConstant(zpd_interlock_counter::kCopyStrideWords)));
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  id_vector_temp_.push_back(builder_->createUnaryOp(spv::OpBitcast, type_int, counter_word));
  builder_->CreateQuadOp(spv::OpAtomicIAdd, type_uint,
                         builder_->createAccessChain(features_.spirv_version >= spv::Spv_1_3
                                                         ? spv::StorageClassStorageBuffer
                                                         : spv::StorageClassUniform,
                                                     buffer_zpd_counter_, id_vector_temp_),
                         builder_->makeUintConstant(static_cast<u32>(spv::ScopeDevice)),
                         const_uint_0_, sample_count);
  if_samples_counted.MakeEndIf();
}

bool SPIRVShaderTranslator::FSIBlendsInFixed10(xenos::ColorRenderTargetFormat format) const {
  return interlock_fixed_point_blend_ && interlock_fixed_blend::IsFixed10Format(format);
}

spv::Id SPIRVShaderTranslator::FSIFloatToUnorm(spv::Id value, u32 bits) {
  spv::Id float_type = builder_->getTypeId(value);
  u32 component_count = static_cast<u32>(builder_->getNumTypeConstituents(float_type));
  spv::Id uint_type = type_uint_vectors[component_count - 1];
  spv::Id bool_type = type_bool_vectors[component_count - 1];
  spv::Id float_0 = const_float_vectors_0[component_count - 1];
  spv::Id float_1 = const_float_vectors_1[component_count - 1];

  // See ReplaceNaNWithInfinity.
  spv::Id nan_value = float_0;
  if (StepsTowardZero()) {
    spv::Id negative = builder_->createBinOp(
        spv::OpINotEqual, bool_type,
        builder_->createBinOp(spv::OpShiftRightLogical, uint_type,
                              builder_->createUnaryOp(spv::OpBitcast, uint_type, value),
                              builder_->SmearUintConstant(31, uint_type)),
        builder_->SmearUintConstant(0, uint_type));
    nan_value = builder_->createTriOp(spv::OpSelect, float_type, negative, float_0, float_1);
  }
  value = builder_->createTriOp(spv::OpSelect, float_type,
                                builder_->createUnaryOp(spv::OpIsNan, bool_type, value), nan_value,
                                value);
  // x * 2^23 is exact, so the conversion truncates to 23 fraction bits.
  spv::Id truncated = builder_->createUnaryOp(
      spv::OpConvertFToU, uint_type,
      builder_->CreateNoContractionBinOp(
          component_count == 1 ? spv::OpFMul : spv::OpVectorTimesScalar, float_type,
          builder_->CreateTriBuiltinCall(float_type, ext_inst_glsl_std_450_, GLSLstd450FClamp,
                                         value, float_0, float_1),
          builder_->makeFloatConstant(8388608.0f)));
  // floor(truncated * max / 2^23 + 1/2) in 32 bits, truncated split at bit 12.
  spv::Id max_value = builder_->SmearUintConstant((UINT32_C(1) << bits) - 1, uint_type);
  spv::Id high =
      builder_->createBinOp(spv::OpIMul, uint_type,
                            builder_->createBinOp(spv::OpShiftRightLogical, uint_type, truncated,
                                                  builder_->SmearUintConstant(12, uint_type)),
                            max_value);
  spv::Id low = builder_->createBinOp(
      spv::OpShiftRightLogical, uint_type,
      builder_->createBinOp(
          spv::OpIAdd, uint_type,
          builder_->createBinOp(
              spv::OpIMul, uint_type,
              builder_->createBinOp(spv::OpBitwiseAnd, uint_type, truncated,
                                    builder_->SmearUintConstant(0xFFF, uint_type)),
              max_value),
          builder_->SmearUintConstant(UINT32_C(1) << 22, uint_type)),
      builder_->SmearUintConstant(12, uint_type));
  return builder_->createBinOp(spv::OpShiftRightLogical, uint_type,
                               builder_->createBinOp(spv::OpIAdd, uint_type, high, low),
                               builder_->SmearUintConstant(11, uint_type));
}

spv::Id SPIRVShaderTranslator::FSIWiden8To10(spv::Id value) {
  spv::Id type = builder_->getTypeId(value);
  return builder_->createBinOp(spv::OpBitwiseOr, type,
                               builder_->createBinOp(spv::OpShiftLeftLogical, type, value,
                                                     builder_->SmearUintConstant(2, type)),
                               builder_->createBinOp(spv::OpShiftRightLogical, type, value,
                                                     builder_->SmearUintConstant(6, type)));
}

spv::Id SPIRVShaderTranslator::FSILinearToGamma8(spv::Id linear) {
  auto segment = [&](u32 shift, u32 offset) {
    return builder_->createBinOp(
        spv::OpIAdd, type_uint3,
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint3, linear,
                              builder_->SmearUintConstant(shift, type_uint3)),
        builder_->SmearUintConstant(offset, type_uint3));
  };
  auto below = [&](u32 threshold) {
    return builder_->createBinOp(spv::OpULessThan, type_bool3, linear,
                                 builder_->SmearUintConstant(threshold, type_uint3));
  };
  spv::Id gamma = segment(3, 128);
  gamma = builder_->createTriOp(spv::OpSelect, type_uint3, below(512), segment(2, 64), gamma);
  gamma = builder_->createTriOp(spv::OpSelect, type_uint3, below(128), segment(1, 32), gamma);
  return builder_->createTriOp(spv::OpSelect, type_uint3, below(64), linear, gamma);
}

spv::Id SPIRVShaderTranslator::FSIGamma8ToLinear10(spv::Id gamma) {
  auto below = [&](u32 threshold) {
    return builder_->createBinOp(spv::OpULessThan, type_bool3, gamma,
                                 builder_->SmearUintConstant(threshold, type_uint3));
  };
  spv::Id below_64 = below(64);
  spv::Id below_96 = below(96);
  spv::Id below_192 = below(192);
  auto select = [&](u32 value_64, u32 value_96, u32 value_192, u32 value_256) {
    spv::Id value = builder_->createTriOp(spv::OpSelect, type_uint3, below_192,
                                          builder_->SmearUintConstant(value_192, type_uint3),
                                          builder_->SmearUintConstant(value_256, type_uint3));
    value = builder_->createTriOp(spv::OpSelect, type_uint3, below_96,
                                  builder_->SmearUintConstant(value_96, type_uint3), value);
    return builder_->createTriOp(spv::OpSelect, type_uint3, below_64,
                                 builder_->SmearUintConstant(value_64, type_uint3), value);
  };
  // Each segment scaled back by its shift, plus the bits the shift dropped.
  spv::Id shift = select(0, 1, 2, 3);
  spv::Id linear = builder_->createBinOp(
      spv::OpISub, type_uint3,
      builder_->createBinOp(spv::OpShiftLeftLogical, type_uint3, gamma, shift),
      select(0, 64, 256, 1024));
  return builder_->createBinOp(
      spv::OpIAdd, type_uint3, linear,
      builder_->createBinOp(
          spv::OpShiftRightLogical, type_uint3,
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint3, linear, shift),
          builder_->SmearUintConstant(10, type_uint3)));
}

spv::Id SPIRVShaderTranslator::FSISourceToFixed10(spv::Id color,
                                                  xenos::ColorRenderTargetFormat format) {
  REX_ASSERT(interlock_fixed_blend::IsFixed10Format(format));
  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(2);
  spv::Id rgb =
      builder_->createRvalueSwizzle(spv::NoPrecision, type_float3, color, uint_vector_temp_);
  spv::Id alpha = builder_->createCompositeExtract(color, type_float, 3);
  spv::Id rgb10;
  spv::Id alpha10;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      rgb10 = FSIWiden8To10(FSIFloatToUnorm(rgb, 8));
      alpha10 = FSIWiden8To10(FSIFloatToUnorm(alpha, 8));
      break;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      // Through the stored gamma, then back to linear.
      rgb10 = FSIGamma8ToLinear10(FSILinearToGamma8(FSIFloatToUnorm(rgb, 10)));
      alpha10 = FSIWiden8To10(FSIFloatToUnorm(alpha, 8));
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      rgb10 = FSIFloatToUnorm(rgb, 10);
      alpha10 = builder_->createBinOp(spv::OpIMul, type_uint, FSIFloatToUnorm(alpha, 2),
                                      builder_->makeUintConstant(0x155));
      break;
    default:
      // AS_10_10_10_10 keeps the source alpha at 10 bits.
      rgb10 = FSIFloatToUnorm(rgb, 10);
      alpha10 = FSIFloatToUnorm(alpha, 10);
      break;
  }
  id_vector_temp_.clear();
  for (u32 i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(builder_->createCompositeExtract(rgb10, type_uint, i));
  }
  id_vector_temp_.push_back(alpha10);
  return builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
}

spv::Id SPIRVShaderTranslator::FSIUnpackToFixed10(spv::Id packed,
                                                  xenos::ColorRenderTargetFormat format) {
  REX_ASSERT(interlock_fixed_blend::IsFixed10Format(format));
  bool is_8bpc = interlock_fixed_blend::Is8bpc(format);
  u32 width = is_8bpc ? 8 : 10;
  spv::Id width_id = builder_->makeUintConstant(width);
  id_vector_temp_.clear();
  for (u32 i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, packed,
                                                    builder_->makeUintConstant(width * i),
                                                    width_id));
  }
  spv::Id rgb = builder_->createCompositeConstruct(type_uint3, id_vector_temp_);
  spv::Id alpha = builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, packed,
                                        builder_->makeUintConstant(is_8bpc ? 24 : 30),
                                        builder_->makeUintConstant(is_8bpc ? 8 : 2));
  if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
    rgb = FSIGamma8ToLinear10(rgb);
  } else if (is_8bpc) {
    rgb = FSIWiden8To10(rgb);
  }
  alpha = is_8bpc ? FSIWiden8To10(alpha)
                  : builder_->createBinOp(spv::OpIMul, type_uint, alpha,
                                          builder_->makeUintConstant(0x155));
  id_vector_temp_.clear();
  for (u32 i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(builder_->createCompositeExtract(rgb, type_uint, i));
  }
  id_vector_temp_.push_back(alpha);
  return builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
}

spv::Id SPIRVShaderTranslator::FSIBlendFactorFixed10(spv::Id factor, bool is_alpha, spv::Id source,
                                                     spv::Id dest, spv::Id constant) {
  spv::Id type = is_alpha ? type_uint : type_uint3;
  spv::Id max_value = builder_->SmearUintConstant(1023, type);
  auto color_of = [&](spv::Id operand) {
    if (is_alpha) {
      return builder_->createCompositeExtract(operand, type_uint, 3);
    }
    uint_vector_temp_.clear();
    uint_vector_temp_.push_back(0);
    uint_vector_temp_.push_back(1);
    uint_vector_temp_.push_back(2);
    return builder_->createRvalueSwizzle(spv::NoPrecision, type_uint3, operand, uint_vector_temp_);
  };
  auto alpha_of = [&](spv::Id operand) {
    spv::Id alpha = builder_->createCompositeExtract(operand, type_uint, 3);
    return is_alpha ? alpha : builder_->smearScalar(spv::NoPrecision, alpha, type_uint3);
  };
  auto one_minus = [&](spv::Id value) {
    return builder_->createBinOp(spv::OpISub, type, max_value, value);
  };

  SPIRVBuilder::SwitchBuilder factor_switch(factor, spv::SelectionControlDontFlattenMask,
                                            *builder_);
  std::vector<spv::Id> phi_operands;
  // Called at the end of the case, for the phi parent.
  auto add_case = [&](spv::Id value) {
    phi_operands.push_back(value);
    phi_operands.push_back(builder_->getBuildPoint()->getId());
  };
  // kOne and anything unknown.
  factor_switch.MakeBeginDefault();
  add_case(max_value);
  factor_switch.MakeBeginCase(std::to_underlying(xenos::BlendFactor::kZero));
  add_case(builder_->SmearUintConstant(0, type));
  const std::array<spv::Id, 3> operands = {source, dest, constant};
  const std::array<std::array<xenos::BlendFactor, 4>, 3> operand_factors = {{
      {xenos::BlendFactor::kSrcColor, xenos::BlendFactor::kOneMinusSrcColor,
       xenos::BlendFactor::kSrcAlpha, xenos::BlendFactor::kOneMinusSrcAlpha},
      {xenos::BlendFactor::kDstColor, xenos::BlendFactor::kOneMinusDstColor,
       xenos::BlendFactor::kDstAlpha, xenos::BlendFactor::kOneMinusDstAlpha},
      {xenos::BlendFactor::kConstantColor, xenos::BlendFactor::kOneMinusConstantColor,
       xenos::BlendFactor::kConstantAlpha, xenos::BlendFactor::kOneMinusConstantAlpha},
  }};
  for (u32 i = 0; i < 3; ++i) {
    factor_switch.MakeBeginCase(std::to_underlying(operand_factors[i][0]));
    add_case(color_of(operands[i]));
    factor_switch.MakeBeginCase(std::to_underlying(operand_factors[i][1]));
    add_case(one_minus(color_of(operands[i])));
    factor_switch.MakeBeginCase(std::to_underlying(operand_factors[i][2]));
    add_case(alpha_of(operands[i]));
    factor_switch.MakeBeginCase(std::to_underlying(operand_factors[i][3]));
    add_case(one_minus(alpha_of(operands[i])));
  }
  // min(source alpha, 1 - destination alpha), for the alpha too.
  factor_switch.MakeBeginCase(std::to_underlying(xenos::BlendFactor::kSrcAlphaSaturate));
  add_case(builder_->CreateBinBuiltinCall(type, ext_inst_glsl_std_450_, GLSLstd450UMin,
                                          alpha_of(source), one_minus(alpha_of(dest))));
  factor_switch.MakeEndSwitch();
  return builder_->createOp(spv::OpPhi, type, phi_operands);
}

spv::Id SPIRVShaderTranslator::FSIBlendFixed10(spv::Id source, spv::Id dest, spv::Id constant,
                                               spv::Id color_equation, spv::Id color_source_factor,
                                               spv::Id color_dest_factor, spv::Id alpha_equation,
                                               spv::Id alpha_source_factor,
                                               spv::Id alpha_dest_factor) {
  auto blend = [&](bool is_alpha, spv::Id equation, spv::Id source_factor, spv::Id dest_factor) {
    spv::Id uint_type = is_alpha ? type_uint : type_uint3;
    spv::Id int_type = is_alpha ? type_int : type_int3;
    auto operand = [&](spv::Id value) {
      if (is_alpha) {
        return builder_->createCompositeExtract(value, type_uint, 3);
      }
      uint_vector_temp_.clear();
      uint_vector_temp_.push_back(0);
      uint_vector_temp_.push_back(1);
      uint_vector_temp_.push_back(2);
      return builder_->createRvalueSwizzle(spv::NoPrecision, type_uint3, value, uint_vector_temp_);
    };
    // A factor x applies as x + (x >> 9), so 1023 is an exact 1.0.
    auto term = [&](spv::Id value, spv::Id factor) {
      spv::Id factor_10 = FSIBlendFactorFixed10(factor, is_alpha, source, dest, constant);
      return builder_->createUnaryOp(
          spv::OpBitcast, int_type,
          builder_->createBinOp(
              spv::OpIMul, uint_type, operand(value),
              builder_->createBinOp(
                  spv::OpIAdd, uint_type, factor_10,
                  builder_->createBinOp(spv::OpShiftRightLogical, uint_type, factor_10,
                                        builder_->SmearUintConstant(9, uint_type)))));
    };
    spv::Id source_term = term(source, source_factor);
    spv::Id dest_term = term(dest, dest_factor);

    SPIRVBuilder::SwitchBuilder equation_switch(equation, spv::SelectionControlDontFlattenMask,
                                                *builder_);
    std::vector<spv::Id> phi_operands;
    auto add_case = [&](spv::Id value) {
      phi_operands.push_back(value);
      phi_operands.push_back(builder_->getBuildPoint()->getId());
    };
    // kAdd and anything unknown.
    equation_switch.MakeBeginDefault();
    add_case(builder_->createBinOp(spv::OpIAdd, int_type, source_term, dest_term));
    equation_switch.MakeBeginCase(std::to_underlying(xenos::BlendOp::kSubtract));
    add_case(builder_->createBinOp(spv::OpISub, int_type, source_term, dest_term));
    equation_switch.MakeBeginCase(std::to_underlying(xenos::BlendOp::kRevSubtract));
    add_case(builder_->createBinOp(spv::OpISub, int_type, dest_term, source_term));
    // The factors apply before MIN and MAX too.
    equation_switch.MakeBeginCase(std::to_underlying(xenos::BlendOp::kMin));
    add_case(builder_->CreateBinBuiltinCall(int_type, ext_inst_glsl_std_450_, GLSLstd450SMin,
                                            source_term, dest_term));
    equation_switch.MakeBeginCase(std::to_underlying(xenos::BlendOp::kMax));
    add_case(builder_->CreateBinBuiltinCall(int_type, ext_inst_glsl_std_450_, GLSLstd450SMax,
                                            source_term, dest_term));
    equation_switch.MakeEndSwitch();
    spv::Id result = builder_->createOp(spv::OpPhi, int_type, phi_operands);
    // One shift for the whole sum, then clamped to 10 bits.
    return builder_->createUnaryOp(
        spv::OpBitcast, uint_type,
        builder_->CreateTriBuiltinCall(
            int_type, ext_inst_glsl_std_450_, GLSLstd450SClamp,
            builder_->createBinOp(spv::OpShiftRightArithmetic, int_type, result,
                                  builder_->SmearIntConstant(10, int_type)),
            builder_->SmearIntConstant(0, int_type), builder_->SmearIntConstant(1023, int_type)));
  };
  spv::Id rgb = blend(false, color_equation, color_source_factor, color_dest_factor);
  spv::Id alpha = blend(true, alpha_equation, alpha_source_factor, alpha_dest_factor);
  id_vector_temp_.clear();
  for (u32 i = 0; i < 3; ++i) {
    id_vector_temp_.push_back(builder_->createCompositeExtract(rgb, type_uint, i));
  }
  id_vector_temp_.push_back(alpha);
  return builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
}

spv::Id SPIRVShaderTranslator::FSIPackFixedFields(spv::Id rgb, spv::Id alpha,
                                                  xenos::ColorRenderTargetFormat format) {
  bool is_8bpc = interlock_fixed_blend::Is8bpc(format);
  u32 width = is_8bpc ? 8 : 10;
  spv::Id width_id = builder_->makeUintConstant(width);
  spv::Id packed = builder_->createCompositeExtract(rgb, type_uint, 0);
  for (u32 i = 1; i < 3; ++i) {
    packed = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed,
                                    builder_->createCompositeExtract(rgb, type_uint, i),
                                    builder_->makeUintConstant(width * i), width_id);
  }
  return builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint, packed, alpha,
                                builder_->makeUintConstant(width * 3),
                                builder_->makeUintConstant(is_8bpc ? 8 : 2));
}

spv::Id SPIRVShaderTranslator::FSIPackFixed10(spv::Id value,
                                              xenos::ColorRenderTargetFormat format) {
  REX_ASSERT(interlock_fixed_blend::IsFixed10Format(format));
  bool is_8bpc = interlock_fixed_blend::Is8bpc(format);
  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(2);
  spv::Id rgb =
      builder_->createRvalueSwizzle(spv::NoPrecision, type_uint3, value, uint_vector_temp_);
  if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
    rgb = FSILinearToGamma8(rgb);
  } else if (is_8bpc) {
    rgb = builder_->createBinOp(spv::OpShiftRightLogical, type_uint3, rgb,
                                builder_->SmearUintConstant(2, type_uint3));
  }
  spv::Id alpha = builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                        builder_->createCompositeExtract(value, type_uint, 3),
                                        builder_->makeUintConstant(is_8bpc ? 2 : 8));
  return FSIPackFixedFields(rgb, alpha, format);
}

spv::Id SPIRVShaderTranslator::FSIPackUnitColor(spv::Id color,
                                                xenos::ColorRenderTargetFormat format) {
  REX_ASSERT(interlock_fixed_blend::IsFixed10Format(format));
  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(2);
  spv::Id rgb =
      builder_->createRvalueSwizzle(spv::NoPrecision, type_float3, color, uint_vector_temp_);
  spv::Id alpha = builder_->createCompositeExtract(color, type_float, 3);
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
      rgb = FSIFloatToUnorm(rgb, 8);
      alpha = FSIFloatToUnorm(alpha, 8);
      break;
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      // Rounded to 10-bit linear first, then through the curve.
      rgb = FSILinearToGamma8(FSIFloatToUnorm(rgb, 10));
      alpha = FSIFloatToUnorm(alpha, 8);
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      rgb = FSIFloatToUnorm(rgb, 10);
      alpha = FSIFloatToUnorm(alpha, 2);
      break;
    default:
      // AS_10_10_10_10 converts the alpha to 10 bits and stores the top 2.
      rgb = FSIFloatToUnorm(rgb, 10);
      alpha = builder_->createBinOp(spv::OpShiftRightLogical, type_uint, FSIFloatToUnorm(alpha, 10),
                                    builder_->makeUintConstant(8));
      break;
  }
  return FSIPackFixedFields(rgb, alpha, format);
}

spv::Id SPIRVShaderTranslator::FSIFixed10FormatSwitch(
    spv::Id format_with_flags, spv::Id result_type,
    const std::function<spv::Id(xenos::ColorRenderTargetFormat)>& emit) {
  SPIRVBuilder::SwitchBuilder format_switch(format_with_flags, spv::SelectionControlDontFlattenMask,
                                            *builder_);
  std::vector<spv::Id> phi_operands;
  auto add_case = [&](xenos::ColorRenderTargetFormat format) {
    spv::Id value = emit(format);
    phi_operands.push_back(value);
    phi_operands.push_back(builder_->getBuildPoint()->getId());
  };
  format_switch.MakeBeginDefault();
  add_case(xenos::ColorRenderTargetFormat::k_8_8_8_8);
  for (xenos::ColorRenderTargetFormat format :
       {xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
        xenos::ColorRenderTargetFormat::k_2_10_10_10,
        xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10}) {
    format_switch.MakeBeginCase(RenderTargetCache::AddPSIColorFormatFlags(format));
    add_case(format);
  }
  format_switch.MakeEndSwitch();
  return builder_->createOp(spv::OpPhi, result_type, phi_operands);
}

}  // namespace rex::gpu
