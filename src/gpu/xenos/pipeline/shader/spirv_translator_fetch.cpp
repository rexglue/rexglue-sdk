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

#include <array>
#include <climits>
#include <cmath>
#include <memory>
#include <sstream>
#include <utility>

#include <SPIRV/GLSL.std.450.h>
#include <format>

#include <rex/assert.h>
#include "xenos/physical_memory.h"
#include "gpu/xenos/pipeline/shader/spirv_alu_code_emitter.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/vertex_fetch_code.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_resolution_scale.h"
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
        builder_->createLoad(builder_->CreateAccessChain(spv::StorageClass::Uniform,
                                                         uniform_fetch_constants_, id_vector_temp_),
                             spv::NoPrecision);
  }
  // The buffer's base address in dwords is in bits 2:31 of word 0, its size in dwords in bits 2:25
  // of word 1. The base is masked to physical memory, which the mirrors above 512 MB map to.
  spv::Id buffer_base = builder_->createUnaryOp(
      spv::Op::OpBitcast, type_int,
      builder_->createBinOp(
          spv::Op::OpBitwiseAnd, type_uint,
          builder_->createBinOp(spv::Op::OpShiftRightLogical, type_uint, fetch_constant_words[0],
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
        index = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, index,
                                                   builder_->makeFloatConstant(0.5f));
      }
      index =
          builder_->createUnaryOp(spv::Op::OpConvertFToS, type_int,
                                  builder_->CreateUnaryBuiltinCall(
                                      type_float, ext_inst_glsl_std_450_, GLSLstd450Floor, index));
      // A negative index reads the first vertex.
      index = builder_->CreateBinBuiltinCall(type_int, ext_inst_glsl_std_450_, GLSLstd450SMax,
                                             index, const_int_0_);
      if (instr.attributes.stride > 1) {
        index = builder_->createBinOp(spv::Op::OpIMul, type_int, index,
                                      builder_->makeIntConstant(int(instr.attributes.stride)));
      }
      address = builder_->createBinOp(spv::Op::OpIAdd, type_int, address, index);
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
      word_address = builder_->createBinOp(spv::Op::OpIAdd, type_int, word_address,
                                           builder_->makeIntConstant(int(word_offset)));
    }
    word_offsets[word_count] = builder_->createUnaryOp(
        spv::Op::OpBitcast, type_uint,
        builder_->createBinOp(spv::Op::OpISub, type_int, word_address, buffer_base));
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
        spv::Op::OpISub, type_uint,
        builder_->CreateBinBuiltinCall(
            type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
            builder_->createBinOp(
                spv::Op::OpBitwiseAnd, type_uint,
                builder_->createBinOp(spv::Op::OpShiftRightLogical, type_uint,
                                      fetch_constant_words[1], builder_->makeUintConstant(2)),
                builder_->makeUintConstant((UINT32_C(1) << 24) - 1)),
            builder_->makeUintConstant(1)),
        builder_->makeUintConstant(1));
    last_offset = builder_->createTriOp(
        spv::Op::OpSelect, type_uint,
        builder_->createBinOp(
            spv::Op::OpINotEqual, type_bool,
            builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, fetch_constant_words[1],
                                  builder_->makeUintConstant(UINT32_C(1) << 30)),
            const_uint_0_),
        builder_->makeUintConstant(UINT32_MAX), last_offset);
    const spv::Id is_outside =
        builder_->createBinOp(spv::Op::OpUGreaterThan, type_bool_vectors[word_count - 1],
                              make_uint_vector(word_offsets), splat_uint(last_offset));
    const spv::Id is_any_outside =
        word_count > 1 ? builder_->createUnaryOp(spv::Op::OpAny, type_bool, is_outside)
                       : is_outside;
    SPIRVBuilder::IfBuilder outside_if(is_any_outside, spv::SelectionControlMask::DontFlatten,
                                       *builder_);
    spv::Id words_outside;
    {
      const spv::Id is_last_read = builder_->createBinOp(
          spv::Op::OpULessThan, type_bool,
          builder_->createBinOp(
              spv::Op::OpISub, type_uint,
              builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, fetch_constant_words[1],
                                    builder_->makeUintConstant(UINT32_C(0x07FFFFFC))),
              builder_->makeUintConstant(1)),
          builder_->makeUintConstant(UINT32_C(0x03FFFFFF)));
      const spv::Id last_word = builder_->createTriOp(
          spv::Op::OpSelect, type_uint, is_last_read,
          LoadUint32FromSharedMemory(builder_->createBinOp(
              spv::Op::OpIAdd, type_int, buffer_base,
              builder_->createUnaryOp(spv::Op::OpBitcast, type_int, last_offset))),
          const_uint_0_);
      words_outside = builder_->createTriOp(spv::Op::OpSelect, builder_->getTypeId(words),
                                            is_outside, splat_uint(last_word), words);
    }
    outside_if.MakeEndIf();
    words = outside_if.CreateMergePhi(words_outside, words);
  }

  words = EndianSwap32Uint(
      words, builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, fetch_constant_words[1],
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
        word = Float16x2ExtendedRangeToFloat32x2(word);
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
                                               spv::Op::OpCompositeConstruct);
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
              spv::Op::OpBitcast, uint_type,
              builder_->CreateUnaryBuiltinCall(
                  int_type, ext_inst_glsl_std_450_, GLSLstd450SAbs,
                  builder_->createUnaryOp(spv::Op::OpBitcast, int_type, words)));
        }
        result = builder_->createUnaryOp(
            spv::Op::OpConvertUToF, result_type,
            builder_->createBinOp(spv::Op::OpBitwiseAnd, uint_type, magnitude,
                                  builder_->createUnaryOp(
                                      spv::Op::OpNot, uint_type,
                                      builder_->createBinOp(spv::Op::OpShiftRightLogical, uint_type,
                                                            magnitude, uint_constant(24)))));
        if (!instr.attributes.is_integer) {
          result = builder_->createTriOp(
              spv::Op::OpSelect, result_type,
              builder_->createBinOp(
                  spv::Op::OpUGreaterThanEqual, bool_type, magnitude,
                  uint_constant(instr.attributes.is_signed ? INT32_MAX : UINT32_MAX)),
              float_constant(1.0f),
              builder_->createBinOp(
                  spv::Op::OpFMul, result_type, result,
                  float_constant(instr.attributes.is_signed ? 0x1.0p-31f : 0x1.0p-32f)));
        }
        if (instr.attributes.is_signed) {
          result = builder_->createTriOp(
              spv::Op::OpSelect, result_type,
              builder_->createBinOp(spv::Op::OpUGreaterThanEqual, bool_type, words,
                                    uint_constant(UINT32_C(1) << 31)),
              builder_->createUnaryOp(spv::Op::OpFNegate, result_type, result), result);
        }
      }
      break;

    case xenos::VertexFormat::k_32_FLOAT:
    case xenos::VertexFormat::k_32_32_FLOAT:
    case xenos::VertexFormat::k_32_32_32_32_FLOAT:
    case xenos::VertexFormat::k_32_32_32_FLOAT:
      REX_ASSERT(used_format_components == needed_words);
      result =
          builder_->createUnaryOp(spv::Op::OpBitcast, type_float_vectors[word_count - 1], words);
      break;

    default:
      REX_UNHANDLED_CASE(instr.attributes.data_format);
  }

  if (format_is_packed) {
    REX_ASSERT(result == spv::NoResult);
    if (instr.attributes.is_signed) {
      words = builder_->createUnaryOp(spv::Op::OpBitcast, type_int_vectors[word_count - 1], words);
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
          instr.attributes.is_signed ? spv::Op::OpBitFieldSExtract : spv::Op::OpBitFieldUExtract,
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
        instr.attributes.is_signed ? spv::Op::OpConvertSToF : spv::Op::OpConvertUToF, result_type,
        result);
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
      result = builder_->createBinOp(spv::Op::OpFMul, result_type, value, float_constants(scales));
      if (std::any_of(rest_masks.cbegin(), rest_masks.cbegin() + used_format_component_count,
                      [](u32 mask) { return mask != 0; })) {
        const spv::Id rest = builder_->createUnaryOp(
            spv::Op::OpBitcast, result_type,
            builder_->createBinOp(spv::Op::OpBitwiseAnd, uint_type,
                                  builder_->createUnaryOp(spv::Op::OpBitcast, uint_type, value),
                                  uint_constants(rest_masks)));
        result = builder_->createBinOp(spv::Op::OpFAdd, result_type, result,
                                       builder_->createBinOp(spv::Op::OpFMul, result_type, rest,
                                                             float_constants(rest_scales)));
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
      result =
          builder_->createTriOp(spv::Op::OpSelect, result_type,
                                builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, bool_type,
                                                      magnitude, float_constants(maxes)),
                                limit, result);
    }
  }

  if (result != spv::NoResult && instr.attributes.exp_adjust) {
    if (fetch::IsExponentBiasExact(instr.attributes.data_format)) {
      result = builder_->createBinOp(spv::Op::OpFMul, result_type, result,
                                     float_constant(std::ldexp(1.0f, instr.attributes.exp_adjust)));
    } else {
      ALUCodeEmitter emitter(*this, used_format_component_count);
      result = builder_->createUnaryOp(
          spv::Op::OpBitcast, result_type,
          fetch::EmitVertexExponentBias(
              emitter, builder_->createUnaryOp(spv::Op::OpBitcast, uint_type, result),
              instr.attributes.exp_adjust));
    }
  }
  StoreResult(instr.result, result);
}

spv::Id SPIRVShaderTranslator::GetOffsetFaceCoordinate(spv::Id face_coordinate, spv::Id offset,
                                                       spv::Id offset_coordinate,
                                                       spv::Id counts_texels,
                                                       bool coordinate_snap) {
  auto limit = [&](spv::Id value) {
    return builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                                          value, const_float_0, const_float_1);
  };
  spv::Id from_start = builder_->CreateNoContractionBinOp(
      spv::Op::OpFAdd, type_float, face_coordinate, builder_->makeFloatConstant(-1.0f));
  if (coordinate_snap) {
    // NaN takes the limit of its sign, as in the snapping of the coordinates.
    const spv::Id sign =
        builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint,
                              builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, from_start),
                              builder_->makeUintConstant(UINT32_C(0x80000000)));
    const spv::Id magnitude = builder_->CreateBinBuiltinCall(
        type_float, ext_inst_glsl_std_450_, GLSLstd450NMin,
        builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                                         from_start),
        builder_->makeFloatConstant(kTextureCoordinateMax));
    from_start = builder_->createUnaryOp(
        spv::Op::OpBitcast, type_float,
        builder_->createBinOp(spv::Op::OpBitwiseOr, type_uint,
                              builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, magnitude),
                              sign));
  }
  const spv::Id limited_first =
      builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, limit(from_start), offset);
  if (counts_texels == spv::NoResult) {
    return limited_first;
  }
  // An axis that counts texels is limited to the face after the offset.
  return builder_->createTriOp(spv::Op::OpSelect, type_float, counts_texels,
                               limit(offset_coordinate), limited_first);
}

spv::Id SPIRVShaderTranslator::SelectBaseMapLevel(const ParsedTextureFetchInstruction& instr,
                                                  spv::Id level) {
  const xenos::TextureFilter mip_filter = instr.attributes.mip_filter;
  if (mip_filter != xenos::TextureFilter::kBaseMap &&
      mip_filter != xenos::TextureFilter::kUseFetchConst) {
    return level;
  }
  const u32 word_0_index = 6 * instr.operands[1].storage_index;
  const auto load_field = [&](const fetch::TextureFetchField& field) {
    const u32 word_index = word_0_index + field.word;
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(builder_->makeIntConstant(int(word_index >> 2)));
    id_vector_temp_.push_back(builder_->makeIntConstant(int(word_index & 3)));
    const spv::Id word =
        builder_->createLoad(builder_->CreateAccessChain(spv::StorageClass::Uniform,
                                                         uniform_fetch_constants_, id_vector_temp_),
                             spv::NoPrecision);
    return builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, word,
                                 builder_->makeUintConstant(field.offset),
                                 builder_->makeUintConstant(field.width));
  };
  // The level that the sampler of the texture caches reads.
  const spv::Id has_base = builder_->createBinOp(
      spv::Op::OpINotEqual, type_bool, load_field(fetch::kTextureBasePageField), const_uint_0_);
  const spv::Id lowest = builder_->CreateBinBuiltinCall(
      type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
      load_field(fetch::kTextureMipLimitFields[0]), builder_->makeUintConstant(1));
  const spv::Id base_map_level =
      builder_->createTriOp(spv::Op::OpSelect, type_uint, has_base, const_uint_0_, lowest);
  if (mip_filter == xenos::TextureFilter::kBaseMap) {
    return base_map_level;
  }
  const spv::Id is_base_map = builder_->createBinOp(
      spv::Op::OpIEqual, type_bool, load_field(fetch::kTextureFilterFields[2]),
      builder_->makeUintConstant(std::to_underlying(xenos::TextureFilter::kBaseMap)));
  return builder_->createTriOp(spv::Op::OpSelect, type_uint, is_base_map, base_map_level, level);
}

void SPIRVShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);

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
      REX_ASSERT_ALWAYS();
      EmitTranslationError("getBCF is unimplemented", false);
      used_result_nonzero_components = 0;
      break;
    case xenos::ucode::FetchOpcode::kGetTextureComputedLOD:
    case xenos::ucode::FetchOpcode::kGetTextureGradients:
      break;
    case xenos::ucode::FetchOpcode::kGetTextureWeights:
      used_result_nonzero_components &= ~static_cast<u32>(0b1000);
      for (u32 axis = 0; axis < 3; ++axis) {
        if (instr.IsWeightAlwaysZero(axis)) {
          used_result_nonzero_components &= ~(UINT32_C(1) << axis);
        }
      }
      break;
    default:
      REX_UNHANDLED_CASE(instr.opcode);
      EmitTranslationError("Unknown texture fetch operation");
      used_result_nonzero_components = 0;
  }
  u32 used_result_component_count = rex::BitCount(used_result_components);
  if (!used_result_nonzero_components) {
    if (used_result_components) {
      StoreResult(instr.result, const_float_vectors_0[used_result_component_count - 1]);
    }
    return;
  }

  spv::Id result[] = {const_float_0, const_float_0, const_float_0, const_float_0};

  if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
    LoadTextureWeights(instr, used_result_nonzero_components, result);
  } else if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureGradients) {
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
    builder_->addCapability(spv::Capability::DerivativeControl);
    u32 derivative_components_remaining = used_result_nonzero_components;
    u32 derivative_component_index;
    while (rex::bit_scan_forward(derivative_components_remaining, &derivative_component_index)) {
      derivative_components_remaining &= ~(UINT32_C(1) << derivative_component_index);
      result[derivative_component_index] = builder_->createUnaryOp(
          (derivative_component_index & 0b01) ? spv::Op::OpDPdyCoarse : spv::Op::OpDPdxCoarse,
          type_float,
          (derivative_component_index & 0b10) ? derivative_function_y : derivative_function_x);
    }
  } else {
    bool use_computed_lod = instr.attributes.use_computed_lod &&
                            (IsPixelShader() || instr.attributes.use_register_gradients);
    if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD &&
        (!use_computed_lod || instr.attributes.use_register_gradients)) {
      REX_ASSERT_ALWAYS();
      EmitTranslationError(
          "getCompTexLOD used with explicit LOD or gradients - contradicts "
          "MSDN",
          false);
      StoreResult(instr.result, const_float_vectors_0[used_result_component_count - 1]);
      return;
    }
    // The coordinates are truncated after their gradients are taken.
    bool coordinate_snap = instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
                           (texture_fetch_ == MathAccuracy::kExact ||
                            IsReadByGetWeights(instr.operands[1].storage_index));

    u32 fetch_constant_index = instr.operands[1].storage_index;
    u32 fetch_constant_word_0_index = 6 * fetch_constant_index;
    if (instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
        instr.IsFilteringForced(use_computed_lod)) {
      forced_filtering_texture_mask_ |= UINT32_C(1) << fetch_constant_index;
    }
    if (instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
        instr.attributes.mip_filter == xenos::TextureFilter::kBaseMap) {
      base_map_fetch_texture_mask_ |= UINT32_C(1) << fetch_constant_index;
    }

    spv::Id sampler = spv::NoResult;
    spv::Id image_2d_array_unsigned = spv::NoResult;
    spv::Id image_2d_array_signed = spv::NoResult;
    spv::Id image_3d_unsigned = spv::NoResult;
    spv::Id image_3d_signed = spv::NoResult;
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
    if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
      image_3d_unsigned_index = FindOrAddTextureBinding(
          fetch_constant_index, xenos::FetchOpDimension::k3DOrStacked, false);
      image_3d_signed_index = FindOrAddTextureBinding(fetch_constant_index,
                                                      xenos::FetchOpDimension::k3DOrStacked, true);
      if (image_3d_unsigned_index == SIZE_MAX || image_3d_signed_index == SIZE_MAX) {
        bindings_set_up = false;
      }
    }
    if (!bindings_set_up) {
      StoreResult(instr.result, const_float_vectors_0[used_result_component_count - 1]);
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
    if (image_3d_unsigned_index != SIZE_MAX) {
      const TextureBinding& image_3d_unsigned_binding = texture_bindings_[image_3d_unsigned_index];
      image_3d_unsigned =
          builder_->createLoad(image_3d_unsigned_binding.variable, spv::NoPrecision);
    }
    if (image_3d_signed_index != SIZE_MAX) {
      const TextureBinding& image_3d_signed_binding = texture_bindings_[image_3d_signed_index];
      image_3d_signed = builder_->createLoad(image_3d_signed_binding.variable, spv::NoPrecision);
    }

    f32 offset_values[3] = {};
    if (instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch) {
      // Without the truncation the coordinates take the rounding offset. The face of a cube map
      // takes none.
      const f32 rounding_offset = coordinate_snap ? 0.0f : kTextureCoordinateRoundingOffset;
      offset_values[0] = instr.attributes.offset_x + rounding_offset;
      if (instr.dimension != xenos::FetchOpDimension::k1D) {
        offset_values[1] = instr.attributes.offset_y + rounding_offset;
      }
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        offset_values[2] = instr.attributes.offset_z + rounding_offset;
      }
    }
    u32 offsets_not_zero = 0b000;
    for (u32 i = 0; i < 3; ++i) {
      if (offset_values[i] != 0.0f) {
        offsets_not_zero |= 1 << i;
      }
    }

    u32 size_needed_components = offsets_not_zero;
    bool data_is_3d_needed = false;
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        if (instr.attributes.unnormalized_coordinates || coordinate_snap) {
          size_needed_components |= 0b0001;
        }
        break;
      case xenos::FetchOpDimension::k2D:
        if (instr.attributes.unnormalized_coordinates || coordinate_snap) {
          size_needed_components |= 0b0011;
        }
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        data_is_3d_needed = true;
        if (instr.attributes.unnormalized_coordinates || coordinate_snap ||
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
        if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD) {
          size_needed_components |= 0b0001;
        }
        size_needed_components &= 0b0011;
        break;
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
          builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      spv::Id data_dimension =
          builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_5,
                                builder_->makeUintConstant(fetch::kTextureDimensionField.offset),
                                builder_->makeUintConstant(fetch::kTextureDimensionField.width));
      data_is_3d = builder_->createBinOp(
          spv::Op::OpIEqual, type_bool, data_dimension,
          builder_->makeUintConstant(static_cast<unsigned int>(xenos::DataDimension::k3D)));
    }
    spv::Id size[3] = {};
    if (size_needed_components) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int((fetch_constant_word_0_index + 2) >> 2)));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(int((fetch_constant_word_0_index + 2) & 3)));
      spv::Id fetch_constant_word_2 = builder_->createLoad(
          builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D: {
          if (size_needed_components & 0b1) {
            size[0] =
                builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                                      builder_->makeUintConstant(fetch::kTextureSize1DField.offset),
                                      builder_->makeUintConstant(fetch::kTextureSize1DField.width));
          }
          REX_ASSERT((size_needed_components & 0b110) == 0);
        } break;
        case xenos::FetchOpDimension::k2D:
        case xenos::FetchOpDimension::kCube: {
          if (size_needed_components & 0b1) {
            size[0] = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize2DFields[0].offset),
                builder_->makeUintConstant(fetch::kTextureSize2DFields[0].width));
          }
          if (size_needed_components & 0b10) {
            size[1] = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize2DFields[1].offset),
                builder_->makeUintConstant(fetch::kTextureSize2DFields[1].width));
          }
          REX_ASSERT((size_needed_components & 0b100) == 0);
        } break;
        case xenos::FetchOpDimension::k3DOrStacked: {
          if (size_needed_components & 0b1) {
            spv::Id size_3d = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize3DFields[0].offset),
                builder_->makeUintConstant(fetch::kTextureSize3DFields[0].width));
            spv::Id size_2d = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize2DFields[0].offset),
                builder_->makeUintConstant(fetch::kTextureSize2DFields[0].width));
            REX_ASSERT(data_is_3d != spv::NoResult);
            size[0] =
                builder_->createTriOp(spv::Op::OpSelect, type_uint, data_is_3d, size_3d, size_2d);
          }
          if (size_needed_components & 0b10) {
            spv::Id size_3d = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize3DFields[1].offset),
                builder_->makeUintConstant(fetch::kTextureSize3DFields[1].width));
            spv::Id size_2d = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize2DFields[1].offset),
                builder_->makeUintConstant(fetch::kTextureSize2DFields[1].width));
            REX_ASSERT(data_is_3d != spv::NoResult);
            size[1] =
                builder_->createTriOp(spv::Op::OpSelect, type_uint, data_is_3d, size_3d, size_2d);
          }
          if (size_needed_components & 0b100) {
            spv::Id size_3d = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize3DFields[2].offset),
                builder_->makeUintConstant(fetch::kTextureSize3DFields[2].width));
            spv::Id size_2d = builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_2,
                builder_->makeUintConstant(fetch::kTextureSize2DFields[2].offset),
                builder_->makeUintConstant(fetch::kTextureSize2DFields[2].width));
            REX_ASSERT(data_is_3d != spv::NoResult);
            size[2] =
                builder_->createTriOp(spv::Op::OpSelect, type_uint, data_is_3d, size_3d, size_2d);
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
            builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        locked_mip_level = builder_->createTriOp(
            spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_4_mips,
            builder_->makeUintConstant(fetch::kTextureMipLimitFields[0].offset),
            builder_->makeUintConstant(fetch::kTextureMipLimitFields[0].width));
        mip_locked = builder_->createBinOp(
            spv::Op::OpIEqual, type_bool, locked_mip_level,
            builder_->createTriOp(
                spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_4_mips,
                builder_->makeUintConstant(fetch::kTextureMipLimitFields[1].offset),
                builder_->makeUintConstant(fetch::kTextureMipLimitFields[1].width)));
        locked_mip_level = SelectBaseMapLevel(instr, locked_mip_level);
      }
      {
        u32 size_remaining_components = size_needed_components;
        u32 size_component_index;
        while (rex::bit_scan_forward(size_remaining_components, &size_component_index)) {
          size_remaining_components &= ~(UINT32_C(1) << size_component_index);
          spv::Id& size_component_ref = size[size_component_index];
          size_component_ref = builder_->createBinOp(spv::Op::OpIAdd, type_uint, size_component_ref,
                                                     builder_->makeUintConstant(1));
          if (mip_locked != spv::NoResult) {
            size_component_ref = builder_->createTriOp(
                spv::Op::OpSelect, type_uint, mip_locked,
                builder_->CreateBinBuiltinCall(
                    type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax,
                    builder_->createBinOp(spv::Op::OpShiftRightLogical, type_uint,
                                          size_component_ref, locked_mip_level),
                    builder_->makeUintConstant(1)),
                size_component_ref);
          }
          size_component_ref =
              builder_->createUnaryOp(spv::Op::OpConvertUToF, type_float, size_component_ref);
        }
      }
    }

    const u32 coordinates_needed_components =
        (UINT32_C(1) << xenos::GetFetchOpDimensionComponentCount(instr.dimension)) - 1;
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
    spv::Id counts_texels[] = {spv::NoResult, spv::NoResult, spv::NoResult};
    if (instr.attributes.unnormalized_coordinates) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(const_int_0_);
      id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_0_index >> 2)));
      id_vector_temp_.push_back(builder_->makeIntConstant(int(fetch_constant_word_0_index & 3)));
      spv::Id fetch_constant_word_0 = builder_->createLoad(
          builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      for (u32 i = 0; i < 3; ++i) {
        if (!(coordinates_needed_components & (UINT32_C(1) << i)) || size[i] == spv::NoResult) {
          continue;
        }
        spv::Id clamp_mode = builder_->createTriOp(
            spv::Op::OpBitFieldUExtract, type_uint, fetch_constant_word_0,
            builder_->makeUintConstant(fetch::kTextureClampModeFields[i].offset),
            builder_->makeUintConstant(fetch::kTextureClampModeFields[i].width));
        spv::Id is_in_texels = builder_->createBinOp(
            spv::Op::OpINotEqual, type_bool,
            builder_->createBinOp(
                spv::Op::OpBitwiseAnd, type_uint,
                builder_->makeUintConstant(xenos::kUnnormalizedCoordinateClampModes),
                builder_->createBinOp(spv::Op::OpShiftLeftLogical, type_uint,
                                      builder_->makeUintConstant(1), clamp_mode)),
            const_uint_0_);
        counts_texels[i] = is_in_texels;
        unnormalized_scale[i] = builder_->createTriOp(spv::Op::OpSelect, type_float, is_in_texels,
                                                      const_float_1, size[i]);
        coordinates[i] = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                            coordinates[i], unnormalized_scale[i]);
      }
    }
    spv::Id texture_resolution_scaled = spv::NoResult;
    u32 revert_resolution_scale_axes = GetTextureResolutionScaleAxes(
        scaled_texture_offsets_, draw_resolution_scale_x_, draw_resolution_scale_y_);
    spv::Id const_texture_resolution_scale_reciprocal[] = {spv::NoResult, spv::NoResult};
    if (revert_resolution_scale_axes) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTexturesResolutionScaled));
      spv::Id textures_resolution_scaled = builder_->createLoad(
          builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      texture_resolution_scaled = builder_->createBinOp(
          spv::Op::OpINotEqual, type_bool,
          builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, textures_resolution_scaled,
                                builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index)),
          const_uint_0_);
      if (revert_resolution_scale_axes & 0b001) {
        const_texture_resolution_scale_reciprocal[0] =
            builder_->makeFloatConstant(1.0f / static_cast<f32>(draw_resolution_scale_x_));
      }
      if (revert_resolution_scale_axes & 0b010) {
        const_texture_resolution_scale_reciprocal[1] =
            builder_->makeFloatConstant(1.0f / static_cast<f32>(draw_resolution_scale_y_));
      }
    }

    const bool has_face_offset = instr.HasFaceOffset();
    {
      CubeFace cube_face = {};
      // The face coordinates before the offset and the offsets over the size, of has_face_offset.
      spv::Id face_coordinates[2] = {spv::NoResult, spv::NoResult};
      spv::Id face_offsets[2] = {spv::NoResult, spv::NoResult};
      for (u32 i = 0; i <= static_cast<u32>(instr.dimension != xenos::FetchOpDimension::k1D); ++i) {
        spv::Id& coordinate_ref = coordinates[i];
        spv::Id component_offset = offset_values[i] != 0.0f
                                       ? builder_->makeFloatConstant(offset_values[i])
                                       : spv::NoResult;
        if (component_offset != spv::NoResult && texture_resolution_scaled != spv::NoResult &&
            (revert_resolution_scale_axes & (UINT32_C(1) << i))) {
          spv::Id component_offset_resolution_scaled =
              builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, component_offset,
                                                 const_texture_resolution_scale_reciprocal[i]);
          component_offset =
              builder_->createTriOp(spv::Op::OpSelect, type_float, texture_resolution_scaled,
                                    component_offset_resolution_scaled, component_offset);
        }
        spv::Id size_component = size[i];
        if (has_face_offset) {
          face_coordinates[i] = coordinate_ref;
          if (instr.attributes.unnormalized_coordinates) {
            face_coordinates[i] = builder_->CreateNoContractionBinOp(
                spv::Op::OpFDiv, type_float, coordinate_ref, size_component);
          }
          face_offsets[i] =
              component_offset == spv::NoResult
                  ? const_float_0
                  : builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float,
                                                       component_offset, size_component);
        }
        if (instr.attributes.unnormalized_coordinates) {
          if (component_offset != spv::NoResult) {
            coordinate_ref = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float,
                                                                coordinate_ref, component_offset);
          }
          REX_ASSERT(size_component != spv::NoResult);
          coordinate_ref = builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float,
                                                              coordinate_ref, size_component);
        } else {
          if (component_offset != spv::NoResult) {
            REX_ASSERT(size_component != spv::NoResult);
            spv::Id component_offset_normalized = builder_->CreateNoContractionBinOp(
                spv::Op::OpFDiv, type_float, component_offset, size_component);
            coordinate_ref = builder_->CreateNoContractionBinOp(
                spv::Op::OpFAdd, type_float, coordinate_ref, component_offset_normalized);
          }
        }
      }
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        spv::Id& z_coordinate_ref = coordinates[2];
        spv::Id z_offset = offset_values[2] != 0.0f ? builder_->makeFloatConstant(offset_values[2])
                                                    : spv::NoResult;
        spv::Id z_size = size[2];
        if (instr.attributes.unnormalized_coordinates) {
          if (z_offset != spv::NoResult) {
            z_coordinate_ref = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float,
                                                                  z_coordinate_ref, z_offset);
          }
          REX_ASSERT(data_is_3d != spv::NoResult);
          SPIRVBuilder::IfBuilder if_data_is_3d(data_is_3d, spv::SelectionControlMask::DontFlatten,
                                                *builder_);
          spv::Id z_3d;
          {
            REX_ASSERT(z_size != spv::NoResult);
            z_3d = builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float, z_coordinate_ref,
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
                                         spv::SelectionControlMask::DontFlatten);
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
                  builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float, z_offset, z_size);
              z_3d = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, z_3d,
                                                        z_offset_normalized);
            }
            builder_->createBranch(false, &block_dimension_merge);
          }
          builder_->setBuildPoint(&block_dimension_stacked);
          spv::Id z_stacked = z_coordinate_ref;
          REX_ASSERT(z_size != spv::NoResult);
          z_stacked =
              builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, z_stacked, z_size);
          if (z_offset != spv::NoResult) {
            z_stacked = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, z_stacked,
                                                           z_offset);
          }
          builder_->createBranch(false, &block_dimension_merge);
          builder_->setBuildPoint(&block_dimension_merge);
          {
            std::unique_ptr<spv::Instruction> z_phi_op = std::make_unique<spv::Instruction>(
                builder_->getUniqueId(), type_float, spv::Op::OpPhi);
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
              spv::Op::OpFAdd, type_float, coordinates[i], builder_->makeFloatConstant(-1.0f));
        }
        // The integer part of the magnitude, and the first face for what isn't one.
        spv::Id face = builder_->CreateUnaryBuiltinCall(
            type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
            builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450FAbs,
                                             coordinates[2]));
        coordinates[2] =
            builder_->createTriOp(spv::Op::OpSelect, type_float,
                                  builder_->createBinOp(spv::Op::OpFOrdLessThan, type_bool, face,
                                                        builder_->makeFloatConstant(6.0f)),
                                  face, const_float_0);
        if (use_computed_lod && !instr.attributes.use_register_gradients) {
          cube_face = GetCubeFace(coordinates);
        }
        // The gradients are taken before the limit.
        if (has_face_offset) {
          for (u32 i = 0; i < 2; ++i) {
            coordinates[i] =
                GetOffsetFaceCoordinate(face_coordinates[i], face_offsets[i], coordinates[i],
                                        counts_texels[i], coordinate_snap);
          }
        }
      }

      id_vector_temp_.clear();
      id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTextureSwizzledSigns));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(static_cast<int>(fetch_constant_index >> 4)));
      id_vector_temp_.push_back(
          builder_->makeIntConstant(static_cast<int>((fetch_constant_index >> 2) & 3)));
      spv::Id swizzled_signs_word = builder_->createLoad(
          builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_system_constants_,
                                      id_vector_temp_),
          spv::NoPrecision);
      u32 swizzled_signs_word_offset = 8 * (fetch_constant_index & 3);

      spv::Builder::TextureParameters texture_parameters = {};

      if (instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD) {
        spv::Id swizzled_signs_all_signed = builder_->createBinOp(
            spv::Op::OpIEqual, type_bool,
            builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, swizzled_signs_word,
                                  builder_->makeUintConstant(swizzled_signs_word_offset),
                                  builder_->makeUintConstant(8)),
            builder_->makeUintConstant(std::to_underlying(xenos::TextureSign::kSigned) *
                                       0b01010101));

        // OpSampledImage must be in the same block as its use.
        if (instr.dimension == xenos::FetchOpDimension::kCube) {
          // The host would take the derivatives of the layers rather than across the faces.
          REX_ASSERT(size[0] != spv::NoResult);
          builder_->addCapability(spv::Capability::DerivativeControl);
          spv::Id cube_gradient_h = GetCubeFaceGradient(
              cube_face,
              builder_->createUnaryOp(spv::Op::OpDPdxCoarse, type_float3, cube_face.direction));
          spv::Id cube_gradient_v = GetCubeFaceGradient(
              cube_face,
              builder_->createUnaryOp(spv::Op::OpDPdyCoarse, type_float3, cube_face.direction));
          result[0] =
              GetIsotropicLOD(type_float2, cube_gradient_h, cube_gradient_v,
                              builder_->smearScalar(spv::NoPrecision, size[0], type_float2));
        } else if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          REX_ASSERT(data_is_3d != spv::NoResult);
          SPIRVBuilder::IfBuilder if_data_is_3d(data_is_3d, spv::SelectionControlMask::DontFlatten,
                                                *builder_);
          spv::Id lod_3d;
          {
            id_vector_temp_.clear();
            for (u32 i = 0; i < 3; ++i) {
              id_vector_temp_.push_back(coordinates[i]);
            }
            texture_parameters.coords =
                builder_->createCompositeConstruct(type_float3, id_vector_temp_);
            lod_3d = QueryTextureLOD(texture_parameters, image_3d_unsigned, image_3d_signed,
                                     sampler, swizzled_signs_all_signed);
          }
          if_data_is_3d.MakeBeginElse();
          spv::Id lod_stacked;
          {
            id_vector_temp_.clear();
            for (u32 i = 0; i < 2; ++i) {
              id_vector_temp_.push_back(coordinates[i]);
            }
            texture_parameters.coords =
                builder_->createCompositeConstruct(type_float2, id_vector_temp_);
            lod_stacked =
                QueryTextureLOD(texture_parameters, image_2d_array_unsigned, image_2d_array_signed,
                                sampler, swizzled_signs_all_signed);
          }
          if_data_is_3d.MakeEndIf();
          result[0] = if_data_is_3d.CreateMergePhi(lod_3d, lod_stacked);
        } else {
          id_vector_temp_.clear();
          for (u32 i = 0; i < 2; ++i) {
            id_vector_temp_.push_back(coordinates[i]);
          }
          texture_parameters.coords =
              builder_->createCompositeConstruct(type_float2, id_vector_temp_);
          result[0] = QueryTextureLOD(texture_parameters, image_2d_array_unsigned,
                                      image_2d_array_signed, sampler, swizzled_signs_all_signed);
        }
      } else {
        REX_ASSERT(instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch);

        spv::Id swizzled_signs[4] = {};
        spv::Id result_is_signed[4] = {};
        spv::Id is_all_signed = spv::NoResult;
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
                spv::Op::OpBitFieldUExtract, type_uint, swizzled_signs_word,
                builder_->makeUintConstant(swizzled_signs_word_offset + 2 * result_component_index),
                const_uint_2);
            swizzled_signs[result_component_index] = result_component_sign;
            spv::Id is_component_signed = builder_->createBinOp(
                spv::Op::OpIEqual, type_bool, result_component_sign, const_uint_sign_signed);
            result_is_signed[result_component_index] = is_component_signed;
            if (is_all_signed != spv::NoResult) {
              is_all_signed = builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool, is_all_signed,
                                                    is_component_signed);
            } else {
              is_all_signed = is_component_signed;
            }
            if (is_any_signed != spv::NoResult) {
              is_any_signed = builder_->createBinOp(spv::Op::OpLogicalOr, type_bool, is_any_signed,
                                                    is_component_signed);
            } else {
              is_any_signed = is_component_signed;
            }
          }
        }
        spv::Id is_any_unsigned =
            builder_->createUnaryOp(spv::Op::OpLogicalNot, type_bool, is_all_signed);

        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 3) >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 3) & 3)));
        spv::Id fetch_constant_word_3 = builder_->createLoad(
            builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        spv::Id fetch_constant_word_3_signed =
            builder_->createUnaryOp(spv::Op::OpBitcast, type_int, fetch_constant_word_3);

        id_vector_temp_.clear();
        id_vector_temp_.push_back(const_int_0_);
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 4) >> 2)));
        id_vector_temp_.push_back(
            builder_->makeIntConstant(int((fetch_constant_word_0_index + 4) & 3)));
        spv::Id fetch_constant_word_4 = builder_->createLoad(
            builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        spv::Id fetch_constant_word_4_signed =
            builder_->createUnaryOp(spv::Op::OpBitcast, type_int, fetch_constant_word_4);

        spv::Id lod = builder_->CreateNoContractionBinOp(
            spv::Op::OpFMul, type_float,
            builder_->createUnaryOp(
                spv::Op::OpConvertSToF, type_float,
                builder_->createTriOp(
                    spv::Op::OpBitFieldSExtract, type_int, fetch_constant_word_4_signed,
                    builder_->makeUintConstant(fetch::kTextureLODBiasField.offset),
                    builder_->makeUintConstant(fetch::kTextureLODBiasField.width))),
            builder_->makeFloatConstant(1.0f / 32.0f));
        // A vertex shader's computed LOD without register gradients is that of zero gradients,
        // which the register LOD doesn't bias.
        if (instr.attributes.use_register_lod &&
            !(instr.attributes.use_computed_lod && !use_computed_lod)) {
          lod = builder_->CreateNoContractionBinOp(
              spv::Op::OpFAdd, type_float,
              builder_->createLoad(var_main_tfetch_lod_, spv::NoPrecision), lod);
        }
        if (instr.attributes.lod_bias != 0.0f) {
          lod = builder_->CreateNoContractionBinOp(
              spv::Op::OpFAdd, type_float, lod,
              builder_->makeFloatConstant(instr.attributes.lod_bias));
        }

        spv::Id gradients_h = spv::NoResult, gradients_v = spv::NoResult;
        if (use_computed_lod) {
          // The LOD scales the gradients of both axes by a power of 2.
          spv::Id lod_gradient_scale = builder_->CreateUnaryBuiltinCall(
              type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2, lod);
          auto normalize_gradient = [&](spv::Id gradient, u32 axis) {
            REX_ASSERT(size[axis] != spv::NoResult && unnormalized_scale[axis] != spv::NoResult);
            return builder_->CreateNoContractionBinOp(
                spv::Op::OpFDiv, type_float,
                builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, gradient,
                                                   unnormalized_scale[axis]),
                size[axis]);
          };
          // Register gradients of a cube map are those of its two face coordinates, as of a 2D
          // texture.
          const bool has_face_gradients = instr.dimension == xenos::FetchOpDimension::kCube &&
                                          instr.attributes.use_register_gradients;
          switch (has_face_gradients ? xenos::FetchOpDimension::k2D : instr.dimension) {
            case xenos::FetchOpDimension::k1D: {
              spv::Id gradient_h_1d, gradient_v_1d;
              if (instr.attributes.use_register_gradients) {
                id_vector_temp_.clear();
                id_vector_temp_.push_back(const_int_0_);
                gradient_h_1d = builder_->createLoad(
                    builder_->CreateAccessChain(spv::StorageClass::Function,
                                                var_main_tfetch_gradients_h_, id_vector_temp_),
                    spv::NoPrecision);
                gradient_v_1d = builder_->createLoad(
                    builder_->CreateAccessChain(spv::StorageClass::Function,
                                                var_main_tfetch_gradients_v_, id_vector_temp_),
                    spv::NoPrecision);
                if (instr.attributes.unnormalized_coordinates) {
                  REX_ASSERT(size[0] != spv::NoResult);
                  gradient_h_1d = normalize_gradient(gradient_h_1d, 0);
                  gradient_v_1d = normalize_gradient(gradient_v_1d, 0);
                }
              } else {
                builder_->addCapability(spv::Capability::DerivativeControl);
                gradient_h_1d =
                    builder_->createUnaryOp(spv::Op::OpDPdxCoarse, type_float, coordinates[0]);
                gradient_v_1d =
                    builder_->createUnaryOp(spv::Op::OpDPdyCoarse, type_float, coordinates[0]);
              }
              gradient_h_1d = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                                 gradient_h_1d, lod_gradient_scale);
              gradient_v_1d = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                                 gradient_v_1d, lod_gradient_scale);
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
                builder_->addCapability(spv::Capability::DerivativeControl);
                gradients_h = builder_->createUnaryOp(spv::Op::OpDPdxCoarse, type_float2,
                                                      gradient_coordinate_vector);
                gradients_v = builder_->createUnaryOp(spv::Op::OpDPdyCoarse, type_float2,
                                                      gradient_coordinate_vector);
              }
              gradients_h = builder_->CreateNoContractionBinOp(
                  spv::Op::OpVectorTimesScalar, type_float2, gradients_h, lod_gradient_scale);
              gradients_v = builder_->CreateNoContractionBinOp(
                  spv::Op::OpVectorTimesScalar, type_float2, gradients_v, lod_gradient_scale);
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
                builder_->addCapability(spv::Capability::DerivativeControl);
                gradients_h = builder_->createUnaryOp(spv::Op::OpDPdxCoarse, type_float3,
                                                      gradient_coordinate_vector);
                gradients_v = builder_->createUnaryOp(spv::Op::OpDPdyCoarse, type_float3,
                                                      gradient_coordinate_vector);
              }
              gradients_h = builder_->CreateNoContractionBinOp(
                  spv::Op::OpVectorTimesScalar, type_float3, gradients_h, lod_gradient_scale);
              gradients_v = builder_->CreateNoContractionBinOp(
                  spv::Op::OpVectorTimesScalar, type_float3, gradients_v, lod_gradient_scale);
            } break;
            case xenos::FetchOpDimension::kCube: {
              builder_->addCapability(spv::Capability::DerivativeControl);
              gradients_h =
                  builder_->createUnaryOp(spv::Op::OpDPdxCoarse, type_float3, cube_face.direction);
              gradients_v =
                  builder_->createUnaryOp(spv::Op::OpDPdyCoarse, type_float3, cube_face.direction);
              gradients_h = builder_->CreateNoContractionBinOp(
                  spv::Op::OpVectorTimesScalar, type_float2,
                  GetCubeFaceGradient(cube_face, gradients_h), lod_gradient_scale);
              gradients_v = builder_->CreateNoContractionBinOp(
                  spv::Op::OpVectorTimesScalar, type_float2,
                  GetCubeFaceGradient(cube_face, gradients_v), lod_gradient_scale);
            } break;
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
            builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_system_constants_,
                                        id_vector_temp_),
            spv::NoPrecision);
        // Whether a single texel is sampled.
        spv::Id is_point_sampled =
            instr.IsPointSamplingPossible(use_computed_lod)
                ? builder_->createBinOp(
                      spv::Op::OpINotEqual, type_bool,
                      builder_->createBinOp(
                          spv::Op::OpBitwiseAnd, type_uint, conversion_bits,
                          builder_->makeUintConstant(kTextureConversionPointSampledBit)),
                      const_uint_0_)
                : builder_->makeBoolConstant(false);
        if (coordinate_snap) {
          // The host texels of the axes.
          const u32 snap_axis_count = xenos::GetFetchOpDimensionComponentCount(instr.dimension);
          spv::Id snap_size[3] = {size[0], size[1], size[2]};
          if (instr.dimension != xenos::FetchOpDimension::k1D &&
              (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1)) {
            spv::Id resolution_scaled = texture_resolution_scaled;
            if (resolution_scaled == spv::NoResult) {
              id_vector_temp_.clear();
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(kSystemConstantTexturesResolutionScaled));
              resolution_scaled = builder_->createBinOp(
                  spv::Op::OpINotEqual, type_bool,
                  builder_->createBinOp(
                      spv::Op::OpBitwiseAnd, type_uint,
                      builder_->createLoad(
                          builder_->CreateAccessChain(spv::StorageClass::Uniform,
                                                      uniform_system_constants_, id_vector_temp_),
                          spv::NoPrecision),
                      builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index)),
                  const_uint_0_);
            }
            for (u32 i = 0; i < 2; ++i) {
              u32 axis_scale = i ? draw_resolution_scale_y_ : draw_resolution_scale_x_;
              if (axis_scale > 1) {
                snap_size[i] = builder_->createTriOp(
                    spv::Op::OpSelect, type_float, resolution_scaled,
                    builder_->CreateNoContractionBinOp(
                        spv::Op::OpFMul, type_float, size[i],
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
            spv::Id texel = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                               coordinates[i], snap_size[i]);
            if (i == 2) {
              // The layers of a stacked texture aren't normalized.
              texel = builder_->createTriOp(spv::Op::OpSelect, type_float, data_is_3d, texel,
                                            coordinates[i]);
            }
            // NaN takes the limit of its sign.
            spv::Id texel_sign =
                builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint,
                                      builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, texel),
                                      builder_->makeUintConstant(UINT32_C(0x80000000)));
            texel = builder_->createUnaryOp(
                spv::Op::OpBitcast, type_float,
                builder_->createBinOp(
                    spv::Op::OpBitwiseOr, type_uint,
                    builder_->createUnaryOp(
                        spv::Op::OpBitcast, type_uint,
                        builder_->CreateBinBuiltinCall(
                            type_float, ext_inst_glsl_std_450_, GLSLstd450NMin,
                            builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                             GLSLstd450FAbs, texel),
                            builder_->makeFloatConstant(kTextureCoordinateMax))),
                    texel_sign));
            texel = builder_->CreateNoContractionBinOp(
                spv::Op::OpFMul, type_float,
                builder_->CreateUnaryBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450Trunc,
                    builder_->CreateNoContractionBinOp(
                        spv::Op::OpFMul, type_float,
                        builder_->CreateNoContractionBinOp(
                            spv::Op::OpFAdd, type_float, texel,
                            builder_->CreateNoContractionBinOp(
                                spv::Op::OpFMul, type_float,
                                builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                                 GLSLstd450FSign, texel),
                                builder_->CreateNoContractionBinOp(
                                    spv::Op::OpFMul, type_float, snap_size[i],
                                    builder_->makeFloatConstant(
                                        kTextureCoordinateInterpolationError)))),
                        builder_->makeFloatConstant(kTextureCoordinateFractions))),
                builder_->makeFloatConstant(1.0f / kTextureCoordinateFractions));
            spv::Id normalized = builder_->CreateNoContractionBinOp(
                spv::Op::OpFDiv, type_float,
                builder_->CreateNoContractionBinOp(
                    spv::Op::OpFAdd, type_float, texel,
                    builder_->makeFloatConstant(kTextureCoordinateRoundingOffset)),
                snap_size[i]);
            coordinates[i] = i == 2 ? builder_->createTriOp(spv::Op::OpSelect, type_float,
                                                            data_is_3d, normalized, texel)
                                    : normalized;
          }
        }
        {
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
              builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                          id_vector_temp_),
              spv::NoPrecision);
          const u32 clamped_axis_count =
              is_cube ? 2 : xenos::GetFetchOpDimensionComponentCount(instr.dimension);
          if (is_cube && !instr.HasFaceOffset()) {
            // The clamp modes apply to what the filter takes past an edge of the face.
            for (u32 i = 0; i < clamped_axis_count; ++i) {
              coordinates[i] = builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                              GLSLstd450NClamp, coordinates[i],
                                                              const_float_0, const_float_1);
            }
          }
          // Uniform, so branching.
          SPIRVBuilder::IfBuilder if_clamped(
              builder_->createBinOp(
                  spv::Op::OpINotEqual, type_bool,
                  builder_->createBinOp(
                      spv::Op::OpBitwiseAnd, type_uint, fetch_constant_word_0,
                      builder_->makeUintConstant(
                          fetch::GetTextureCoordinateClampBits(clamped_axis_count))),
                  const_uint_0_),
              spv::SelectionControlMask::DontFlatten, *builder_);
          spv::Id clamped[3] = {};
          for (u32 i = 0; i < clamped_axis_count; ++i) {
            REX_ASSERT(size[i] != spv::NoResult);
            // Clamp modes are 3 bits per axis from bit 10.
            auto clamp_mode_bits_equal = [&](u32 mask, u32 bits) {
              spv::Id is_equal = builder_->createBinOp(
                  spv::Op::OpIEqual, type_bool,
                  builder_->createBinOp(
                      spv::Op::OpBitwiseAnd, type_uint, fetch_constant_word_0,
                      builder_->makeUintConstant(mask << fetch::kTextureClampModeFields[i].offset)),
                  builder_->makeUintConstant(bits << fetch::kTextureClampModeFields[i].offset));
              // The clamp mode of the layers of a stacked texture is applied to their indices.
              return i == 2 ? builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool, is_equal,
                                                    data_is_3d)
                            : is_equal;
            };
            // kMirrorClampToHalfway and kMirrorClampToBorder. Nothing before the center of the
            // first texel, where the filter would take the border.
            clamped[i] = builder_->createTriOp(
                spv::Op::OpSelect, type_float, clamp_mode_bits_equal(0b101, 0b101),
                builder_->CreateBinBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                    builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                     GLSLstd450FAbs, coordinates[i]),
                    builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float,
                                                       builder_->makeFloatConstant(0.5f), size[i])),
                coordinates[i]);
            // kClampToHalfway and kMirrorClampToHalfway. Point sampling takes the last texel.
            clamped[i] = builder_->createTriOp(
                spv::Op::OpSelect, type_float, clamp_mode_bits_equal(0b110, 0b100),
                builder_->CreateTriBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, clamped[i], const_float_0,
                    builder_->CreateNoContractionBinOp(
                        spv::Op::OpFSub, type_float, const_float_1,
                        builder_->CreateNoContractionBinOp(
                            spv::Op::OpFDiv, type_float,
                            builder_->makeFloatConstant(kTextureCoordinateRoundingOffset),
                            size[i]))),
                clamped[i]);
          }
          if_clamped.MakeEndIf();
          for (u32 i = 0; i < clamped_axis_count; ++i) {
            coordinates[i] = if_clamped.CreateMergePhi(clamped[i], coordinates[i]);
          }
        }

        spv::ImageOperandsMask image_operands_mask =
            use_computed_lod ? spv::ImageOperandsMask::Grad : spv::ImageOperandsMask::Lod;
        spv::Id sample_result_unsigned, sample_result_signed;
        if (!use_computed_lod) {
          texture_parameters.lod = lod;
        }
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          REX_ASSERT(data_is_3d != spv::NoResult && size[2] != spv::NoResult);
          const bool vol_filter_always_linear = instr.IsVolumeFilterAlwaysLinear();
          const bool vol_filter_always_point = instr.IsVolumeFilterAlwaysPoint();
          auto extract = [&](spv::Id word, const fetch::TextureFetchField& field) {
            return builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, word,
                                         builder_->makeUintConstant(field.offset),
                                         builder_->makeUintConstant(field.width));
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
              id_vector_temp_.push_back(builder_->createTriOp(spv::Op::OpSelect, type_float,
                                                              data_is_3d, size[2], const_float_0));
              vol_lod =
                  GetIsotropicLOD(type_float3, gradients_h, gradients_v,
                                  builder_->createCompositeConstruct(type_float3, id_vector_temp_));
            }
            if (!vol_filter_always_point) {
              // VolMagFilter and VolMinFilter in bits 0 and 1 of word 4.
              auto filter_is_linear = [&](xenos::TextureFilter filter,
                                          const fetch::TextureFetchField& field) {
                return filter == xenos::TextureFilter::kUseFetchConst
                           ? builder_->createBinOp(
                                 spv::Op::OpINotEqual, type_bool,
                                 builder_->createBinOp(
                                     spv::Op::OpBitwiseAnd, type_uint, fetch_constant_word_4,
                                     builder_->makeUintConstant(UINT32_C(1) << field.offset)),
                                 const_uint_0_)
                           : builder_->makeBoolConstant(filter == xenos::TextureFilter::kLinear);
              };
              spv::Id vol_min_filter_is_linear = filter_is_linear(
                  instr.attributes.vol_min_filter, fetch::kTextureVolumeFilterFields[1]);
              spv::Id vol_mag_filter_is_linear = filter_is_linear(
                  instr.attributes.vol_mag_filter, fetch::kTextureVolumeFilterFields[0]);
              vol_filter_is_linear =
                  builder_->createTriOp(spv::Op::OpSelect, type_bool,
                                        builder_->createBinOp(spv::Op::OpFOrdGreaterThan, type_bool,
                                                              vol_lod, const_float_0),
                                        vol_min_filter_is_linear, vol_mag_filter_is_linear);
            }
          }
          SPIRVBuilder::IfBuilder if_data_is_3d(data_is_3d, spv::SelectionControlMask::DontFlatten,
                                                *builder_);
          spv::Id sample_result_unsigned_3d, sample_result_signed_3d;
          {
            spv::Id coordinate_z_3d = coordinates[2];
            if (!vol_filter_always_linear) {
              // The host filters the depth like the other axes, so the center of the slice in the
              // nearest of the levels in bits 2:5 to 6:9 of word 4 if it's point sampled.
              spv::Id level = const_float_0;
              if (instr.attributes.mip_filter != xenos::TextureFilter::kBaseMap) {
                spv::Id mip_min_level = builder_->createUnaryOp(
                    spv::Op::OpConvertUToF, type_float,
                    extract(fetch_constant_word_4, fetch::kTextureMipLimitFields[0]));
                spv::Id mip_max_level = builder_->CreateBinBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                    builder_->createUnaryOp(
                        spv::Op::OpConvertUToF, type_float,
                        extract(fetch_constant_word_4, fetch::kTextureMipLimitFields[1])),
                    mip_min_level);
                level = builder_->CreateUnaryBuiltinCall(
                    type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                    builder_->CreateNoContractionBinOp(
                        spv::Op::OpFAdd, type_float,
                        builder_->CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                       GLSLstd450NClamp, vol_lod, mip_min_level,
                                                       mip_max_level),
                        builder_->makeFloatConstant(0.5f)));
              }
              if (instr.attributes.mip_filter == xenos::TextureFilter::kBaseMap ||
                  instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst) {
                level = builder_->createUnaryOp(
                    spv::Op::OpConvertUToF, type_float,
                    SelectBaseMapLevel(
                        instr, builder_->createUnaryOp(spv::Op::OpConvertFToU, type_uint, level)));
              }
              spv::Id level_depth = builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                      builder_->CreateNoContractionBinOp(
                          spv::Op::OpFMul, type_float, size[2],
                          builder_->CreateUnaryBuiltinCall(
                              type_float, ext_inst_glsl_std_450_, GLSLstd450Exp2,
                              builder_->CreateNoContractionUnaryOp(spv::Op::OpFNegate, type_float,
                                                                   level)))),
                  const_float_1);
              spv::Id slice_center = builder_->CreateNoContractionBinOp(
                  spv::Op::OpFDiv, type_float,
                  builder_->CreateNoContractionBinOp(
                      spv::Op::OpFAdd, type_float,
                      builder_->CreateUnaryBuiltinCall(
                          type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                          builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                             coordinate_z_3d, level_depth)),
                      builder_->makeFloatConstant(0.5f)),
                  level_depth);
              coordinate_z_3d =
                  vol_filter_always_point
                      ? slice_center
                      : builder_->createTriOp(spv::Op::OpSelect, type_float, vol_filter_is_linear,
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
            auto load_fetch_constant_word = [&](u32 word_offset) {
              id_vector_temp_.clear();
              id_vector_temp_.push_back(const_int_0_);
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(int((fetch_constant_word_0_index + word_offset) >> 2)));
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(int((fetch_constant_word_0_index + word_offset) & 3)));
              return builder_->createLoad(
                  builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_fetch_constants_,
                                              id_vector_temp_),
                  spv::NoPrecision);
            };
            // The clamp mode of Z in bits 16:18 of word 0. The host clamps to the edge.
            spv::Id layer_clamp_mode =
                extract(load_fetch_constant_word(0), fetch::kTextureClampModeFields[2]);
            // Modes 6 and 7 take the border, and modes 4 and 5 too with linear filtering.
            spv::Id layer_border_clamp_mode =
                builder_->makeUintConstant(std::to_underlying(xenos::ClampMode::kClampToBorder));
            if (!vol_filter_always_point) {
              spv::Id halfway_clamp_mode =
                  builder_->makeUintConstant(std::to_underlying(xenos::ClampMode::kClampToHalfway));
              layer_border_clamp_mode =
                  vol_filter_always_linear
                      ? halfway_clamp_mode
                      : builder_->createTriOp(spv::Op::OpSelect, type_uint, vol_filter_is_linear,
                                              halfway_clamp_mode, layer_border_clamp_mode);
            }
            spv::Id layer_clamp_z_uses_border = builder_->createBinOp(
                spv::Op::OpUGreaterThanEqual, type_bool, layer_clamp_mode, layer_border_clamp_mode);
            spv::Id layer_count = size[2];
            // Repeat and mirrored repeat wrap the coordinate before the half layer of linear
            // filtering and the clamp below, which would lose the layer of a large one. NaN and
            // infinities wrap to 0. For linear filtering, mirrored repeat folds the coordinate into
            // the first half of the period, and repeat adds a period to make it positive before the
            // weight cut. The halfway modes clamp a linear coordinate between 0 and the layer
            // count, kMirrorClampToHalfway its magnitude. A point filter chosen by the fetch
            // constant takes the coordinate plus a period in both repeat modes and reads the same
            // layer.
            spv::Id layer_clamp_mode_is_mirrored_repeat = builder_->createBinOp(
                spv::Op::OpIEqual, type_bool, layer_clamp_mode,
                builder_->makeUintConstant(std::to_underlying(xenos::ClampMode::kMirroredRepeat)));
            spv::Id layer_period = builder_->CreateNoContractionBinOp(
                spv::Op::OpFMul, type_float, layer_count,
                builder_->createTriOp(spv::Op::OpSelect, type_float,
                                      layer_clamp_mode_is_mirrored_repeat,
                                      builder_->makeFloatConstant(2.0f), const_float_1));
            spv::Id layer_coordinate_wrapped = builder_->CreateNoContractionBinOp(
                spv::Op::OpFSub, type_float, coordinates[2],
                builder_->CreateNoContractionBinOp(
                    spv::Op::OpFMul, type_float,
                    builder_->CreateUnaryBuiltinCall(
                        type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                        builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float,
                                                           coordinates[2], layer_period)),
                    layer_period));
            layer_coordinate_wrapped = builder_->createTriOp(
                spv::Op::OpSelect, type_float,
                builder_->createBinOp(
                    spv::Op::OpFOrdLessThan, type_bool,
                    builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                     GLSLstd450FAbs, coordinates[2]),
                    builder_->makeFloatConstant(kTextureCoordinateMax)),
                layer_coordinate_wrapped, const_float_0);
            spv::Id layer_coordinate_unwrapped = coordinates[2];
            if (!vol_filter_always_point) {
              spv::Id layer_fold = layer_clamp_mode_is_mirrored_repeat;
              spv::Id layer_clamp_mode_is_halfway = builder_->createBinOp(
                  spv::Op::OpIEqual, type_bool,
                  builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, layer_clamp_mode,
                                        builder_->makeUintConstant(0b110)),
                  builder_->makeUintConstant(
                      std::to_underlying(xenos::ClampMode::kClampToHalfway)));
              if (!vol_filter_always_linear) {
                layer_fold = builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool, layer_fold,
                                                   vol_filter_is_linear);
                layer_clamp_mode_is_halfway =
                    builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool,
                                          layer_clamp_mode_is_halfway, vol_filter_is_linear);
              }
              layer_coordinate_wrapped = builder_->createTriOp(
                  spv::Op::OpSelect, type_float, layer_fold,
                  builder_->CreateBinBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450NMin, layer_coordinate_wrapped,
                      builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float, layer_period,
                                                         layer_coordinate_wrapped)),
                  builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float,
                                                     layer_coordinate_wrapped, layer_period));
              layer_coordinate_unwrapped = builder_->createTriOp(
                  spv::Op::OpSelect, type_float, layer_clamp_mode_is_halfway,
                  builder_->CreateTriBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp,
                      builder_->createTriOp(
                          spv::Op::OpSelect, type_float,
                          builder_->createBinOp(spv::Op::OpIEqual, type_bool, layer_clamp_mode,
                                                builder_->makeUintConstant(std::to_underlying(
                                                    xenos::ClampMode::kMirrorClampToHalfway))),
                          builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                           GLSLstd450FAbs, coordinates[2]),
                          coordinates[2]),
                      const_float_0, layer_count),
                  coordinates[2]);
            }
            spv::Id layer_coordinate = builder_->createTriOp(
                spv::Op::OpSelect, type_float,
                builder_->createBinOp(spv::Op::OpULessThanEqual, type_bool, layer_clamp_mode,
                                      builder_->makeUintConstant(
                                          std::to_underlying(xenos::ClampMode::kMirroredRepeat))),
                layer_coordinate_wrapped, layer_coordinate_unwrapped);
            if (!vol_filter_always_point) {
              // Linear filtering blends the layers with their centers around the coordinate,
              // without its rounding offset, with the weight cut toward zero to 1/32 of a layer.
              spv::Id layer_coordinate_linear = builder_->CreateNoContractionBinOp(
                  spv::Op::OpFAdd, type_float, layer_coordinate,
                  builder_->makeFloatConstant(
                      coordinate_snap ? -0.5f : -0.5f - kTextureCoordinateRoundingOffset));
              layer_coordinate_linear = builder_->CreateNoContractionBinOp(
                  spv::Op::OpFMul, type_float,
                  builder_->CreateUnaryBuiltinCall(
                      type_float, ext_inst_glsl_std_450_, GLSLstd450Trunc,
                      builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float,
                                                         layer_coordinate_linear,
                                                         builder_->makeFloatConstant(32.0f))),
                  builder_->makeFloatConstant(1.0f / 32.0f));
              layer_coordinate =
                  vol_filter_always_linear
                      ? layer_coordinate_linear
                      : builder_->createTriOp(spv::Op::OpSelect, type_float, vol_filter_is_linear,
                                              layer_coordinate_linear, layer_coordinate);
            }
            // With the fraction exact, and without infinities and NaN.
            layer_coordinate = builder_->CreateTriBuiltinCall(
                type_float, ext_inst_glsl_std_450_, GLSLstd450NClamp, layer_coordinate,
                builder_->makeFloatConstant(-static_cast<f32>(1 << 16)),
                builder_->makeFloatConstant(static_cast<f32>(1 << 16)));
            spv::Id layer_0 = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                                               GLSLstd450Floor, layer_coordinate);
            auto address_layer = [&](spv::Id layer) {
              auto is_mode = [&](xenos::ClampMode mode) {
                return builder_->createBinOp(spv::Op::OpIEqual, type_bool, layer_clamp_mode,
                                             builder_->makeUintConstant(std::to_underlying(mode)));
              };
              auto modulo = [&](spv::Id divisor) {
                return builder_->CreateNoContractionBinOp(
                    spv::Op::OpFSub, type_float, layer,
                    builder_->CreateNoContractionBinOp(
                        spv::Op::OpFMul, type_float, divisor,
                        builder_->CreateUnaryBuiltinCall(
                            type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                            builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float, layer,
                                                               divisor))));
              };
              spv::Id const_float_minus_1 = builder_->makeFloatConstant(-1.0f);
              spv::Id layer_count_2 = builder_->CreateNoContractionBinOp(
                  spv::Op::OpFMul, type_float, layer_count, builder_->makeFloatConstant(2.0f));
              spv::Id mirrored = modulo(layer_count_2);
              mirrored = builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NMin, mirrored,
                  builder_->CreateNoContractionBinOp(
                      spv::Op::OpFSub, type_float,
                      builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, layer_count_2,
                                                         const_float_minus_1),
                      mirrored));
              // The odd modes after the mirrored repeat mirror once.
              spv::Id mirrored_once = builder_->CreateBinBuiltinCall(
                  type_float, ext_inst_glsl_std_450_, GLSLstd450NMax, layer,
                  builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float,
                                                     const_float_minus_1, layer));
              spv::Id addressed = builder_->createTriOp(
                  spv::Op::OpSelect, type_float,
                  builder_->createBinOp(
                      spv::Op::OpINotEqual, type_bool,
                      builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, layer_clamp_mode,
                                            builder_->makeUintConstant(1)),
                      const_uint_0_),
                  mirrored_once, layer);
              addressed = builder_->createTriOp(spv::Op::OpSelect, type_float,
                                                is_mode(xenos::ClampMode::kMirroredRepeat),
                                                mirrored, addressed);
              return builder_->createTriOp(spv::Op::OpSelect, type_float,
                                           is_mode(xenos::ClampMode::kRepeat), modulo(layer_count),
                                           addressed);
            };
            spv::Id layer_0_coordinate = address_layer(layer_0);
            // Replaces both samples of a layer outside the texture in a border clamp mode.
            auto apply_layer_border = [&](spv::Id layer_index, spv::Id& sample_unsigned,
                                          spv::Id& sample_signed) {
              SPIRVBuilder::IfBuilder if_uses_border(
                  layer_clamp_z_uses_border, spv::SelectionControlMask::DontFlatten, *builder_);
              spv::Id layer_is_outside =
                  builder_->createBinOp(spv::Op::OpLogicalOr, type_bool,
                                        builder_->createBinOp(spv::Op::OpFOrdLessThan, type_bool,
                                                              layer_index, const_float_0),
                                        builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual,
                                                              type_bool, layer_index, layer_count));
              SPIRVBuilder::IfBuilder if_outside(layer_is_outside,
                                                 spv::SelectionControlMask::DontFlatten, *builder_);
              id_vector_temp_.clear();
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(kSystemConstantTextureLayerBorderColors));
              id_vector_temp_.push_back(
                  builder_->makeIntConstant(static_cast<int>(fetch_constant_index)));
              spv::Id border_color = builder_->createLoad(
                  builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_system_constants_,
                                              id_vector_temp_),
                  spv::NoPrecision);
              if_outside.MakeEndIf();
              spv::Id border_or_unsigned = if_outside.CreateMergePhi(border_color, sample_unsigned);
              spv::Id border_or_signed = if_outside.CreateMergePhi(border_color, sample_signed);
              if_uses_border.MakeEndIf();
              sample_unsigned = if_uses_border.CreateMergePhi(border_or_unsigned, sample_unsigned);
              sample_signed = if_uses_border.CreateMergePhi(border_or_signed, sample_signed);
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
            apply_layer_border(layer_0_coordinate, sample_result_unsigned_stacked,
                               sample_result_signed_stacked);
            if (!vol_filter_always_point) {
              spv::Block& block_z_head = *builder_->getBuildPoint();
              spv::Block& block_z_linear =
                  (vol_filter_is_linear != spv::NoResult) ? builder_->makeNewBlock() : block_z_head;
              spv::Block& block_z_merge =
                  (vol_filter_is_linear != spv::NoResult) ? builder_->makeNewBlock() : block_z_head;
              if (vol_filter_is_linear != spv::NoResult) {
                builder_->createSelectionMerge(&block_z_merge,
                                               spv::SelectionControlMask::DontFlatten);
                builder_->createConditionalBranch(vol_filter_is_linear, &block_z_linear,
                                                  &block_z_merge);
                builder_->setBuildPoint(&block_z_linear);
              }
              spv::Id layer_1_coordinate = address_layer(builder_->CreateNoContractionBinOp(
                  spv::Op::OpFAdd, type_float, layer_0, const_float_1));
              id_vector_temp_.clear();
              id_vector_temp_.push_back(coordinates[0]);
              id_vector_temp_.push_back(coordinates[1]);
              id_vector_temp_.push_back(layer_1_coordinate);
              texture_parameters.coords =
                  builder_->createCompositeConstruct(type_float3, id_vector_temp_);
              spv::Id layer_lerp_factor = builder_->CreateNoContractionBinOp(
                  spv::Op::OpFSub, type_float, layer_coordinate, layer_0);
              spv::Id sample_result_unsigned_stacked_filtered;
              spv::Id sample_result_signed_stacked_filtered;
              SampleTexture(texture_parameters, image_operands_mask, image_2d_array_unsigned,
                            image_2d_array_signed, sampler, is_any_unsigned, is_any_signed,
                            sample_result_unsigned_stacked_filtered,
                            sample_result_signed_stacked_filtered);
              apply_layer_border(layer_1_coordinate, sample_result_unsigned_stacked_filtered,
                                 sample_result_signed_stacked_filtered);
              for (u32 i = 0; i < 2; ++i) {
                spv::Id& filtered_ref = i ? sample_result_signed_stacked_filtered
                                          : sample_result_unsigned_stacked_filtered;
                spv::Id first = i ? sample_result_signed_stacked : sample_result_unsigned_stacked;
                spv::Id second = filtered_ref;
                filtered_ref = builder_->CreateNoContractionBinOp(
                    spv::Op::OpFAdd, type_float4, first,
                    builder_->CreateNoContractionBinOp(
                        spv::Op::OpVectorTimesScalar, type_float4,
                        builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float4, second,
                                                           first),
                        layer_lerp_factor));
              }
              if (vol_filter_is_linear != spv::NoResult) {
                // Take the build point after the SampleTexture call for the phi.
                spv::Block& block_z_linear_end = *builder_->getBuildPoint();
                builder_->createBranch(false, &block_z_merge);
                builder_->setBuildPoint(&block_z_merge);
                {
                  std::unique_ptr<spv::Instruction> filter_phi_op =
                      std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_float4,
                                                         spv::Op::OpPhi);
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
                                                         spv::Op::OpPhi);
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
              builder_->CreateAccessChain(spv::StorageClass::Uniform, uniform_system_constants_,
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
                spv::Op::OpINotEqual, type_bool,
                builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, swizzle_word,
                                      builder_->makeUintConstant(swizzle_bit_0_value)),
                const_uint_0_);
            spv::Id swizzle_bit_2 = builder_->createBinOp(
                spv::Op::OpINotEqual, type_bool,
                builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, swizzle_word,
                                      builder_->makeUintConstant(swizzle_bit_0_value << 2)),
                const_uint_0_);
            SPIRVBuilder::IfBuilder if_swizzle_constant(
                swizzle_bit_2, spv::SelectionControlMask::DontFlatten, *builder_);
            spv::Id swizzle_result_constant;
            {
              swizzle_result_constant = builder_->createTriOp(
                  spv::Op::OpSelect, type_float, swizzle_bit_0, const_float_1, const_float_0);
            }
            if_swizzle_constant.MakeBeginElse();
            spv::Id swizzle_result_component;
            {
              spv::Id swizzle_sample_result = builder_->createTriOp(
                  spv::Op::OpSelect, type_float4,
                  builder_->smearScalar(spv::NoPrecision, result_is_signed[result_component_index],
                                        type_bool4),
                  sample_result_signed, sample_result_unsigned);
              spv::Id swizzle_x_or_y = builder_->createTriOp(
                  spv::Op::OpSelect, type_float, swizzle_bit_0,
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 1),
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 0));
              spv::Id swizzle_z_or_w = builder_->createTriOp(
                  spv::Op::OpSelect, type_float, swizzle_bit_0,
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 3),
                  builder_->createCompositeExtract(swizzle_sample_result, type_float, 2));
              spv::Id swizzle_bit_1 = builder_->createBinOp(
                  spv::Op::OpINotEqual, type_bool,
                  builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, swizzle_word,
                                        builder_->makeUintConstant(swizzle_bit_0_value << 1)),
                  const_uint_0_);
              swizzle_result_component = builder_->createTriOp(
                  spv::Op::OpSelect, type_float, swizzle_bit_1, swizzle_z_or_w, swizzle_x_or_y);
            }
            if_swizzle_constant.MakeEndIf();
            result[result_component_index] = if_swizzle_constant.CreateMergePhi(
                swizzle_result_constant, swizzle_result_component);
          }
        }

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
                                           spv::SelectionControlMask::DontFlatten);
            {
              std::unique_ptr<spv::Instruction> sign_switch_op =
                  std::make_unique<spv::Instruction>(spv::Op::OpSwitch);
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
              builder_->createBranch(false, &block_sign_merge);
            }
            builder_->setBuildPoint(&block_sign_unsigned_biased);
            spv::Id sample_result_component_unsigned_biased = DecodeTextureUnsignedBiased(
                sample_result_component_unsigned, conversion_bits, result_component_index,
                instr.attributes.mag_filter == xenos::TextureFilter::kPoint &&
                    instr.attributes.min_filter == xenos::TextureFilter::kPoint);
            builder_->createBranch(false, &block_sign_merge);
            builder_->setBuildPoint(&block_sign_gamma_start);
            spv::Id sample_result_component_gamma =
                ConvertTextureGamma(sample_result_component_unsigned, is_point_sampled);
            builder_->createBranch(false, &block_sign_merge);
            builder_->setBuildPoint(&block_sign_merge);
            {
              std::unique_ptr<spv::Instruction> sign_phi_op = std::make_unique<spv::Instruction>(
                  builder_->getUniqueId(), type_float, spv::Op::OpPhi);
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

        spv::Id exponent_bias = builder_->createTriOp(
            spv::Op::OpBitFieldSExtract, type_int, fetch_constant_word_3_signed,
            builder_->makeUintConstant(fetch::kTextureExponentBiasField.offset),
            builder_->makeUintConstant(fetch::kTextureExponentBiasField.width));
        // The swizzle's constant 1 isn't biased.
        auto unless_constant = [&](u32 component, spv::Id biased) {
          spv::Id swizzle_is_constant = builder_->createBinOp(
              spv::Op::OpINotEqual, type_bool,
              builder_->createBinOp(
                  spv::Op::OpBitwiseAnd, type_int, fetch_constant_word_3_signed,
                  builder_->makeIntConstant(
                      INT32_C(1) << (fetch::kTextureSwizzleFields[component].offset + 2))),
              const_int_0_);
          return builder_->createTriOp(spv::Op::OpSelect, type_float, swizzle_is_constant,
                                       result[component], biased);
        };
        auto for_each_component = [&](auto&& bias) {
          u32 components = used_result_nonzero_components;
          u32 component;
          while (rex::bit_scan_forward(components, &component)) {
            components &= ~(UINT32_C(1) << component);
            bias(component);
          }
        };
        // A multiplication by 1 would flush denormals and quiet signaling NaNs.
        const std::array<spv::Id, 4> result_unbiased = std::to_array(result);
        SPIRVBuilder::IfBuilder if_biased(
            builder_->createBinOp(spv::Op::OpINotEqual, type_bool, exponent_bias, const_int_0_),
            spv::SelectionControlMask::DontFlatten, *builder_);
        std::array<spv::Id, 4> result_added = {}, result_multiplied = {};
        // Uniform, so branching.
        SPIRVBuilder::IfBuilder if_add_exponent(
            builder_->createBinOp(
                spv::Op::OpIEqual, type_bool,
                builder_->createBinOp(
                    spv::Op::OpBitwiseAnd, type_uint, conversion_bits,
                    builder_->makeUintConstant(kTextureConversionAddExponentMask)),
                builder_->makeUintConstant(kTextureConversionAddExponentBit)),
            spv::SelectionControlMask::DontFlatten, *builder_);
        {
          ALUCodeEmitter emitter(*this);
          spv::Id exponent_bias_bits =
              builder_->createUnaryOp(spv::Op::OpBitcast, type_uint, exponent_bias);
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
                component,
                builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, result[component],
                                                   exponent_bias_factor));
          });
        }
        if_add_exponent.MakeEndIf();
        for_each_component([&](u32 component) {
          result[component] =
              if_add_exponent.CreateMergePhi(result_added[component], result_multiplied[component]);
        });
        if_biased.MakeEndIf();
        for_each_component([&](u32 component) {
          result[component] =
              if_biased.CreateMergePhi(result[component], result_unbiased[component]);
        });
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
  StoreResult(instr.result, result_vector);
}

