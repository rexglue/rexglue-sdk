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
#include <climits>
#include <cmath>
#include <memory>
#include <sstream>
#include <utility>

#include <SPIRV/GLSL.std.450.h>
#include <format>

#include <rex/assert.h>
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/pipeline/shader/spirv_alu_code_emitter.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline/shader/vertex_fetch_code.h"
#include "gpu/xenos/texture_fetch_2d_as_3d.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_register_gradient_aniso.h"
#include "gpu/xenos/texture_resolution_scale.h"
#include "gpu/xenos/texture_tri_clamp.h"
#include <rex/bit.h>

namespace rex::gpu {

void SPIRVShaderTranslator::ProcessVertexFetchInstruction(
    const ParsedVertexFetchInstruction& instr) {
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);

  u32 used_result_components = instr.result.GetUsedResultComponents();
  u32 needed_words =
      xenos::GetVertexFormatNeededWords(instr.attributes.data_format, used_result_components);
  if (!needed_words && instr.is_mini_fetch) {
    StoreResult(instr.result, spv::NoResult);
    return;
  }

  StartNewBlockIfTerminated();

  u32 fetch_constant_word_0_index = instr.operands[1].storage_index << 1;
  spv::Id fetch_constant_words[2];
  for (u32 i = 0; i < 2; ++i) {
    u32 fetch_constant_word_index = fetch_constant_word_0_index + i;
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_index >> 2)));
    id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_index & 3)));
    fetch_constant_words[i] =
        builder_->createLoad(builder_->createAccessChain(spv::StorageClassUniform,
                                                         uniform_fetch_constants_, id_vector_temp_),
                             spv::NoPrecision);
  }
  // The buffer's base address in dwords is in bits 2:31 of word 0, its size in dwords in bits 2:25
  // of word 1. The base is masked to physical memory, which the mirrors above 512 MB map to.
  spv::Id buffer_base = builder_->createUnaryOp(
      spv::OpBitcast, type_int,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint,
          builder_->createBinOp(spv::OpShiftRightLogical, type_uint, fetch_constant_words[0],
                                builder_->makeUintConstant(2)),
          builder_->makeUintConstant(kPhysicalAddressDwordsMask)));

  spv::Id address;
  if (instr.is_mini_fetch) {
    address = builder_->createLoad(var_main_vfetch_address_, spv::NoPrecision);
  } else {
    address = buffer_base;
    if (instr.attributes.stride) {
      spv::Id index =
          GetOperandComponents(LoadOperandStorage(instr.operands[0]), instr.operands[0], 0b0001);
      if (instr.attributes.is_index_rounded) {
        index = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, index,
                                                   builder_->makeFloatConstant(0.5f));
      }
      index =
          builder_->createUnaryOp(spv::OpConvertFToS, type_int,
                                  builder_->CreateUnaryBuiltinCall(
                                      type_float, ext_inst_glsl_std_450_, GLSLstd450Floor, index));
      // A negative index reads the first vertex.
      index = builder_->CreateBinBuiltinCall(type_int, ext_inst_glsl_std_450_, GLSLstd450SMax,
                                             index, const_int_0_);
      if (instr.attributes.stride > 1) {
        index = builder_->createBinOp(spv::OpIMul, type_int, index,
                                      builder_->makeIntConstant(int(instr.attributes.stride)));
      }
      address = builder_->createBinOp(spv::OpIAdd, type_int, address, index);
    }
    builder_->createStore(address, var_main_vfetch_address_);
  }

  if (!needed_words) {
    StoreResult(instr.result, spv::NoResult);
    return;
  }

  unsigned int word_composite_indices[4] = {};
  spv::Id word_composite_constituents[4];
  spv::Id word_offsets[4];
  u32 word_count = 0;
  u32 words_remaining = needed_words;
  u32 word_index;
  while (rex::bit_scan_forward(words_remaining, &word_index)) {
    words_remaining &= ~(1 << word_index);
    spv::Id word_address = address;
    i32 word_offset = instr.attributes.offset + static_cast<i32>(word_index);
    if (word_offset) {
      word_address = builder_->createBinOp(spv::OpIAdd, type_int, word_address,
                                           builder_->makeIntConstant(int(word_offset)));
    }
    word_offsets[word_count] = builder_->createUnaryOp(
        spv::OpBitcast, type_uint,
        builder_->createBinOp(spv::OpISub, type_int, word_address, buffer_base));
    word_composite_indices[word_index] = word_count;
    word_composite_constituents[word_count++] = LoadUint32FromSharedMemory(word_address);
  }
  auto make_uint_vector = [&](const spv::Id* components) {
    if (word_count == 1) {
      return components[0];
    }
    // Copy to id_vector_temp_ after the loop, as LoadUint32FromSharedMemory may use it.
    id_vector_temp_.assign(components, components + word_count);
    return builder_->createCompositeConstruct(type_uint_vectors[word_count - 1], id_vector_temp_);
  };
  auto splat_uint = [&](spv::Id component) {
    const spv::Id components[4] = {component, component, component, component};
    return make_uint_vector(components);
  };
  spv::Id words = make_uint_vector(word_composite_constituents);

  // Outside of the buffer, the last dword is read if bit 26 of word 1 is 0 and the size isn't,
  // zero otherwise. An empty buffer has one dword, and bit 30 of word 1 turns the limit off.
  {
    spv::Id last_offset = builder_->createBinOp(
        spv::OpISub, type_uint,
        builder_->CreateBinBuiltinCall(
            type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint,
                builder_->createBinOp(spv::OpShiftRightLogical, type_uint, fetch_constant_words[1],
                                      builder_->makeUintConstant(2)),
                builder_->makeUintConstant((UINT32_C(1) << 24) - 1)),
            builder_->makeUintConstant(1)),
        builder_->makeUintConstant(1));
    last_offset = builder_->createTriOp(
        spv::OpSelect, type_uint,
        builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(spv::OpBitwiseAnd, type_uint, fetch_constant_words[1],
                                  builder_->makeUintConstant(UINT32_C(1) << 30)),
            const_uint_0_),
        builder_->makeUintConstant(UINT32_MAX), last_offset);
    const spv::Id is_outside =
        builder_->createBinOp(spv::OpUGreaterThan, type_bool_vectors[word_count - 1],
                              make_uint_vector(word_offsets), splat_uint(last_offset));
    const spv::Id is_any_outside =
        word_count > 1 ? builder_->createUnaryOp(spv::OpAny, type_bool, is_outside) : is_outside;
    SPIRVBuilder::IfBuilder outside_if(is_any_outside, spv::SelectionControlDontFlattenMask,
                                       *builder_);
    spv::Id words_outside;
    {
      const spv::Id is_last_read = builder_->createBinOp(
          spv::OpULessThan, type_bool,
          builder_->createBinOp(
              spv::OpISub, type_uint,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, fetch_constant_words[1],
                                    builder_->makeUintConstant(UINT32_C(0x07FFFFFC))),
              builder_->makeUintConstant(1)),
          builder_->makeUintConstant(UINT32_C(0x03FFFFFF)));
      const spv::Id last_word = builder_->createTriOp(
          spv::OpSelect, type_uint, is_last_read,
          LoadUint32FromSharedMemory(builder_->createBinOp(
              spv::OpIAdd, type_int, buffer_base,
              builder_->createUnaryOp(spv::OpBitcast, type_int, last_offset))),
          const_uint_0_);
      words_outside = builder_->createTriOp(spv::OpSelect, builder_->getTypeId(words), is_outside,
                                            splat_uint(last_word), words);
    }
    outside_if.MakeEndIf();
    words = outside_if.CreateMergePhi(words_outside, words);
  }

  words = EndianSwap32Uint(
      words, builder_->createBinOp(spv::OpBitwiseAnd, type_uint, fetch_constant_words[1],
                                   builder_->makeUintConstant(0b11)));

  spv::Id result = spv::NoResult;

  // Components that the format lacks are not in the write mask.
  u32 used_format_components = used_result_components;
  REX_ASSERT(!(used_format_components >>
               xenos::GetVertexFormatComponentCount(instr.attributes.data_format)));
  u32 used_format_component_count = rex::BitCount(used_format_components);
  spv::Id result_type = type_float_vectors[used_format_component_count - 1];
  auto uint_constants = [&](const std::array<u32, 4>& values) {
    return ALUCodeEmitter(*this, used_format_component_count).Constants(values);
  };
  auto uint_constant = [&](u32 value) { return uint_constants({value, value, value, value}); };
  auto float_constants = [&](const std::array<f32, 4>& values) {
    if (used_format_component_count == 1) {
      return builder_->makeFloatConstant(values[0]);
    }
    std::vector<spv::Id> components;
    components.reserve(used_format_component_count);
    for (u32 i = 0; i < used_format_component_count; ++i) {
      components.push_back(builder_->makeFloatConstant(values[i]));
    }
    return builder_->makeCompositeConstant(result_type, components);
  };
  auto float_constant = [&](f32 value) { return float_constants({value, value, value, value}); };
  const spv::Id uint_type = type_uint_vectors[used_format_component_count - 1];
  const spv::Id bool_type = type_bool_vectors[used_format_component_count - 1];
  bool format_is_packed = false;
  int packed_widths[4] = {}, packed_offsets[4] = {};
  u32 packed_words[4] = {};
  switch (instr.attributes.data_format) {
    case xenos::VertexFormat::k_8_8_8_8:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = packed_widths[2] = packed_widths[3] = 8;
      packed_offsets[1] = 8;
      packed_offsets[2] = 16;
      packed_offsets[3] = 24;
      break;
    case xenos::VertexFormat::k_2_10_10_10:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = packed_widths[2] = 10;
      packed_widths[3] = 2;
      packed_offsets[1] = 10;
      packed_offsets[2] = 20;
      packed_offsets[3] = 30;
      break;
    case xenos::VertexFormat::k_10_11_11:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = 11;
      packed_widths[2] = 10;
      packed_offsets[1] = 11;
      packed_offsets[2] = 22;
      break;
    case xenos::VertexFormat::k_11_11_10:
      format_is_packed = true;
      packed_widths[0] = 10;
      packed_widths[1] = packed_widths[2] = 11;
      packed_offsets[1] = 10;
      packed_offsets[2] = 21;
      break;
    case xenos::VertexFormat::k_16_16:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = 16;
      packed_offsets[1] = 16;
      break;
    case xenos::VertexFormat::k_16_16_16_16:
      format_is_packed = true;
      packed_widths[0] = packed_widths[1] = packed_widths[2] = packed_widths[3] = 16;
      packed_offsets[1] = packed_offsets[3] = 16;
      packed_words[2] = packed_words[3] = 1;
      break;

    case xenos::VertexFormat::k_16_16_FLOAT:
    case xenos::VertexFormat::k_16_16_16_16_FLOAT: {
      spv::Id word_needed_component_values[2] = {};
      for (u32 i = 0; i < 2; ++i) {
        u32 word_needed_components = (used_format_components >> (i * 2)) & 0b11;
        if (!word_needed_components) {
          continue;
        }
        spv::Id word;
        if (word_count > 1) {
          word = builder_->createCompositeExtract(words, type_uint, word_composite_indices[i]);
        } else {
          word = words;
        }
        word = Float16x2ExtendedRangeToFloat32x2(*builder_, word, ext_inst_glsl_std_450_);
        if (word_needed_components != 0b11) {
          word = builder_->createCompositeExtract(word, type_float,
                                                  (word_needed_components & 0b01) ? 0 : 1);
        }
        word_needed_component_values[i] = word;
      }
      if (word_needed_component_values[1] == spv::NoResult) {
        result = word_needed_component_values[0];
      } else if (word_needed_component_values[0] == spv::NoResult) {
        result = word_needed_component_values[1];
      } else {
        // Vectors can be concatenated by createCompositeConstruct despite its assertion.
        std::unique_ptr<spv::Instruction> composite_construct_op =
            std::make_unique<spv::Instruction>(builder_->getUniqueId(), result_type,
                                               spv::OpCompositeConstruct);
        composite_construct_op->addIdOperand(word_needed_component_values[0]);
        composite_construct_op->addIdOperand(word_needed_component_values[1]);
        result = composite_construct_op->getResultId();
        builder_->getBuildPoint()->addInstruction(std::move(composite_construct_op));
      }
    } break;

    case xenos::VertexFormat::k_32:
    case xenos::VertexFormat::k_32_32:
    case xenos::VertexFormat::k_32_32_32_32:
      REX_ASSERT(used_format_components == needed_words);
      // Rounded toward zero, see fetch::FixedToFloat.
      {
        spv::Id magnitude = words;
        if (instr.attributes.is_signed) {
          const spv::Id int_type = type_int_vectors[used_format_component_count - 1];
          magnitude = builder_->createUnaryOp(
              spv::OpBitcast, uint_type,
              builder_->CreateUnaryBuiltinCall(
                  int_type, ext_inst_glsl_std_450_, GLSLstd450SAbs,
                  builder_->createUnaryOp(spv::OpBitcast, int_type, words)));
        }
        result = builder_->createUnaryOp(
            spv::OpConvertUToF, result_type,
            builder_->createBinOp(
                spv::OpBitwiseAnd, uint_type, magnitude,
                builder_->createUnaryOp(spv::OpNot, uint_type,
                                        builder_->createBinOp(spv::OpShiftRightLogical, uint_type,
                                                              magnitude, uint_constant(24)))));
        if (!instr.attributes.is_integer) {
          result = builder_->createTriOp(
              spv::OpSelect, result_type,
              builder_->createBinOp(
                  spv::OpUGreaterThanEqual, bool_type, magnitude,
                  uint_constant(instr.attributes.is_signed ? INT32_MAX : UINT32_MAX)),
              float_constant(1.0f),
              builder_->createBinOp(
                  spv::OpFMul, result_type, result,
                  float_constant(instr.attributes.is_signed ? 0x1.0p-31f : 0x1.0p-32f)));
        }
        if (instr.attributes.is_signed) {
          result = builder_->createTriOp(
              spv::OpSelect, result_type,
              builder_->createBinOp(spv::OpUGreaterThanEqual, bool_type, words,
                                    uint_constant(UINT32_C(1) << 31)),
              builder_->createUnaryOp(spv::OpFNegate, result_type, result), result);
        }
      }
      break;

    case xenos::VertexFormat::k_32_FLOAT:
    case xenos::VertexFormat::k_32_32_FLOAT:
    case xenos::VertexFormat::k_32_32_32_32_FLOAT:
    case xenos::VertexFormat::k_32_32_32_FLOAT:
      REX_ASSERT(used_format_components == needed_words);
      result = builder_->createUnaryOp(spv::OpBitcast, type_float_vectors[word_count - 1], words);
      break;

    default:
      REX_UNHANDLED_CASE(instr.attributes.data_format);
  }

  if (format_is_packed) {
    REX_ASSERT(result == spv::NoResult);
    if (instr.attributes.is_signed) {
      words = builder_->createUnaryOp(spv::OpBitcast, type_int_vectors[word_count - 1], words);
    }
    std::array<u32, 4> extracted_widths = {8, 8, 8, 8};
    spv::Id extracted_components[4] = {};
    u32 extracted_component_count = 0;
    unsigned int extraction_word_current_index = UINT_MAX;
    spv::Id extraction_word_current = words;
    for (u32 i = 0; i < 4; ++i) {
      if (!(used_format_components & (1 << i))) {
        continue;
      }
      if (word_count > 1) {
        unsigned int extraction_word_new_index = word_composite_indices[packed_words[i]];
        if (extraction_word_current_index != extraction_word_new_index) {
          extraction_word_current_index = extraction_word_new_index;
          extraction_word_current = builder_->createCompositeExtract(
              words, instr.attributes.is_signed ? type_int : type_uint, extraction_word_new_index);
        }
      }
      int extraction_width = packed_widths[i];
      REX_ASSERT(extraction_width != 0);
      extracted_widths[extracted_component_count] = static_cast<u32>(extraction_width);
      extracted_components[extracted_component_count] = builder_->createTriOp(
          instr.attributes.is_signed ? spv::OpBitFieldSExtract : spv::OpBitFieldUExtract,
          instr.attributes.is_signed ? type_int : type_uint, extraction_word_current,
          builder_->makeIntConstant(packed_offsets[i]),
          builder_->makeIntConstant(extraction_width));
      ++extracted_component_count;
    }
    REX_ASSERT(extracted_component_count == used_format_component_count);
    if (used_format_component_count > 1) {
      id_vector_temp_.clear();
      id_vector_temp_.insert(id_vector_temp_.cend(), extracted_components,
                             extracted_components + used_format_component_count);
      result = builder_->createCompositeConstruct(
          instr.attributes.is_signed ? type_int_vectors[used_format_component_count - 1]
                                     : type_uint_vectors[used_format_component_count - 1],
          id_vector_temp_);
    } else {
      result = extracted_components[0];
    }
    result = builder_->createUnaryOp(
        instr.attributes.is_signed ? spv::OpConvertSToF : spv::OpConvertUToF, result_type, result);
    if (!instr.attributes.is_integer) {
      // Rounded toward zero, see fetch::NormConstants.
      std::array<f32, 4> maxes, scales, rest_scales;
      std::array<u32, 4> rest_masks;
      for (u32 i = 0; i < 4; ++i) {
        const fetch::NormConstants constants =
            fetch::GetNormConstants(extracted_widths[i] - (instr.attributes.is_signed ? 1 : 0));
        maxes[i] = constants.max;
        scales[i] = constants.scale;
        rest_scales[i] = constants.rest_scale;
        rest_masks[i] = constants.rest_mask;
      }
      const spv::Id value = result;
      result = builder_->createBinOp(spv::OpFMul, result_type, value, float_constants(scales));
      if (std::any_of(rest_masks.cbegin(), rest_masks.cbegin() + used_format_component_count,
                      [](u32 mask) { return mask != 0; })) {
        const spv::Id rest = builder_->createUnaryOp(
            spv::OpBitcast, result_type,
            builder_->createBinOp(spv::OpBitwiseAnd, uint_type,
                                  builder_->createUnaryOp(spv::OpBitcast, uint_type, value),
                                  uint_constants(rest_masks)));
        result = builder_->createBinOp(
            spv::OpFAdd, result_type, result,
            builder_->createBinOp(spv::OpFMul, result_type, rest, float_constants(rest_scales)));
      }
      spv::Id magnitude = value;
      spv::Id limit = float_constant(1.0f);
      if (instr.attributes.is_signed) {
        magnitude = builder_->CreateUnaryBuiltinCall(result_type, ext_inst_glsl_std_450_,
                                                     GLSLstd450FAbs, value);
        limit =
            builder_->CreateTriBuiltinCall(result_type, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                                           value, float_constant(-1.0f), limit);
      }
      result = builder_->createTriOp(spv::OpSelect, result_type,
                                     builder_->createBinOp(spv::OpFOrdGreaterThanEqual, bool_type,
                                                           magnitude, float_constants(maxes)),
                                     limit, result);
    }
  }

  if (result != spv::NoResult && instr.attributes.exp_adjust) {
    if (fetch::IsExponentBiasExact(instr.attributes.data_format)) {
      result = builder_->createBinOp(spv::OpFMul, result_type, result,
                                     float_constant(std::ldexp(1.0f, instr.attributes.exp_adjust)));
    } else {
      ALUCodeEmitter emitter(*this, used_format_component_count);
      result = builder_->createUnaryOp(
          spv::OpBitcast, result_type,
          fetch::EmitVertexExponentBias(emitter,
                                        builder_->createUnaryOp(spv::OpBitcast, uint_type, result),
                                        instr.attributes.exp_adjust));
    }
  }
  StoreResult(instr.result, result);
}

u32 SPIRVShaderTranslator::GetParamGenTextureFetchAxes(
    const ParsedTextureFetchInstruction& instr) const {
  if (instr.opcode != xenos::ucode::FetchOpcode::kTextureFetch ||
      instr.dimension != xenos::FetchOpDimension::k2D || !IsPixelShader() ||
      GetPSParamGenInterpolator() == UINT32_MAX) {
    return 0;
  }
  u32 axes = GetCurrentShader().GetTextureFetchAxesFromEntryXY(GetCurrentInstructionAddress(),
                                                               GetPSParamGenInterpolator());
  if (draw_resolution_scale_x_ <= 1) {
    axes &= ~UINT32_C(0b01);
  }
  if (draw_resolution_scale_y_ <= 1) {
    axes &= ~UINT32_C(0b10);
  }
  return axes;
}

void SPIRVShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& guest_instr) {
  // With SetFetch2DAs3D, 2D fetches bind 3D textures too, and the modifications for 3D and stacked
  // textures fetch them as 3D with Z from the third source component.
  bool fetch_2d_binds_3d =
      IsTextureFetch2DAs3DCandidate(guest_instr) && IsFetch2DAs3DPossible(IsPixelShader());
  ParsedTextureFetchInstruction instr = guest_instr;
  if (fetch_2d_binds_3d && AreFetches2DAs3D()) {
    instr.dimension = xenos::FetchOpDimension::k3DOrStacked;
    instr.operands[0].component_count = 3;
  }

  const bool run_for_subgroup = IsTextureFetchRunForSubgroup(instr);
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition,
                               run_for_subgroup ? PredicateVote::kAny : PredicateVote::kPerLane);

  StartNewBlockIfTerminated();

  switch (instr.opcode) {
    case xenos::ucode::FetchOpcode::kSetTextureLOD:
      builder_->createStore(
          GetOperandComponents(LoadOperandStorage(instr.operands[0]), instr.operands[0], 0b0001),
          var_main_tfetch_lod_);
      return;
    case xenos::ucode::FetchOpcode::kSetTextureGradientsHorz:
      builder_->createStore(
          GetOperandComponents(LoadOperandStorage(instr.operands[0]), instr.operands[0], 0b0111),
          var_main_tfetch_gradients_h_);
      return;
    case xenos::ucode::FetchOpcode::kSetTextureGradientsVert:
      builder_->createStore(
          GetOperandComponents(LoadOperandStorage(instr.operands[0]), instr.operands[0], 0b0111),
          var_main_tfetch_gradients_v_);
      return;
    default:
      break;
  }

  u32 used_result_components = instr.result.GetUsedResultComponents();
  u32 used_result_nonzero_components = instr.GetNonZeroResultComponents();
  switch (instr.opcode) {
    case xenos::ucode::FetchOpcode::kTextureFetch:
      break;
    case xenos::ucode::FetchOpcode::kGetTextureBorderColorFrac:
      // Cube maps have no border.
      if (instr.dimension == xenos::FetchOpDimension::kCube) {
        used_result_nonzero_components = 0;
      }
      break;
    case xenos::ucode::FetchOpcode::kGetTextureComputedLOD:
    case xenos::ucode::FetchOpcode::kGetTextureGradients:
      break;
    case xenos::ucode::FetchOpcode::kGetTextureWeights:
      used_result_nonzero_components &= ~static_cast<u32>(0b1000);
      break;
    default:
      REX_UNHANDLED_CASE(instr.opcode);
      EmitTranslationError("Unknown texture fetch operation");
      used_result_nonzero_components = 0;
  }
  u32 used_result_component_count = rex::BitCount(used_result_components);
  if (!used_result_nonzero_components) {
    if (used_result_components) {
      StoreTextureFetchResult(instr, const_float_vectors_0[used_result_component_count - 1],
                              run_for_subgroup);
    }
    return;
  }

  spv::Id result[] = {const_float_0, const_float_0, const_float_0, const_float_0};

  if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureGradients) {
    spv::Id operand_0_storage = LoadOperandStorage(instr.operands[0]);
    bool derivative_function_x_used = (used_result_nonzero_components & 0b0011) != 0;
    bool derivative_function_y_used = (used_result_nonzero_components & 0b1100) != 0;
    spv::Id derivative_function_x = spv::NoResult;
    spv::Id derivative_function_y = spv::NoResult;
    if (derivative_function_x_used && derivative_function_y_used) {
      spv::Id derivative_function =
          GetOperandComponents(operand_0_storage, instr.operands[0], 0b0011);
      derivative_function_x = builder_->createCompositeExtract(derivative_function, type_float, 0);
      derivative_function_y = builder_->createCompositeExtract(derivative_function, type_float, 1);
    } else {
      if (derivative_function_x_used) {
        derivative_function_x = GetOperandComponents(operand_0_storage, instr.operands[0], 0b0001);
      }
      if (derivative_function_y_used) {
        derivative_function_y = GetOperandComponents(operand_0_storage, instr.operands[0], 0b0010);
      }
    }
    builder_->addCapability(spv::CapabilityDerivativeControl);
    u32 derivative_components_remaining = used_result_nonzero_components;
    u32 derivative_component_index;
    while (rex::bit_scan_forward(derivative_components_remaining, &derivative_component_index)) {
      derivative_components_remaining &= ~(UINT32_C(1) << derivative_component_index);
      result[derivative_component_index] = builder_->createUnaryOp(
          (derivative_component_index & 0b01) ? spv::OpDPdyCoarse : spv::OpDPdxCoarse, type_float,
          (derivative_component_index & 0b10) ? derivative_function_y : derivative_function_x);
    }
  } else if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureBorderColorFrac) {
    // Needs only the fetch constant.
    TextureBorderColorFrac(instr, result[0], result[1]);
    result[2] = result[1];
    result[3] = result[1];
  } else {
    bool use_computed_lod = TextureFetchUsesComputedLOD(instr);
    if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD &&
        (!use_computed_lod || instr.attributes.use_register_gradients)) {
      REX_ASSERT_ALWAYS();
      EmitTranslationError(
          "getCompTexLOD used with explicit LOD or gradients - contradicts "
          "MSDN",
          false);
      StoreTextureFetchResult(instr, const_float_vectors_0[used_result_component_count - 1],
                              run_for_subgroup);
      return;
    }
    // A 2D fetch with register gradients takes the console's anisotropic taps.
    bool register_gradient_aniso = register_gradient_aniso_ &&
                                   instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
                                   instr.dimension == xenos::FetchOpDimension::k2D &&
                                   use_computed_lod && instr.attributes.use_register_gradients;

    // The coordinates are truncated after their gradients are taken.
    bool coordinate_snap =
        texture_coordinate_snap_ && instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch;

    // Gradients the trilinear threshold may scale, which take the size in texels.
    bool tri_clamp_gradients =
        use_computed_lod && !register_gradient_aniso && IsTextureTriClampPossible(instr);

    u32 fetch_constant_index = instr.operands[1].storage_index;
    u32 fetch_constant_word_0_index = 6 * fetch_constant_index;

    // 2D fetch coordinate axes from only the PsParamGen position. At the guest pixel, they restore
    // the host pixel's place within the guest texel in a texture the size of the scissor. At the
    // host pixel, they keep a fraction of a guest texel added to the position within the host
    // texel, on the axes with offsets in host texels.
    const u32 param_gen_axes = GetParamGenTextureFetchAxes(instr);
    const bool param_gen_guest_pixel = param_gen_axes && IsPSParamGenPositionGuestPixel();
    const u32 guest_pixel_axes =
        param_gen_guest_pixel && resolution_scale_param_gen_guest_pixel_ ? param_gen_axes : 0;
    const u32 host_pixel_axes =
        !param_gen_guest_pixel && resolution_scale_param_gen_texel_fraction_
            ? param_gen_axes & GetTextureResolutionScaleAxes(scaled_texture_offsets_,
                                                             draw_resolution_scale_x_,
                                                             draw_resolution_scale_y_)
            : 0;

    spv::Id sampler = spv::NoResult;
    spv::Id image_2d_array_unsigned = spv::NoResult;
    spv::Id image_2d_array_signed = spv::NoResult;
    spv::Id image_3d_unsigned = spv::NoResult;
    spv::Id image_3d_signed = spv::NoResult;
    if (instr.opcode != xenos::ucode::FetchOpcode::kGetTextureWeights) {
      bool bindings_set_up = true;
      size_t sampler_index = FindOrAddSamplerBinding(
          fetch_constant_index, instr.attributes.mag_filter, instr.attributes.min_filter,
          instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD
              ? xenos::TextureFilter::kLinear
              : instr.attributes.mip_filter,
          use_computed_lod ? instr.attributes.aniso_filter : xenos::AnisoFilter::kDisabled);
      xenos::FetchOpDimension dimension_2d_array =
          instr.dimension == xenos::FetchOpDimension::k3DOrStacked ? xenos::FetchOpDimension::k2D
                                                                   : instr.dimension;
      size_t image_2d_array_unsigned_index =
          FindOrAddTextureBinding(fetch_constant_index, dimension_2d_array, false);
      size_t image_2d_array_signed_index =
          FindOrAddTextureBinding(fetch_constant_index, dimension_2d_array, true);
      if (sampler_index == SIZE_MAX || image_2d_array_unsigned_index == SIZE_MAX ||
          image_2d_array_signed_index == SIZE_MAX) {
        bindings_set_up = false;
      }
      size_t image_3d_unsigned_index = SIZE_MAX;
      size_t image_3d_signed_index = SIZE_MAX;
      // The bindings are the same in all modifications.
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked || fetch_2d_binds_3d) {
        image_3d_unsigned_index = FindOrAddTextureBinding(
            fetch_constant_index, xenos::FetchOpDimension::k3DOrStacked, false);
        image_3d_signed_index = FindOrAddTextureBinding(
            fetch_constant_index, xenos::FetchOpDimension::k3DOrStacked, true);
        if (image_3d_unsigned_index == SIZE_MAX || image_3d_signed_index == SIZE_MAX) {
          bindings_set_up = false;
        }
      }
      if (!bindings_set_up) {
        StoreTextureFetchResult(instr, const_float_vectors_0[used_result_component_count - 1],
                                run_for_subgroup);
        return;
      }
      sampler = builder_->createLoad(sampler_bindings_[sampler_index].variable, spv::NoPrecision);
      const TextureBinding& image_2d_array_unsigned_binding =
          texture_bindings_[image_2d_array_unsigned_index];
      image_2d_array_unsigned =
          builder_->createLoad(image_2d_array_unsigned_binding.variable, spv::NoPrecision);
      const TextureBinding& image_2d_array_signed_binding =
          texture_bindings_[image_2d_array_signed_index];
      image_2d_array_signed =
          builder_->createLoad(image_2d_array_signed_binding.variable, spv::NoPrecision);
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        const TextureBinding& image_3d_unsigned_binding =
            texture_bindings_[image_3d_unsigned_index];
        image_3d_unsigned =
            builder_->createLoad(image_3d_unsigned_binding.variable, spv::NoPrecision);
        const TextureBinding& image_3d_signed_binding = texture_bindings_[image_3d_signed_index];
        image_3d_signed = builder_->createLoad(image_3d_signed_binding.variable, spv::NoPrecision);
      }
    }

    f32 offset_values[3] = {};
    if (instr.opcode != xenos::ucode::FetchOpcode::kGetTextureComputedLOD) {
      const f32 rounding_offset = coordinate_snap ? 0.0f : kTextureCoordinateRoundingOffset;
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D:
          offset_values[0] = instr.attributes.offset_x + rounding_offset;
          if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
          }
          break;
        case xenos::FetchOpDimension::k2D:
          offset_values[0] = instr.attributes.offset_x + rounding_offset;
          offset_values[1] = instr.attributes.offset_y + rounding_offset;
          if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
            offset_values[1] -= 0.5f;
          }
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          offset_values[0] = instr.attributes.offset_x + rounding_offset;
          offset_values[1] = instr.attributes.offset_y + rounding_offset;
          offset_values[2] = instr.attributes.offset_z + rounding_offset;
          if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
            offset_values[1] -= 0.5f;
            offset_values[2] -= 0.5f;
          }
          break;
        case xenos::FetchOpDimension::kCube:
          offset_values[0] = instr.attributes.offset_x + rounding_offset;
          offset_values[1] = instr.attributes.offset_y + rounding_offset;
          if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
            offset_values[0] -= 0.5f;
            offset_values[1] -= 0.5f;
          } else {
            offset_values[2] = instr.attributes.offset_z;
          }
          break;
      }
    }
    u32 offsets_not_zero = 0b000;
    for (u32 i = 0; i < 3; ++i) {
      if (offset_values[i] != 0.0f) {
        offsets_not_zero |= 1 << i;
      }
    }

    u32 size_needed_components = 0b000;
    bool data_is_3d_needed = false;
    if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D:
          size_needed_components |= used_result_nonzero_components & 0b0001;
          break;
        case xenos::FetchOpDimension::k2D:
        case xenos::FetchOpDimension::kCube:
          size_needed_components |= used_result_nonzero_components & 0b0011;
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          size_needed_components |= used_result_nonzero_components & 0b0111;
          break;
      }
    } else {
      size_needed_components |= offsets_not_zero;
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D:
          // The width also says whether the texture is a wide 1D one.
          size_needed_components |= 0b0001;
          break;
        case xenos::FetchOpDimension::k2D:
          // The size also gives the register gradients in texels.
          if (instr.attributes.unnormalized_coordinates || register_gradient_aniso ||
              guest_pixel_axes || host_pixel_axes || coordinate_snap || tri_clamp_gradients) {
            size_needed_components |= 0b0011;
          }
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          data_is_3d_needed = true;
          if (instr.attributes.unnormalized_coordinates || coordinate_snap || tri_clamp_gradients ||
              !instr.IsVolumeFilterAlwaysLinear()) {
            size_needed_components |= 0b0111;
          } else {
            size_needed_components |= 0b0100;
          }
          break;
        case xenos::FetchOpDimension::kCube:
          if (instr.attributes.unnormalized_coordinates || coordinate_snap) {
            size_needed_components |= 0b0011;
          }
          if (tri_clamp_gradients ||
              instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD) {
            size_needed_components |= 0b0001;
          }
          size_needed_components &= 0b0011;
          break;
      }
    }
    if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked && size_needed_components) {
      data_is_3d_needed = true;
    }
    spv::Id data_is_3d = spv::NoResult;
    if (data_is_3d_needed) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int((fetch_constant_word_0_index + 5) >> 2)));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int((fetch_constant_word_0_index + 5) & 3)));
      spv::Id fetch_constant_word_5 = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      spv::Id data_dimension =
          builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_5,
                                builder_->makeUintConstant(9), builder_->makeUintConstant(2));
      data_is_3d = builder_->createBinOp(
          spv::OpIEqual, type_bool, data_dimension,
          builder_->makeUintConstant(static_cast<unsigned int>(xenos::DataDimension::k3D)));
    }
    spv::Id size[3] = {};
    spv::Id size_1d_width_minus_1 = spv::NoResult;
    if (size_needed_components) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int((fetch_constant_word_0_index + 2) >> 2)));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int((fetch_constant_word_0_index + 2) & 3)));
      spv::Id fetch_constant_word_2 = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D: {
          if (size_needed_components & 0b1) {
            size[0] = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2, const_uint_0_,
                builder_->makeUintConstant(xenos::kTexture1DMaxWidthLog2));
            size_1d_width_minus_1 = size[0];
          }
          REX_ASSERT((size_needed_components & 0b110) == 0);
        } break;
        case xenos::FetchOpDimension::k2D:
        case xenos::FetchOpDimension::kCube: {
          if (size_needed_components & 0b1) {
            size[0] = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2, const_uint_0_,
                builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeightLog2));
          }
          if (size_needed_components & 0b10) {
            spv::Id width_height_bit_count =
                builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeightLog2);
            size[1] =
                builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                                      width_height_bit_count, width_height_bit_count);
          }
          REX_ASSERT((size_needed_components & 0b100) == 0);
        } break;
        case xenos::FetchOpDimension::k3DOrStacked: {
          if (size_needed_components & 0b1) {
            spv::Id size_3d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2, const_uint_0_,
                builder_->makeUintConstant(xenos::kTexture3DMaxWidthHeightLog2));
            spv::Id size_2d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2, const_uint_0_,
                builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeightLog2));
            REX_ASSERT(data_is_3d != spv::NoResult);
            size[0] = builder_->createTriOp(spv::OpSelect, type_uint, data_is_3d, size_3d, size_2d);
          }
          if (size_needed_components & 0b10) {
            spv::Id width_height_bit_count_3d =
                builder_->makeUintConstant(xenos::kTexture3DMaxWidthHeightLog2);
            spv::Id size_3d =
                builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                                      width_height_bit_count_3d, width_height_bit_count_3d);
            spv::Id width_height_bit_count_2d =
                builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeightLog2);
            spv::Id size_2d =
                builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                                      width_height_bit_count_2d, width_height_bit_count_2d);
            REX_ASSERT(data_is_3d != spv::NoResult);
            size[1] = builder_->createTriOp(spv::OpSelect, type_uint, data_is_3d, size_3d, size_2d);
          }
          if (size_needed_components & 0b100) {
            spv::Id size_3d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(xenos::kTexture3DMaxWidthHeightLog2 * 2),
                builder_->makeUintConstant(xenos::kTexture3DMaxDepthLog2));
            spv::Id size_2d = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeightLog2 * 2),
                builder_->makeUintConstant(xenos::kTexture2DMaxStackDepthLog2));
            REX_ASSERT(data_is_3d != spv::NoResult);
            size[2] = builder_->createTriOp(spv::OpSelect, type_uint, data_is_3d, size_3d, size_2d);
          }
        } break;
      }
      // Unnormalized coordinates address the texels of the mip a fetch constant locks the sampler
      // to with an equal minimum and maximum level, so its size is the denominator.
      spv::Id locked_mip_level = spv::NoResult;
      spv::Id mip_locked = spv::NoResult;
      if (instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D &&
          instr.attributes.unnormalized_coordinates) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 4) >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 4) & 3)));
        spv::Id fetch_constant_word_4_mips = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        locked_mip_level =
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_4_mips,
                                  builder_->makeUintConstant(2), builder_->makeUintConstant(4));
        mip_locked = builder_->createBinOp(
            spv::OpIEqual, type_bool, locked_mip_level,
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_4_mips,
                                  builder_->makeUintConstant(6), builder_->makeUintConstant(4)));
      }
      {
        u32 size_remaining_components = size_needed_components;
        u32 size_component_index;
        while (rex::bit_scan_forward(size_remaining_components, &size_component_index)) {
          size_remaining_components &= ~(UINT32_C(1) << size_component_index);
          spv::Id& size_component_ref = size[size_component_index];
          size_component_ref = builder_->createBinOp(spv::OpIAdd, type_uint, size_component_ref,
                                                     builder_->makeUintConstant(1));
          if (mip_locked != spv::NoResult) {
            size_component_ref = builder_->createTriOp(
                spv::OpSelect, type_uint, mip_locked,
                builder_->CreateBinBuiltinCall(
                    type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
                    builder_->createBinOp(spv::OpShiftRightLogical, type_uint, size_component_ref,
                                          locked_mip_level),
                    builder_->makeUintConstant(1)),
                size_component_ref);
          }
          size_component_ref =
              builder_->createUnaryOp(spv::OpConvertUToF, type_float, size_component_ref);
        }
      }
    }

    REX_ASSERT(!(instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights &&
                 (used_result_nonzero_components & 0b1000)));

    u32 coordinates_needed_components =
        instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights
            ? used_result_nonzero_components
            : ((UINT32_C(1) << xenos::GetFetchOpDimensionComponentCount(instr.dimension)) - 1);
    REX_ASSERT(coordinates_needed_components != 0);
    spv::Id coordinates_operand = GetOperandComponents(
        LoadOperandStorage(instr.operands[0]), instr.operands[0], coordinates_needed_components);
    spv::Id coordinates[] = {const_float_0, const_float_0, const_float_0};
    if (rex::BitCount(coordinates_needed_components) > 1) {
      u32 coordinates_remaining_components = coordinates_needed_components;
      u32 coordinate_component_index;
      u32 coordinate_operand_component_index = 0;
      while (rex::bit_scan_forward(coordinates_remaining_components, &coordinate_component_index)) {
        coordinates_remaining_components &= ~(UINT32_C(1) << coordinate_component_index);
        coordinates[coordinate_component_index] = builder_->createCompositeExtract(
            coordinates_operand, type_float, coordinate_operand_component_index++);
      }
    } else {
      u32 coordinate_component_index;
      rex::bit_scan_forward(coordinates_needed_components, &coordinate_component_index);
      coordinates[coordinate_component_index] = coordinates_operand;
    }
    // Unnormalized coordinates are in texels only in the clamp to edge, halfway and border modes.
    // The repeating and mirroring modes take them as normalized, as if they were not flagged.
    spv::Id unnormalized_scale[] = {spv::NoResult, spv::NoResult, spv::NoResult};
    if (instr.attributes.unnormalized_coordinates) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_0_index >> 2)));
      id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_0_index & 3)));
      spv::Id fetch_constant_word_0 = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      for (u32 i = 0; i < 3; ++i) {
        if (!(coordinates_needed_components & (UINT32_C(1) << i)) || size[i] == spv::NoResult) {
          continue;
        }
        spv::Id clamp_mode = builder_->createTriOp(
            spv::OpBitFieldUExtract, type_uint, fetch_constant_word_0,
            builder_->makeUintConstant(10 + 3 * i), builder_->makeUintConstant(3));
        spv::Id is_in_texels = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint,
                builder_->makeUintConstant(xenos::kUnnormalizedCoordinateClampModes),
                builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                      builder_->makeUintConstant(1), clamp_mode)),
            const_uint_0_);
        unnormalized_scale[i] =
            builder_->createTriOp(spv::OpSelect, type_float, is_in_texels, const_float_1, size[i]);
        coordinates[i] = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, coordinates[i],
                                                            unnormalized_scale[i]);
      }
    }
    spv::Id texture_resolution_scaled = spv::NoResult;
    u32 revert_resolution_scale_axes = GetTextureResolutionScaleAxes(
        scaled_texture_offsets_, draw_resolution_scale_x_, draw_resolution_scale_y_);
    spv::Id const_texture_resolution_scale[] = {spv::NoResult, spv::NoResult};
    spv::Id const_texture_resolution_scale_reciprocal[] = {spv::NoResult, spv::NoResult};
    if (revert_resolution_scale_axes) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTexturesResolutionScaled));
      spv::Id textures_resolution_scaled = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      texture_resolution_scaled = builder_->createBinOp(
          spv::OpINotEqual, type_bool,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint, textures_resolution_scaled,
                                builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index)),
          const_uint_0_);
      if (revert_resolution_scale_axes & 0b001) {
        const_texture_resolution_scale[0] =
            builder_->makeFloatConstant(static_cast<f32>(draw_resolution_scale_x_));
        const_texture_resolution_scale_reciprocal[0] =
            builder_->makeFloatConstant(1.0f / static_cast<f32>(draw_resolution_scale_x_));
      }
      if (revert_resolution_scale_axes & 0b010) {
        const_texture_resolution_scale[1] =
            builder_->makeFloatConstant(static_cast<f32>(draw_resolution_scale_y_));
        const_texture_resolution_scale_reciprocal[1] =
            builder_->makeFloatConstant(1.0f / static_cast<f32>(draw_resolution_scale_y_));
      }
    }

    if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
      u32 resolution_scaled_result_components =
          used_result_nonzero_components & revert_resolution_scale_axes;
      u32 resolution_scaled_coord_components =
          instr.attributes.unnormalized_coordinates ? resolution_scaled_result_components : 0b000;
      u32 resolution_scaled_size_components =
          size_needed_components & resolution_scaled_result_components;
      if (texture_resolution_scaled != spv::NoResult &&
          (resolution_scaled_coord_components || resolution_scaled_size_components)) {
        for (u32 i = 0; i < 2; ++i) {
          if (resolution_scaled_coord_components & (UINT32_C(1) << i)) {
            coordinates[i] = builder_->createTriOp(
                spv::OpSelect, type_float, texture_resolution_scaled,
                builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, coordinates[i],
                                                   const_texture_resolution_scale[i]),
                coordinates[i]);
          }
          if (resolution_scaled_size_components & (UINT32_C(1) << i)) {
            REX_ASSERT(size[i] != spv::NoResult);
            size[i] = builder_->createTriOp(
                spv::OpSelect, type_float, texture_resolution_scaled,
                builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, size[i],
                                                   const_texture_resolution_scale[i]),
                size[i]);
          }
        }
      }

      u32 coordinates_remaining_components = coordinates_needed_components;
      u32 coordinate_component_index;
      while (rex::bit_scan_forward(coordinates_remaining_components, &coordinate_component_index)) {
        coordinates_remaining_components &= ~(UINT32_C(1) << coordinate_component_index);
        spv::Id result_component = coordinates[coordinate_component_index];
        if (!instr.attributes.unnormalized_coordinates) {
          spv::Id size_component = size[coordinate_component_index];
          REX_ASSERT(size_component != spv::NoResult);
          result_component = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                                result_component, size_component);
        }
        f32 component_offset = offset_values[coordinate_component_index];
        if (component_offset != 0.0f) {
          result_component =
              builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, result_component,
                                                 builder_->makeFloatConstant(component_offset));
        }
        result_component = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                            GLSLstd450Fract, result_component);
        result[coordinate_component_index] = result_component;
      }
    } else {
      spv::Id coordinate_x_original = coordinates[0];
      CubeFace cube_face = {};
      // The normalized 1D coordinate before a wide 1D texture moves it into its rows.
      spv::Id coordinate_x_1d = spv::NoResult;
      spv::Id texture_is_wide_1d = spv::NoResult;
      for (u32 i = 0; i <= static_cast<u32>(instr.dimension != xenos::FetchOpDimension::k1D); ++i) {
        spv::Id& coordinate_ref = coordinates[i];
        spv::Id component_offset = offset_values[i] != 0.0f
                                       ? builder_->makeFloatConstant(offset_values[i])
                                       : spv::NoResult;
        if (component_offset != spv::NoResult && texture_resolution_scaled != spv::NoResult &&
            (revert_resolution_scale_axes & (UINT32_C(1) << i))) {
          spv::Id component_offset_resolution_scaled =
              builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, component_offset,
                                                 const_texture_resolution_scale_reciprocal[i]);
          component_offset =
              builder_->createTriOp(spv::OpSelect, type_float, texture_resolution_scaled,
                                    component_offset_resolution_scaled, component_offset);
        }
        spv::Id size_component = size[i];
        if (instr.attributes.unnormalized_coordinates) {
          if (component_offset != spv::NoResult) {
            coordinate_ref = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float,
                                                                coordinate_ref, component_offset);
          }
          REX_ASSERT(size_component != spv::NoResult);
          coordinate_ref = builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float,
                                                              coordinate_ref, size_component);
        } else {
          if (component_offset != spv::NoResult) {
            REX_ASSERT(size_component != spv::NoResult);
            spv::Id component_offset_normalized = builder_->CreateNoContractionBinOp(
                spv::OpFDiv, type_float, component_offset, size_component);
            coordinate_ref = builder_->CreateNoContractionBinOp(
                spv::OpFAdd, type_float, coordinate_ref, component_offset_normalized);
          }
        }
      }
      // Coordinates only from the guest pixel's PsParamGen position take back the host pixel's
      // place within the guest texel in a scaled texture the size of the scissor: the host texel
      // there when point sampled, the host pixel's offset from the guest pixel center when
      // filtered.
      if (guest_pixel_axes) {
        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTexturesScissorSized));
        spv::Id is_scissor_sized = builder_->createBinOp(
            spv::OpINotEqual, type_bool,
            builder_->createBinOp(
                spv::OpBitwiseAnd, type_uint,
                builder_->createLoad(
                    builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                                id_vector_temp_),
                    spv::NoPrecision),
                builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index)),
            const_uint_0_);
        // The magnification filter, as host texels are as large as host pixels.
        spv::Id is_point_sampled;
        if (instr.attributes.mag_filter == xenos::TextureFilter::kUseFetchConst) {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int((fetch_constant_word_0_index + 3) >> 2)));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int((fetch_constant_word_0_index + 3) & 3)));
          is_point_sampled = builder_->createBinOp(
              spv::OpIEqual, type_bool,
              builder_->createTriOp(
                  spv::OpBitFieldUExtract, type_uint,
                  builder_->createLoad(
                      builder_->createAccessChain(spv::StorageClassUniform,
                                                  uniform_fetch_constants_, id_vector_temp_),
                      spv::NoPrecision),
                  builder_->makeUintConstant(19), builder_->makeUintConstant(2)),
              builder_->makeUintConstant(static_cast<u32>(xenos::TextureFilter::kPoint)));
        } else {
          is_point_sampled = builder_->makeBoolConstant(instr.attributes.mag_filter ==
                                                        xenos::TextureFilter::kPoint);
        }
        REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
        for (u32 i = 0; i < 2; ++i) {
          if (!(guest_pixel_axes & (UINT32_C(1) << i))) {
            continue;
          }
          const u32 axis_scale = i ? draw_resolution_scale_y_ : draw_resolution_scale_x_;
          spv::Id axis_scale_float = builder_->makeFloatConstant(static_cast<f32>(axis_scale));
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<int>(i)));
          spv::Id host_pixel = builder_->CreateUnaryBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
              builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                              id_vector_temp_),
                  spv::NoPrecision));
          // The host pixel's place within the guest pixel.
          spv::Id host_subpixel = builder_->CreateNoContractionBinOp(
              spv::OpFSub, type_float, host_pixel,
              builder_->CreateNoContractionBinOp(
                  spv::OpFMul, type_float,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, host_pixel,
                                                         axis_scale_float)),
                  axis_scale_float));
          REX_ASSERT(size[i] != spv::NoResult);
          spv::Id size_host = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, size[i],
                                                                 axis_scale_float);
          // The offset in guest texels rather than host texels.
          spv::Id coordinate = coordinates[i];
          if (scaled_texture_offsets_ && offset_values[i] != 0.0f) {
            coordinate = builder_->CreateNoContractionBinOp(
                spv::OpFAdd, type_float, coordinate,
                builder_->CreateNoContractionBinOp(
                    spv::OpFDiv, type_float,
                    builder_->makeFloatConstant(offset_values[i] *
                                                static_cast<f32>(axis_scale - 1)),
                    size_host));
          }
          spv::Id coordinate_point = builder_->CreateNoContractionBinOp(
              spv::OpFDiv, type_float,
              builder_->CreateNoContractionBinOp(
                  spv::OpFAdd, type_float,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFAdd, type_float,
                      builder_->CreateNoContractionBinOp(
                          spv::OpFMul, type_float,
                          builder_->CreateUnaryBuiltinCall(
                              type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                              builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                                 coordinate, size[i])),
                          axis_scale_float),
                      host_subpixel),
                  builder_->makeFloatConstant(0.5f)),
              size_host);
          spv::Id coordinate_filtered = builder_->CreateNoContractionBinOp(
              spv::OpFAdd, type_float, coordinate,
              builder_->CreateNoContractionBinOp(
                  spv::OpFDiv, type_float,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFAdd, type_float, host_subpixel,
                      builder_->makeFloatConstant(0.5f - 0.5f * static_cast<f32>(axis_scale))),
                  size_host));
          // Draws at 1x keep the coordinates.
          coordinates[i] = SelectResolutionScaleNative(
              type_float, coordinates[i],
              builder_->createTriOp(
                  spv::OpSelect, type_float, is_scissor_sized,
                  builder_->createTriOp(spv::OpSelect, type_float, is_point_sampled,
                                        coordinate_point, coordinate_filtered),
                  coordinates[i]));
        }
      }
      // A fraction of a guest texel added to the host pixel's PsParamGen position, such as half a
      // texel for the texel center, stays within the host texel, like the offsets, in fetches
      // stepping by one host texel per host pixel.
      if (host_pixel_axes) {
        REX_ASSERT(input_fragment_coordinates_ != spv::NoResult);
        builder_->addCapability(spv::CapabilityDerivativeControl);
        // Above the float error of the coordinates in host texels.
        spv::Id tolerance = builder_->makeFloatConstant(1.0f / 64.0f);
        for (u32 i = 0; i < 2; ++i) {
          if (!(host_pixel_axes & (UINT32_C(1) << i))) {
            continue;
          }
          const f32 axis_scale =
              static_cast<f32>(i ? draw_resolution_scale_y_ : draw_resolution_scale_x_);
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<int>(i)));
          spv::Id host_pixel = builder_->CreateUnaryBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
              builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassInput, input_fragment_coordinates_,
                                              id_vector_temp_),
                  spv::NoPrecision));
          // The texels the offset is in.
          REX_ASSERT(size[i] != spv::NoResult && texture_resolution_scaled != spv::NoResult);
          spv::Id size_offset = builder_->createTriOp(
              spv::OpSelect, type_float, texture_resolution_scaled,
              builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, size[i],
                                                 const_texture_resolution_scale[i]),
              size[i]);
          // From the host pixel to the coordinate without the offset in host texels, the same in
          // the whole quad if the mapping is one to one.
          spv::Id host_texels = builder_->CreateNoContractionBinOp(
              spv::OpFSub, type_float,
              builder_->CreateNoContractionBinOp(
                  spv::OpFSub, type_float,
                  builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, coordinates[i],
                                                     size_offset),
                  builder_->makeFloatConstant(offset_values[i])),
              host_pixel);
          spv::Id is_one_to_one = builder_->createBinOp(
              spv::OpFOrdLessThan, type_bool,
              builder_->CreateNoContractionBinOp(
                  spv::OpFAdd, type_float,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createUnaryOp(spv::OpDPdxCoarse, type_float, host_texels)),
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->createUnaryOp(spv::OpDPdyCoarse, type_float, host_texels))),
              tolerance);
          spv::Id guest_texels = builder_->CreateNoContractionBinOp(
              spv::OpFMul, type_float, host_texels, builder_->makeFloatConstant(1.0f / axis_scale));
          // Near 0 rather than near 1 for whole guest texels.
          spv::Id guest_texel_fraction = builder_->CreateNoContractionBinOp(
              spv::OpFSub, type_float, guest_texels,
              builder_->CreateUnaryBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                  builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, guest_texels,
                                                     tolerance)));
          spv::Id coordinate_kept = builder_->CreateNoContractionBinOp(
              spv::OpFSub, type_float, coordinates[i],
              builder_->CreateNoContractionBinOp(
                  spv::OpFDiv, type_float,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFMul, type_float, guest_texel_fraction,
                      builder_->makeFloatConstant(axis_scale - 1.0f)),
                  size_offset));
          coordinates[i] = SelectResolutionScaleNative(
              type_float, coordinates[i],
              builder_->createTriOp(
                  spv::OpSelect, type_float,
                  builder_->createBinOp(spv::OpLogicalAnd, type_bool, is_one_to_one,
                                        builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                              guest_texel_fraction, tolerance)),
                  coordinate_kept, coordinates[i]));
        }
      }
      // A 1D texture wider than kTexture2DCubeMaxWidthHeight is fetched from rows that wide.
      if (instr.dimension == xenos::FetchOpDimension::k1D) {
        coordinate_x_1d = coordinates[0];
        REX_ASSERT(size_1d_width_minus_1 != spv::NoResult);
        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 5) >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 5) & 3)));
        spv::Id fetch_constant_word_5_1d = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        spv::Id data_is_1d = builder_->createBinOp(
            spv::OpIEqual, type_bool,
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_5_1d,
                                  builder_->makeUintConstant(9), builder_->makeUintConstant(2)),
            builder_->makeUintConstant(static_cast<unsigned int>(xenos::DataDimension::k1D)));
        texture_is_wide_1d = builder_->createBinOp(
            spv::OpLogicalAnd, type_bool, data_is_1d,
            builder_->createBinOp(
                spv::OpUGreaterThan, type_bool, size_1d_width_minus_1,
                builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeight - 1)));
        SPIRVBuilder::IfBuilder if_wide_1d(texture_is_wide_1d, spv::SelectionControlDontFlattenMask,
                                           *builder_);
        spv::Id coordinate_x_wide, coordinate_y_wide;
        {
          // The texel along the whole width, with the offset in texels.
          spv::Id texel_x = coordinate_x_original;
          if (!instr.attributes.unnormalized_coordinates) {
            REX_ASSERT(size[0] != spv::NoResult);
            texel_x = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, texel_x, size[0]);
          }
          if (offset_values[0] != 0.0f) {
            texel_x = builder_->CreateNoContractionBinOp(
                spv::OpFAdd, type_float, texel_x, builder_->makeFloatConstant(offset_values[0]));
          }
          spv::Id texel_x_in_rows = builder_->CreateNoContractionBinOp(
              spv::OpFMul, type_float, texel_x,
              builder_->makeFloatConstant(1.0f /
                                          static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight)));
          spv::Id row = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                         GLSLstd450Floor, texel_x_in_rows);
          coordinate_x_wide =
              builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, texel_x_in_rows, row);
          // The center of the row, of the rows the texture cache loads.
          spv::Id row_count = builder_->CreateBinBuiltinCall(
              type_uint, ext_inst_glsl_std_450_, GLSLstd450UMin,
              builder_->createBinOp(
                  spv::OpIAdd, type_uint,
                  builder_->createBinOp(
                      spv::OpShiftRightLogical, type_uint, size_1d_width_minus_1,
                      builder_->makeUintConstant(xenos::kTexture2DCubeMaxWidthHeightLog2)),
                  builder_->makeUintConstant(1)),
              builder_->makeUintConstant(xenos::kTexture1DWideMaxRows));
          coordinate_y_wide = builder_->CreateNoContractionBinOp(
              spv::OpFDiv, type_float,
              builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, row,
                                                 builder_->makeFloatConstant(0.5f)),
              builder_->createUnaryOp(spv::OpConvertUToF, type_float, row_count));
        }
        if_wide_1d.MakeEndIf();
        coordinates[0] = if_wide_1d.CreateMergePhi(coordinate_x_wide, coordinates[0]);
        coordinates[1] = if_wide_1d.CreateMergePhi(coordinate_y_wide, coordinates[1]);
      }
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        spv::Id& z_coordinate_ref = coordinates[2];
        spv::Id z_offset = offset_values[2] != 0.0f ? builder_->makeFloatConstant(offset_values[2])
                                                    : spv::NoResult;
        spv::Id z_size = size[2];
        if (instr.attributes.unnormalized_coordinates) {
          if (z_offset != spv::NoResult) {
            z_coordinate_ref = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float,
                                                                  z_coordinate_ref, z_offset);
          }
          REX_ASSERT(data_is_3d != spv::NoResult);
          SPIRVBuilder::IfBuilder if_data_is_3d(data_is_3d, spv::SelectionControlDontFlattenMask,
                                                *builder_);
          spv::Id z_3d;
          {
            REX_ASSERT(z_size != spv::NoResult);
            z_3d = builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, z_coordinate_ref,
                                                      z_size);
          }
          if_data_is_3d.MakeEndIf();
          z_coordinate_ref = if_data_is_3d.CreateMergePhi(z_3d, z_coordinate_ref);
        } else {
          spv::Block& block_dimension_head = *builder_->getBuildPoint();
          spv::Block& block_dimension_merge = builder_->makeNewBlock();
          spv::Block* block_dimension_3d =
              z_offset != spv::NoResult ? &builder_->makeNewBlock() : nullptr;
          spv::Block& block_dimension_stacked = builder_->makeNewBlock();
          builder_->createSelectionMerge(&block_dimension_merge,
                                         spv::SelectionControlDontFlattenMask);
          REX_ASSERT(data_is_3d != spv::NoResult);
          builder_->createConditionalBranch(
              data_is_3d, block_dimension_3d ? block_dimension_3d : &block_dimension_merge,
              &block_dimension_stacked);
          spv::Id z_3d = z_coordinate_ref;
          if (block_dimension_3d) {
            builder_->setBuildPoint(block_dimension_3d);
            if (z_offset != spv::NoResult) {
              REX_ASSERT(z_size != spv::NoResult);
              spv::Id z_offset_normalized =
                  builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, z_offset, z_size);
              z_3d = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, z_3d,
                                                        z_offset_normalized);
            }
            builder_->createBranch(&block_dimension_merge);
          }
          builder_->setBuildPoint(&block_dimension_stacked);
          spv::Id z_stacked = z_coordinate_ref;
          REX_ASSERT(z_size != spv::NoResult);
          z_stacked =
              builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, z_stacked, z_size);
          if (z_offset != spv::NoResult) {
            z_stacked =
                builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, z_stacked, z_offset);
          }
          builder_->createBranch(&block_dimension_merge);
          builder_->setBuildPoint(&block_dimension_merge);
          {
            std::unique_ptr<spv::Instruction> z_phi_op =
                std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float, spv::OpPhi);
            z_phi_op->addIdOperand(z_3d);
            z_phi_op->addIdOperand(
                (block_dimension_3d ? *block_dimension_3d : block_dimension_head).getId());
            z_phi_op->addIdOperand(z_stacked);
            z_phi_op->addIdOperand(block_dimension_stacked.getId());
            z_coordinate_ref = z_phi_op->getResultId();
            builder_->getBuildPoint()->addInstruction(std::move(z_phi_op));
          }
        }
      } else if (instr.dimension == xenos::FetchOpDimension::kCube) {
        // The faces are layers, so filtering stays within one. SC and TC are from 1 to 2.
        for (u32 i = 0; i < 2; ++i) {
          coordinates[i] = builder_->CreateNoContractionBinOp(
              spv::OpFAdd, type_float, coordinates[i], builder_->makeFloatConstant(-1.0f));
        }
        // The integer part of the magnitude, and the first face for what isn't one.
        spv::Id face = coordinates[2];
        if (offset_values[2] != 0.0f) {
          face = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, face,
                                                    builder_->makeFloatConstant(offset_values[2]));
        }
        face = builder_->CreateUnaryBuiltinCall(
            type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
            builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                                             face));
        coordinates[2] =
            builder_->createTriOp(spv::OpSelect, type_float,
                                  builder_->createBinOp(spv::OpFOrdLessThan, type_bool, face,
                                                        builder_->makeFloatConstant(6.0f)),
                                  face, const_float_0);
        if (use_computed_lod) {
          cube_face = GetCubeFace(coordinates);
        }
      }

      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTextureSwizzledSigns));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(static_cast<int>(fetch_constant_index >> 4)));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(static_cast<int>((fetch_constant_index >> 2) & 3)));
      spv::Id swizzled_signs_word = builder_->createLoad(
          builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      u32 swizzled_signs_word_offset = 8 * (fetch_constant_index & 3);

      spv::Builder::TextureParameters texture_parameters = {};

      if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD) {
        spv::Id swizzled_signs_all_signed = builder_->createBinOp(
            spv::OpIEqual, type_bool,
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, swizzled_signs_word,
                                  builder_->makeUintConstant(swizzled_signs_word_offset),
                                  builder_->makeUintConstant(8)),
            builder_->makeUintConstant(std::to_underlying(xenos::TextureSign::kSigned) *
                                       0b01010101));

        if (instr.dimension == xenos::FetchOpDimension::kCube) {
          // The host would take the derivatives of the layers rather than across the faces.
          REX_ASSERT(size[0] != spv::NoResult);
          builder_->addCapability(spv::CapabilityDerivativeControl);
          spv::Id cube_gradient_h = GetCubeFaceGradient(
              cube_face,
              builder_->createUnaryOp(spv::OpDPdxCoarse, type_float3, cube_face.direction));
          spv::Id cube_gradient_v = GetCubeFaceGradient(
              cube_face,
              builder_->createUnaryOp(spv::OpDPdyCoarse, type_float3, cube_face.direction));
          result[0] =
              GetIsotropicLOD(type_float2, cube_gradient_h, cube_gradient_v,
                              builder_->smearScalar(spv::NoPrecision, size[0], type_float2));
        } else {
          result[0] = QueryTextureFetchLOD(
              instr.dimension, coordinates, image_2d_array_unsigned, image_2d_array_signed,
              image_3d_unsigned, image_3d_signed, sampler, data_is_3d, swizzled_signs_all_signed);
        }
      } else {
        REX_ASSERT(instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch);

        spv::Id swizzled_signs[4] = {};
        spv::Id result_is_signed[4] = {};
        const u32 fetch_variant = GetFetchVariant();
        const bool is_never_signed =
            fetch_variant && !(fetch_variant & kTextureFetchPlainSignedBit);
        spv::Id is_all_signed = is_never_signed ? builder_->makeBoolConstant(false) : spv::NoResult;
        // None if no component can be signed.
        spv::Id is_any_signed = spv::NoResult;
        spv::Id const_uint_2 = builder_->makeUintConstant(2);
        spv::Id const_uint_sign_signed =
            builder_->makeUintConstant(std::to_underlying(xenos::TextureSign::kSigned));
        {
          u32 result_remaining_components = used_result_nonzero_components;
          u32 result_component_index;
          while (rex::bit_scan_forward(result_remaining_components, &result_component_index)) {
            result_remaining_components &= ~(UINT32_C(1) << result_component_index);
            spv::Id result_component_sign = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, swizzled_signs_word,
                builder_->makeUintConstant(swizzled_signs_word_offset + 2 * result_component_index),
                const_uint_2);
            swizzled_signs[result_component_index] = result_component_sign;
            if (is_never_signed) {
              result_is_signed[result_component_index] = is_all_signed;
              continue;
            }
            spv::Id is_component_signed = builder_->createBinOp(
                spv::OpIEqual, type_bool, result_component_sign, const_uint_sign_signed);
            result_is_signed[result_component_index] = is_component_signed;
            if (is_all_signed != spv::NoResult) {
              is_all_signed = builder_->createBinOp(spv::OpLogicalAnd, type_bool, is_all_signed,
                                                    is_component_signed);
            } else {
              is_all_signed = is_component_signed;
            }
            if (is_any_signed != spv::NoResult) {
              is_any_signed = builder_->createBinOp(spv::OpLogicalOr, type_bool, is_any_signed,
                                                    is_component_signed);
            } else {
              is_any_signed = is_component_signed;
            }
          }
        }
        spv::Id is_any_unsigned =
            builder_->createUnaryOp(spv::OpLogicalNot, type_bool, is_all_signed);

        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 3) >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 3) & 3)));
        spv::Id fetch_constant_word_3 = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        spv::Id fetch_constant_word_3_signed =
            builder_->createUnaryOp(spv::OpBitcast, type_int, fetch_constant_word_3);

        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 4) >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 4) & 3)));
        spv::Id fetch_constant_word_4 = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        spv::Id fetch_constant_word_4_signed =
            builder_->createUnaryOp(spv::OpBitcast, type_int, fetch_constant_word_4);

        spv::Id lod = TextureFetchLOD(instr, fetch_constant_word_4_signed);
        const TextureTriClamp tri_clamp = LoadTextureTriClamp(instr, fetch_constant_word_3);

        spv::Id gradients_h = spv::NoResult, gradients_v = spv::NoResult;
        if (use_computed_lod) {
          // The gradient exponent biases of word 4 scale each axis's gradients by a power of 2.
          auto gradient_exponent = [&](u32 exp_adjust_offset) {
            spv::Id exp_adjust = builder_->createUnaryOp(
                spv::OpConvertSToF, type_float,
                builder_->createTriOp(
                    spv::OpBitFieldSExtract, type_int, fetch_constant_word_4_signed,
                    builder_->makeUintConstant(exp_adjust_offset), builder_->makeUintConstant(5)));
            return builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, lod, exp_adjust);
          };
          // The anisotropic taps of register gradients add the LOD bias to their LOD and take
          // no exponent biases.
          spv::Id lod_gradient_exponent_h = spv::NoResult;
          spv::Id lod_gradient_exponent_v = spv::NoResult;
          spv::Id lod_gradient_scale_h = spv::NoResult;
          spv::Id lod_gradient_scale_v = spv::NoResult;
          if (!register_gradient_aniso) {
            lod_gradient_exponent_h = gradient_exponent(22);
            lod_gradient_scale_h = builder_->CreateUnaryBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2, lod_gradient_exponent_h);
            lod_gradient_exponent_v = gradient_exponent(27);
            lod_gradient_scale_v = builder_->CreateUnaryBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2, lod_gradient_exponent_v);
          }
          auto normalize_gradient = [&](spv::Id gradient, u32 axis) {
            REX_ASSERT(size[axis] != spv::NoResult && unnormalized_scale[axis] != spv::NoResult);
            return builder_->CreateNoContractionBinOp(
                spv::OpFDiv, type_float,
                builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, gradient,
                                                   unnormalized_scale[axis]),
                size[axis]);
          };
          switch (instr.dimension) {
            case xenos::FetchOpDimension::k1D: {
              spv::Id gradient_h_1d, gradient_v_1d;
              if (instr.attributes.use_register_gradients) {
                id_vector_temp_.clear();
                id_vector_temp_.push_back(const_int_0_);
                gradient_h_1d = builder_->createLoad(
                    builder_->createAccessChain(spv::StorageClassFunction,
                                                var_main_tfetch_gradients_h_, id_vector_temp_),
                    spv::NoPrecision);
                gradient_v_1d = builder_->createLoad(
                    builder_->createAccessChain(spv::StorageClassFunction,
                                                var_main_tfetch_gradients_v_, id_vector_temp_),
                    spv::NoPrecision);
                if (instr.attributes.unnormalized_coordinates) {
                  REX_ASSERT(size[0] != spv::NoResult);
                  gradient_h_1d = normalize_gradient(gradient_h_1d, 0);
                  gradient_v_1d = normalize_gradient(gradient_v_1d, 0);
                }
              } else {
                REX_ASSERT(coordinate_x_1d != spv::NoResult);
                builder_->addCapability(spv::CapabilityDerivativeControl);
                gradient_h_1d =
                    builder_->createUnaryOp(spv::OpDPdxCoarse, type_float, coordinate_x_1d);
                gradient_v_1d =
                    builder_->createUnaryOp(spv::OpDPdyCoarse, type_float, coordinate_x_1d);
              }
              // Along a row of a wide 1D texture, the gradient grows by the width over the row's.
              REX_ASSERT(texture_is_wide_1d != spv::NoResult && size[0] != spv::NoResult);
              spv::Id gradient_scale_1d = builder_->createTriOp(
                  spv::OpSelect, type_float, texture_is_wide_1d,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFMul, type_float, size[0],
                      builder_->makeFloatConstant(
                          1.0f / static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight))),
                  builder_->makeFloatConstant(1.0f));
              gradient_h_1d = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                                 gradient_h_1d, gradient_scale_1d);
              gradient_v_1d = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                                 gradient_v_1d, gradient_scale_1d);
              gradient_h_1d = builder_->CreateNoContractionBinOp(
                  spv::OpFMul, type_float, gradient_h_1d, lod_gradient_scale_h);
              gradient_v_1d = builder_->CreateNoContractionBinOp(
                  spv::OpFMul, type_float, gradient_v_1d, lod_gradient_scale_v);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(gradient_h_1d);
              id_vector_temp_.push_back(const_float_0);
              gradients_h = builder_->createCompositeConstruct(type_float2, id_vector_temp_);
              id_vector_temp_[0] = gradient_v_1d;
              gradients_v = builder_->createCompositeConstruct(type_float2, id_vector_temp_);
            } break;
            case xenos::FetchOpDimension::k2D: {
              if (instr.attributes.use_register_gradients) {
                for (u32 i = 0; i < 2; ++i) {
                  spv::Id register_gradient_3d = builder_->createLoad(
                      i ? var_main_tfetch_gradients_v_ : var_main_tfetch_gradients_h_,
                      spv::NoPrecision);
                  spv::Id register_gradient_x =
                      builder_->createCompositeExtract(register_gradient_3d, type_float, 0);
                  spv::Id register_gradient_y =
                      builder_->createCompositeExtract(register_gradient_3d, type_float, 1);
                  if (instr.attributes.unnormalized_coordinates) {
                    register_gradient_x = normalize_gradient(register_gradient_x, 0);
                    register_gradient_y = normalize_gradient(register_gradient_y, 1);
                  }
                  id_vector_temp_.clear();
                  id_vector_temp_.push_back(register_gradient_x);
                  id_vector_temp_.push_back(register_gradient_y);
                  (i ? gradients_v : gradients_h) =
                      builder_->createCompositeConstruct(type_float2, id_vector_temp_);
                }
              } else {
                id_vector_temp_.clear();
                for (u32 i = 0; i < 2; ++i) {
                  id_vector_temp_.push_back(coordinates[i]);
                }
                spv::Id gradient_coordinate_vector =
                    builder_->createCompositeConstruct(type_float2, id_vector_temp_);
                builder_->addCapability(spv::CapabilityDerivativeControl);
                gradients_h = builder_->createUnaryOp(spv::OpDPdxCoarse, type_float2,
                                                      gradient_coordinate_vector);
                gradients_v = builder_->createUnaryOp(spv::OpDPdyCoarse, type_float2,
                                                      gradient_coordinate_vector);
              }
              if (!register_gradient_aniso) {
                gradients_h = builder_->CreateNoContractionBinOp(
                    spv::OpVectorTimesScalar, type_float2, gradients_h, lod_gradient_scale_h);
                gradients_v = builder_->CreateNoContractionBinOp(
                    spv::OpVectorTimesScalar, type_float2, gradients_v, lod_gradient_scale_v);
              }
            } break;
            case xenos::FetchOpDimension::k3DOrStacked: {
              if (instr.attributes.use_register_gradients) {
                gradients_h = builder_->createLoad(var_main_tfetch_gradients_h_, spv::NoPrecision);
                gradients_v = builder_->createLoad(var_main_tfetch_gradients_v_, spv::NoPrecision);
                if (instr.attributes.unnormalized_coordinates) {
                  for (u32 i = 0; i < 2; ++i) {
                    spv::Id& gradient_ref = i ? gradients_v : gradients_h;
                    spv::Id gradient_components[3];
                    for (u32 j = 0; j < 3; ++j) {
                      gradient_components[j] = normalize_gradient(
                          builder_->createCompositeExtract(gradient_ref, type_float, j), j);
                    }
                    id_vector_temp_.clear();
                    for (u32 j = 0; j < 3; ++j) {
                      id_vector_temp_.push_back(gradient_components[j]);
                    }
                    gradient_ref = builder_->createCompositeConstruct(type_float3, id_vector_temp_);
                  }
                }
              } else {
                id_vector_temp_.clear();
                for (u32 i = 0; i < 3; ++i) {
                  id_vector_temp_.push_back(coordinates[i]);
                }
                spv::Id gradient_coordinate_vector =
                    builder_->createCompositeConstruct(type_float3, id_vector_temp_);
                builder_->addCapability(spv::CapabilityDerivativeControl);
                gradients_h = builder_->createUnaryOp(spv::OpDPdxCoarse, type_float3,
                                                      gradient_coordinate_vector);
                gradients_v = builder_->createUnaryOp(spv::OpDPdyCoarse, type_float3,
                                                      gradient_coordinate_vector);
              }
              gradients_h = builder_->CreateNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3, gradients_h, lod_gradient_scale_h);
              gradients_v = builder_->CreateNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float3, gradients_v, lod_gradient_scale_v);
            } break;
            case xenos::FetchOpDimension::kCube: {
              if (instr.attributes.use_register_gradients) {
                gradients_h = builder_->createLoad(var_main_tfetch_gradients_h_, spv::NoPrecision);
                gradients_v = builder_->createLoad(var_main_tfetch_gradients_v_, spv::NoPrecision);
              } else {
                builder_->addCapability(spv::CapabilityDerivativeControl);
                gradients_h =
                    builder_->createUnaryOp(spv::OpDPdxCoarse, type_float3, cube_face.direction);
                gradients_v =
                    builder_->createUnaryOp(spv::OpDPdyCoarse, type_float3, cube_face.direction);
              }
              gradients_h = builder_->CreateNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float2,
                  GetCubeFaceGradient(cube_face, gradients_h), lod_gradient_scale_h);
              gradients_v = builder_->CreateNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_float2,
                  GetCubeFaceGradient(cube_face, gradients_v), lod_gradient_scale_v);
            } break;
          }
          if (tri_clamp_gradients) {
            // The gradients scaled by GetTriClampGradientScale of the host's LOD of them: the LOD
            // queried for the implicit derivatives, moved by what the LOD and exponent biases
            // change in the isotropic LOD, or the isotropic LOD of register gradients. Uniform, so
            // branching.
            REX_ASSERT(tri_clamp.active != spv::NoResult);
            u32 gradient_component_count = 2;
            spv::Id texel_scale;
            switch (instr.dimension) {
              case xenos::FetchOpDimension::k1D: {
                // The width of the rows of a wide 1D texture.
                REX_ASSERT(size[0] != spv::NoResult && texture_is_wide_1d != spv::NoResult);
                id_vector_temp_.clear();
                id_vector_temp_.push_back(builder_->createTriOp(
                    spv::OpSelect, type_float, texture_is_wide_1d,
                    builder_->makeFloatConstant(
                        static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight)),
                    size[0]));
                id_vector_temp_.push_back(const_float_0);
                texel_scale = builder_->createCompositeConstruct(type_float2, id_vector_temp_);
              } break;
              case xenos::FetchOpDimension::k2D: {
                REX_ASSERT(size[0] != spv::NoResult && size[1] != spv::NoResult);
                id_vector_temp_.clear();
                id_vector_temp_.push_back(size[0]);
                id_vector_temp_.push_back(size[1]);
                texel_scale = builder_->createCompositeConstruct(type_float2, id_vector_temp_);
              } break;
              case xenos::FetchOpDimension::k3DOrStacked: {
                // Stacked texture layers have no mips.
                REX_ASSERT(size[0] != spv::NoResult && size[1] != spv::NoResult &&
                           size[2] != spv::NoResult && data_is_3d != spv::NoResult);
                gradient_component_count = 3;
                id_vector_temp_.clear();
                id_vector_temp_.push_back(size[0]);
                id_vector_temp_.push_back(size[1]);
                id_vector_temp_.push_back(builder_->createTriOp(
                    spv::OpSelect, type_float, data_is_3d, size[2], const_float_0));
                texel_scale = builder_->createCompositeConstruct(type_float3, id_vector_temp_);
              } break;
              case xenos::FetchOpDimension::kCube: {
                REX_ASSERT(size[0] != spv::NoResult);
                texel_scale = builder_->smearScalar(spv::NoPrecision, size[0], type_float2);
              } break;
            }
            spv::Id type_gradient = type_float_vectors[gradient_component_count - 1];
            auto isotropic_lod = [&](spv::Id gradient) {
              spv::Id texels = builder_->CreateNoContractionBinOp(spv::OpFMul, type_gradient,
                                                                  gradient, texel_scale);
              return builder_->CreateNoContractionBinOp(
                  spv::OpFMul, type_float,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450Log2,
                      builder_->CreateNoContractionBinOp(spv::OpDot, type_float, texels, texels)),
                  builder_->makeFloatConstant(0.5f));
            };
            SPIRVBuilder::IfBuilder if_tri_clamp(tri_clamp.active,
                                                 spv::SelectionControlDontFlattenMask, *builder_);
            spv::Id tri_clamp_gradient_scale;
            {
              spv::Id lod_h = isotropic_lod(gradients_h);
              spv::Id lod_v = isotropic_lod(gradients_v);
              spv::Id lod_host = builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                                GLSLstd450NMax, lod_h, lod_v);
              // The derivatives of the layers of a cube map aren't those across its faces.
              if (!instr.attributes.use_register_gradients &&
                  instr.dimension != xenos::FetchOpDimension::kCube) {
                spv::Id lod_unbiased = builder_->CreateBinBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                    builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, lod_h,
                                                       lod_gradient_exponent_h),
                    builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, lod_v,
                                                       lod_gradient_exponent_v));
                lod_host = builder_->CreateNoContractionBinOp(
                    spv::OpFAdd, type_float,
                    QueryTextureFetchLOD(instr.dimension, coordinates, image_2d_array_unsigned,
                                         image_2d_array_signed, image_3d_unsigned, image_3d_signed,
                                         sampler, data_is_3d, is_all_signed),
                    builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, lod_host,
                                                       lod_unbiased));
              }
              // Zero, infinite and NaN gradients keep their scale.
              spv::Id lod_max = builder_->makeFloatConstant(kTextureTriClampGradientLODMax);
              lod_host = builder_->CreateTriBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, lod_host,
                  builder_->makeFloatConstant(-kTextureTriClampGradientLODMax), lod_max);
              tri_clamp_gradient_scale = builder_->CreateUnaryBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFSub, type_float, TextureTriClampLOD(tri_clamp, lod_host), lod_host));
            }
            if_tri_clamp.MakeEndIf();
            spv::Id gradient_scale =
                if_tri_clamp.CreateMergePhi(tri_clamp_gradient_scale, const_float_1);
            if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
              // The layers of a stacked texture keep the Z gradient choosing their filter.
              id_vector_temp_.clear();
              id_vector_temp_.push_back(gradient_scale);
              id_vector_temp_.push_back(gradient_scale);
              id_vector_temp_.push_back(builder_->createTriOp(spv::OpSelect, type_float, data_is_3d,
                                                              gradient_scale, const_float_1));
              spv::Id gradient_scales =
                  builder_->createCompositeConstruct(type_float3, id_vector_temp_);
              gradients_h = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float3,
                                                               gradients_h, gradient_scales);
              gradients_v = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float3,
                                                               gradients_v, gradient_scales);
            } else {
              gradients_h = builder_->CreateNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_gradient, gradients_h, gradient_scale);
              gradients_v = builder_->CreateNoContractionBinOp(
                  spv::OpVectorTimesScalar, type_gradient, gradients_v, gradient_scale);
            }
          }
        }

        // GetTextureConversionBits of the fetch constant.
        id_vector_temp_.clear();
        id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTextureConversionBits));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(static_cast<int>(fetch_constant_index >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(static_cast<int>(fetch_constant_index & 3)));
        spv::Id conversion_bits = builder_->createLoad(
            builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        // Whether a single texel is sampled.
        spv::Id is_point_sampled =
            instr.IsPointSamplingPossible(use_computed_lod)
                ? builder_->createBinOp(
                      spv::OpINotEqual, type_bool,
                      builder_->createBinOp(
                          spv::OpBitwiseAnd, type_uint, conversion_bits,
                          builder_->makeUintConstant(kTextureConversionPointSampledBit)),
                      const_uint_0_)
                : builder_->makeBoolConstant(false);
        if (coordinate_snap) {
          // The host texels of the axes, a row of a wide 1D texture.
          const u32 snap_axis_count = xenos::GetFetchOpDimensionComponentCount(instr.dimension);
          spv::Id snap_size[3] = {size[0], size[1], size[2]};
          if (instr.dimension == xenos::FetchOpDimension::k1D) {
            REX_ASSERT(texture_is_wide_1d != spv::NoResult);
            snap_size[0] = builder_->createTriOp(
                spv::OpSelect, type_float, texture_is_wide_1d,
                builder_->makeFloatConstant(static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight)),
                snap_size[0]);
          } else if (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1) {
            spv::Id resolution_scaled = texture_resolution_scaled;
            if (resolution_scaled == spv::NoResult) {
              id_vector_temp_.clear();
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(kSystemConstantTexturesResolutionScaled));
              resolution_scaled = builder_->createBinOp(
                  spv::OpINotEqual, type_bool,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint,
                      builder_->createLoad(
                          builder_->createAccessChain(spv::StorageClassUniform,
                                                      uniform_system_constants_, id_vector_temp_),
                          spv::NoPrecision),
                      builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index)),
                  const_uint_0_);
            }
            for (u32 i = 0; i < 2; ++i) {
              u32 axis_scale = i ? draw_resolution_scale_y_ : draw_resolution_scale_x_;
              if (axis_scale > 1) {
                snap_size[i] = builder_->createTriOp(
                    spv::OpSelect, type_float, resolution_scaled,
                    builder_->CreateNoContractionBinOp(
                        spv::OpFMul, type_float, size[i],
                        builder_->makeFloatConstant(static_cast<f32>(axis_scale))),
                    size[i]);
              }
            }
          }
          for (u32 i = 0; i < snap_axis_count; ++i) {
            // The third coordinate of a cube map is the face.
            if (i == 2 && instr.dimension == xenos::FetchOpDimension::kCube) {
              break;
            }
            REX_ASSERT(snap_size[i] != spv::NoResult);
            // In fractions of a texel.
            spv::Id fractions_size = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float, snap_size[i],
                builder_->makeFloatConstant(kTextureCoordinateFractions));
            spv::Id fractions = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                                   coordinates[i], fractions_size);
            if (i == 2) {
              // The layers of a stacked texture aren't normalized.
              fractions = builder_->createTriOp(
                  spv::OpSelect, type_float, data_is_3d, fractions,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFMul, type_float, coordinates[i],
                      builder_->makeFloatConstant(kTextureCoordinateFractions)));
            }
            constexpr f32 kFractionsMax = kTextureCoordinateMax * kTextureCoordinateFractions;
            fractions = builder_->CreateBinBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NMin,
                                               fractions,
                                               builder_->makeFloatConstant(kFractionsMax)),
                builder_->makeFloatConstant(-kFractionsMax));
            // The error with the sign of the coordinate.
            spv::Id error = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float, fractions_size,
                builder_->makeFloatConstant(kTextureCoordinateInterpolationError));
            error = builder_->createUnaryOp(
                spv::OpBitcast, type_float,
                builder_->createBinOp(
                    spv::OpBitwiseOr, type_uint,
                    builder_->createUnaryOp(spv::OpBitcast, type_uint, error),
                    builder_->createBinOp(
                        spv::OpBitwiseAnd, type_uint,
                        builder_->createUnaryOp(spv::OpBitcast, type_uint, fractions),
                        builder_->makeUintConstant(UINT32_C(1) << 31))));
            fractions = builder_->CreateUnaryBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450Trunc,
                builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, fractions, error));
            spv::Id normalized = builder_->CreateNoContractionBinOp(
                spv::OpFDiv, type_float,
                builder_->CreateNoContractionBinOp(
                    spv::OpFAdd, type_float, fractions,
                    builder_->makeFloatConstant(kTextureCoordinateRoundingOffset *
                                                kTextureCoordinateFractions)),
                fractions_size);
            coordinates[i] =
                i == 2 ? builder_->createTriOp(
                             spv::OpSelect, type_float, data_is_3d, normalized,
                             builder_->CreateNoContractionBinOp(
                                 spv::OpFMul, type_float, fractions,
                                 builder_->makeFloatConstant(1.0f / kTextureCoordinateFractions)))
                       : normalized;
          }
        }
        if (!fetch_variant || instr.dimension == xenos::FetchOpDimension::kCube) {
          // The samplers of the axes with halfway clamp modes and kMirrorClampToBorder clamp to the
          // border.
          const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int(fetch_constant_word_0_index >> 2)));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int(fetch_constant_word_0_index & 3)));
          spv::Id fetch_constant_word_0 = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
          const u32 clamped_axis_count =
              is_cube ? 2 : xenos::GetFetchOpDimensionComponentCount(instr.dimension);
          for (u32 i = 0; i < clamped_axis_count; ++i) {
            REX_ASSERT(size[i] != spv::NoResult);
            // Clamp modes are 3 bits per axis from bit 10.
            auto clamp_mode_bits_equal = [&](u32 mask, u32 bits) {
              spv::Id is_equal = builder_->createBinOp(
                  spv::OpIEqual, type_bool,
                  builder_->createBinOp(spv::OpBitwiseAnd, type_uint, fetch_constant_word_0,
                                        builder_->makeUintConstant(mask << (10 + i * 3))),
                  builder_->makeUintConstant(bits << (10 + i * 3)));
              // The clamp mode of the layers of a stacked texture is applied to their indices.
              return i == 2
                         ? builder_->createBinOp(spv::OpLogicalAnd, type_bool, is_equal, data_is_3d)
                         : is_equal;
            };
            if (is_cube) {
              // The clamp modes apply to what the filter takes past an edge of the face.
              coordinates[i] = builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                              GLSLstd450NClamp, coordinates[i],
                                                              const_float_0, const_float_1);
            }
            if (fetch_variant) {
              continue;
            }
            // kMirrorClampToHalfway and kMirrorClampToBorder. Nothing before the center of the
            // first texel, where the filter would take the border.
            coordinates[i] = builder_->createTriOp(
                spv::OpSelect, type_float, clamp_mode_bits_equal(0b101, 0b101),
                builder_->CreateBinBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                    builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                     GLSLstd450FAbs, coordinates[i]),
                    builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float,
                                                       builder_->makeFloatConstant(0.5f), size[i])),
                coordinates[i]);
            // kClampToHalfway and kMirrorClampToHalfway. Point sampling takes the last texel.
            coordinates[i] = builder_->createTriOp(
                spv::OpSelect, type_float, clamp_mode_bits_equal(0b110, 0b100),
                builder_->CreateTriBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, coordinates[i],
                    const_float_0,
                    builder_->CreateNoContractionBinOp(
                        spv::OpFSub, type_float, const_float_1,
                        builder_->CreateNoContractionBinOp(
                            spv::OpFDiv, type_float,
                            builder_->makeFloatConstant(kTextureCoordinateRoundingOffset),
                            size[i]))),
                coordinates[i]);
          }
        }

        spv::ImageOperandsMask image_operands_mask =
            use_computed_lod ? spv::ImageOperandsGradMask : spv::ImageOperandsLodMask;
        spv::Id sample_result_unsigned, sample_result_signed;
        if (!use_computed_lod) {
          texture_parameters.lod =
              tri_clamp.active != spv::NoResult ? TextureTriClampLOD(tri_clamp, lod) : lod;
        }
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          REX_ASSERT(data_is_3d != spv::NoResult && size[2] != spv::NoResult);
          const bool vol_filter_always_linear = instr.IsVolumeFilterAlwaysLinear();
          const bool vol_filter_always_point = instr.IsVolumeFilterAlwaysPoint();
          auto extract = [&](spv::Id word, u32 offset, u32 count) {
            return builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, word,
                                         builder_->makeUintConstant(offset),
                                         builder_->makeUintConstant(count));
          };
          spv::Id vol_filter_is_linear = spv::NoResult;
          spv::Id vol_lod = lod;
          if (!vol_filter_always_linear) {
            if (use_computed_lod) {
              // Stacked texture layers have no mips.
              REX_ASSERT(size[0] != spv::NoResult && size[1] != spv::NoResult);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(size[0]);
              id_vector_temp_.push_back(size[1]);
              id_vector_temp_.push_back(builder_->createTriOp(spv::OpSelect, type_float, data_is_3d,
                                                              size[2], const_float_0));
              vol_lod =
                  GetIsotropicLOD(type_float3, gradients_h, gradients_v,
                                  builder_->createCompositeConstruct(type_float3, id_vector_temp_));
            }
            if (!vol_filter_always_point) {
              // VolMagFilter and VolMinFilter in bits 0 and 1 of word 4.
              auto filter_is_linear = [&](xenos::TextureFilter filter, u32 bit) {
                return filter == xenos::TextureFilter::kUseFetchConst
                           ? builder_->createBinOp(
                                 spv::OpINotEqual, type_bool,
                                 builder_->createBinOp(
                                     spv::OpBitwiseAnd, type_uint, fetch_constant_word_4,
                                     builder_->makeUintConstant(UINT32_C(1) << bit)),
                                 const_uint_0_)
                           : builder_->makeBoolConstant(filter == xenos::TextureFilter::kLinear);
              };
              spv::Id vol_min_filter_is_linear =
                  filter_is_linear(instr.attributes.vol_min_filter, 1);
              spv::Id vol_mag_filter_is_linear =
                  filter_is_linear(instr.attributes.vol_mag_filter, 0);
              vol_filter_is_linear = builder_->createTriOp(
                  spv::OpSelect, type_bool,
                  builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool, vol_lod, const_float_0),
                  vol_min_filter_is_linear, vol_mag_filter_is_linear);
            }
          }
          SPIRVBuilder::IfBuilder if_data_is_3d(data_is_3d, spv::SelectionControlDontFlattenMask,
                                                *builder_);
          spv::Id sample_result_unsigned_3d, sample_result_signed_3d;
          {
            spv::Id coordinate_z_3d = coordinates[2];
            if (!vol_filter_always_linear) {
              // The host filters the depth like the other axes, so the center of the slice in the
              // nearest of the levels in bits 2:5 to 6:9 of word 4 if it's point sampled.
              spv::Id mip_min_level = builder_->createUnaryOp(spv::OpConvertUToF, type_float,
                                                              extract(fetch_constant_word_4, 2, 4));
              spv::Id level = mip_min_level;
              if (instr.attributes.mip_filter != xenos::TextureFilter::kBaseMap) {
                spv::Id mip_max_level = builder_->CreateBinBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                    builder_->createUnaryOp(spv::OpConvertUToF, type_float,
                                            extract(fetch_constant_word_4, 6, 4)),
                    mip_min_level);
                level = builder_->CreateUnaryBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                    builder_->CreateNoContractionBinOp(
                        spv::OpFAdd, type_float,
                        builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                       GLSLstd450NClamp, vol_lod, mip_min_level,
                                                       mip_max_level),
                        builder_->makeFloatConstant(0.5f)));
                if (instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst) {
                  level = builder_->createTriOp(
                      spv::OpSelect, type_float,
                      builder_->createBinOp(spv::OpIEqual, type_bool,
                                            extract(fetch_constant_word_3, kTextureMipFilterShift,
                                                    kTextureMipFilterBits),
                                            builder_->makeUintConstant(std::to_underlying(
                                                xenos::TextureFilter::kBaseMap))),
                      mip_min_level, level);
                }
              }
              spv::Id level_depth = builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->CreateNoContractionBinOp(
                          spv::OpFMul, type_float, size[2],
                          builder_->CreateUnaryBuiltinCall(
                              type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2,
                              builder_->CreateNoContractionUnaryOp(spv::OpFNegate, type_float,
                                                                   level)))),
                  const_float_1);
              spv::Id slice_center = builder_->CreateNoContractionBinOp(
                  spv::OpFDiv, type_float,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFAdd, type_float,
                      builder_->CreateUnaryBuiltinCall(
                          type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                             coordinate_z_3d, level_depth)),
                      builder_->makeFloatConstant(0.5f)),
                  level_depth);
              coordinate_z_3d =
                  vol_filter_always_point
                      ? slice_center
                      : builder_->createTriOp(spv::OpSelect, type_float, vol_filter_is_linear,
                                              coordinate_z_3d, slice_center);
            }
            if (use_computed_lod) {
              texture_parameters.gradX = gradients_h;
              texture_parameters.gradY = gradients_v;
            }
            id_vector_temp_.clear();
            id_vector_temp_.push_back(coordinates[0]);
            id_vector_temp_.push_back(coordinates[1]);
            id_vector_temp_.push_back(coordinate_z_3d);
            texture_parameters.coords =
                builder_->createCompositeConstruct(type_float3, id_vector_temp_);
            SampleTexture(texture_parameters, image_operands_mask, image_3d_unsigned,
                          image_3d_signed, sampler, is_any_unsigned, is_any_signed,
                          sample_result_unsigned_3d, sample_result_signed_3d);
          }
          if_data_is_3d.MakeBeginElse();
          spv::Id sample_result_unsigned_stacked, sample_result_signed_stacked;
          {
            if (use_computed_lod) {
              uint_vector_temp_.clear();
              uint_vector_temp_.push_back(0);
              uint_vector_temp_.push_back(1);
              texture_parameters.gradX = builder_->createRvalueSwizzle(
                  spv::NoPrecision, type_float2, gradients_h, uint_vector_temp_);
              texture_parameters.gradY = builder_->createRvalueSwizzle(
                  spv::NoPrecision, type_float2, gradients_v, uint_vector_temp_);
            }
            // Linear filtering blends the layers with their centers around the coordinate, without
            // its rounding offset.
            spv::Id layer_coordinate = coordinates[2];
            if (!vol_filter_always_point) {
              spv::Id layer_coordinate_linear = builder_->CreateNoContractionBinOp(
                  spv::OpFAdd, type_float, layer_coordinate,
                  builder_->makeFloatConstant(
                      coordinate_snap ? -0.5f : -0.5f - kTextureCoordinateRoundingOffset));
              layer_coordinate =
                  vol_filter_always_linear
                      ? layer_coordinate_linear
                      : builder_->createTriOp(spv::OpSelect, type_float, vol_filter_is_linear,
                                              layer_coordinate_linear, layer_coordinate);
            }
            // With the fraction exact, and without infinities and NaN.
            layer_coordinate = builder_->CreateTriBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, layer_coordinate,
                builder_->makeFloatConstant(-static_cast<f32>(1 << 16)),
                builder_->makeFloatConstant(static_cast<f32>(1 << 16)));
            spv::Id layer_0 = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                               GLSLstd450Floor, layer_coordinate);
            auto load_fetch_constant_word = [&](u32 word_offset) {
              id_vector_temp_.clear();
              id_vector_temp_.push_back(const_int_0_);
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(int((fetch_constant_word_0_index + word_offset) >> 2)));
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(int((fetch_constant_word_0_index + word_offset) & 3)));
              return builder_->createLoad(
                  builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                              id_vector_temp_),
                  spv::NoPrecision);
            };
            // The clamp mode of Z in bits 16:18 of word 0. The host clamps to the edge.
            spv::Id layer_clamp_mode = extract(load_fetch_constant_word(0), 16, 3);
            spv::Id layer_clamp_z_uses_border = builder_->createBinOp(
                spv::OpUGreaterThanEqual, type_bool, layer_clamp_mode,
                builder_->makeUintConstant(std::to_underlying(xenos::ClampMode::kClampToBorder)));
            spv::Id layer_count = size[2];
            auto address_layer = [&](spv::Id layer) {
              auto is_mode = [&](xenos::ClampMode mode) {
                return builder_->createBinOp(spv::OpIEqual, type_bool, layer_clamp_mode,
                                             builder_->makeUintConstant(std::to_underlying(mode)));
              };
              auto modulo = [&](spv::Id divisor) {
                return builder_->CreateNoContractionBinOp(
                    spv::OpFSub, type_float, layer,
                    builder_->CreateNoContractionBinOp(
                        spv::OpFMul, type_float, divisor,
                        builder_->CreateUnaryBuiltinCall(
                            type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                            builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, layer,
                                                               divisor))));
              };
              spv::Id const_float_minus_1 = builder_->makeFloatConstant(-1.0f);
              spv::Id layer_count_2 = builder_->CreateNoContractionBinOp(
                  spv::OpFMul, type_float, layer_count, builder_->makeFloatConstant(2.0f));
              spv::Id mirrored = modulo(layer_count_2);
              mirrored = builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NMin, mirrored,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFSub, type_float,
                      builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, layer_count_2,
                                                         const_float_minus_1),
                      mirrored));
              // The odd modes after the mirrored repeat mirror once.
              spv::Id mirrored_once = builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NMax, layer,
                  builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, const_float_minus_1,
                                                     layer));
              spv::Id addressed = builder_->createTriOp(
                  spv::OpSelect, type_float,
                  builder_->createBinOp(
                      spv::OpINotEqual, type_bool,
                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, layer_clamp_mode,
                                            builder_->makeUintConstant(1)),
                      const_uint_0_),
                  mirrored_once, layer);
              addressed = builder_->createTriOp(spv::OpSelect, type_float,
                                                is_mode(xenos::ClampMode::kMirroredRepeat),
                                                mirrored, addressed);
              return builder_->createTriOp(spv::OpSelect, type_float,
                                           is_mode(xenos::ClampMode::kRepeat), modulo(layer_count),
                                           addressed);
            };
            spv::Id layer_0_coordinate = address_layer(layer_0);
            spv::Id layer_fetch_constant_word_5 = load_fetch_constant_word(5);
            spv::Id layer_border_color_index = builder_->createTriOp(
                spv::OpBitFieldUExtract, type_uint, layer_fetch_constant_word_5, const_uint_0_,
                builder_->makeUintConstant(2));
            // ForceBCWToMax makes W white.
            spv::Id layer_border_w_is_max = builder_->createBinOp(
                spv::OpINotEqual, type_bool,
                builder_->createBinOp(spv::OpBitwiseAnd, type_uint, layer_fetch_constant_word_5,
                                      builder_->makeUintConstant(UINT32_C(1) << 2)),
                const_uint_0_);
            spv::Id layer_border_is_white = builder_->createBinOp(
                spv::OpIEqual, type_bool, layer_border_color_index, builder_->makeUintConstant(1));
            spv::Id layer_border_is_ycbcr_0 = builder_->createBinOp(
                spv::OpIEqual, type_bool, layer_border_color_index, builder_->makeUintConstant(2));
            spv::Id layer_border_is_ycbcr_1 = builder_->createBinOp(
                spv::OpIEqual, type_bool, layer_border_color_index, builder_->makeUintConstant(3));
            spv::Id const_float_half = builder_->makeFloatConstant(0.5f);
            spv::Id const_float_one = builder_->makeFloatConstant(1.0f);
            spv::Id const_float_zero = builder_->makeFloatConstant(0.0f);
            id_vector_temp_.clear();
            id_vector_temp_.push_back(builder_->createTriOp(
                spv::OpSelect, type_float, layer_border_is_white, const_float_one,
                builder_->createTriOp(spv::OpSelect, type_float, layer_border_is_ycbcr_0,
                                      const_float_half, const_float_zero)));
            id_vector_temp_.push_back(builder_->createTriOp(
                spv::OpSelect, type_float, layer_border_is_white, const_float_one,
                builder_->createTriOp(spv::OpSelect, type_float, layer_border_is_ycbcr_1,
                                      const_float_half, const_float_zero)));
            id_vector_temp_.push_back(builder_->createTriOp(
                spv::OpSelect, type_float, layer_border_is_white, const_float_one,
                builder_->createTriOp(
                    spv::OpSelect, type_float,
                    builder_->createBinOp(spv::OpLogicalOr, type_bool, layer_border_is_ycbcr_0,
                                          layer_border_is_ycbcr_1),
                    const_float_half, const_float_zero)));
            id_vector_temp_.push_back(builder_->createTriOp(
                spv::OpSelect, type_float,
                builder_->createBinOp(spv::OpLogicalOr, type_bool, layer_border_is_white,
                                      layer_border_w_is_max),
                const_float_one, const_float_zero));
            spv::Id layer_border_color =
                builder_->createCompositeConstruct(type_float4, id_vector_temp_);
            auto apply_layer_border = [&](spv::Id layer_index, spv::Id sample_result) {
              spv::Id layer_is_outside =
                  builder_->createBinOp(spv::OpLogicalOr, type_bool,
                                        builder_->createBinOp(spv::OpFOrdLessThan, type_bool,
                                                              layer_index, const_float_zero),
                                        builder_->createBinOp(spv::OpFOrdGreaterThanEqual,
                                                              type_bool, layer_index, layer_count));
              return builder_->createTriOp(
                  spv::OpSelect, type_float4,
                  builder_->smearScalar(
                      spv::NoPrecision,
                      builder_->createBinOp(spv::OpLogicalAnd, type_bool, layer_clamp_z_uses_border,
                                            layer_is_outside),
                      type_bool4),
                  layer_border_color, sample_result);
            };
            id_vector_temp_.clear();
            id_vector_temp_.push_back(coordinates[0]);
            id_vector_temp_.push_back(coordinates[1]);
            id_vector_temp_.push_back(layer_0_coordinate);
            texture_parameters.coords =
                builder_->createCompositeConstruct(type_float3, id_vector_temp_);
            SampleTexture(texture_parameters, image_operands_mask, image_2d_array_unsigned,
                          image_2d_array_signed, sampler, is_any_unsigned, is_any_signed,
                          sample_result_unsigned_stacked, sample_result_signed_stacked);
            sample_result_unsigned_stacked =
                apply_layer_border(layer_0_coordinate, sample_result_unsigned_stacked);
            sample_result_signed_stacked =
                apply_layer_border(layer_0_coordinate, sample_result_signed_stacked);
            if (!vol_filter_always_point) {
              spv::Block& block_z_head = *builder_->getBuildPoint();
              spv::Block& block_z_linear =
                  (vol_filter_is_linear != spv::NoResult) ? builder_->makeNewBlock() : block_z_head;
              spv::Block& block_z_merge =
                  (vol_filter_is_linear != spv::NoResult) ? builder_->makeNewBlock() : block_z_head;
              if (vol_filter_is_linear != spv::NoResult) {
                builder_->createSelectionMerge(&block_z_merge,
                                               spv::SelectionControlDontFlattenMask);
                builder_->createConditionalBranch(vol_filter_is_linear, &block_z_linear,
                                                  &block_z_merge);
                builder_->setBuildPoint(&block_z_linear);
              }
              spv::Id layer_1_coordinate = address_layer(builder_->CreateNoContractionBinOp(
                  spv::OpFAdd, type_float, layer_0, const_float_1));
              id_vector_temp_.clear();
              id_vector_temp_.push_back(coordinates[0]);
              id_vector_temp_.push_back(coordinates[1]);
              id_vector_temp_.push_back(layer_1_coordinate);
              texture_parameters.coords =
                  builder_->createCompositeConstruct(type_float3, id_vector_temp_);
              spv::Id layer_lerp_factor = builder_->CreateNoContractionBinOp(
                  spv::OpFSub, type_float, layer_coordinate, layer_0);
              spv::Id sample_result_unsigned_stacked_filtered;
              spv::Id sample_result_signed_stacked_filtered;
              SampleTexture(texture_parameters, image_operands_mask, image_2d_array_unsigned,
                            image_2d_array_signed, sampler, is_any_unsigned, is_any_signed,
                            sample_result_unsigned_stacked_filtered,
                            sample_result_signed_stacked_filtered);
              for (u32 i = 0; i < 2; ++i) {
                spv::Id& filtered_ref = i ? sample_result_signed_stacked_filtered
                                          : sample_result_unsigned_stacked_filtered;
                spv::Id first = i ? sample_result_signed_stacked : sample_result_unsigned_stacked;
                spv::Id second = apply_layer_border(layer_1_coordinate, filtered_ref);
                filtered_ref = builder_->CreateNoContractionBinOp(
                    spv::OpFAdd, type_float4, first,
                    builder_->CreateNoContractionBinOp(
                        spv::OpVectorTimesScalar, type_float4,
                        builder_->CreateNoContractionBinOp(spv::OpFSub, type_float4, second, first),
                        layer_lerp_factor));
              }
              if (vol_filter_is_linear != spv::NoResult) {
                // Take the build point after the SampleTexture call for the phi.
                spv::Block& block_z_linear_end = *builder_->getBuildPoint();
                builder_->createBranch(&block_z_merge);
                builder_->setBuildPoint(&block_z_merge);
                {
                  std::unique_ptr<spv::Instruction> filter_phi_op =
                      std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float4,
                                                         spv::OpPhi);
                  filter_phi_op->addIdOperand(sample_result_unsigned_stacked_filtered);
                  filter_phi_op->addIdOperand(block_z_linear_end.getId());
                  filter_phi_op->addIdOperand(sample_result_unsigned_stacked);
                  filter_phi_op->addIdOperand(block_z_head.getId());
                  sample_result_unsigned_stacked = filter_phi_op->getResultId();
                  builder_->getBuildPoint()->addInstruction(std::move(filter_phi_op));
                }
                {
                  std::unique_ptr<spv::Instruction> filter_phi_op =
                      std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float4,
                                                         spv::OpPhi);
                  filter_phi_op->addIdOperand(sample_result_signed_stacked_filtered);
                  filter_phi_op->addIdOperand(block_z_linear_end.getId());
                  filter_phi_op->addIdOperand(sample_result_signed_stacked);
                  filter_phi_op->addIdOperand(block_z_head.getId());
                  sample_result_signed_stacked = filter_phi_op->getResultId();
                  builder_->getBuildPoint()->addInstruction(std::move(filter_phi_op));
                }
              } else {
                sample_result_unsigned_stacked = sample_result_unsigned_stacked_filtered;
                sample_result_signed_stacked = sample_result_signed_stacked_filtered;
              }
            }
          }
          if_data_is_3d.MakeEndIf();

          sample_result_unsigned = if_data_is_3d.CreateMergePhi(sample_result_unsigned_3d,
                                                                sample_result_unsigned_stacked);
          sample_result_signed =
              if_data_is_3d.CreateMergePhi(sample_result_signed_3d, sample_result_signed_stacked);
        } else if (register_gradient_aniso) {
          // The console's taps along the major axis with explicit LOD, as
          // GetRegisterGradientAnisoTaps in gpu/xenos/texture_register_gradient_aniso.h.
          REX_ASSERT(size[0] != spv::NoResult && size[1] != spv::NoResult);
          // Disabled and 1:1 take one tap, up to 16:1.
          spv::Id max_tap_count, max_tap_count_log2;
          if (instr.attributes.aniso_filter == xenos::AnisoFilter::kUseFetchConst) {
            spv::Id max_tap_count_log2_uint = builder_->createBinOp(
                spv::OpISub, type_uint,
                builder_->CreateTriBuiltinCall(
                    type_uint, ext_inst_glsl_std_450_, GLSLstd450UClamp,
                    builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_3,
                                          builder_->makeUintConstant(25),
                                          builder_->makeUintConstant(3)),
                    builder_->makeUintConstant(std::to_underlying(xenos::AnisoFilter::kMax11)),
                    builder_->makeUintConstant(std::to_underlying(xenos::AnisoFilter::kMax161))),
                builder_->makeUintConstant(1));
            max_tap_count = builder_->createUnaryOp(
                spv::OpConvertUToF, type_float,
                builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                      builder_->makeUintConstant(1), max_tap_count_log2_uint));
            max_tap_count_log2 =
                builder_->createUnaryOp(spv::OpConvertUToF, type_float, max_tap_count_log2_uint);
          } else {
            u32 max_tap_count_log2_value =
                std::clamp(std::to_underlying(instr.attributes.aniso_filter),
                           std::to_underlying(xenos::AnisoFilter::kMax11),
                           std::to_underlying(xenos::AnisoFilter::kMax161)) -
                1;
            max_tap_count = builder_->makeFloatConstant(
                static_cast<f32>(UINT32_C(1) << max_tap_count_log2_value));
            max_tap_count_log2 =
                builder_->makeFloatConstant(static_cast<f32>(max_tap_count_log2_value));
          }
          spv::Id length_min = builder_->makeFloatConstant(kRegisterGradientAnisoLengthMin);
          // The major axis is the longer gradient in texels, the minor one the height of their
          // parallelogram over it.
          spv::Id texel_gradients[2][2];
          spv::Id gradient_lengths[2];
          for (u32 i = 0; i < 2; ++i) {
            spv::Id gradient = i ? gradients_v : gradients_h;
            for (u32 j = 0; j < 2; ++j) {
              texel_gradients[i][j] = builder_->CreateNoContractionBinOp(
                  spv::OpFMul, type_float,
                  builder_->createCompositeExtract(gradient, type_float, j), size[j]);
            }
            id_vector_temp_.clear();
            id_vector_temp_.push_back(texel_gradients[i][0]);
            id_vector_temp_.push_back(texel_gradients[i][1]);
            gradient_lengths[i] = builder_->CreateUnaryBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450Length,
                builder_->createCompositeConstruct(type_float2, id_vector_temp_));
          }
          spv::Id h_major = builder_->createBinOp(spv::OpFOrdGreaterThanEqual, type_bool,
                                                  gradient_lengths[0], gradient_lengths[1]);
          spv::Id major_axis[2];
          for (u32 i = 0; i < 2; ++i) {
            major_axis[i] =
                builder_->createTriOp(spv::OpSelect, type_float, h_major,
                                      builder_->createCompositeExtract(gradients_h, type_float, i),
                                      builder_->createCompositeExtract(gradients_v, type_float, i));
          }
          spv::Id major_length = builder_->CreateBinBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450FMax,
              builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                             gradient_lengths[0], length_min),
              gradient_lengths[1]);
          spv::Id minor_length = builder_->CreateBinBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450FMax,
              builder_->CreateNoContractionBinOp(
                  spv::OpFDiv, type_float,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                      builder_->CreateNoContractionBinOp(
                          spv::OpFSub, type_float,
                          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                             texel_gradients[0][0],
                                                             texel_gradients[1][1]),
                          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float,
                                                             texel_gradients[0][1],
                                                             texel_gradients[1][0]))),
                  major_length),
              length_min);
          // log2(major) - log2(anisotropy), at least log2(minor) plus the aniso bias unless that
          // is above log2(major), in 1/64 steps, then the LOD biases.
          id_vector_temp_.clear();
          id_vector_temp_.push_back(const_int_0_);
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int((fetch_constant_word_0_index + 5) >> 2)));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(int((fetch_constant_word_0_index + 5) & 3)));
          spv::Id aniso_bias = builder_->CreateNoContractionBinOp(
              spv::OpFMul, type_float,
              builder_->createUnaryOp(
                  spv::OpConvertUToF, type_float,
                  builder_->createTriOp(
                      spv::OpBitFieldUExtract, type_uint,
                      builder_->createLoad(
                          builder_->createAccessChain(spv::StorageClassUniform,
                                                      uniform_fetch_constants_, id_vector_temp_),
                          spv::NoPrecision),
                      builder_->makeUintConstant(kRegisterGradientAnisoBiasShift),
                      builder_->makeUintConstant(kRegisterGradientAnisoBiasBits))),
              builder_->makeFloatConstant(kRegisterGradientAnisoBiasScale));
          spv::Id major_log2 = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                                GLSLstd450Log2, major_length);
          spv::Id aniso_lod = builder_->CreateBinBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450FMax,
              builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, major_log2,
                                                 max_tap_count_log2),
              builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450FMin, major_log2,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFAdd, type_float,
                      builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                       GLSLstd450Log2, minor_length),
                      aniso_bias)));
          spv::Id lod_steps = builder_->makeFloatConstant(kRegisterGradientAnisoLODSteps);
          spv::Id tap_lod = builder_->CreateNoContractionBinOp(
              spv::OpFAdd, type_float,
              builder_->CreateNoContractionBinOp(
                  spv::OpFDiv, type_float,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, aniso_lod,
                                                         lod_steps)),
                  lod_steps),
              lod);
          // Rounds a positive float up to a power of two with its bits, at least length_min.
          auto pow2_ceil = [&](spv::Id value) {
            spv::Id bits = builder_->createUnaryOp(
                spv::OpBitcast, type_uint,
                builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                               value, length_min));
            spv::Id mantissa_not_zero =
                builder_->createBinOp(spv::OpINotEqual, type_bool,
                                      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, bits,
                                                            builder_->makeUintConstant(0x007FFFFF)),
                                      const_uint_0_);
            return builder_->createUnaryOp(
                spv::OpBitcast, type_float,
                builder_->createBinOp(
                    spv::OpIAdd, type_uint,
                    builder_->createBinOp(spv::OpBitwiseAnd, type_uint, bits,
                                          builder_->makeUintConstant(0x7F800000)),
                    builder_->createTriOp(spv::OpSelect, type_uint, mantissa_not_zero,
                                          builder_->makeUintConstant(0x00800000), const_uint_0_)));
          };
          // With the aniso walk bit of word 4 for the LOD, mag at most 0 and min above, the axis
          // ratio rounded up to a power of two of taps, at most the anisotropy and the major axis
          // rounded up to a power of two, otherwise one.
          spv::Id walk_tap_count = builder_->CreateTriBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450FClamp,
              builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450FMin,
                  pow2_ceil(builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float,
                                                               major_length, minor_length)),
                  pow2_ceil(major_length)),
              const_float_1, max_tap_count);
          spv::Id walk_enabled = builder_->createBinOp(
              spv::OpINotEqual, type_bool,
              builder_->createTriOp(
                  spv::OpBitFieldUExtract, type_uint, fetch_constant_word_4,
                  builder_->createTriOp(
                      spv::OpSelect, type_uint,
                      builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool, tap_lod,
                                            const_float_0),
                      builder_->makeUintConstant(kRegisterGradientAnisoMinWalkShift),
                      builder_->makeUintConstant(kRegisterGradientAnisoMagWalkShift)),
                  builder_->makeUintConstant(1)),
              const_uint_0_);
          spv::Id tap_count = builder_->createTriOp(spv::OpSelect, type_float, walk_enabled,
                                                    walk_tap_count, const_float_1);
          spv::Id tap_count_rcp =
              builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, const_float_1, tap_count);
          // The taps cover min(major, 2 * (major - minor) rounded up to a power of two).
          spv::Id walk_fraction = builder_->CreateBinBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450FMin,
              builder_->CreateNoContractionBinOp(
                  spv::OpFDiv, type_float,
                  builder_->CreateNoContractionBinOp(
                      spv::OpFMul, type_float, builder_->makeFloatConstant(2.0f),
                      pow2_ceil(builder_->CreateNoContractionBinOp(spv::OpFSub, type_float,
                                                                   major_length, minor_length))),
                  major_length),
              const_float_1);
          spv::Builder::TextureParameters tap_parameters = texture_parameters;
          tap_parameters.gradX = spv::NoResult;
          tap_parameters.gradY = spv::NoResult;
          tap_parameters.lod =
              tri_clamp.active != spv::NoResult ? TextureTriClampLOD(tri_clamp, tap_lod) : tap_lod;

          spv::Id var_tap_sums[2];
          for (u32 i = 0; i < 2; ++i) {
            var_tap_sums[i] = builder_->createVariable(
                spv::NoPrecision, spv::StorageClassFunction, type_float4,
                i ? "xe_var_tfetch_aniso_sum_signed" : "xe_var_tfetch_aniso_sum_unsigned");
            builder_->createStore(const_float4_0, var_tap_sums[i]);
          }
          spv::Id var_tap_index = builder_->createVariable(
              spv::NoPrecision, spv::StorageClassFunction, type_float, "xe_var_tfetch_aniso_tap");
          builder_->createStore(const_float_0, var_tap_index);
          spv::Builder::LoopBlocks& tap_loop = builder_->makeNewLoop();
          builder_->createBranch(&tap_loop.head);
          builder_->setBuildPoint(&tap_loop.head);
          spv::Id tap_index = builder_->createLoad(var_tap_index, spv::NoPrecision);
          spv::Id tap_remaining =
              builder_->createBinOp(spv::OpFOrdLessThan, type_bool, tap_index, tap_count);
          uint_vector_temp_.clear();
          builder_->createLoopMerge(&tap_loop.merge, &tap_loop.continue_target,
                                    spv::LoopControlDontUnrollMask, uint_vector_temp_);
          builder_->createConditionalBranch(tap_remaining, &tap_loop.body, &tap_loop.merge);
          builder_->setBuildPoint(&tap_loop.body);
          {
            // Centered on its share of the covered part.
            spv::Id tap_offset = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float,
                builder_->CreateNoContractionBinOp(
                    spv::OpFSub, type_float,
                    builder_->CreateNoContractionBinOp(
                        spv::OpFMul, type_float,
                        builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, tap_index,
                                                           builder_->makeFloatConstant(0.5f)),
                        tap_count_rcp),
                    builder_->makeFloatConstant(0.5f)),
                walk_fraction);
            id_vector_temp_.clear();
            for (u32 i = 0; i < 2; ++i) {
              id_vector_temp_.push_back(builder_->CreateNoContractionBinOp(
                  spv::OpFAdd, type_float, coordinates[i],
                  builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, major_axis[i],
                                                     tap_offset)));
            }
            id_vector_temp_.push_back(coordinates[2]);
            tap_parameters.coords =
                builder_->createCompositeConstruct(type_float3, id_vector_temp_);
            spv::Id tap_results[2];
            SampleTexture(tap_parameters, spv::ImageOperandsLodMask, image_2d_array_unsigned,
                          image_2d_array_signed, sampler, is_any_unsigned, is_any_signed,
                          tap_results[0], tap_results[1]);
            for (u32 i = 0; i < 2; ++i) {
              builder_->createStore(
                  builder_->CreateNoContractionBinOp(
                      spv::OpFAdd, type_float4,
                      builder_->createLoad(var_tap_sums[i], spv::NoPrecision), tap_results[i]),
                  var_tap_sums[i]);
            }
          }
          builder_->createBranch(&tap_loop.continue_target);
          builder_->setBuildPoint(&tap_loop.continue_target);
          builder_->createStore(
              builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, tap_index, const_float_1),
              var_tap_index);
          builder_->createBranch(&tap_loop.head);
          builder_->closeLoop();
          builder_->setBuildPoint(&tap_loop.merge);
          sample_result_unsigned = builder_->CreateNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4,
              builder_->createLoad(var_tap_sums[0], spv::NoPrecision), tap_count_rcp);
          sample_result_signed = builder_->CreateNoContractionBinOp(
              spv::OpVectorTimesScalar, type_float4,
              builder_->createLoad(var_tap_sums[1], spv::NoPrecision), tap_count_rcp);
        } else {
          if (use_computed_lod) {
            texture_parameters.gradX = gradients_h;
            texture_parameters.gradY = gradients_v;
          }
          id_vector_temp_.clear();
          for (u32 i = 0; i < 3; ++i) {
            id_vector_temp_.push_back(coordinates[i]);
          }
          texture_parameters.coords =
              builder_->createCompositeConstruct(type_float3, id_vector_temp_);
          SampleTexture(texture_parameters, image_operands_mask, image_2d_array_unsigned,
                        image_2d_array_signed, sampler, is_any_unsigned, is_any_signed,
                        sample_result_unsigned, sample_result_signed);
        }

        if (!features_.image_view_format_swizzle) {
          id_vector_temp_.clear();
          id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTextureSwizzles));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(static_cast<int>(fetch_constant_index >> 3)));
          id_vector_temp_.push_back(
              builder_->makeIntConstant(static_cast<int>((fetch_constant_index >> 1) & 3)));
          spv::Id swizzle_word = builder_->createLoad(
              builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
          u32 swizzle_word_offset = 3 * 4 * (fetch_constant_index & 1);
          spv::Id const_float_1 = builder_->makeFloatConstant(1.0f);
          u32 result_remaining_components = used_result_nonzero_components;
          u32 result_component_index;
          while (rex::bit_scan_forward(result_remaining_components, &result_component_index)) {
            result_remaining_components &= ~(UINT32_C(1) << result_component_index);
            u32 swizzle_bit_0_value = UINT32_C(1)
                                      << (swizzle_word_offset + 3 * result_component_index);
            spv::Id swizzle_bit_0 = builder_->createBinOp(
                spv::OpINotEqual, type_bool,
                builder_->createBinOp(spv::OpBitwiseAnd, type_uint, swizzle_word,
                                      builder_->makeUintConstant(swizzle_bit_0_value)),
                const_uint_0_);
            spv::Id swizzle_bit_2 = builder_->createBinOp(
                spv::OpINotEqual, type_bool,
                builder_->createBinOp(spv::OpBitwiseAnd, type_uint, swizzle_word,
                                      builder_->makeUintConstant(swizzle_bit_0_value << 2)),
                const_uint_0_);
            SPIRVBuilder::IfBuilder if_swizzle_constant(
                swizzle_bit_2, spv::SelectionControlDontFlattenMask, *builder_);
            spv::Id swizzle_result_constant;
            {
              swizzle_result_constant = builder_->createTriOp(
                  spv::OpSelect, type_float, swizzle_bit_0, const_float_1, const_float_0);
            }
            if_swizzle_constant.MakeBeginElse();
            spv::Id swizzle_result_component;
            {
              spv::Id swizzle_sample_result = builder_->createTriOp(
                  spv::OpSelect, type_float4,
                  builder_->smearScalar(spv::NoPrecision, result_is_signed[result_component_index],
                                        type_bool4),
                  sample_result_signed, sample_result_unsigned);
              spv::Id swizzle_x_or_y = builder_->createTriOp(
                  spv::OpSelect, type_float, swizzle_bit_0,
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 1),
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 0));
              spv::Id swizzle_z_or_w = builder_->createTriOp(
                  spv::OpSelect, type_float, swizzle_bit_0,
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 3),
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 2));
              spv::Id swizzle_bit_1 = builder_->createBinOp(
                  spv::OpINotEqual, type_bool,
                  builder_->createBinOp(spv::OpBitwiseAnd, type_uint, swizzle_word,
                                        builder_->makeUintConstant(swizzle_bit_0_value << 1)),
                  const_uint_0_);
              swizzle_result_component = builder_->createTriOp(
                  spv::OpSelect, type_float, swizzle_bit_1, swizzle_z_or_w, swizzle_x_or_y);
            }
            if_swizzle_constant.MakeEndIf();
            result[result_component_index] = if_swizzle_constant.CreateMergePhi(
                swizzle_result_constant, swizzle_result_component);
          }
        }

        auto for_each_component = [&](auto&& bias) {
          u32 components = used_result_nonzero_components;
          u32 component;
          while (rex::bit_scan_forward(components, &component)) {
            components &= ~(UINT32_C(1) << component);
            bias(component);
          }
        };
        if (fetch_variant) {
          // Selected, as a branch per fetch would wait for its sample.
          spv::Id is_rounded = builder_->createBinOp(
              spv::OpINotEqual, type_bool,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, conversion_bits,
                                    builder_->makeUintConstant(kTextureConversionFractionBit)),
              const_uint_0_);
          for_each_component([&](u32 component) {
            spv::Id value = features_.image_view_format_swizzle
                                ? builder_->createCompositeExtract(sample_result_unsigned,
                                                                   type_float, component)
                                : result[component];
            if (features_.image_view_format_swizzle && !is_never_signed) {
              value = builder_->createTriOp(
                  spv::OpSelect, type_float, result_is_signed[component],
                  builder_->createCompositeExtract(sample_result_signed, type_float, component),
                  value);
            }
            if (fetch_variant & kTextureFetchPlainGammaBit) {
              value = builder_->createTriOp(
                  spv::OpSelect, type_float,
                  builder_->createBinOp(
                      spv::OpIEqual, type_bool, swizzled_signs[component],
                      builder_->makeUintConstant(std::to_underlying(xenos::TextureSign::kGamma))),
                  ConvertTextureGamma(value, is_point_sampled), value);
            }
            auto steps = [&](f32 unsigned_steps, f32 signed_steps) {
              spv::Id constant = builder_->makeFloatConstant(unsigned_steps);
              return is_never_signed ? constant
                                     : builder_->createTriOp(
                                           spv::OpSelect, type_float, result_is_signed[component],
                                           builder_->makeFloatConstant(signed_steps), constant);
            };
            spv::Id rounded = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float,
                builder_->CreateUnaryBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
                    builder_->CreateNoContractionBinOp(
                        spv::OpFMul, type_float, value,
                        steps(kTexturePlainSteps, kTexturePlainSignedSteps))),
                steps(1.0f / kTexturePlainSteps, 1.0f / kTexturePlainSignedSteps));
            if (!is_never_signed) {
              rounded =
                  builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                                 rounded, builder_->makeFloatConstant(-1.0f));
            }
            result[component] =
                builder_->createTriOp(spv::OpSelect, type_float, is_rounded, rounded, value);
          });
        } else {
          {
            u32 result_remaining_components = used_result_nonzero_components;
            u32 result_component_index;
            while (rex::bit_scan_forward(result_remaining_components, &result_component_index)) {
              result_remaining_components &= ~(UINT32_C(1) << result_component_index);
              spv::Id sample_result_component_unsigned =
                  features_.image_view_format_swizzle
                      ? builder_->createCompositeExtract(sample_result_unsigned, type_float,
                                                         result_component_index)
                      : result[result_component_index];
              spv::Block& block_sign_head = *builder_->getBuildPoint();
              spv::Block* block_sign_signed =
                  features_.image_view_format_swizzle ? &builder_->makeNewBlock() : nullptr;
              spv::Block& block_sign_unsigned_biased = builder_->makeNewBlock();
              spv::Block& block_sign_gamma_start = builder_->makeNewBlock();
              spv::Block& block_sign_merge = builder_->makeNewBlock();
              builder_->createSelectionMerge(&block_sign_merge,
                                             spv::SelectionControlDontFlattenMask);
              {
                std::unique_ptr<spv::Instruction> sign_switch_op =
                    std::make_unique<spv::Instruction>(spv::OpSwitch);
                sign_switch_op->addIdOperand(swizzled_signs[result_component_index]);
                sign_switch_op->addIdOperand(block_sign_merge.getId());
                if (block_sign_signed) {
                  sign_switch_op->addImmediateOperand(
                      std::to_underlying(xenos::TextureSign::kSigned));
                  sign_switch_op->addIdOperand(block_sign_signed->getId());
                }
                sign_switch_op->addImmediateOperand(
                    std::to_underlying(xenos::TextureSign::kUnsignedBiased));
                sign_switch_op->addIdOperand(block_sign_unsigned_biased.getId());
                sign_switch_op->addImmediateOperand(std::to_underlying(xenos::TextureSign::kGamma));
                sign_switch_op->addIdOperand(block_sign_gamma_start.getId());
                builder_->getBuildPoint()->addInstruction(std::move(sign_switch_op));
              }
              if (block_sign_signed) {
                block_sign_signed->addPredecessor(&block_sign_head);
              }
              block_sign_unsigned_biased.addPredecessor(&block_sign_head);
              block_sign_gamma_start.addPredecessor(&block_sign_head);
              block_sign_merge.addPredecessor(&block_sign_head);
              spv::Id sample_result_component_signed = sample_result_component_unsigned;
              if (block_sign_signed) {
                builder_->setBuildPoint(block_sign_signed);
                sample_result_component_signed = builder_->createCompositeExtract(
                    sample_result_signed, type_float, result_component_index);
                builder_->createBranch(&block_sign_merge);
              }
              builder_->setBuildPoint(&block_sign_unsigned_biased);
              spv::Id sample_result_component_unsigned_biased = DecodeTextureUnsignedBiased(
                  sample_result_component_unsigned, conversion_bits, result_component_index);
              builder_->createBranch(&block_sign_merge);
              builder_->setBuildPoint(&block_sign_gamma_start);
              spv::Id sample_result_component_gamma =
                  ConvertTextureGamma(sample_result_component_unsigned, is_point_sampled);
              builder_->createBranch(&block_sign_merge);
              builder_->setBuildPoint(&block_sign_merge);
              {
                std::unique_ptr<spv::Instruction> sign_phi_op = std::make_unique<spv::Instruction>(
                    builder_->getUniqueId(), type_float, spv::OpPhi);
                if (block_sign_signed) {
                  sign_phi_op->addIdOperand(sample_result_component_signed);
                  sign_phi_op->addIdOperand(block_sign_signed->getId());
                }
                sign_phi_op->addIdOperand(sample_result_component_unsigned_biased);
                sign_phi_op->addIdOperand(block_sign_unsigned_biased.getId());
                sign_phi_op->addIdOperand(sample_result_component_gamma);
                sign_phi_op->addIdOperand(block_sign_gamma_start.getId());
                sign_phi_op->addIdOperand(sample_result_component_unsigned);
                sign_phi_op->addIdOperand(block_sign_head.getId());
                result[result_component_index] = sign_phi_op->getResultId();
                builder_->getBuildPoint()->addInstruction(std::move(sign_phi_op));
              }
            }
          }

          ConvertTextureFixedPoint(conversion_bits, is_point_sampled,
                                   instr.IsPointSamplingPossible(use_computed_lod),
                                   used_result_nonzero_components, result);

          spv::Id exponent_bias =
              builder_->createTriOp(spv::OpBitFieldSExtract, type_int, fetch_constant_word_3_signed,
                                    builder_->makeUintConstant(13), builder_->makeUintConstant(6));
          // The swizzle's constant 1 isn't biased.
          auto unless_constant = [&](u32 component, spv::Id biased) {
            spv::Id swizzle_is_constant = builder_->createBinOp(
                spv::OpINotEqual, type_bool,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, type_int, fetch_constant_word_3_signed,
                    builder_->makeIntConstant(INT32_C(1) << (1 + 3 * component + 2))),
                const_int_0_);
            return builder_->createTriOp(spv::OpSelect, type_float, swizzle_is_constant,
                                         result[component], biased);
          };
          std::array<spv::Id, 4> result_added = {}, result_multiplied = {};
          // Uniform, so branching.
          SPIRVBuilder::IfBuilder if_add_exponent(
              builder_->createBinOp(
                  spv::OpIEqual, type_bool,
                  builder_->createBinOp(
                      spv::OpBitwiseAnd, type_uint, conversion_bits,
                      builder_->makeUintConstant(kTextureConversionAddExponentMask)),
                  builder_->makeUintConstant(kTextureConversionAddExponentBit)),
              spv::SelectionControlDontFlattenMask, *builder_);
          {
            ALUCodeEmitter emitter(*this);
            spv::Id exponent_bias_bits =
                builder_->createUnaryOp(spv::OpBitcast, type_uint, exponent_bias);
            for_each_component([&](u32 component) {
              result_added[component] = unless_constant(
                  component, emitter.FromBits(fetch::EmitTextureExponentBias(
                                 emitter, emitter.Bits(result[component]), exponent_bias_bits)));
            });
          }
          if_add_exponent.MakeBeginElse();
          {
            spv::Id exponent_bias_factor = builder_->CreateBinBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450Ldexp, const_float_1, exponent_bias);
            for_each_component([&](u32 component) {
              result_multiplied[component] = unless_constant(
                  component, builder_->CreateNoContractionBinOp(
                                 spv::OpFMul, type_float, result[component], exponent_bias_factor));
            });
          }
          if_add_exponent.MakeEndIf();
          for_each_component([&](u32 component) {
            result[component] = if_add_exponent.CreateMergePhi(result_added[component],
                                                               result_multiplied[component]);
          });
        }
      }
    }
  }

  spv::Id result_vector;
  if (used_result_component_count > 1) {
    id_vector_temp_.clear();
    u32 result_components_remaining = used_result_components;
    u32 result_component_index;
    while (rex::bit_scan_forward(result_components_remaining, &result_component_index)) {
      result_components_remaining &= ~(UINT32_C(1) << result_component_index);
      id_vector_temp_.push_back(result[result_component_index]);
    }
    result_vector = builder_->createCompositeConstruct(
        type_float_vectors[used_result_component_count - 1], id_vector_temp_);
  } else {
    u32 result_component_index;
    rex::bit_scan_forward(used_result_components, &result_component_index);
    result_vector = result[result_component_index];
  }
  StoreTextureFetchResult(instr, result_vector, run_for_subgroup);
}