void SPIRVShaderTranslator::LoadTextureWeights(const ParsedTextureFetchInstruction& instr, u32 axes,
                                               spv::Id (&result)[4]) {
  const u32 fetch_constant_index = instr.operands[1].storage_index;
  const bool is_unnormalized = instr.attributes.unnormalized_coordinates;
  const u32 axis_count = rex::BitCount(axes);
  const spv::Id type_uint_axes = type_uint_vectors[axis_count - 1];
  const spv::Id type_float_axes = type_float_vectors[axis_count - 1];
  const auto load_word = [&](u32 word) {
    const u32 index = 6 * fetch_constant_index + word;
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_int_0_);
    id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<int>(index >> 2)));
    id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<int>(index & 3)));
    const spv::Id pointer = builder_->CreateAccessChain(spv::StorageClass::Uniform,
                                                        uniform_fetch_constants_, id_vector_temp_);
    return builder_->createLoad(pointer, spv::NoPrecision);
  };
  const auto extract = [&](spv::Id word, const fetch::TextureFetchField& field) {
    const spv::Id offset = builder_->makeUintConstant(field.offset);
    const spv::Id width = builder_->makeUintConstant(field.width);
    return builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, word, offset, width);
  };
  // A scalar for one axis, or a vector with a component for each axis.
  const auto for_axes = [&](spv::Id type, const auto& get_value) {
    std::vector<spv::Id> values;
    for (u32 axis = 0; axis < 3; ++axis) {
      if (axes & (UINT32_C(1) << axis)) {
        values.push_back(get_value(axis));
      }
    }
    return values.size() == 1 ? values[0] : builder_->createCompositeConstruct(type, values);
  };
  ALUCodeEmitter emitter(*this, axis_count);

  const spv::Id size_word = load_word(2);
  spv::Id is_3d = spv::NoResult;
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
    const spv::Id dimension_word = load_word(5);
    const spv::Id data_dimension = extract(dimension_word, fetch::kTextureDimensionField);
    is_3d = builder_->createBinOp(
        spv::Op::OpIEqual, type_bool, data_dimension,
        builder_->makeUintConstant(std::to_underlying(xenos::DataDimension::k3D)));
  }
  const spv::Id size_less_one = for_axes(type_uint_axes, [&](u32 axis) {
    if (instr.dimension == xenos::FetchOpDimension::k1D) {
      return extract(size_word, fetch::kTextureSize1DField);
    }
    const spv::Id size_2d = extract(size_word, fetch::kTextureSize2DFields[axis]);
    if (is_3d == spv::NoResult) {
      return size_2d;
    }
    const spv::Id size_3d = extract(size_word, fetch::kTextureSize3DFields[axis]);
    return builder_->createTriOp(spv::Op::OpSelect, type_uint, is_3d, size_3d, size_2d);
  });
  const spv::Id one = emitter.Constant(1);
  spv::Id size = emitter.Int(alu::IntOp::kAdd, size_less_one, one);

  const spv::Id clamp_mode_word = load_word(0);
  const spv::Id clamp_mode = for_axes(type_uint_axes, [&](u32 axis) {
    return extract(clamp_mode_word, fetch::kTextureClampModeFields[axis]);
  });

  const spv::Id operand_storage = LoadOperandStorage(instr.operands[0]);
  spv::Id coordinates = GetOperandComponents(operand_storage, instr.operands[0], axes);

  const u32 scaled_axes =
      axes & GetTextureResolutionScaleAxes(scaled_texture_offsets_, draw_resolution_scale_x_,
                                           draw_resolution_scale_y_);
  if (scaled_axes) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(kSystemConstantTexturesResolutionScaled));
    const spv::Id scaled_textures_pointer = builder_->CreateAccessChain(
        spv::StorageClass::Uniform, uniform_system_constants_, id_vector_temp_);
    const spv::Id scaled_textures = builder_->createLoad(scaled_textures_pointer, spv::NoPrecision);
    const spv::Id scaled_texture =
        builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, scaled_textures,
                              builder_->makeUintConstant(UINT32_C(1) << fetch_constant_index));
    const spv::Id is_scaled =
        builder_->createBinOp(spv::Op::OpINotEqual, type_bool, scaled_texture, const_uint_0_);
    const spv::Id scale = for_axes(type_uint_axes, [&](u32 axis) {
      const spv::Id scale_1 = builder_->makeUintConstant(1);
      if (!(scaled_axes & (UINT32_C(1) << axis))) {
        return scale_1;
      }
      const spv::Id axis_scale =
          builder_->makeUintConstant(axis ? draw_resolution_scale_y_ : draw_resolution_scale_x_);
      return builder_->createTriOp(spv::Op::OpSelect, type_uint, is_scaled, axis_scale, scale_1);
    });
    size = emitter.MultiplyLow(size, scale);
    if (is_unnormalized) {
      // Coordinates in texels take the scale. The others take it from the size.
      const spv::Id texel_modes = emitter.Constant(xenos::kUnnormalizedCoordinateClampModes);
      const spv::Id mode_flags = emitter.Int(alu::IntOp::kShiftRight, texel_modes, clamp_mode);
      const spv::Id mode_flag = emitter.Int(alu::IntOp::kAnd, mode_flags, one);
      const spv::Id is_in_texels = emitter.Compare(alu::IntCompare::kEqual, mode_flag, one);
      const spv::Id coordinate_scale = emitter.Select(is_in_texels, scale, one);
      const spv::Id coordinate_scale_float =
          builder_->createUnaryOp(spv::Op::OpConvertUToF, type_float_axes, coordinate_scale);
      coordinates = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float_axes,
                                                       coordinates, coordinate_scale_float);
    }
  }

  fetch::TexelCoordinateCodeEmitter coordinate_emitter(emitter);
  const spv::Id bits = emitter.Bits(coordinates);
  const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
  auto texel_coordinate =
      is_cube ? coordinate_emitter.FaceCoordinate(bits, size, clamp_mode, is_unnormalized)
              : coordinate_emitter.Coordinate(bits, size, clamp_mode, is_unnormalized);
  const std::array<u32, 3> offsets = instr.GetWeightOffsets(axes);
  if (offsets != std::array<u32, 3>{}) {
    const spv::Id offset = for_axes(
        type_uint_axes, [&](u32 axis) { return builder_->makeUintConstant(offsets[axis]); });
    texel_coordinate = coordinate_emitter.AddOffset(texel_coordinate, offset);
  }
  // The coordinates of every cube map clamp to the face.
  const spv::Id weight_clamp_mode =
      is_cube ? emitter.Constant(std::to_underlying(xenos::ClampMode::kClampToHalfway))
              : clamp_mode;
  const spv::Id weight = coordinate_emitter.LinearWeight(texel_coordinate, size, weight_clamp_mode);
  const spv::Id weight_float =
      builder_->createUnaryOp(spv::Op::OpConvertUToF, type_float_axes, weight);

  spv::Id is_linear = spv::NoResult;
  u32 component = 0;
  for (u32 axis = 0; axis < 3; ++axis) {
    if (!(axes & (UINT32_C(1) << axis))) {
      continue;
    }
    const spv::Id axis_weight =
        axis_count == 1 ? weight_float
                        : builder_->createCompositeExtract(weight_float, type_float, component);
    ++component;
    result[axis] = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, axis_weight,
                                                      builder_->makeFloatConstant(1.0f / 64.0f));
    if (instr.GetWeightFilter(axis) != xenos::TextureFilter::kUseFetchConst) {
      continue;
    }
    // An axis with a point filter returns 0. X and Y have the same filter.
    if (is_linear == spv::NoResult || axis == 2) {
      const fetch::TextureFetchField& field =
          axis == 2 ? fetch::kTextureVolumeFilterFields[0] : fetch::kTextureFilterFields[0];
      const spv::Id filter_word = load_word(field.word);
      const spv::Id filter = extract(filter_word, field);
      is_linear = builder_->createBinOp(
          spv::Op::OpIEqual, type_bool, filter,
          builder_->makeUintConstant(std::to_underlying(xenos::TextureFilter::kLinear)));
    }
    result[axis] = builder_->createTriOp(spv::Op::OpSelect, type_float, is_linear, result[axis],
                                         const_float_0);
  }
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
      type_dimension = spv::Dim::Dim3D;
      is_array = false;
      dimension_name = "3d";
      break;
    case xenos::FetchOpDimension::kCube:
      // A layer per face, as the console doesn't filter across the edges.
      type_dimension = spv::Dim::Dim2D;
      is_array = true;
      dimension_name = "cube";
      break;
    default:
      type_dimension = spv::Dim::Dim2D;
      is_array = true;
      dimension_name = "2d";
  }
  new_texture_binding.variable = builder_->createVariable(
      spv::NoPrecision, spv::StorageClass::UniformConstant,
      builder_->makeImageType(type_float, type_dimension, false, is_array, false, 1,
                              spv::ImageFormat::Unknown, ""),
      std::format("xe_texture{}_{}_{}", fetch_constant, dimension_name, is_signed ? 's' : 'u')
          .c_str());
  builder_->addDecoration(
      new_texture_binding.variable, spv::Decoration::DescriptorSet,
      int(IsVertexShader() ? kDescriptorSetTexturesVertex : kDescriptorSetTexturesPixel));
  builder_->addDecoration(new_texture_binding.variable, spv::Decoration::Binding,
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
      builder_->createVariable(spv::NoPrecision, spv::StorageClass::UniformConstant,
                               builder_->makeSamplerType(""), name.str().c_str());
  builder_->addDecoration(
      new_sampler_binding.variable, spv::Decoration::DescriptorSet,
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
  for (u32 i = 0; i < 2; ++i) {
    SPIRVBuilder::IfBuilder sign_if(i ? is_any_signed : is_any_unsigned,
                                    spv::SelectionControlMask::DontFlatten, *builder_);
    spv::Id sign_result;
    {
      spv::Id image = i ? image_signed : image_unsigned;
      // OpSampledImage must be in the same block as its use.
      texture_parameters.sampler = builder_->createBinOp(
          spv::Op::OpSampledImage, builder_->makeSampledImageType(builder_->getTypeId(image), ""),
          image, sampler);
      sign_result =
          builder_->createTextureCall(spv::NoPrecision, type_float4, false, false, false, false,
                                      false, texture_parameters, image_operands_mask);
    }
    sign_if.MakeEndIf();
    (i ? result_signed_out : result_unsigned_out) =
        sign_if.CreateMergePhi(sign_result, const_float4_0);
  }
}

spv::Id SPIRVShaderTranslator::QueryTextureLOD(spv::Builder::TextureParameters& texture_parameters,
                                               spv::Id image_unsigned, spv::Id image_signed,
                                               spv::Id sampler, spv::Id is_all_signed) {
  // OpSampledImage must be in the same block as its use.
  SPIRVBuilder::IfBuilder if_signed(is_all_signed, spv::SelectionControlMask::DontFlatten,
                                    *builder_);
  spv::Id lod_signed;
  {
    texture_parameters.sampler =
        builder_->createBinOp(spv::Op::OpSampledImage,
                              builder_->makeSampledImageType(builder_->getTypeId(image_signed), ""),
                              image_signed, sampler);
    lod_signed = builder_->createCompositeExtract(
        builder_->createTextureQueryCall(spv::Op::OpImageQueryLod, texture_parameters, false),
        type_float, 1);
  }
  if_signed.MakeBeginElse();
  spv::Id lod_unsigned;
  {
    texture_parameters.sampler = builder_->createBinOp(
        spv::Op::OpSampledImage,
        builder_->makeSampledImageType(builder_->getTypeId(image_unsigned), ""), image_unsigned,
        sampler);
    lod_unsigned = builder_->createCompositeExtract(
        builder_->createTextureQueryCall(spv::Op::OpImageQueryLod, texture_parameters, false),
        type_float, 1);
  }
  if_signed.MakeEndIf();
  return if_signed.CreateMergePhi(lod_signed, lod_unsigned);
}

SPIRVShaderTranslator::CubeFace SPIRVShaderTranslator::GetCubeFace(
    const spv::Id (&coordinates)[3]) {
  // +X, -X, +Y, -Y, +Z, -Z.
  spv::Id face = builder_->createUnaryOp(spv::Op::OpConvertFToU, type_uint, coordinates[2]);
  spv::Id const_uint_1 = builder_->makeUintConstant(1);
  spv::Id is_negative = builder_->createBinOp(
      spv::Op::OpINotEqual, type_bool,
      builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, face, const_uint_1), const_uint_0_);
  spv::Id axis = builder_->createBinOp(spv::Op::OpShiftRightLogical, type_uint, face, const_uint_1);
  spv::Id is_x = builder_->smearScalar(
      spv::NoPrecision, builder_->createBinOp(spv::Op::OpIEqual, type_bool, axis, const_uint_0_),
      type_bool3);
  spv::Id is_y = builder_->smearScalar(
      spv::NoPrecision, builder_->createBinOp(spv::Op::OpIEqual, type_bool, axis, const_uint_1),
      type_bool3);
  spv::Id sign =
      builder_->createTriOp(spv::Op::OpSelect, type_float, is_negative,
                            builder_->makeFloatConstant(-1.0f), builder_->makeFloatConstant(1.0f));
  auto vector = [&](f32 x, f32 y, f32 z) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeFloatConstant(x));
    id_vector_temp_.push_back(builder_->makeFloatConstant(y));
    id_vector_temp_.push_back(builder_->makeFloatConstant(z));
    return builder_->makeCompositeConstant(type_float3, id_vector_temp_);
  };
  auto signed_vector = [&](f32 x, f32 y, f32 z) {
    return builder_->CreateNoContractionBinOp(spv::Op::OpVectorTimesScalar, type_float3,
                                              vector(x, y, z), sign);
  };
  auto by_axis = [&](spv::Id x, spv::Id y, spv::Id z) {
    return builder_->createTriOp(spv::Op::OpSelect, type_float3, is_x, x,
                                 builder_->createTriOp(spv::Op::OpSelect, type_float3, is_y, y, z));
  };
  auto from_unit = [&](spv::Id coordinate) {
    return builder_->CreateNoContractionBinOp(
        spv::Op::OpFAdd, type_float,
        builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, coordinate,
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
      spv::Op::OpFAdd, type_float3, cube_face.major_axis,
      builder_->CreateNoContractionBinOp(
          spv::Op::OpFAdd, type_float3,
          builder_->CreateNoContractionBinOp(spv::Op::OpVectorTimesScalar, type_float3,
                                             cube_face.s_axis, cube_face.s),
          builder_->CreateNoContractionBinOp(spv::Op::OpVectorTimesScalar, type_float3,
                                             cube_face.t_axis, cube_face.t)));
  return cube_face;
}