size_t SPIRVShaderTranslator::FindOrAddTextureBinding(u32 fetch_constant,
                                                      xenos::FetchOpDimension dimension,
                                                      bool is_signed) {
  if (dimension == xenos::FetchOpDimension::k1D) {
    dimension = xenos::FetchOpDimension::k2D;
  }
  for (size_t i = 0; i < texture_bindings_.size(); ++i) {
    const TextureBinding& texture_binding = texture_bindings_[i];
    if (texture_binding.fetch_constant == fetch_constant &&
        texture_binding.dimension == dimension && texture_binding.is_signed == is_signed) {
      return i;
    }
  }
  size_t new_texture_binding_index = texture_bindings_.size();
  TextureBinding& new_texture_binding = texture_bindings_.emplace_back();
  new_texture_binding.fetch_constant = fetch_constant;
  new_texture_binding.dimension = dimension;
  new_texture_binding.is_signed = is_signed;
  spv::Dim type_dimension;
  bool is_array;
  const char* dimension_name;
  switch (dimension) {
    case xenos::FetchOpDimension::k3DOrStacked:
      type_dimension = spv::Dim3D;
      is_array = false;
      dimension_name = "3d";
      break;
    case xenos::FetchOpDimension::kCube:
      // A layer per face, as the console doesn't filter across the edges.
      type_dimension = spv::Dim2D;
      is_array = true;
      dimension_name = "cube";
      break;
    default:
      type_dimension = spv::Dim2D;
      is_array = true;
      dimension_name = "2d";
  }
  new_texture_binding.variable = builder_->createVariable(
      spv::NoPrecision, spv::StorageClassUniformConstant,
      builder_->makeImageType(type_float, type_dimension, false, is_array, false, 1,
                              spv::ImageFormatUnknown),
      std::format("xe_texture{}_{}_{}", fetch_constant, dimension_name, is_signed ? 's' : 'u')
          .c_str());
  builder_->addDecoration(
      new_texture_binding.variable, spv::DecorationDescriptorSet,
      int(IsVertexShader() ? kDescriptorSetTexturesVertex : kDescriptorSetTexturesPixel));
  builder_->addDecoration(new_texture_binding.variable, spv::DecorationBinding,
                          int(new_texture_binding_index));
  if (features_.spirv_version >= spv::Spv_1_4) {
    main_interface_.push_back(new_texture_binding.variable);
  }
  return new_texture_binding_index;
}

size_t SPIRVShaderTranslator::FindOrAddSamplerBinding(u32 fetch_constant,
                                                      xenos::TextureFilter mag_filter,
                                                      xenos::TextureFilter min_filter,
                                                      xenos::TextureFilter mip_filter,
                                                      xenos::AnisoFilter aniso_filter) {
  if (aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    aniso_filter = std::min(aniso_filter, xenos::AnisoFilter::kMax161);
  }
  for (size_t i = 0; i < sampler_bindings_.size(); ++i) {
    const SamplerBinding& sampler_binding = sampler_bindings_[i];
    if (sampler_binding.fetch_constant == fetch_constant &&
        sampler_binding.mag_filter == mag_filter && sampler_binding.min_filter == min_filter &&
        sampler_binding.mip_filter == mip_filter && sampler_binding.aniso_filter == aniso_filter) {
      return i;
    }
  }
  size_t new_sampler_binding_index = sampler_bindings_.size();
  SamplerBinding& new_sampler_binding = sampler_bindings_.emplace_back();
  new_sampler_binding.fetch_constant = fetch_constant;
  new_sampler_binding.mag_filter = mag_filter;
  new_sampler_binding.min_filter = min_filter;
  new_sampler_binding.mip_filter = mip_filter;
  new_sampler_binding.aniso_filter = aniso_filter;
  std::ostringstream name;
  static const char kFilterSuffixes[] = {'p', 'l', 'b', 'f'};
  name << "xe_sampler" << fetch_constant << '_' << kFilterSuffixes[static_cast<u32>(mag_filter)]
       << kFilterSuffixes[static_cast<u32>(min_filter)]
       << kFilterSuffixes[static_cast<u32>(mip_filter)];
  if (aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    if (aniso_filter == xenos::AnisoFilter::kDisabled) {
      name << "_a0";
    } else {
      name << "_a" << (UINT32_C(1) << (static_cast<u32>(aniso_filter) - 1));
    }
  }
  new_sampler_binding.variable =
      builder_->createVariable(spv::NoPrecision, spv::StorageClassUniformConstant,
                               builder_->makeSamplerType(), name.str().c_str());
  builder_->addDecoration(
      new_sampler_binding.variable, spv::DecorationDescriptorSet,
      int(IsVertexShader() ? kDescriptorSetTexturesVertex : kDescriptorSetTexturesPixel));
  if (features_.spirv_version >= spv::Spv_1_4) {
    main_interface_.push_back(new_sampler_binding.variable);
  }
  return new_sampler_binding_index;
}