spv::Id SPIRVShaderTranslator::GetCubeFaceGradient(const CubeFace& face,
                                                   spv::Id direction_gradient) {
  // The derivative of the direction over its major axis, of coordinates spanning 2.
  auto along = [&](spv::Id axis) {
    return builder_->CreateNoContractionBinOp(spv::Op::OpDot, type_float, direction_gradient, axis);
  };
  spv::Id major = along(face.major_axis);
  auto component = [&](spv::Id axis, spv::Id coordinate) {
    return builder_->CreateNoContractionBinOp(
        spv::Op::OpFMul, type_float,
        builder_->CreateNoContractionBinOp(
            spv::Op::OpFSub, type_float, along(axis),
            builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, coordinate, major)),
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
        builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_gradient, gradient, texel_scale);
    return builder_->CreateNoContractionBinOp(spv::Op::OpDot, type_float, texels, texels);
  };
  spv::Id length_squared_h = length_squared(gradient_h);
  spv::Id length_squared_v = length_squared(gradient_v);
  return builder_->CreateNoContractionBinOp(
      spv::Op::OpFMul, type_float,
      builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450Log2,
          builder_->CreateBinBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450NMax,
                                         length_squared_h, length_squared_v)),
      builder_->makeFloatConstant(0.5f));
}

spv::Id SPIRVShaderTranslator::DecodeTextureUnsignedBiased(spv::Id value, spv::Id conversion_bits,
                                                           u32 component, bool point_sampled) {
  spv::Id const_float_1 = builder_->makeFloatConstant(1.0f);
  spv::Id const_float_minus_1 = builder_->makeFloatConstant(-1.0f);
  spv::Id const_float_2 = builder_->makeFloatConstant(2.0f);
  spv::Id width_minus_1 =
      builder_->createTriOp(spv::Op::OpBitFieldUExtract, type_uint, conversion_bits,
                            builder_->makeUintConstant(kTextureConversionFieldBits * component),
                            builder_->makeUintConstant(kTextureConversionFieldBits));
  spv::Id half =
      builder_->createUnaryOp(spv::Op::OpConvertUToF, type_float,
                              builder_->createBinOp(spv::Op::OpShiftLeftLogical, type_uint,
                                                    builder_->makeUintConstant(1), width_minus_1));
  spv::Id stored = builder_->CreateNoContractionBinOp(
      spv::Op::OpFMul, type_float, value,
      builder_->CreateNoContractionBinOp(
          spv::Op::OpFSub, type_float,
          builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, half, const_float_2),
          const_float_1));
  // A point sampled fetch reads one texel, rounded to the stored value. A filtered sample keeps
  // the value between texels.
  if (point_sampled) {
    stored = builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_,
                                              GLSLstd450RoundEven, stored);
  }
  spv::Id biased = builder_->CreateNoContractionBinOp(
      spv::Op::OpFDiv, type_float,
      builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float, stored, half),
      builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float, half, const_float_1));
  // A normalized num_format clamps to -1 and rounds 8 bit components half up to a multiple of
  // 2^-14.
  spv::Id biased_clamped = builder_->CreateBinBuiltinCall(
      type_float, ext_inst_glsl_std_450_, GLSLstd450FMax, biased, const_float_minus_1);
  spv::Id biased_rounded = builder_->CreateNoContractionBinOp(
      spv::Op::OpFMul, type_float,
      builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
          builder_->CreateNoContractionBinOp(
              spv::Op::OpFAdd, type_float,
              builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, biased_clamped,
                                                 builder_->makeFloatConstant(16384.0f)),
              builder_->makeFloatConstant(0.5f))),
      builder_->makeFloatConstant(1.0f / 16384.0f));
  biased_clamped =
      builder_->createTriOp(spv::Op::OpSelect, type_float,
                            builder_->createBinOp(spv::Op::OpIEqual, type_bool, width_minus_1,
                                                  builder_->makeUintConstant(7)),
                            biased_rounded, biased_clamped);
  spv::Id is_fraction = builder_->createBinOp(
      spv::Op::OpINotEqual, type_bool,
      builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, conversion_bits,
                            builder_->makeUintConstant(kTextureConversionFractionBit)),
      const_uint_0_);
  biased =
      builder_->createTriOp(spv::Op::OpSelect, type_float, is_fraction, biased_clamped, biased);
  // 1 bit.
  spv::Id biased_bit = builder_->CreateNoContractionBinOp(
      spv::Op::OpFSub, type_float,
      builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, value, const_float_2),
      const_float_1);
  return builder_->createTriOp(
      spv::Op::OpSelect, type_float,
      builder_->createBinOp(spv::Op::OpINotEqual, type_bool, width_minus_1, const_uint_0_), biased,
      biased_bit);
}