void SPIRVShaderTranslator::SampleTexture(spv::Builder::TextureParameters& texture_parameters,
                                          spv::ImageOperandsMask image_operands_mask,
                                          spv::Id image_unsigned, spv::Id image_signed,
                                          spv::Id sampler, spv::Id is_any_unsigned,
                                          spv::Id is_any_signed, spv::Id& result_unsigned_out,
                                          spv::Id& result_signed_out) {
  auto sample = [&](spv::Id image) {
    // OpSampledImage must be in the same block as its use.
    texture_parameters.sampler = builder_->createBinOp(
        spv::OpSampledImage, builder_->makeSampledImageType(builder_->getTypeId(image)), image,
        sampler);
    return builder_->createTextureCall(spv::NoPrecision, type_float4, false, false, false, false,
                                       false, texture_parameters, image_operands_mask);
  };
  if (is_any_signed == spv::NoResult) {
    result_unsigned_out = sample(image_unsigned);
    result_signed_out = const_float4_0;
    return;
  }
  for (u32 i = 0; i < 2; ++i) {
    SPIRVBuilder::IfBuilder sign_if(i ? is_any_signed : is_any_unsigned,
                                    spv::SelectionControlDontFlattenMask, *builder_);
    spv::Id sign_result = sample(i ? image_signed : image_unsigned);
    sign_if.MakeEndIf();
    (i ? result_signed_out : result_unsigned_out) =
        sign_if.CreateMergePhi(sign_result, const_float4_0);
  }
}

spv::Id SPIRVShaderTranslator::QueryTextureLOD(spv::Builder::TextureParameters& texture_parameters,
                                               spv::Id image_unsigned, spv::Id image_signed,
                                               spv::Id sampler, spv::Id is_all_signed) {
  // OpSampledImage must be in the same block as its use.
  SPIRVBuilder::IfBuilder if_signed(is_all_signed, spv::SelectionControlDontFlattenMask, *builder_);
  spv::Id lod_signed;
  {
    texture_parameters.sampler = builder_->createBinOp(
        spv::OpSampledImage, builder_->makeSampledImageType(builder_->getTypeId(image_signed)),
        image_signed, sampler);
    lod_signed = builder_->createCompositeExtract(
        builder_->createTextureQueryCall(spv::OpImageQueryLod, texture_parameters, false),
        type_float, 1);
  }
  if_signed.MakeBeginElse();
  spv::Id lod_unsigned;
  {
    texture_parameters.sampler = builder_->createBinOp(
        spv::OpSampledImage, builder_->makeSampledImageType(builder_->getTypeId(image_unsigned)),
        image_unsigned, sampler);
    lod_unsigned = builder_->createCompositeExtract(
        builder_->createTextureQueryCall(spv::OpImageQueryLod, texture_parameters, false),
        type_float, 1);
  }
  if_signed.MakeEndIf();
  return if_signed.CreateMergePhi(lod_signed, lod_unsigned);
}