spv::Id SPIRVShaderTranslator::ConvertTextureGamma(spv::Id value, spv::Id is_point_sampled) {
  spv::Id stored = builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, value,
                                                      builder_->makeFloatConstant(255.0f));
  spv::Id piece = builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, stored,
                                                     builder_->makeFloatConstant(1.0f / 256.0f));
  auto is_from = [&](f32 start) {
    return builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, type_bool, piece,
                                 builder_->makeFloatConstant(start));
  };
  auto select = [&](spv::Id condition, spv::Id if_true, spv::Id if_false) {
    return builder_->createTriOp(spv::Op::OpSelect, type_float, condition, if_true, if_false);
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
      spv::Op::OpFAdd, type_float,
      builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float, stored, scale), offset);
  linear = select(
      is_point_sampled,
      builder_->CreateUnaryBuiltinCall(
          type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
          builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float, linear,
                                             builder_->makeFloatConstant(0.5f + 1.0f / 256.0f))),
      linear);
  return builder_->CreateNoContractionBinOp(spv::Op::OpFDiv, type_float, linear,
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
        spv::Op::OpINotEqual, type_bool,
        builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint, conversion_bits,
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
    return builder_->createBinOp(spv::Op::OpShiftLeftLogical, type_uint4, value, smear_uint(shift));
  };
  auto bitcast_float = [&](spv::Id value) {
    return builder_->createUnaryOp(spv::Op::OpBitcast, type_float4, value);
  };
  auto round_even = [&](spv::Id value) {
    return builder_->CreateUnaryBuiltinCall(type_float4, ext_inst_glsl_std_450_,
                                            GLSLstd450RoundEven, value);
  };
  const auto load_fields = [&]() {
    id_vector_temp_.clear();
    for (u32 i = 0; i < 4; ++i) {
      id_vector_temp_.push_back(builder_->makeUintConstant(i * kTextureConversionFieldBits));
    }
    spv::Id fields = builder_->createBinOp(
        spv::Op::OpBitwiseAnd, type_uint4,
        builder_->createBinOp(spv::Op::OpShiftRightLogical, type_uint4,
                              builder_->smearScalar(spv::NoPrecision, conversion_bits, type_uint4),
                              builder_->makeCompositeConstant(type_uint4, id_vector_temp_)),
        smear_uint(kTextureConversionFieldMask));
    return fields;
  };
  // The bits of 1, for powers of 2 by adding to the exponent.
  const auto load_bits_1 = [&]() { return smear_uint(0x3F800000); };
  const auto clamp_fraction = [&](spv::Id value) {
    return builder_->CreateBinBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                          value, smear_float(-1.0f));
  };
  const auto convert_integer = [&](spv::Id fields, spv::Id const_uint4_bits_1) {
    spv::Id integer;
    // As ConvertTextureInteger.
    spv::Id is_wide = builder_->createBinOp(spv::Op::OpUGreaterThanEqual, type_bool4, fields,
                                            smear_uint(kTextureConversionWideField));
    spv::Id scale = bitcast_float(builder_->createBinOp(
        spv::Op::OpIAdd, type_uint4, const_uint4_bits_1, shift_left(fields, 23)));
    // The float below, for the highest integer.
    spv::Id wide_max = builder_->CreateUnaryBuiltinCall(
        type_float4, ext_inst_glsl_std_450_, GLSLstd450Trunc,
        bitcast_float(builder_->createBinOp(
            spv::Op::OpISub, type_uint4,
            builder_->createUnaryOp(spv::Op::OpBitcast, type_uint4, scale), smear_uint(1))));
    scale = builder_->createTriOp(
        spv::Op::OpSelect, type_float4, is_wide, scale,
        builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float4, scale, const_float4_1));
    spv::Id const_float4_half = smear_float(0.5f);
    spv::Id offset = builder_->CreateNoContractionBinOp(
        spv::Op::OpFSub, type_float4,
        builder_->CreateBinBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FMin, scale,
                                       const_float4_half),
        const_float4_half);
    scale = builder_->CreateBinBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FMax,
                                           scale, const_float4_half);
    integer = builder_->CreateNoContractionBinOp(
        spv::Op::OpFAdd, type_float4,
        builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float4, unconverted, scale),
        offset);
    if (point_sampling_possible) {
      // A single texel is an integer, which hosts may not decode exactly.
      integer = builder_->createTriOp(
          spv::Op::OpSelect, type_float4,
          builder_->smearScalar(spv::NoPrecision, is_point_sampled, type_bool4),
          builder_->createTriOp(spv::Op::OpSelect, type_float4, is_wide,
                                builder_->CreateUnaryBuiltinCall(
                                    type_float4, ext_inst_glsl_std_450_, GLSLstd450Trunc, integer),
                                round_even(integer)),
          integer);
    }
    integer = builder_->CreateBinBuiltinCall(
        type_float4, ext_inst_glsl_std_450_, GLSLstd450FMin, integer,
        builder_->createTriOp(spv::Op::OpSelect, type_float4, is_wide, wide_max, scale));
    // Components that the cache read as unsigned. Uniform, so branching.
    SPIRVBuilder::IfBuilder if_unsigned(has_bits(kTextureConversionComponentFlagMask),
                                        spv::SelectionControlMask::DontFlatten, *builder_);
    SPIRVBuilder::IfBuilder if_loaded_gamma(has_bits(kTextureConversionLoadedGammaBit),
                                            spv::SelectionControlMask::DontFlatten, *builder_);
    id_vector_temp_.clear();
    for (u32 i = 0; i < 4; ++i) {
      id_vector_temp_.push_back(
          builder_->makeUintConstant(kTextureConversionLoadedGammaBit |
                                     (UINT32_C(1) << (kTextureConversionComponentFlagShift + i))));
    }
    spv::Id flags = builder_->makeCompositeConstant(type_uint4, id_vector_temp_);
    spv::Id is_loaded_gamma = builder_->createBinOp(
        spv::Op::OpIEqual, type_bool4,
        builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint4,
                              builder_->smearScalar(spv::NoPrecision, conversion_bits, type_uint4),
                              flags),
        flags);
    // 2^(8 - field).
    spv::Id gamma_scale = bitcast_float(builder_->createBinOp(
        spv::Op::OpIAdd, type_uint4, const_uint4_bits_1,
        shift_left(builder_->createBinOp(spv::Op::OpISub, type_uint4, smear_uint(8), fields), 23)));
    spv::Id gamma_integer = builder_->CreateNoContractionBinOp(
        spv::Op::OpFMul, type_float4, integer,
        builder_->createTriOp(spv::Op::OpSelect, type_float4, is_loaded_gamma, gamma_scale,
                              const_float4_1));
    if_loaded_gamma.MakeBeginElse();
    id_vector_temp_.clear();
    for (u32 i = 0; i < 4; ++i) {
      id_vector_temp_.push_back(
          builder_->makeUintConstant(UINT32_C(1) << (kTextureConversionComponentFlagShift + i)));
    }
    spv::Id twos_complement_flags = builder_->makeCompositeConstant(type_uint4, id_vector_temp_);
    spv::Id conversion_bits_flagged =
        builder_->createBinOp(spv::Op::OpBitwiseAnd, type_uint4,
                              builder_->smearScalar(spv::NoPrecision, conversion_bits, type_uint4),
                              twos_complement_flags);
    spv::Id const_uint4_0 = smear_uint(0);
    spv::Id is_twos_complement = builder_->createBinOp(spv::Op::OpINotEqual, type_bool4,
                                                       conversion_bits_flagged, const_uint4_0);
    // 2^field, subtracted from the flagged components of at least 2^(field - 1).
    spv::Id range_shifted = shift_left(fields, 23);
    spv::Id range = bitcast_float(
        builder_->createBinOp(spv::Op::OpIAdd, type_uint4, const_uint4_bits_1, range_shifted));
    spv::Id half_range =
        builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float4, range, const_float4_half);
    spv::Id is_high =
        builder_->createBinOp(spv::Op::OpFOrdGreaterThanEqual, type_bool4, integer, half_range);
    spv::Id is_negative =
        builder_->createBinOp(spv::Op::OpLogicalAnd, type_bool4, is_twos_complement, is_high);
    spv::Id const_float4_0 = smear_float(0.0f);
    spv::Id negative_range =
        builder_->createTriOp(spv::Op::OpSelect, type_float4, is_negative, range, const_float4_0);
    spv::Id twos_complement_integer =
        builder_->CreateNoContractionBinOp(spv::Op::OpFSub, type_float4, integer, negative_range);
    if_loaded_gamma.MakeEndIf();
    spv::Id unsigned_integer =
        if_loaded_gamma.CreateMergePhi(gamma_integer, twos_complement_integer);
    if_unsigned.MakeEndIf();
    integer = if_unsigned.CreateMergePhi(unsigned_integer, integer);
    return integer;
  };
  // Uniform, so branching.
  spv::Id converted;
  if (texture_fetch_ == MathAccuracy::kExact) {
    SPIRVBuilder::IfBuilder if_fixed(has_bits(kTextureConversionPointSampledBit - 1),
                                     spv::SelectionControlMask::DontFlatten, *builder_);
    spv::Id fields = load_fields();
    spv::Id const_uint4_bits_1 = load_bits_1();
    SPIRVBuilder::IfBuilder if_fraction(has_bits(kTextureConversionFractionBit),
                                        spv::SelectionControlMask::DontFlatten, *builder_);
    spv::Id fraction;
    {
      // As ConvertTextureFraction.
      spv::Id rounded = unconverted;
      spv::Id min_field =
          builder_->createBinOp(spv::Op::OpShiftRightLogical, type_uint, conversion_bits,
                                builder_->makeUintConstant(kTextureConversionMinFieldShift));
      if (!point_sampling_possible) {
        min_field = builder_->CreateBinBuiltinCall(
            type_uint, ext_inst_glsl_std_450_, GLSLstd450UMax, min_field,
            builder_->makeUintConstant(kTextureConversionFilteredMinField));
      }
      spv::Id fraction_fields = builder_->CreateBinBuiltinCall(
          type_uint4, ext_inst_glsl_std_450_, GLSLstd450UMax, fields,
          builder_->smearScalar(spv::NoPrecision, min_field, type_uint4));
      // The value rounded on the grid of 2^(-2 * fraction_fields).
      const auto round_to_grid = [&](spv::Id value) {
        spv::Id exponents = shift_left(fraction_fields, 24);
        spv::Id scale = bitcast_float(
            builder_->createBinOp(spv::Op::OpIAdd, type_uint4, const_uint4_bits_1, exponents));
        spv::Id inverse_scale = bitcast_float(
            builder_->createBinOp(spv::Op::OpISub, type_uint4, const_uint4_bits_1, exponents));
        return builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float4,
                                                  round_even(builder_->CreateNoContractionBinOp(
                                                      spv::Op::OpFMul, type_float4, value, scale)),
                                                  inverse_scale);
      };
      if (point_sampling_possible) {
        // A snap with a least field of up to kTextureConversionFilteredMinField rounds the stored
        // value s of the field k as s / (2^k - 1) on the grid of 2^-2k, with no divide.
        SPIRVBuilder::IfBuilder if_exact(
            builder_->createBinOp(
                spv::Op::OpIEqual, type_bool,
                builder_->createBinOp(
                    spv::Op::OpBitwiseAnd, type_uint, conversion_bits,
                    builder_->makeUintConstant(kTextureConversionSnapBit |
                                               kTextureConversionHighMinFieldMask)),
                builder_->makeUintConstant(kTextureConversionSnapBit)),
            spv::SelectionControlMask::DontFlatten, *builder_);
        spv::Id exact;
        {
          // k, in the place of the float exponent.
          spv::Id exponents = shift_left(
              builder_->CreateBinBuiltinCall(type_uint4, ext_inst_glsl_std_450_, GLSLstd450UMax,
                                             fraction_fields, smear_uint(1)),
              23);
          spv::Id steps = builder_->CreateNoContractionBinOp(
              spv::Op::OpFSub, type_float4,
              bitcast_float(builder_->createBinOp(spv::Op::OpIAdd, type_uint4, const_uint4_bits_1,
                                                  exponents)),
              const_float4_1);
          spv::Id stored = round_even(
              builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float4, unconverted, steps));
          // trunc(s * 2^(1-k)).
          spv::Id carry = builder_->CreateUnaryBuiltinCall(
              type_float4, ext_inst_glsl_std_450_, GLSLstd450Trunc,
              builder_->CreateNoContractionBinOp(
                  spv::Op::OpFMul, type_float4, stored,
                  bitcast_float(builder_->createBinOp(spv::Op::OpISub, type_uint4,
                                                      smear_uint(0x40000000), exponents))));
          spv::Id inverse = bitcast_float(
              builder_->createBinOp(spv::Op::OpISub, type_uint4, const_uint4_bits_1, exponents));
          // ((s + c) * 2^-k + s) * 2^-k.
          exact = builder_->CreateNoContractionBinOp(
              spv::Op::OpFMul, type_float4,
              builder_->CreateNoContractionBinOp(
                  spv::Op::OpFAdd, type_float4,
                  builder_->CreateNoContractionBinOp(
                      spv::Op::OpFMul, type_float4,
                      builder_->CreateNoContractionBinOp(spv::Op::OpFAdd, type_float4, stored,
                                                         carry),
                      inverse),
                  stored),
              inverse);
        }
        if_exact.MakeBeginElse();
        SPIRVBuilder::IfBuilder if_snap(has_bits(kTextureConversionSnapBit),
                                        spv::SelectionControlMask::DontFlatten, *builder_);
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
                spv::Op::OpFSub, type_float4,
                bitcast_float(builder_->createBinOp(spv::Op::OpIAdd, type_uint4, const_uint4_bits_1,
                                                    shift_left(snap_fields, 23))),
                const_float4_1),
            const_float4_1);
        spv::Id snapped = builder_->CreateNoContractionBinOp(
            spv::Op::OpFDiv, type_float4,
            round_even(builder_->CreateNoContractionBinOp(spv::Op::OpFMul, type_float4, unconverted,
                                                          steps)),
            steps);
        if_snap.MakeEndIf();
        snapped = if_snap.CreateMergePhi(snapped, unconverted);
        rounded = round_to_grid(snapped);
        if_exact.MakeEndIf();
        rounded = if_exact.CreateMergePhi(exact, rounded);
      } else {
        rounded = round_to_grid(unconverted);
      }
      fraction = clamp_fraction(rounded);
    }
    if_fraction.MakeBeginElse();
    spv::Id integer = convert_integer(fields, const_uint4_bits_1);
    if_fraction.MakeEndIf();
    converted = if_fraction.CreateMergePhi(fraction, integer);
    if_fixed.MakeEndIf();
    converted = if_fixed.CreateMergePhi(converted, unconverted);
  } else {
    SPIRVBuilder::IfBuilder if_fraction(has_bits(kTextureConversionFractionBit),
                                        spv::SelectionControlMask::DontFlatten, *builder_);
    spv::Id fraction = clamp_fraction(unconverted);
    if_fraction.MakeBeginElse();
    SPIRVBuilder::IfBuilder if_fixed(has_bits(kTextureConversionPointSampledBit - 1),
                                     spv::SelectionControlMask::DontFlatten, *builder_);
    spv::Id fields = load_fields();
    spv::Id integer = convert_integer(fields, load_bits_1());
    if_fixed.MakeEndIf();
    integer = if_fixed.CreateMergePhi(integer, unconverted);
    if_fraction.MakeEndIf();
    converted = if_fraction.CreateMergePhi(fraction, integer);
  }
  u32 components_remaining = result_components;
  u32 component_index;
  while (rex::bit_scan_forward(components_remaining, &component_index)) {
    components_remaining &= ~(UINT32_C(1) << component_index);
    result[component_index] =
        builder_->createCompositeExtract(converted, type_float, component_index);
  }
}

}  // namespace rex::gpu