SPIRVShaderTranslator::CubeFace SPIRVShaderTranslator::GetCubeFace(
    const spv::Id (&coordinates)[3]) {
  // +X, -X, +Y, -Y, +Z, -Z.
  spv::Id face = builder_->createUnaryOp(spv::OpConvertFToU, type_uint, coordinates[2]);
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id is_negative = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, face, const_uint_1), const_uint_0_);
  spv::Id axis = builder_->createBinOp(spv::OpShiftRightLogical, type_uint, face, const_uint_1);
  spv::Id is_x = builder_->smearScalar(
      spv::NoPrecision, builder_->createBinOp(spv::OpIEqual, type_bool, axis, const_uint_0_),
      type_bool3);
  spv::Id is_y = builder_->smearScalar(
      spv::NoPrecision, builder_->createBinOp(spv::OpIEqual, type_bool, axis, const_uint_1),
      type_bool3);
  spv::Id sign =
      builder_->createTriOp(spv::OpSelect, type_float, is_negative,
                            builder_->makeFloatConstant(-1.0f), builder_->makeFloatConstant(1.0f));
  auto vector = [&](f32 x, f32 y, f32 z) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeFloatConstant(x));
    id_vector_temp_.push_back(builder_->makeFloatConstant(y));
    id_vector_temp_.push_back(builder_->makeFloatConstant(z));
    return builder_->makeCompositeConstant(type_float3, id_vector_temp_);
  };
  auto signed_vector = [&](f32 x, f32 y, f32 z) {
    return builder_->CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                              vector(x, y, z), sign);
  };
  auto by_axis = [&](spv::Id x, spv::Id y, spv::Id z) {
    return builder_->createTriOp(spv::OpSelect, type_float3, is_x, x,
                                 builder_->createTriOp(spv::OpSelect, type_float3, is_y, y, z));
  };
  auto from_unit = [&](spv::Id coordinate) {
    return builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float,
        builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, coordinate,
                                           builder_->makeFloatConstant(2.0f)),
        builder_->makeFloatConstant(-1.0f));
  };
  CubeFace cube_face;
  cube_face.s_axis = by_axis(signed_vector(0.0f, 0.0f, -1.0f), vector(1.0f, 0.0f, 0.0f),
                             signed_vector(1.0f, 0.0f, 0.0f));
  cube_face.t_axis = by_axis(vector(0.0f, -1.0f, 0.0f), signed_vector(0.0f, 0.0f, 1.0f),
                             vector(0.0f, -1.0f, 0.0f));
  cube_face.major_axis = by_axis(signed_vector(1.0f, 0.0f, 0.0f), signed_vector(0.0f, 1.0f, 0.0f),
                                 signed_vector(0.0f, 0.0f, 1.0f));
  cube_face.s = from_unit(coordinates[0]);
  cube_face.t = from_unit(coordinates[1]);
  cube_face.direction = builder_->CreateNoContractionBinOp(
      spv::OpFAdd, type_float3, cube_face.major_axis,
      builder_->CreateNoContractionBinOp(
          spv::OpFAdd, type_float3,
          builder_->CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                             cube_face.s_axis, cube_face.s),
          builder_->CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                             cube_face.t_axis, cube_face.t)));
  return cube_face;
}

spv::Id SPIRVShaderTranslator::GetCubeFaceGradient(const CubeFace& face,
                                                   spv::Id direction_gradient) {
  // The derivative of the direction over its major axis, of coordinates spanning 2.
  auto along = [&](spv::Id axis) {
    return builder_->CreateNoContractionBinOp(spv::OpDot, type_float, direction_gradient, axis);
  };
  spv::Id major = along(face.major_axis);
  auto component = [&](spv::Id axis, spv::Id coordinate) {
    return builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float,
        builder_->CreateNoContractionBinOp(
            spv::OpFSub, type_float, along(axis),
            builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, coordinate, major)),
        builder_->makeFloatConstant(0.5f));
  };
  spv::Id s = component(face.s_axis, face.s);
  spv::Id t = component(face.t_axis, face.t);
  id_vector_temp_.clear();
  id_vector_temp_.push_back(s);
  id_vector_temp_.push_back(t);
  return builder_->createCompositeConstruct(type_float2, id_vector_temp_);
}

spv::Id SPIRVShaderTranslator::GetIsotropicLOD(spv::Id type_gradient, spv::Id gradient_h,
                                               spv::Id gradient_v, spv::Id texel_scale) {
  auto length_squared = [&](spv::Id gradient) {
    spv::Id texels =
        builder_->CreateNoContractionBinOp(spv::OpFMul, type_gradient, gradient, texel_scale);
    return builder_->CreateNoContractionBinOp(spv::OpDot, type_float, texels, texels);
  };
  spv::Id length_squared_h = length_squared(gradient_h);
  spv::Id length_squared_v = length_squared(gradient_v);
  return builder_->CreateNoContractionBinOp(
      spv::OpFMul, type_float,
      builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450Log2,
          builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                                         length_squared_h, length_squared_v)),
      builder_->makeFloatConstant(0.5f));
}

spv::Id SPIRVShaderTranslator::QueryTextureFetchLOD(
    xenos::FetchOpDimension dimension, const spv::Id (&coordinates)[3],
    spv::Id image_2d_array_unsigned, spv::Id image_2d_array_signed, spv::Id image_3d_unsigned,
    spv::Id image_3d_signed, spv::Id sampler, spv::Id data_is_3d, spv::Id is_all_signed) {
  spv::Builder::TextureParameters texture_parameters = {};
  // OpSampledImage must be in the same block as its use.
  if (dimension == xenos::FetchOpDimension::k3DOrStacked) {
    REX_ASSERT(data_is_3d != spv::NoResult);
    SPIRVBuilder::IfBuilder if_data_is_3d(data_is_3d, spv::SelectionControlDontFlattenMask,
                                          *builder_);
    spv::Id lod_3d;
    {
      id_vector_temp_.clear();
      for (u32 i = 0; i < 3; ++i) {
        id_vector_temp_.push_back(coordinates[i]);
      }
      texture_parameters.coords = builder_->createCompositeConstruct(type_float3, id_vector_temp_);
      lod_3d = QueryTextureLOD(texture_parameters, image_3d_unsigned, image_3d_signed, sampler,
                               is_all_signed);
    }
    if_data_is_3d.MakeBeginElse();
    spv::Id lod_stacked;
    {
      id_vector_temp_.clear();
      for (u32 i = 0; i < 2; ++i) {
        id_vector_temp_.push_back(coordinates[i]);
      }
      texture_parameters.coords = builder_->createCompositeConstruct(type_float2, id_vector_temp_);
      lod_stacked = QueryTextureLOD(texture_parameters, image_2d_array_unsigned,
                                    image_2d_array_signed, sampler, is_all_signed);
    }
    if_data_is_3d.MakeEndIf();
    return if_data_is_3d.CreateMergePhi(lod_3d, lod_stacked);
  }
  REX_ASSERT(dimension != xenos::FetchOpDimension::kCube);
  id_vector_temp_.clear();
  for (u32 i = 0; i < 2; ++i) {
    id_vector_temp_.push_back(coordinates[i]);
  }
  texture_parameters.coords = builder_->createCompositeConstruct(type_float2, id_vector_temp_);
  return QueryTextureLOD(texture_parameters, image_2d_array_unsigned, image_2d_array_signed,
                         sampler, is_all_signed);
}

spv::Id SPIRVShaderTranslator::DecodeTextureUnsignedBiased(spv::Id value, spv::Id conversion_bits,
                                                           u32 component) {
  spv::Id const_float_1 = builder_->makeFloatConstant(1.0f);
  spv::Id const_float_2 = builder_->makeFloatConstant(2.0f);
  spv::Id width_minus_1 =
      builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, conversion_bits,
                            builder_->makeUintConstant(kTextureConversionFieldBits * component),
                            builder_->makeUintConstant(kTextureConversionFieldBits));
  spv::Id half =
      builder_->createUnaryOp(spv::OpConvertUToF, type_float,
                              builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                                    builder_->makeUintConstant(1), width_minus_1));
  spv::Id stored = builder_->CreateNoContractionBinOp(
      spv::OpFMul, type_float, value,
      builder_->CreateNoContractionBinOp(
          spv::OpFSub, type_float,
          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, half, const_float_2),
          const_float_1));
  spv::Id biased = builder_->CreateNoContractionBinOp(
      spv::OpFDiv, type_float,
      builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, stored, half),
      builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, half, const_float_1));
  // 1 bit.
  spv::Id biased_bit = builder_->CreateNoContractionBinOp(
      spv::OpFSub, type_float,
      builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, value, const_float_2),
      const_float_1);
  return builder_->createTriOp(
      spv::OpSelect, type_float,
      builder_->createBinOp(spv::OpINotEqual, type_bool, width_minus_1, const_uint_0_), biased,
      biased_bit);
}

spv::Id SPIRVShaderTranslator::ConvertTextureGamma(spv::Id value, spv::Id is_point_sampled) {
  spv::Id stored = builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, value,
                                                      builder_->makeFloatConstant(255.0f));
  spv::Id piece = builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, stored,
                                                     builder_->makeFloatConstant(1.0f / 256.0f));
  auto is_from = [&](f32 start) {
    return builder_->createBinOp(spv::OpFOrdGreaterThanEqual, type_bool, piece,
                                 builder_->makeFloatConstant(start));
  };
  auto select = [&](spv::Id condition, spv::Id if_true, spv::Id if_false) {
    return builder_->createTriOp(spv::OpSelect, type_float, condition, if_true, if_false);
  };
  spv::Id is_from_64 = is_from(64.0f), is_from_96 = is_from(96.0f), is_from_192 = is_from(192.0f);
  spv::Id scale = select(
      is_from_96,
      select(is_from_192, builder_->makeFloatConstant(2.0f), builder_->makeFloatConstant(1.0f)),
      select(is_from_64, builder_->makeFloatConstant(0.5f), builder_->makeFloatConstant(0.25f)));
  spv::Id offset = select(
      is_from_96,
      select(is_from_192, builder_->makeFloatConstant(-255.0f),
             builder_->makeFloatConstant(-64.0f)),
      select(is_from_64, builder_->makeFloatConstant(-16.0f), builder_->makeFloatConstant(0.0f)));
  spv::Id linear = builder_->CreateNoContractionBinOp(
      spv::OpFAdd, type_float,
      builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, stored, scale), offset);
  linear = select(
      is_point_sampled,
      builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
          builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, linear,
                                             builder_->makeFloatConstant(0.5f + 1.0f / 256.0f))),
      linear);
  return builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float, linear,
                                            builder_->makeFloatConstant(255.0f));
}

void SPIRVShaderTranslator::ConvertTextureFixedPoint(spv::Id conversion_bits,
                                                     spv::Id is_point_sampled,
                                                     bool point_sampling_possible,
                                                     u32 result_components, spv::Id (&result)[4]) {
  id_vector_temp_.clear();
  id_vector_temp_.insert(id_vector_temp_.cend(), result, result + 4);
  spv::Id unconverted = builder_->createCompositeConstruct(type_float4, id_vector_temp_);
  auto has_bits = [&](u32 mask) {
    return builder_->createBinOp(
        spv::OpINotEqual, type_bool,
        builder_->createBinOp(spv::OpBitwiseAnd, type_uint, conversion_bits,
                              builder_->makeUintConstant(mask)),
        const_uint_0_);
  };
  auto smear_uint = [&](u32 value) {
    return builder_->smearScalar(spv::NoPrecision, builder_->makeUintConstant(value), type_uint4);
  };
  auto smear_float = [&](f32 value) {
    return builder_->smearScalar(spv::NoPrecision, builder_->makeFloatConstant(value), type_float4);
  };
  auto shift_left = [&](spv::Id value, u32 shift) {
    return builder_->createBinOp(spv::OpShiftLeftLogical, type_uint4, value, smear_uint(shift));
  };
  auto bitcast_float = [&](spv::Id value) {
    return builder_->createUnaryOp(spv::OpBitcast, type_float4, value);
  };
  auto round_even = [&](spv::Id value) {
    return builder_->CreateUnaryBuiltinCall(type_float4, ext_inst_glsl_std_450_,
                                            GLSLstd450RoundEven, value);
  };
  // Uniform, so branching.
  SPIRVBuilder::IfBuilder if_fixed(has_bits(kTextureConversionPointSampledBit - 1),
                                   spv::SelectionControlDontFlattenMask, *builder_);
  spv::Id converted;
  {
    id_vector_temp_.clear();
    for (u32 i = 0; i < 4; ++i) {
      id_vector_temp_.push_back(builder_->makeUintConstant(i * kTextureConversionFieldBits));
    }
    spv::Id fields = builder_->createBinOp(
        spv::OpBitwiseAnd, type_uint4,
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint4,
                              builder_->smearScalar(spv::NoPrecision, conversion_bits, type_uint4),
                              builder_->makeCompositeConstant(type_uint4, id_vector_temp_)),
        smear_uint(kTextureConversionFieldMask));
    // The bits of 1, for powers of 2 by adding to the exponent.
    spv::Id const_uint4_bits_1 = smear_uint(0x3F800000);
    SPIRVBuilder::IfBuilder if_fraction(has_bits(kTextureConversionFractionBit),
                                        spv::SelectionControlDontFlattenMask, *builder_);
    spv::Id fraction;
    {
      // As ConvertTextureFraction.
      spv::Id min_field =
          builder_->createBinOp(spv::OpShiftRightLogical, type_uint, conversion_bits,
                                builder_->makeUintConstant(kTextureConversionMinFieldShift));
      if (!point_sampling_possible) {
        min_field = builder_->CreateBinBuiltinCall(
            type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax, min_field,
            builder_->makeUintConstant(kTextureConversionFilteredMinField));
      }
      spv::Id fraction_fields = builder_->CreateBinBuiltinCall(
          type_uint4, ext_inst_glsl_std_450_, GLSLstd450UMax, fields,
          builder_->smearScalar(spv::NoPrecision, min_field, type_uint4));
      spv::Id snapped = unconverted;
      if (point_sampling_possible) {
        SPIRVBuilder::IfBuilder if_snap(has_bits(kTextureConversionSnapBit),
                                        spv::SelectionControlDontFlattenMask, *builder_);
        spv::Id snap_fields = builder_->CreateBinBuiltinCall(
            type_uint4, ext_inst_glsl_std_450_, GLSLstd450UMax, fields,
            builder_->smearScalar(
                spv::NoPrecision,
                builder_->CreateBinBuiltinCall(
                    type_uint, ext_inst_glsl_std_450_, GLSLstd450UMin, min_field,
                    builder_->makeUintConstant(kTextureConversionFilteredMinField)),
                type_uint4));
        spv::Id steps = builder_->CreateBinBuiltinCall(
            type_float4, ext_inst_glsl_std_450_, GLSLstd450FMax,
            builder_->CreateNoContractionBinOp(
                spv::OpFSub, type_float4,
                bitcast_float(builder_->createBinOp(spv::OpIAdd, type_uint4, const_uint4_bits_1,
                                                    shift_left(snap_fields, 23))),
                const_float4_1),
            const_float4_1);
        snapped =
            builder_->CreateNoContractionBinOp(spv::OpFDiv, type_float4,
                                               round_even(builder_->CreateNoContractionBinOp(
                                                   spv::OpFMul, type_float4, unconverted, steps)),
                                               steps);
        if_snap.MakeEndIf();
        snapped = if_snap.CreateMergePhi(snapped, unconverted);
      }
      spv::Id exponents = shift_left(fraction_fields, 24);
      spv::Id scale = bitcast_float(
          builder_->createBinOp(spv::OpIAdd, type_uint4, const_uint4_bits_1, exponents));
      spv::Id inverse_scale = bitcast_float(
          builder_->createBinOp(spv::OpISub, type_uint4, const_uint4_bits_1, exponents));
      fraction = builder_->CreateNoContractionBinOp(
          spv::OpFMul, type_float4,
          round_even(builder_->CreateNoContractionBinOp(spv::OpFMul, type_float4, snapped, scale)),
          inverse_scale);
      fraction = builder_->CreateBinBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                                fraction, smear_float(-1.0f));
    }
    if_fraction.MakeBeginElse();
    spv::Id integer;
    {
      // As ConvertTextureInteger.
      spv::Id is_wide = builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool4, fields,
                                              smear_uint(kTextureConversionWideField));
      spv::Id scale = bitcast_float(builder_->createBinOp(
          spv::OpIAdd, type_uint4, const_uint4_bits_1, shift_left(fields, 23)));
      // The float below, for the highest integer.
      spv::Id wide_max = builder_->CreateUnaryBuiltinCall(
          type_float4, ext_inst_glsl_std_450_, GLSLstd450Trunc,
          bitcast_float(builder_->createBinOp(
              spv::OpISub, type_uint4, builder_->createUnaryOp(spv::OpBitcast, type_uint4, scale),
              smear_uint(1))));
      scale = builder_->createTriOp(
          spv::OpSelect, type_float4, is_wide, scale,
          builder_->CreateNoContractionBinOp(spv::OpFSub, type_float4, scale, const_float4_1));
      spv::Id const_float4_half = smear_float(0.5f);
      spv::Id offset = builder_->CreateNoContractionBinOp(
          spv::OpFSub, type_float4,
          builder_->CreateBinBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FMin, scale,
                                         const_float4_half),
          const_float4_half);
      scale = builder_->CreateBinBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                             scale, const_float4_half);
      integer = builder_->CreateNoContractionBinOp(
          spv::OpFAdd, type_float4,
          builder_->CreateNoContractionBinOp(spv::OpFMul, type_float4, unconverted, scale), offset);
      if (point_sampling_possible) {
        // A single texel is an integer, which hosts may not decode exactly.
        integer = builder_->createTriOp(
            spv::OpSelect, type_float4,
            builder_->smearScalar(spv::NoPrecision, is_point_sampled, type_bool4),
            builder_->createTriOp(
                spv::OpSelect, type_float4, is_wide,
                builder_->CreateUnaryBuiltinCall(type_float4, ext_inst_glsl_std_450_,
                                                 GLSLstd450Trunc, integer),
                round_even(integer)),
            integer);
      }
      integer = builder_->CreateBinBuiltinCall(
          type_float4, ext_inst_glsl_std_450_, GLSLstd450FMin, integer,
          builder_->createTriOp(spv::OpSelect, type_float4, is_wide, wide_max, scale));
    }
    if_fraction.MakeEndIf();
    converted = if_fraction.CreateMergePhi(fraction, integer);
  }
  if_fixed.MakeEndIf();
  converted = if_fixed.CreateMergePhi(converted, unconverted);
  u32 components_remaining = result_components;
  u32 component_index;
  while (rex::bit_scan_forward(components_remaining, &component_index)) {
    components_remaining &= ~(UINT32_C(1) << component_index);
    result[component_index] =
        builder_->createCompositeExtract(converted, type_float, component_index);
  }
}

spv::Id SPIRVShaderTranslator::TextureFetchLOD(const ParsedTextureFetchInstruction& instr,
                                               spv::Id fetch_constant_word_4_signed) {
  // The LOD bias of the fetch constant, in bits 12:21 of word 4.
  spv::Id lod = builder_->CreateNoContractionBinOp(
      spv::OpFMul, type_float,
      builder_->createUnaryOp(
          spv::OpConvertSToF, type_float,
          builder_->createTriOp(spv::OpBitFieldSExtract, type_int, fetch_constant_word_4_signed,
                                builder_->makeUintConstant(12), builder_->makeUintConstant(10))),
      builder_->makeFloatConstant(1.0f / 32.0f));
  // A vertex shader's computed LOD without register gradients is that of zero gradients, which the
  // register LOD doesn't bias.
  if (instr.attributes.use_register_lod &&
      !(instr.attributes.use_computed_lod && !TextureFetchUsesComputedLOD(instr))) {
    lod = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float, builder_->createLoad(var_main_tfetch_lod_, spv::NoPrecision), lod);
  }
  if (instr.attributes.lod_bias != 0.0f) {
    lod = builder_->CreateNoContractionBinOp(
        spv::OpFAdd, type_float, lod, builder_->makeFloatConstant(instr.attributes.lod_bias));
  }
  return lod;
}

SPIRVShaderTranslator::TextureTriClamp SPIRVShaderTranslator::LoadTextureTriClamp(
    const ParsedTextureFetchInstruction& instr, spv::Id fetch_constant_word_3) {
  TextureTriClamp tri_clamp;
  if (!IsTextureTriClampPossible(instr)) {
    return tri_clamp;
  }
  u32 fetch_constant_word_5_index = 6 * instr.operands[1].storage_index + 5;
  id_vector_temp_.clear();
  id_vector_temp_.push_back(const_int_0_);
  id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_5_index >> 2)));
  id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_5_index & 3)));
  spv::Id tri_clamp_value = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint,
      builder_->createLoad(builder_->createAccessChain(spv::StorageClassUniform,
                                                       uniform_fetch_constants_, id_vector_temp_),
                           spv::NoPrecision),
      builder_->makeUintConstant(kTextureTriClampShift),
      builder_->makeUintConstant(kTextureTriClampBits));
  tri_clamp.active =
      builder_->createBinOp(spv::OpINotEqual, type_bool, tri_clamp_value, const_uint_0_);
  if (instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst) {
    tri_clamp.active = builder_->createBinOp(
        spv::OpLogicalAnd, type_bool, tri_clamp.active,
        builder_->createBinOp(
            spv::OpIEqual, type_bool,
            builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, fetch_constant_word_3,
                                  builder_->makeUintConstant(kTextureMipFilterShift),
                                  builder_->makeUintConstant(kTextureMipFilterBits)),
            builder_->makeUintConstant(std::to_underlying(xenos::TextureFilter::kLinear))));
  }
  auto select_value = [&](const std::array<f32, 4>& values) {
    id_vector_temp_.clear();
    for (f32 value : values) {
      id_vector_temp_.push_back(builder_->makeFloatConstant(value));
    }
    return builder_->createVectorExtractDynamic(
        builder_->makeCompositeConstant(type_float4, id_vector_temp_), type_float, tri_clamp_value);
  };
  tri_clamp.scale = select_value(kTextureTriClampScales);
  tri_clamp.offset = select_value(kTextureTriClampOffsets);
  return tri_clamp;
}

spv::Id SPIRVShaderTranslator::TextureTriClampLOD(const TextureTriClamp& tri_clamp, spv::Id lod) {
  REX_ASSERT(tri_clamp.active != spv::NoResult);
  spv::Id level =
      builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450Floor, lod);
  spv::Id weight = builder_->CreateTriBuiltinCall(
      type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
      builder_->CreateNoContractionBinOp(
          spv::OpFSub, type_float,
          builder_->CreateNoContractionBinOp(
              spv::OpFMul, type_float,
              builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, lod, level),
              tri_clamp.scale),
          tri_clamp.offset),
      const_float_0, const_float_1);
  return builder_->createTriOp(
      spv::OpSelect, type_float, tri_clamp.active,
      builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, level, weight), lod);
}

void SPIRVShaderTranslator::TextureBorderColorFrac(const ParsedTextureFetchInstruction& instr,
                                                   spv::Id& lane_0_out, spv::Id& lanes_1_3_out) {
  // Filters a virtual unsigned 8_8_8_8 texture of zeros with a 0xFF border in the integer steps of
  // the texture unit.
  REX_ASSERT(instr.dimension != xenos::FetchOpDimension::kCube);
  u32 axis_count = instr.operands[0].component_count;
  u32 fetch_constant_word_0_index = 6 * instr.operands[1].storage_index;
  auto load_fetch_constant_word = [&](u32 word) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(
        builder_->makeIntConstant(int((fetch_constant_word_0_index + word) >> 2)));
    id_vector_temp_.push_back(
        builder_->makeIntConstant(int((fetch_constant_word_0_index + word) & 3)));
    return builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_fetch_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
  };
  auto extract = [&](spv::Id word, u32 offset, u32 count) {
    return builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, word,
                                 builder_->makeUintConstant(offset),
                                 builder_->makeUintConstant(count));
  };
  auto equal = [&](spv::Id value, u32 constant) {
    return builder_->createBinOp(spv::OpIEqual, type_bool, value,
                                 builder_->makeUintConstant(constant));
  };
  spv::Id fetch_constant_word_0 = load_fetch_constant_word(0);
  spv::Id fetch_constant_word_2 = load_fetch_constant_word(2);
  spv::Id fetch_constant_word_3 = load_fetch_constant_word(3);
  spv::Id fetch_constant_word_4 = load_fetch_constant_word(4);
  spv::Id fetch_constant_word_5 = load_fetch_constant_word(5);
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id const_uint_64 = builder_->makeUintConstant(64);

  spv::Id coordinates_operand = GetOperandComponents(
      LoadOperandStorage(instr.operands[0]), instr.operands[0], (UINT32_C(1) << axis_count) - 1);
  spv::Id coordinates[3] = {};
  for (u32 i = 0; i < axis_count; ++i) {
    coordinates[i] = axis_count > 1
                         ? builder_->createCompositeExtract(coordinates_operand, type_float, i)
                         : coordinates_operand;
  }

  // The size, packed by the data dimension, stored minus 1.
  spv::Id data_dimension = extract(fetch_constant_word_5, 9, 2);
  spv::Id data_is_1d = equal(data_dimension, static_cast<u32>(xenos::DataDimension::k1D));
  spv::Id data_is_3d = equal(data_dimension, static_cast<u32>(xenos::DataDimension::k3D));
  spv::Id size[3] = {};
  size[0] = builder_->createTriOp(
      spv::OpSelect, type_uint, data_is_3d,
      extract(fetch_constant_word_2, 0, xenos::kTexture3DMaxWidthHeightLog2),
      builder_->createTriOp(
          spv::OpSelect, type_uint, data_is_1d,
          extract(fetch_constant_word_2, 0, xenos::kTexture1DMaxWidthLog2),
          extract(fetch_constant_word_2, 0, xenos::kTexture2DCubeMaxWidthHeightLog2)));
  if (axis_count > 1) {
    size[1] = builder_->createTriOp(
        spv::OpSelect, type_uint, data_is_3d,
        extract(fetch_constant_word_2, xenos::kTexture3DMaxWidthHeightLog2,
                xenos::kTexture3DMaxWidthHeightLog2),
        builder_->createTriOp(
            spv::OpSelect, type_uint, data_is_1d, const_uint_0_,
            extract(fetch_constant_word_2, xenos::kTexture2DCubeMaxWidthHeightLog2,
                    xenos::kTexture2DCubeMaxWidthHeightLog2)));
  }
  if (axis_count > 2) {
    size[2] = builder_->createTriOp(
        spv::OpSelect, type_uint, data_is_3d,
        extract(fetch_constant_word_2, xenos::kTexture3DMaxWidthHeightLog2 * 2,
                xenos::kTexture3DMaxDepthLog2),
        extract(fetch_constant_word_2, xenos::kTexture2DCubeMaxWidthHeightLog2 * 2,
                xenos::kTexture2DMaxStackDepthLog2));
  }
  for (u32 i = 0; i < axis_count; ++i) {
    size[i] = builder_->createBinOp(spv::OpIAdd, type_uint, size[i], const_uint_1);
  }

  auto filter_is_linear = [&](xenos::TextureFilter filter, spv::Id fetch_constant_word, u32 offset,
                              u32 count) {
    if (filter != xenos::TextureFilter::kUseFetchConst) {
      return builder_->makeBoolConstant(filter == xenos::TextureFilter::kLinear);
    }
    return equal(extract(fetch_constant_word, offset, count),
                 static_cast<u32>(xenos::TextureFilter::kLinear));
  };
  // MagFilter and MinFilter in bits 19:20 and 21:22 of word 3.
  spv::Id mag_linear = filter_is_linear(instr.attributes.mag_filter, fetch_constant_word_3, 19, 2);
  spv::Id min_linear = filter_is_linear(instr.attributes.min_filter, fetch_constant_word_3, 21, 2);
  bool filter_lod_dependent = instr.attributes.mag_filter != instr.attributes.min_filter ||
                              instr.attributes.mag_filter == xenos::TextureFilter::kUseFetchConst;
  spv::Id vol_mag_linear = spv::NoResult, vol_min_linear = spv::NoResult;
  if (axis_count > 2) {
    // VolMagFilter and VolMinFilter in bits 0 and 1 of word 4.
    vol_mag_linear = filter_is_linear(instr.attributes.vol_mag_filter, fetch_constant_word_4, 0, 1);
    vol_min_linear = filter_is_linear(instr.attributes.vol_min_filter, fetch_constant_word_4, 1, 1);
    filter_lod_dependent = filter_lod_dependent ||
                           instr.attributes.vol_mag_filter != instr.attributes.vol_min_filter ||
                           instr.attributes.vol_mag_filter == xenos::TextureFilter::kUseFetchConst;
  }
  xenos::TextureFilter mip_filter = instr.attributes.mip_filter;

  // The LOD of the gradients in texels of the base level, without anisotropy.
  spv::Id lod = spv::NoResult;
  if (filter_lod_dependent || mip_filter != xenos::TextureFilter::kBaseMap) {
    spv::Id fetch_constant_word_4_signed =
        builder_->createUnaryOp(spv::OpBitcast, type_int, fetch_constant_word_4);
    lod = TextureFetchLOD(instr, fetch_constant_word_4_signed);
    if (TextureFetchUsesComputedLOD(instr)) {
      spv::Id direction_lods[2] = {};
      for (u32 i = 0; i < 2; ++i) {
        spv::Id register_gradient = spv::NoResult;
        if (instr.attributes.use_register_gradients) {
          register_gradient = builder_->createLoad(
              i ? var_main_tfetch_gradients_v_ : var_main_tfetch_gradients_h_, spv::NoPrecision);
        } else {
          builder_->addCapability(spv::CapabilityDerivativeControl);
        }
        spv::Id length_squared = spv::NoResult;
        for (u32 j = 0; j < axis_count; ++j) {
          spv::Id gradient =
              register_gradient != spv::NoResult
                  ? builder_->createCompositeExtract(register_gradient, type_float, j)
                  : builder_->createUnaryOp(i ? spv::OpDPdyCoarse : spv::OpDPdxCoarse, type_float,
                                            coordinates[j]);
          if (!instr.attributes.unnormalized_coordinates) {
            gradient = builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float, gradient,
                builder_->createUnaryOp(spv::OpConvertUToF, type_float, size[j]));
          }
          gradient =
              builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, gradient, gradient);
          if (j == 2) {
            // Stacked texture layers have no mips.
            gradient = builder_->createTriOp(spv::OpSelect, type_float, data_is_3d, gradient,
                                             const_float_0);
          }
          length_squared = length_squared != spv::NoResult
                               ? builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float,
                                                                    length_squared, gradient)
                               : gradient;
        }
        // The gradient exponent biases in bits 22:26 and 27:31 of word 4.
        direction_lods[i] = builder_->CreateNoContractionBinOp(
            spv::OpFAdd, type_float,
            builder_->CreateNoContractionBinOp(
                spv::OpFMul, type_float,
                builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450Log2,
                                                 length_squared),
                builder_->makeFloatConstant(0.5f)),
            builder_->createUnaryOp(spv::OpConvertSToF, type_float,
                                    builder_->createTriOp(spv::OpBitFieldSExtract, type_int,
                                                          fetch_constant_word_4_signed,
                                                          builder_->makeUintConstant(22 + 5 * i),
                                                          builder_->makeUintConstant(5))));
      }
      lod = builder_->CreateNoContractionBinOp(
          spv::OpFAdd, type_float,
          builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                                         direction_lods[0], direction_lods[1]),
          lod);
    }
  }
  spv::Id xy_linear = mag_linear;
  spv::Id z_linear = vol_mag_linear;
  if (filter_lod_dependent) {
    spv::Id is_minifying =
        builder_->createBinOp(spv::OpFOrdGreaterThan, type_bool, lod, const_float_0);
    xy_linear =
        builder_->createTriOp(spv::OpSelect, type_bool, is_minifying, min_linear, mag_linear);
    if (axis_count > 2) {
      z_linear = builder_->createTriOp(spv::OpSelect, type_bool, is_minifying, vol_min_linear,
                                       vol_mag_linear);
    }
  }

  // The mip levels between MipMinLevel and MipMaxLevel, in bits 2:5 and 6:9 of word 4.
  spv::Id mip_min_level = extract(fetch_constant_word_4, 2, 4);
  spv::Id mip_max_level =
      builder_->CreateBinBuiltinCall(type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
                                     extract(fetch_constant_word_4, 6, 4), mip_min_level);
  spv::Id level_0 = mip_min_level;
  spv::Id level_1 = spv::NoResult;
  spv::Id level_1_weight = spv::NoResult;
  if (mip_filter != xenos::TextureFilter::kBaseMap) {
    spv::Id lod_clamped = builder_->CreateTriBuiltinCall(
        type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, lod,
        builder_->createUnaryOp(spv::OpConvertUToF, type_float, mip_min_level),
        builder_->createUnaryOp(spv::OpConvertUToF, type_float, mip_max_level));
    spv::Id level_nearest = builder_->createUnaryOp(
        spv::OpConvertFToU, type_uint,
        builder_->CreateUnaryBuiltinCall(
            type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
            builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, lod_clamped,
                                               builder_->makeFloatConstant(0.5f))));
    if (mip_filter == xenos::TextureFilter::kPoint) {
      level_0 = level_nearest;
    } else {
      spv::Id lod_floor = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                           GLSLstd450Floor, lod_clamped);
      spv::Id level_floor = builder_->createUnaryOp(spv::OpConvertFToU, type_uint, lod_floor);
      level_1_weight =
          builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, lod_clamped, lod_floor);
      if (mip_filter == xenos::TextureFilter::kLinear) {
        level_0 = level_floor;
      } else {
        // MipFilter in bits 23:24 of word 3.
        spv::Id fetch_mip_filter = extract(fetch_constant_word_3, 23, 2);
        spv::Id fetch_mip_linear =
            equal(fetch_mip_filter, static_cast<u32>(xenos::TextureFilter::kLinear));
        level_0 = builder_->createTriOp(
            spv::OpSelect, type_uint,
            equal(fetch_mip_filter, static_cast<u32>(xenos::TextureFilter::kBaseMap)),
            mip_min_level,
            builder_->createTriOp(spv::OpSelect, type_uint, fetch_mip_linear, level_floor,
                                  level_nearest));
        level_1_weight = builder_->createTriOp(spv::OpSelect, type_float, fetch_mip_linear,
                                               level_1_weight, const_float_0);
      }
      level_1 = builder_->CreateBinBuiltinCall(
          type_uint, ext_inst_glsl_std_450_, GLSLstd450UMin,
          builder_->createBinOp(spv::OpIAdd, type_uint, level_0, const_uint_1), mip_max_level);
    }
  }

  spv::Id type_uint_uint = builder_->makeStructResultType(type_uint, type_uint);
  // The border share of a level in 1/256 of the 0xFF of the lanes.
  auto level_border = [&](spv::Id level, spv::Id& lane_0, spv::Id& lanes_1_3) {
    spv::Id taps_inside[3][2] = {};
    spv::Id tap_1_weights[3] = {};
    spv::Id axis_inside[3] = {};
    for (u32 i = 0; i < axis_count; ++i) {
      spv::Id axis_size = builder_->CreateBinBuiltinCall(
          type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
          builder_->createBinOp(spv::OpShiftRightLogical, type_uint, size[i], level), const_uint_1);
      if (i == 2) {
        axis_size = builder_->createTriOp(spv::OpSelect, type_uint, data_is_3d, axis_size, size[i]);
      }
      // The clamp modes in bits 10:12, 13:15 and 16:18 of word 0.
      spv::Id clamp_mode = extract(fetch_constant_word_0, 10 + 3 * i, 3);
      // Modes 5 and 7.
      spv::Id clamp_mirror_once =
          equal(builder_->createBinOp(spv::OpBitwiseAnd, type_uint, clamp_mode,
                                      builder_->makeUintConstant(0b101)),
                0b101);
      spv::Id linear = i == 2 ? z_linear : xy_linear;

      // The texel coordinate in 1/64 truncated toward zero, a normalized one first truncated to 24
      // fraction bits and multiplied by the size exactly.
      spv::Id coordinate_24 = builder_->createUnaryOp(
          spv::OpConvertFToS, type_int,
          builder_->CreateNoContractionBinOp(
              spv::OpFMul, type_float,
              builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                                             coordinates[i], builder_->makeFloatConstant(-1.5f),
                                             builder_->makeFloatConstant(1.5f)),
              builder_->makeFloatConstant(static_cast<f32>(1 << 24))));
      spv::Id texel_product = builder_->createBinOp(
          spv::OpUMulExtended, type_uint_uint,
          builder_->createUnaryOp(spv::OpBitcast, type_uint,
                                  builder_->CreateUnaryBuiltinCall(type_int, ext_inst_glsl_std_450_,
                                                                   GLSLstd450SAbs, coordinate_24)),
          axis_size);
      spv::Id texel_64 = builder_->createUnaryOp(
          spv::OpBitcast, type_int,
          builder_->createBinOp(
              spv::OpBitwiseOr, type_uint,
              builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                    builder_->createCompositeExtract(texel_product, type_uint, 1),
                                    builder_->makeUintConstant(14)),
              builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                    builder_->createCompositeExtract(texel_product, type_uint, 0),
                                    builder_->makeUintConstant(18))));
      texel_64 = builder_->createTriOp(
          spv::OpSelect, type_int,
          builder_->createBinOp(spv::OpSLessThan, type_bool, coordinate_24, const_int_0_),
          builder_->createUnaryOp(spv::OpSNegate, type_int, texel_64), texel_64);
      if (instr.attributes.unnormalized_coordinates) {
        // The mirror once modes take an unnormalized coordinate as normalized.
        texel_64 = builder_->createTriOp(
            spv::OpSelect, type_int, clamp_mirror_once, texel_64,
            builder_->createUnaryOp(
                spv::OpConvertFToS, type_int,
                builder_->CreateNoContractionBinOp(
                    spv::OpFMul, type_float,
                    builder_->CreateTriBuiltinCall(
                        type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, coordinates[i],
                        builder_->makeFloatConstant(-1.5f * static_cast<f32>(1 << 24)),
                        builder_->makeFloatConstant(1.5f * static_cast<f32>(1 << 24))),
                    builder_->makeFloatConstant(64.0f))));
      }
      f32 offset = i == 0   ? instr.attributes.offset_x
                   : i == 1 ? instr.attributes.offset_y
                            : instr.attributes.offset_z;
      if (offset != 0.0f) {
        texel_64 = builder_->createBinOp(spv::OpIAdd, type_int, texel_64,
                                         builder_->makeIntConstant(int(offset * 64.0f)));
      }

      // The halfway modes clamp the coordinate to [0, size], mode 5 its magnitude.
      spv::Id size_64 =
          builder_->createUnaryOp(spv::OpBitcast, type_int,
                                  builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                                        axis_size, builder_->makeUintConstant(6)));
      texel_64 = builder_->createTriOp(
          spv::OpSelect, type_int, equal(clamp_mode, 4),
          builder_->CreateTriBuiltinCall(type_int, ext_inst_glsl_std_450_, GLSLstd450SClamp,
                                         texel_64, const_int_0_, size_64),
          texel_64);
      texel_64 =
          builder_->createTriOp(spv::OpSelect, type_int, equal(clamp_mode, 5),
                                builder_->CreateBinBuiltinCall(
                                    type_int, ext_inst_glsl_std_450_, GLSLstd450SMin,
                                    builder_->CreateUnaryBuiltinCall(
                                        type_int, ext_inst_glsl_std_450_, GLSLstd450SAbs, texel_64),
                                    size_64),
                                texel_64);
      spv::Id tap_0_64 = builder_->createTriOp(
          spv::OpSelect, type_int, linear,
          builder_->createBinOp(spv::OpISub, type_int, texel_64, builder_->makeIntConstant(32)),
          texel_64);
      tap_1_weights[i] = builder_->createTriOp(
          spv::OpSelect, type_uint, linear,
          builder_->createBinOp(spv::OpBitwiseAnd, type_uint,
                                builder_->createUnaryOp(spv::OpBitcast, type_uint, tap_0_64),
                                builder_->makeUintConstant(63)),
          const_uint_0_);
      spv::Id tap_0 = builder_->createBinOp(spv::OpShiftRightArithmetic, type_int, tap_0_64,
                                            builder_->makeUintConstant(6));
      // Point sampling in the halfway modes clamps to the edge.
      spv::Id clamp_uses_border = builder_->createBinOp(
          spv::OpLogicalOr, type_bool,
          builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool, clamp_mode,
                                builder_->makeUintConstant(6)),
          builder_->createBinOp(spv::OpLogicalAnd, type_bool, linear,
                                builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool,
                                                      clamp_mode, builder_->makeUintConstant(4))));
      for (u32 j = 0; j < 2; ++j) {
        spv::Id tap =
            j ? builder_->createBinOp(spv::OpIAdd, type_int, tap_0, builder_->makeIntConstant(1))
              : tap_0;
        // Mirroring takes -t - 1 for t < 0.
        tap = builder_->createTriOp(
            spv::OpSelect, type_int, clamp_mirror_once,
            builder_->createBinOp(spv::OpBitwiseXor, type_int, tap,
                                  builder_->createBinOp(spv::OpShiftRightArithmetic, type_int, tap,
                                                        builder_->makeUintConstant(31))),
            tap);
        taps_inside[i][j] = builder_->createUnaryOp(
            spv::OpLogicalNot, type_bool,
            builder_->createBinOp(
                spv::OpLogicalAnd, type_bool, clamp_uses_border,
                builder_->createBinOp(spv::OpUGreaterThanEqual, type_bool,
                                      builder_->createUnaryOp(spv::OpBitcast, type_uint, tap),
                                      axis_size)));
      }
      // The weight of the taps inside, in 1/64.
      axis_inside[i] = builder_->createBinOp(
          spv::OpIAdd, type_uint,
          builder_->createTriOp(
              spv::OpSelect, type_uint, taps_inside[i][0],
              builder_->createBinOp(spv::OpISub, type_uint, const_uint_64, tap_1_weights[i]),
              const_uint_0_),
          builder_->createTriOp(spv::OpSelect, type_uint, taps_inside[i][1], tap_1_weights[i],
                                const_uint_0_));
    }

    // 255 times the XY border share in 1/4096, floored to 4 fraction bits in lane 0 and to 8 in
    // lanes 1 to 3.
    spv::Id inside_xy = builder_->createBinOp(spv::OpIMul, type_uint, axis_inside[0],
                                              axis_count > 1 ? axis_inside[1] : const_uint_64);
    spv::Id border_xy_255 = builder_->createBinOp(
        spv::OpIMul, type_uint,
        builder_->createBinOp(spv::OpISub, type_uint, builder_->makeUintConstant(4096), inside_xy),
        builder_->makeUintConstant(255));
    lane_0 =
        builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                              builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                                    border_xy_255, builder_->makeUintConstant(8)),
                              builder_->makeUintConstant(4));
    lanes_1_3 = builder_->createBinOp(spv::OpShiftRightLogical, type_uint, border_xy_255,
                                      builder_->makeUintConstant(4));
    if (axis_count > 2) {
      // Z blends the XY shares of the layers and the border, floored to 8 fraction bits.
      auto blend_z = [&](spv::Id lane) {
        spv::Id tap_values[2] = {};
        for (u32 j = 0; j < 2; ++j) {
          tap_values[j] = builder_->createTriOp(spv::OpSelect, type_uint, taps_inside[2][j], lane,
                                                builder_->makeUintConstant(255 << 8));
        }
        return builder_->createBinOp(
            spv::OpShiftRightLogical, type_uint,
            builder_->createBinOp(
                spv::OpIAdd, type_uint,
                builder_->createBinOp(
                    spv::OpIMul, type_uint, tap_values[0],
                    builder_->createBinOp(spv::OpISub, type_uint, const_uint_64, tap_1_weights[2])),
                builder_->createBinOp(spv::OpIMul, type_uint, tap_values[1], tap_1_weights[2])),
            builder_->makeUintConstant(6));
      };
      lane_0 = blend_z(lane_0);
      lanes_1_3 = blend_z(lanes_1_3);
    }
  };
  spv::Id lane_0 = spv::NoResult, lanes_1_3 = spv::NoResult;
  level_border(level_0, lane_0, lanes_1_3);
  if (level_1 != spv::NoResult) {
    spv::Id level_1_lane_0 = spv::NoResult, level_1_lanes_1_3 = spv::NoResult;
    level_border(level_1, level_1_lane_0, level_1_lanes_1_3);
    auto blend_levels = [&](spv::Id lane, spv::Id level_1_lane) {
      return builder_->createUnaryOp(
          spv::OpConvertFToU, type_uint,
          builder_->CreateTriBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450FMix,
              builder_->createUnaryOp(spv::OpConvertUToF, type_float, lane),
              builder_->createUnaryOp(spv::OpConvertUToF, type_float, level_1_lane),
              level_1_weight));
    };
    lane_0 = blend_levels(lane_0, level_1_lane_0);
    lanes_1_3 = blend_levels(lanes_1_3, level_1_lanes_1_3);
  }

  // An 8-bit lane m in 1/256 to float as floor(257m + 1/2 + (m >= 128) / 2) / 65536.
  auto lane_to_float = [&](spv::Id lane) {
    spv::Id rounding = builder_->createBinOp(
        spv::OpIAdd, type_uint, builder_->makeUintConstant(128),
        builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                              builder_->createBinOp(spv::OpShiftRightLogical, type_uint, lane,
                                                    builder_->makeUintConstant(15)),
                              builder_->makeUintConstant(7)));
    return builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float,
        builder_->createUnaryOp(
            spv::OpConvertUToF, type_float,
            builder_->createBinOp(
                spv::OpShiftRightLogical, type_uint,
                builder_->createBinOp(spv::OpIAdd, type_uint,
                                      builder_->createBinOp(spv::OpIMul, type_uint, lane,
                                                            builder_->makeUintConstant(257)),
                                      rounding),
                builder_->makeUintConstant(8))),
        builder_->makeFloatConstant(1.0f / 65536.0f));
  };
  lane_0_out = lane_to_float(lane_0);
  lanes_1_3_out = lane_to_float(lanes_1_3);
}

}  // namespace rex::gpu
