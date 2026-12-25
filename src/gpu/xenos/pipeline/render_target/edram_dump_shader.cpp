/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the EDRAM dump shader key, constants and SPIR-V emitter
 *              out of the Vulkan render target cache, added the direct resolve variant
 */

#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"

#include <initializer_list>
#include <iterator>
#include <vector>

#include <SPIRV/GLSL.std.450.h>
#include <rex/bit.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/direct_resolve.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

namespace rex::gpu {

namespace {

/** Whether the dump packs the components as they are, so an integer source view works. */
bool IsUintSourceFormat(xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return true;
    default:
      return false;
  }
}

}  // namespace

std::vector<u32> BuildEDRAMDumpShaderSPIRV(EDRAMDumpShaderKey key,
                                           const EDRAMDumpShaderOptions& options) {
  if (!key.IsFormatDumpable()) {
    return {};
  }
  // A direct resolve writes the unscaled destination layout only.
  if (key.direct_resolve && (options.resolution_scale_x != 1 || options.resolution_scale_y != 1)) {
    return {};
  }

  std::vector<spv::Id> id_vector_temp;

  SPIRVBuilder builder(spv::Spv_1_0, (SPIRVShaderTranslator::kSPIRVMagicToolID << 16) | 1, nullptr);
  spv::Id ext_inst_glsl_std_450 = builder.import("GLSL.std.450");
  builder.addCapability(spv::Capability::Shader);
  builder.setMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
  builder.setSource(spv::SourceLanguage::Unknown, 0);

  spv::Id type_void = builder.makeVoidType();
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_int2 = builder.makeVectorType(type_int, 2);
  spv::Id type_uint = builder.makeUintType(32);
  spv::Id type_uint2 = builder.makeVectorType(type_uint, 2);
  spv::Id type_uint3 = builder.makeVectorType(type_uint, 3);
  spv::Id type_uint4 = builder.makeVectorType(type_uint, 4);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_bool = builder.makeBoolType();

  bool format_is_64bpp =
      !key.is_depth && xenos::IsColorRenderTargetFormat64bpp(key.GetColorFormat());
  // The EDRAM buffer in whole samples, or the resolve destination in the 16-byte stores of a
  // direct resolve's runs of pixels.
  id_vector_temp.clear();
  id_vector_temp.push_back(builder.makeRuntimeArray(
      key.direct_resolve ? type_uint4 : (format_is_64bpp ? type_uint2 : type_uint)));
  // Storage buffers use std430 packing, so there is no vec4 padding.
  builder.addDecoration(id_vector_temp.back(), spv::Decoration::ArrayStride,
                        key.direct_resolve
                            ? static_cast<int>(sizeof(u32) * 4)
                            : static_cast<int>(sizeof(u32) << static_cast<u32>(format_is_64bpp)));
  spv::Id type_dest =
      builder.makeStructType(id_vector_temp, {}, key.direct_resolve ? "XeResolveDest" : "XeEdram");
  builder.addMemberName(type_dest, 0, key.direct_resolve ? "resolve_dest" : "edram");
  builder.addMemberDecoration(type_dest, 0, spv::Decoration::NonReadable);
  builder.addMemberDecoration(type_dest, 0, spv::Decoration::Offset, 0);
  // BufferBlock rather than Block, as SPIR-V 1.0 is generated.
  builder.addDecoration(type_dest, spv::Decoration::BufferBlock);
  // Uniform rather than StorageBuffer, as SPIR-V 1.0 is generated.
  spv::Id dest_buffer =
      builder.createVariable(spv::NoPrecision, spv::StorageClass::Uniform, type_dest,
                             key.direct_resolve ? "xe_resolve_dest" : "xe_edram");
  builder.addDecoration(dest_buffer, spv::Decoration::DescriptorSet,
                        static_cast<int>(options.descriptor_set_dest));
  builder.addDecoration(dest_buffer, spv::Decoration::Binding, 0);
  bool source_is_multisampled = key.msaa_samples != xenos::MSAASamples::k1X;
  bool source_is_uint =
      !key.is_depth && options.source_is_uint && IsUintSourceFormat(key.GetColorFormat());
  spv::Id source_component_type = source_is_uint ? type_uint : type_float;
  spv::Id source_texture = builder.createVariable(
      spv::NoPrecision, spv::StorageClass::UniformConstant,
      builder.makeImageType(source_component_type, spv::Dim::Dim2D, false, false,
                            source_is_multisampled, 1, spv::ImageFormat::Unknown, ""),
      "xe_edram_dump_source");
  builder.addDecoration(source_texture, spv::Decoration::DescriptorSet,
                        static_cast<int>(options.descriptor_set_source));
  builder.addDecoration(source_texture, spv::Decoration::Binding, 0);
  spv::Id source_stencil_texture = spv::NoResult;
  if (key.is_depth) {
    source_stencil_texture = builder.createVariable(
        spv::NoPrecision, spv::StorageClass::UniformConstant,
        builder.makeImageType(type_uint, spv::Dim::Dim2D, false, false, source_is_multisampled, 1,
                              spv::ImageFormat::Unknown, ""),
        "xe_edram_dump_stencil");
    builder.addDecoration(source_stencil_texture, spv::Decoration::DescriptorSet,
                          static_cast<int>(options.descriptor_set_source));
    builder.addDecoration(source_stencil_texture, spv::Decoration::Binding, 1);
  }
  id_vector_temp.clear();
  id_vector_temp.reserve(kEDRAMDumpShaderPushConstantCount);
  for (u32 i = 0; i < kEDRAMDumpShaderPushConstantCount; ++i) {
    id_vector_temp.push_back(type_uint);
  }
  spv::Id type_push_constants =
      builder.makeStructType(id_vector_temp, {}, "XeEdramDumpPushConstants");
  // The direct resolve constants are declared but unused in the dumps, for one layout for both.
  static const char* const kPushConstantNames[] = {
      "pitches",
      "offsets",
      "resolve_edram_info",
      "resolve_coordinate_info",
      "resolve_dest_info",
      "resolve_dest_coordinate_info",
      "resolve_dest_base",
      "resolve_height_div_8",
      "resolve_dispatch_tile",
  };
  static_assert(std::size(kPushConstantNames) == kEDRAMDumpShaderPushConstantCount,
                "Every push constant needs a name");
  for (u32 i = 0; i < kEDRAMDumpShaderPushConstantCount; ++i) {
    builder.addMemberName(type_push_constants, static_cast<int>(i), kPushConstantNames[i]);
    builder.addMemberDecoration(type_push_constants, i, spv::Decoration::Offset,
                                static_cast<int>(sizeof(u32) * i));
  }
  builder.addDecoration(type_push_constants, spv::Decoration::Block);
  spv::Id push_constants =
      builder.createVariable(spv::NoPrecision, spv::StorageClass::PushConstant, type_push_constants,
                             "xe_edram_dump_push_constants");

  spv::Id input_global_invocation_id = builder.createVariable(
      spv::NoPrecision, spv::StorageClass::Input, type_uint3, "gl_GlobalInvocationID");
  builder.addDecoration(input_global_invocation_id, spv::Decoration::BuiltIn,
                        static_cast<int>(spv::BuiltIn::GlobalInvocationId));

  std::vector<spv::Id> main_param_types;
  std::vector<std::vector<spv::Decoration>> main_precisions;
  spv::Block* main_entry;
  spv::Function* main_function =
      builder.makeFunctionEntry(spv::NoPrecision, type_void, "main", spv::LinkageType::Max,
                                main_param_types, main_precisions, &main_entry);

  spv::Id global_invocation_id = builder.createLoad(input_global_invocation_id, spv::NoPrecision);
  spv::Id const_uint_0 = builder.makeUintConstant(0);
  const bool source_color_16_is_float = !key.is_depth && options.source_16_is_float;
  spv::Id const_uint_16 = builder.makeUintConstant(16);
  spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
  spv::Id const_float_1 = builder.makeFloatConstant(1.0f);
  spv::Id const_float_minus_1 = builder.makeFloatConstant(-1.0f);
  spv::Id const_float_32767 = builder.makeFloatConstant(32767.0f);
  auto linear_to_pwl_gamma = [&](spv::Id linear, bool linear_pre_saturated) -> spv::Id {
    if (!linear_pre_saturated) {
      linear = builder.CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450, GLSLstd450NClamp,
                                            linear, const_float_0, const_float_1);
    }
    spv::Id is_piece_at_least_3 =
        builder.createBinOp(spv::Op::OpFOrdGreaterThanEqual, builder.makeBoolType(), linear,
                            builder.makeFloatConstant(512.0f / 1023.0f));
    spv::Id scale_3_or_2 = builder.createTriOp(spv::Op::OpSelect, type_float, is_piece_at_least_3,
                                               builder.makeFloatConstant(1023.0f / 8.0f),
                                               builder.makeFloatConstant(1023.0f / 4.0f));
    spv::Id offset_3_or_2 = builder.createTriOp(spv::Op::OpSelect, type_float, is_piece_at_least_3,
                                                builder.makeFloatConstant(128.0f / 255.0f),
                                                builder.makeFloatConstant(64.0f / 255.0f));
    spv::Id is_piece_at_least_1 =
        builder.createBinOp(spv::Op::OpFOrdGreaterThanEqual, builder.makeBoolType(), linear,
                            builder.makeFloatConstant(64.0f / 1023.0f));
    spv::Id scale_1_or_0 = builder.createTriOp(spv::Op::OpSelect, type_float, is_piece_at_least_1,
                                               builder.makeFloatConstant(1023.0f / 2.0f),
                                               builder.makeFloatConstant(1023.0f));
    spv::Id offset_1_or_0 =
        builder.createTriOp(spv::Op::OpSelect, type_float, is_piece_at_least_1,
                            builder.makeFloatConstant(32.0f / 255.0f), const_float_0);
    spv::Id is_piece_at_least_2 =
        builder.createBinOp(spv::Op::OpFOrdGreaterThanEqual, builder.makeBoolType(), linear,
                            builder.makeFloatConstant(128.0f / 1023.0f));
    spv::Id scale = builder.createTriOp(spv::Op::OpSelect, type_float, is_piece_at_least_2,
                                        scale_3_or_2, scale_1_or_0);
    spv::Id offset = builder.createTriOp(spv::Op::OpSelect, type_float, is_piece_at_least_2,
                                         offset_3_or_2, offset_1_or_0);
    return builder.createBinOp(
        spv::Op::OpFAdd, type_float,
        builder.createBinOp(spv::Op::OpFMul, type_float,
                            builder.CreateUnaryBuiltinCall(
                                type_float, ext_inst_glsl_std_450, GLSLstd450Trunc,
                                builder.createBinOp(spv::Op::OpFMul, type_float, linear, scale)),
                            builder.makeFloatConstant(1.0f / 255.0f)),
        offset);
  };
  auto pack_dump_source16_component_to_uint = [&](spv::Id component) -> spv::Id {
    if (source_is_uint) {
      return component;
    }
    if (source_color_16_is_float) {
      id_vector_temp.clear();
      id_vector_temp.push_back(component);
      id_vector_temp.push_back(const_float_0);
      spv::Id packed_half = builder.CreateUnaryBuiltinCall(
          type_uint, ext_inst_glsl_std_450, GLSLstd450PackHalf2x16,
          builder.createCompositeConstruct(builder.makeVectorType(type_float, 2), id_vector_temp));
      return builder.createTriOp(spv::Op::OpBitFieldUExtract, type_uint, packed_half, const_uint_0,
                                 const_uint_16);
    }
    spv::Id component_clamped =
        builder.CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450, GLSLstd450NClamp, component,
                                     const_float_minus_1, const_float_1);
    spv::Id component_rounded = builder.CreateUnaryBuiltinCall(
        type_float, ext_inst_glsl_std_450, GLSLstd450RoundEven,
        builder.createBinOp(spv::Op::OpFMul, type_float, component_clamped, const_float_32767));
    spv::Id component_snorm =
        builder.createUnaryOp(spv::Op::OpConvertFToS, type_int, component_rounded);
    return builder.createTriOp(
        spv::Op::OpBitFieldUExtract, type_uint,
        builder.createUnaryOp(spv::Op::OpBitcast, type_uint, component_snorm), const_uint_0,
        const_uint_16);
  };
  auto pack_dump_source16_pair_to_uint32 = [&](spv::Id component_0,
                                               spv::Id component_1) -> spv::Id {
    return builder.CreateQuadOp(
        spv::Op::OpBitFieldInsert, type_uint, pack_dump_source16_component_to_uint(component_0),
        pack_dump_source16_component_to_uint(component_1), const_uint_16, const_uint_16);
  };
  // Loads one source sample and packs it into one or two dwords in the render target's EDRAM
  // layout. The only part the dump and the direct resolve share.
  auto load_and_pack = [&](spv::Id source_pixel_x, spv::Id source_pixel_y, spv::Id source_sample_id,
                           spv::Id(&packed)[2]) {
    spv::Builder::TextureParameters source_texture_parameters = {};
    source_texture_parameters.sampler = builder.createLoad(source_texture, spv::NoPrecision);
    id_vector_temp.clear();
    id_vector_temp.push_back(builder.createUnaryOp(spv::Op::OpBitcast, type_int, source_pixel_x));
    id_vector_temp.push_back(builder.createUnaryOp(spv::Op::OpBitcast, type_int, source_pixel_y));
    source_texture_parameters.coords = builder.createCompositeConstruct(type_int2, id_vector_temp);
    if (source_is_multisampled) {
      source_texture_parameters.sample =
          builder.createUnaryOp(spv::Op::OpBitcast, type_int, source_sample_id);
    } else {
      source_texture_parameters.lod = builder.makeIntConstant(0);
    }
    spv::Id source_vec4 = builder.createTextureCall(
        spv::NoPrecision, builder.makeVectorType(source_component_type, 4), false, true, false,
        false, false, source_texture_parameters, spv::ImageOperandsMask::MaskNone);
    if (key.is_depth) {
      source_texture_parameters.sampler =
          builder.createLoad(source_stencil_texture, spv::NoPrecision);
      spv::Id source_stencil = builder.createCompositeExtract(
          builder.createTextureCall(spv::NoPrecision, builder.makeVectorType(type_uint, 4), false,
                                    true, false, false, false, source_texture_parameters,
                                    spv::ImageOperandsMask::MaskNone),
          type_uint, 0);
      spv::Id source_depth32 = builder.createCompositeExtract(source_vec4, type_float, 0);
      switch (key.GetDepthFormat()) {
        case xenos::DepthRenderTargetFormat::kD24S8: {
          // Nearest even rounding, as +0.5 with truncation makes black red in a clear shader.
          packed[0] = builder.createUnaryOp(
              spv::Op::OpConvertFToU, type_uint,
              builder.CreateUnaryBuiltinCall(
                  type_float, ext_inst_glsl_std_450, GLSLstd450RoundEven,
                  builder.createBinOp(spv::Op::OpFMul, type_float, source_depth32,
                                      builder.makeFloatConstant(static_cast<f32>(0xFFFFFF)))));
        } break;
        case xenos::DepthRenderTargetFormat::kD24FS8: {
          packed[0] = SPIRVShaderTranslator::PreClampedDepthTo20e4(
              builder, source_depth32, options.depth_float24_round, true, ext_inst_glsl_std_450);
        } break;
      }
      packed[0] =
          builder.CreateQuadOp(spv::Op::OpBitFieldInsert, type_uint, source_stencil, packed[0],
                               builder.makeUintConstant(8), builder.makeUintConstant(24));
    } else {
      switch (key.GetColorFormat()) {
        case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA: {
          if (options.gamma_as_unorm16) {
            // 8_8_8_8_GAMMA is stored as linear in R16G16B16A16_UNORM.
            id_vector_temp.clear();
            for (u32 i = 0; i < 3; ++i) {
              id_vector_temp.push_back(linear_to_pwl_gamma(
                  builder.createCompositeExtract(source_vec4, type_float, i), true));
            }
          }
        }
          [[fallthrough]];
        case xenos::ColorRenderTargetFormat::k_8_8_8_8: {
          spv::Id unorm_round_offset = builder.makeFloatConstant(0.5f);
          spv::Id unorm_scale = builder.makeFloatConstant(255.0f);
          spv::Id color_0 = builder.createCompositeExtract(source_vec4, type_float, 0);
          if (key.GetColorFormat() == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
              options.gamma_as_unorm16) {
            color_0 = id_vector_temp[0];
          }
          packed[0] = builder.createUnaryOp(
              spv::Op::OpConvertFToU, type_uint,
              builder.createBinOp(
                  spv::Op::OpFAdd, type_float,
                  builder.createBinOp(spv::Op::OpFMul, type_float, color_0, unorm_scale),
                  unorm_round_offset));
          spv::Id component_width = builder.makeUintConstant(8);
          for (u32 i = 1; i < 4; ++i) {
            spv::Id color_i = builder.createCompositeExtract(source_vec4, type_float, i);
            if (key.GetColorFormat() == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
                options.gamma_as_unorm16 && i < 3) {
              color_i = id_vector_temp[i];
            }
            packed[0] = builder.CreateQuadOp(
                spv::Op::OpBitFieldInsert, type_uint, packed[0],
                builder.createUnaryOp(
                    spv::Op::OpConvertFToU, type_uint,
                    builder.createBinOp(
                        spv::Op::OpFAdd, type_float,
                        builder.createBinOp(spv::Op::OpFMul, type_float, color_i, unorm_scale),
                        unorm_round_offset)),
                builder.makeUintConstant(8 * i), component_width);
          }
        } break;
        case xenos::ColorRenderTargetFormat::k_2_10_10_10:
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10: {
          spv::Id unorm_round_offset = builder.makeFloatConstant(0.5f);
          spv::Id unorm_scale_rgb = builder.makeFloatConstant(1023.0f);
          packed[0] = builder.createUnaryOp(
              spv::Op::OpConvertFToU, type_uint,
              builder.createBinOp(
                  spv::Op::OpFAdd, type_float,
                  builder.createBinOp(spv::Op::OpFMul, type_float,
                                      builder.createCompositeExtract(source_vec4, type_float, 0),
                                      unorm_scale_rgb),
                  unorm_round_offset));
          spv::Id width_rgb = builder.makeUintConstant(10);
          spv::Id unorm_scale_a = builder.makeFloatConstant(3.0f);
          spv::Id width_a = builder.makeUintConstant(2);
          for (u32 i = 1; i < 4; ++i) {
            packed[0] = builder.CreateQuadOp(
                spv::Op::OpBitFieldInsert, type_uint, packed[0],
                builder.createUnaryOp(
                    spv::Op::OpConvertFToU, type_uint,
                    builder.createBinOp(
                        spv::Op::OpFAdd, type_float,
                        builder.createBinOp(
                            spv::Op::OpFMul, type_float,
                            builder.createCompositeExtract(source_vec4, type_float, i),
                            i == 3 ? unorm_scale_a : unorm_scale_rgb),
                        unorm_round_offset)),
                builder.makeUintConstant(10 * i), i == 3 ? width_a : width_rgb);
          }
        } break;
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16: {
          // Float16 has a wider range for color and alpha, and NaNs, so clamp and convert.
          packed[0] = SPIRVShaderTranslator::UnclampedFloat32To7e3(
              builder, builder.createCompositeExtract(source_vec4, type_float, 0),
              ext_inst_glsl_std_450);
          spv::Id width_rgb = builder.makeUintConstant(10);
          for (u32 i = 1; i < 3; ++i) {
            packed[0] = builder.CreateQuadOp(
                spv::Op::OpBitFieldInsert, type_uint, packed[0],
                SPIRVShaderTranslator::UnclampedFloat32To7e3(
                    builder, builder.createCompositeExtract(source_vec4, type_float, i),
                    ext_inst_glsl_std_450),
                builder.makeUintConstant(10 * i), width_rgb);
          }
          spv::Id alpha_saturated = builder.CreateTriBuiltinCall(
              type_float, ext_inst_glsl_std_450, GLSLstd450NClamp,
              builder.createCompositeExtract(source_vec4, type_float, 3),
              builder.makeFloatConstant(0.0f), builder.makeFloatConstant(1.0f));
          packed[0] = builder.CreateQuadOp(
              spv::Op::OpBitFieldInsert, type_uint, packed[0],
              builder.createUnaryOp(
                  spv::Op::OpConvertFToU, type_uint,
                  builder.createBinOp(
                      spv::Op::OpFAdd, type_float,
                      builder.createBinOp(spv::Op::OpFMul, type_float, alpha_saturated,
                                          builder.makeFloatConstant(3.0f)),
                      builder.makeFloatConstant(0.5f))),
              builder.makeUintConstant(30), builder.makeUintConstant(2));
        } break;
        case xenos::ColorRenderTargetFormat::k_16_16:
        case xenos::ColorRenderTargetFormat::k_16_16_16_16:
        case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
        case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT: {
          for (u32 i = 0; i <= static_cast<u32>(format_is_64bpp); ++i) {
            packed[i] = pack_dump_source16_pair_to_uint32(
                builder.createCompositeExtract(source_vec4, source_component_type, 2 * i),
                builder.createCompositeExtract(source_vec4, source_component_type, 2 * i + 1));
          }
        } break;
        // Float32 goes as uint32 to keep NaN encodings, though integer MSAA images are optional.
        case xenos::ColorRenderTargetFormat::k_32_FLOAT:
        case xenos::ColorRenderTargetFormat::k_32_32_FLOAT: {
          for (u32 i = 0; i <= static_cast<u32>(format_is_64bpp); ++i) {
            spv::Id& packed_ref = packed[i];
            packed_ref = builder.createCompositeExtract(source_vec4, source_component_type, i);
            if (!source_is_uint) {
              packed_ref = builder.createUnaryOp(spv::Op::OpBitcast, type_uint, packed_ref);
            }
          }
        } break;
      }
    }
  };

  if (!key.direct_resolve) {
    spv::Id rectangle_sample_x = builder.createCompositeExtract(global_invocation_id, type_uint, 0);
    u32 tile_width = (xenos::kEDRAMTileWidthSamples >> static_cast<u32>(format_is_64bpp)) *
                     options.resolution_scale_x;
    spv::Id const_tile_width = builder.makeUintConstant(tile_width);
    spv::Id rectangle_tile_index_x =
        builder.createBinOp(spv::Op::OpUDiv, type_uint, rectangle_sample_x, const_tile_width);
    spv::Id tile_sample_x =
        builder.createBinOp(spv::Op::OpUMod, type_uint, rectangle_sample_x, const_tile_width);
    spv::Id rectangle_sample_y = builder.createCompositeExtract(global_invocation_id, type_uint, 1);
    u32 tile_height = xenos::kEDRAMTileHeightSamples * options.resolution_scale_y;
    spv::Id const_tile_height = builder.makeUintConstant(tile_height);
    spv::Id rectangle_tile_index_y =
        builder.createBinOp(spv::Op::OpUDiv, type_uint, rectangle_sample_y, const_tile_height);
    spv::Id tile_sample_y =
        builder.createBinOp(spv::Op::OpUMod, type_uint, rectangle_sample_y, const_tile_height);

    id_vector_temp.clear();
    id_vector_temp.push_back(builder.makeIntConstant(kEDRAMDumpShaderPushConstantPitches));
    spv::Id pitches_constant = builder.createLoad(
        builder.CreateAccessChain(spv::StorageClass::PushConstant, push_constants, id_vector_temp),
        spv::NoPrecision);
    spv::Id const_edram_pitch_tiles_bits = builder.makeUintConstant(xenos::kEDRAMPitchTilesBits);
    spv::Id rectangle_tile_index = builder.createBinOp(
        spv::Op::OpIAdd, type_uint,
        builder.createBinOp(
            spv::Op::OpIMul, type_uint,
            builder.createTriOp(spv::Op::OpBitFieldUExtract, type_uint, pitches_constant,
                                const_uint_0, const_edram_pitch_tiles_bits),
            rectangle_tile_index_y),
        rectangle_tile_index_x);
    // Not wrapped yet, so the address relative to the base stays non negative after subtraction.
    id_vector_temp.clear();
    id_vector_temp.push_back(builder.makeIntConstant(kEDRAMDumpShaderPushConstantOffsets));
    spv::Id offsets_constant = builder.createLoad(
        builder.CreateAccessChain(spv::StorageClass::PushConstant, push_constants, id_vector_temp),
        spv::NoPrecision);
    spv::Id const_edram_base_tiles_bits_plus_1 =
        builder.makeUintConstant(xenos::kEDRAMBaseTilesBits + 1);
    spv::Id edram_tile_index_non_wrapped = builder.createBinOp(
        spv::Op::OpIAdd, type_uint,
        builder.createTriOp(spv::Op::OpBitFieldUExtract, type_uint, offsets_constant, const_uint_0,
                            const_edram_base_tiles_bits_plus_1),
        rectangle_tile_index);

    spv::Id edram_sample_address = builder.createBinOp(
        spv::Op::OpIAdd, type_uint,
        builder.createBinOp(
            spv::Op::OpIMul, type_uint, builder.makeUintConstant(tile_width * tile_height),
            builder.createBinOp(spv::Op::OpBitwiseAnd, type_uint, edram_tile_index_non_wrapped,
                                builder.makeUintConstant(xenos::kEDRAMTileCount - 1))),
        builder.createBinOp(
            spv::Op::OpIAdd, type_uint,
            builder.createBinOp(spv::Op::OpIMul, type_uint, const_tile_width, tile_sample_y),
            tile_sample_x));
    if (key.is_depth) {
      // Depth buffers swap 40 sample columns in the destination address.
      u32 tile_width_half = tile_width >> 1;
      edram_sample_address = builder.createUnaryOp(
          spv::Op::OpBitcast, type_uint,
          builder.createBinOp(
              spv::Op::OpIAdd, type_int,
              builder.createUnaryOp(spv::Op::OpBitcast, type_int, edram_sample_address),
              builder.createTriOp(
                  spv::Op::OpSelect, type_int,
                  builder.createBinOp(spv::Op::OpULessThan, builder.makeBoolType(), tile_sample_x,
                                      builder.makeUintConstant(tile_width_half)),
                  builder.makeIntConstant(static_cast<i32>(tile_width_half)),
                  builder.makeIntConstant(-static_cast<i32>(tile_width_half)))));
    }

    spv::Id source_tile_index = builder.createBinOp(
        spv::Op::OpISub, type_uint, edram_tile_index_non_wrapped,
        builder.createTriOp(spv::Op::OpBitFieldUExtract, type_uint, offsets_constant,
                            const_edram_base_tiles_bits_plus_1,
                            builder.makeUintConstant(xenos::kEDRAMBaseTilesBits)));
    spv::Id source_pitch_tiles =
        builder.createTriOp(spv::Op::OpBitFieldUExtract, type_uint, pitches_constant,
                            const_edram_pitch_tiles_bits, const_edram_pitch_tiles_bits);
    spv::Id source_tile_index_y =
        builder.createBinOp(spv::Op::OpUDiv, type_uint, source_tile_index, source_pitch_tiles);
    spv::Id source_tile_index_x =
        builder.createBinOp(spv::Op::OpUMod, type_uint, source_tile_index, source_pitch_tiles);
    spv::Id source_sample_x = builder.createBinOp(
        spv::Op::OpIAdd, type_uint,
        builder.createBinOp(spv::Op::OpIMul, type_uint, const_tile_width, source_tile_index_x),
        tile_sample_x);
    spv::Id source_sample_y = builder.createBinOp(
        spv::Op::OpIAdd, type_uint,
        builder.createBinOp(spv::Op::OpIMul, type_uint, const_tile_height, source_tile_index_y),
        tile_sample_y);
    spv::Id source_pixel_x = source_sample_x, source_pixel_y = source_sample_y;
    spv::Id source_sample_id = spv::NoResult;
    if (source_is_multisampled) {
      spv::Id const_uint_1 = builder.makeUintConstant(1);
      source_pixel_y = builder.createBinOp(spv::Op::OpShiftRightLogical, type_uint, source_sample_y,
                                           const_uint_1);
      if (key.msaa_samples >= xenos::MSAASamples::k4X) {
        source_pixel_x = builder.createBinOp(spv::Op::OpShiftRightLogical, type_uint,
                                             source_sample_x, const_uint_1);
        // The 4x sample index has the horizontal sample in bit 0 and the vertical one in bit 1.
        source_sample_id = builder.CreateQuadOp(
            spv::Op::OpBitFieldInsert, type_uint,
            builder.createBinOp(spv::Op::OpBitwiseAnd, type_uint, source_sample_x, const_uint_1),
            source_sample_y, const_uint_1, const_uint_1);
      } else {
        // The 2x sample index is converted from the guest to Vulkan standard sample locations.
        source_sample_id = builder.createTriOp(
            spv::Op::OpSelect, type_uint,
            builder.createBinOp(spv::Op::OpINotEqual, builder.makeBoolType(),
                                builder.createBinOp(spv::Op::OpBitwiseAnd, type_uint,
                                                    source_sample_y, const_uint_1),
                                const_uint_0),
            builder.makeUintConstant(draw_state::GetD3D10SampleIndexForGuest2xMSAA(
                1, options.msaa_2x_attachments_supported)),
            builder.makeUintConstant(draw_state::GetD3D10SampleIndexForGuest2xMSAA(
                0, options.msaa_2x_attachments_supported)));
      }
    }

    spv::Id packed[2] = {};
    load_and_pack(source_pixel_x, source_pixel_y, source_sample_id, packed);
    spv::Id store_value = packed[0];
    if (format_is_64bpp) {
      id_vector_temp.clear();
      id_vector_temp.push_back(packed[0]);
      id_vector_temp.push_back(packed[1]);
      store_value = builder.createCompositeConstruct(type_uint2, id_vector_temp);
    }
    id_vector_temp.clear();
    // The only SSBO structure member.
    id_vector_temp.push_back(builder.makeIntConstant(0));
    id_vector_temp.push_back(
        builder.createUnaryOp(spv::Op::OpBitcast, type_int, edram_sample_address));
    // Uniform rather than StorageBuffer, as SPIR-V 1.0 is generated.
    builder.createStore(store_value, builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                               dest_buffer, id_vector_temp));

  } else {
    auto load_push_constant = [&](EDRAMDumpShaderPushConstant constant) {
      id_vector_temp.clear();
      id_vector_temp.push_back(builder.makeIntConstant(static_cast<int>(constant)));
      return builder.createLoad(builder.CreateAccessChain(spv::StorageClass::PushConstant,
                                                          push_constants, id_vector_temp),
                                spv::NoPrecision);
    };
    auto uconst = [&](u32 value) { return builder.makeUintConstant(value); };
    auto extract = [&](spv::Id value, u32 offset, u32 count) {
      return builder.createTriOp(spv::Op::OpBitFieldUExtract, type_uint, value, uconst(offset),
                                 uconst(count));
    };
    auto shift_left = [&](spv::Id value, u32 amount) {
      return builder.createBinOp(spv::Op::OpShiftLeftLogical, type_uint, value, uconst(amount));
    };
    auto shift_right = [&](spv::Id value, u32 amount) {
      return builder.createBinOp(spv::Op::OpShiftRightLogical, type_uint, value, uconst(amount));
    };
    auto bitwise_and = [&](spv::Id value, u32 mask) {
      return builder.createBinOp(spv::Op::OpBitwiseAnd, type_uint, value, uconst(mask));
    };
    auto bitwise_or = [&](spv::Id a, spv::Id b) {
      return builder.createBinOp(spv::Op::OpBitwiseOr, type_uint, a, b);
    };
    auto bitwise_xor = [&](spv::Id a, spv::Id b) {
      return builder.createBinOp(spv::Op::OpBitwiseXor, type_uint, a, b);
    };
    auto add = [&](spv::Id a, spv::Id b) {
      return builder.createBinOp(spv::Op::OpIAdd, type_uint, a, b);
    };
    auto subtract = [&](spv::Id a, spv::Id b) {
      return builder.createBinOp(spv::Op::OpISub, type_uint, a, b);
    };
    auto multiply = [&](spv::Id a, spv::Id b) {
      return builder.createBinOp(spv::Op::OpIMul, type_uint, a, b);
    };
    auto equals = [&](spv::Id value, u32 constant) {
      return builder.createBinOp(spv::Op::OpIEqual, type_bool, value, uconst(constant));
    };
    auto select = [&](spv::Id condition, spv::Id a, spv::Id b) {
      return builder.createTriOp(spv::Op::OpSelect, type_uint, condition, a, b);
    };

    // One thread writes a run of destination pixels that the guest layout stores contiguously, so
    // the loads are adjacent texels and the stores whole 16-byte blocks. Mirrors
    // GetDirectResolveThread in direct_resolve.h.
    u32 pixels_per_store =
        kEDRAMDumpShaderResolvePixelsPerStore >> static_cast<u32>(format_is_64bpp);
    u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(format_is_64bpp);
    u32 msaa_x_log2 = static_cast<u32>(key.msaa_samples >= xenos::MSAASamples::k4X);
    u32 msaa_y_log2 = static_cast<u32>(key.msaa_samples >= xenos::MSAASamples::k2X);
    auto [tile_pixels_x, tile_pixels_y] =
        GetDirectResolveTilePixels(format_is_64bpp, key.msaa_samples);
    u32 tile_width = tile_pixels_x << msaa_x_log2;
    u32 tile_height = tile_pixels_y << msaa_y_log2;

    spv::Id pitches_constant = load_push_constant(kEDRAMDumpShaderPushConstantPitches);
    spv::Id offsets_constant = load_push_constant(kEDRAMDumpShaderPushConstantOffsets);
    spv::Id resolve_edram_info = load_push_constant(kEDRAMDumpShaderPushConstantResolveEDRAMInfo);
    spv::Id resolve_coordinate_info =
        load_push_constant(kEDRAMDumpShaderPushConstantResolveCoordinateInfo);
    spv::Id resolve_dest_info = load_push_constant(kEDRAMDumpShaderPushConstantResolveDestInfo);
    spv::Id resolve_dest_coordinate_info =
        load_push_constant(kEDRAMDumpShaderPushConstantResolveDestCoordinateInfo);
    spv::Id dispatch_tile = load_push_constant(kEDRAMDumpShaderPushConstantResolveDispatchTile);

    spv::Id run_x = multiply(builder.createCompositeExtract(global_invocation_id, type_uint, 0),
                             uconst(pixels_per_thread));
    spv::Id run_y = builder.createCompositeExtract(global_invocation_id, type_uint, 1);
    // A run never crosses a tile edge, as tiles are a whole number of runs wide. Tiles are a
    // power of two pixels tall, but not wide.
    spv::Id tile_x =
        add(extract(dispatch_tile, 0, xenos::kEDRAMPitchTilesBits),
            builder.createBinOp(spv::Op::OpUDiv, type_uint, run_x, uconst(tile_pixels_x)));
    spv::Id tile_y =
        add(extract(dispatch_tile, xenos::kEDRAMPitchTilesBits, xenos::kEDRAMPitchTilesBits),
            shift_right(run_y, rex::log2_floor(tile_pixels_y)));
    spv::Id pixel_in_tile_x =
        builder.createBinOp(spv::Op::OpUMod, type_uint, run_x, uconst(tile_pixels_x));
    spv::Id pixel_in_tile_y = bitwise_and(run_y, tile_pixels_y - 1);

    // The destination pixel relative to the resolve rectangle. Pixels of the first tile before
    // the rectangle wrap around and fail the width comparison.
    spv::Id dest_x = subtract(
        add(multiply(tile_x, uconst(tile_pixels_x)), pixel_in_tile_x),
        shift_left(extract(resolve_coordinate_info, kDirectResolveCoordinateInfoOffsetXShift,
                           kDirectResolveCoordinateInfoOffsetXBits),
                   xenos::kResolveAlignmentPixelsLog2));
    spv::Id dest_y = subtract(
        add(multiply(tile_y, uconst(tile_pixels_y)), pixel_in_tile_y),
        shift_left(extract(resolve_coordinate_info, kDirectResolveCoordinateInfoOffsetYShift, 1),
                   xenos::kResolveAlignmentPixelsLog2));
    // The groups round the dispatch up, and runs past its tiles belong to other dispatches.
    spv::Id in_dispatch = builder.createBinOp(
        spv::Op::OpULessThan, type_bool, run_x,
        multiply(
            extract(dispatch_tile, 2 * xenos::kEDRAMPitchTilesBits, xenos::kEDRAMPitchTilesBits),
            uconst(tile_pixels_x)));
    spv::Id write_condition = builder.createBinOp(
        spv::Op::OpLogicalAnd, type_bool, in_dispatch,
        builder.createBinOp(
            spv::Op::OpLogicalAnd, type_bool,
            builder.createBinOp(
                spv::Op::OpULessThan, type_bool, dest_x,
                shift_left(extract(resolve_coordinate_info, kDirectResolveCoordinateInfoWidthShift,
                                   kDirectResolveCoordinateInfoWidthBits),
                           xenos::kResolveAlignmentPixelsLog2)),
            builder.createBinOp(
                spv::Op::OpULessThan, type_bool, dest_y,
                shift_left(load_push_constant(kEDRAMDumpShaderPushConstantResolveHeightDiv8),
                           xenos::kResolveAlignmentPixelsLog2))));

    // The selected sample, as in XeEdramOffsetBytes: bit 1 of the sample index on X, bit 0 on Y.
    // The fast copies select a single sample, so the field is the sample index.
    spv::Id sample_select =
        extract(resolve_dest_coordinate_info, kDirectResolveDestCoordinateInfoSampleSelectShift, 3);
    spv::Id tile_sample_x = add(shift_left(pixel_in_tile_x, msaa_x_log2),
                                bitwise_and(shift_right(sample_select, 1), 1));
    spv::Id tile_sample_y =
        add(shift_left(pixel_in_tile_y, msaa_y_log2), bitwise_and(sample_select, 1));
    spv::Id edram_tile_index =
        add(add(extract(resolve_edram_info, kDirectResolveEDRAMInfoBaseTilesShift,
                        xenos::kEDRAMBaseTilesBits),
                multiply(extract(resolve_edram_info, 0, xenos::kEDRAMPitchTilesBits), tile_y)),
            tile_x);
    // The same tile in the source render target, with its own base and pitch.
    spv::Id source_tile_index = subtract(
        edram_tile_index,
        extract(offsets_constant, xenos::kEDRAMBaseTilesBits + 1, xenos::kEDRAMBaseTilesBits));
    spv::Id source_pitch_tiles =
        extract(pitches_constant, xenos::kEDRAMPitchTilesBits, xenos::kEDRAMPitchTilesBits);
    spv::Id source_sample_x = add(
        multiply(uconst(tile_width), builder.createBinOp(spv::Op::OpUMod, type_uint,
                                                         source_tile_index, source_pitch_tiles)),
        tile_sample_x);
    spv::Id source_sample_y = add(
        multiply(uconst(tile_height), builder.createBinOp(spv::Op::OpUDiv, type_uint,
                                                          source_tile_index, source_pitch_tiles)),
        tile_sample_y);
    // The sample index is the same across the run, which only advances the pixel.
    spv::Id source_pixel_x = shift_right(source_sample_x, msaa_x_log2);
    spv::Id source_pixel_y = shift_right(source_sample_y, msaa_y_log2);
    spv::Id source_sample_id = spv::NoResult;
    if (source_is_multisampled) {
      spv::Id const_uint_1 = uconst(1);
      if (key.msaa_samples >= xenos::MSAASamples::k4X) {
        // The 4x sample index has the horizontal sample in bit 0 and the vertical one in bit 1.
        source_sample_id = builder.CreateQuadOp(spv::Op::OpBitFieldInsert, type_uint,
                                                bitwise_and(source_sample_x, 1), source_sample_y,
                                                const_uint_1, const_uint_1);
      } else {
        // The 2x sample index is converted from the guest to Vulkan standard sample locations.
        source_sample_id = select(builder.createBinOp(spv::Op::OpINotEqual, type_bool,
                                                      bitwise_and(source_sample_y, 1), uconst(0)),
                                  uconst(draw_state::GetD3D10SampleIndexForGuest2xMSAA(
                                      1, options.msaa_2x_attachments_supported)),
                                  uconst(draw_state::GetD3D10SampleIndexForGuest2xMSAA(
                                      0, options.msaa_2x_attachments_supported)));
      }
    }

    SPIRVBuilder::IfBuilder if_write(write_condition, spv::SelectionControlMask::MaskNone, builder);

    // Dense dwords, one per pixel at 32bpp and two at 64bpp, so four are one 16-byte store.
    u32 dwords_per_pixel = static_cast<u32>(format_is_64bpp) + 1;
    std::vector<spv::Id> run_packed(static_cast<size_t>(pixels_per_thread) * dwords_per_pixel);
    for (u32 i = 0; i < pixels_per_thread; ++i) {
      spv::Id pixel_packed[2] = {};
      load_and_pack(i ? add(source_pixel_x, uconst(i)) : source_pixel_x, source_pixel_y,
                    source_sample_id, pixel_packed);
      for (u32 j = 0; j < dwords_per_pixel; ++j) {
        run_packed[i * dwords_per_pixel + j] = pixel_packed[j];
      }
    }

    // What the fast copy does to the bits after reading them back from EDRAM. The red and blue
    // swap is keyed on the resolve's format, not the render target's, like the round trip.
    spv::Id dest_swap = builder.createBinOp(
        spv::Op::OpINotEqual, type_bool,
        bitwise_and(resolve_dest_info, u32(1) << kDirectResolveDestInfoSwapShift), uconst(0));
    spv::Id edram_format = extract(resolve_edram_info, kDirectResolveEDRAMInfoFormatShift,
                                   xenos::kRenderTargetFormatBits);
    auto format_is = [&](std::initializer_list<xenos::ColorRenderTargetFormat> formats) {
      spv::Id result = spv::NoResult;
      for (xenos::ColorRenderTargetFormat format : formats) {
        spv::Id is_format = equals(edram_format, static_cast<u32>(format));
        result = result == spv::NoResult
                     ? is_format
                     : builder.createBinOp(spv::Op::OpLogicalOr, type_bool, result, is_format);
      }
      return result;
    };
    // The 8in64 and 8in128 swaps of the fast copies never need a neighbor's dwords.
    spv::Id endian = extract(resolve_dest_info, 0, kDirectResolveDestInfoEndianBits);
    spv::Id is_8in64 = equals(endian, static_cast<u32>(xenos::Endian128::k8in64));
    if (format_is_64bpp) {
      // XeEndianSwap64 exchanges the dwords for 8in64, then swaps as 8in32.
      endian = select(is_8in64, uconst(static_cast<u32>(xenos::Endian128::k8in32)), endian);
    }
    spv::Id endian_is_8in32 = equals(endian, static_cast<u32>(xenos::Endian128::k8in32));
    spv::Id swap_bytes_in_16 = builder.createBinOp(
        spv::Op::OpLogicalOr, type_bool, equals(endian, static_cast<u32>(xenos::Endian128::k8in16)),
        endian_is_8in32);
    spv::Id swap_halves_in_32 =
        builder.createBinOp(spv::Op::OpLogicalOr, type_bool, endian_is_8in32,
                            equals(endian, static_cast<u32>(xenos::Endian128::k16in32)));
    if (!format_is_64bpp) {
      spv::Id swap_8888 = format_is({xenos::ColorRenderTargetFormat::k_8_8_8_8,
                                     xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA});
      spv::Id swap_2101010 =
          format_is({xenos::ColorRenderTargetFormat::k_2_10_10_10,
                     xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
                     xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
                     xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16});
      for (u32 i = 0; i < pixels_per_thread; ++i) {
        spv::Id& pixel = run_packed[i];
        // XeResolveSwapRedBlue_8_8_8_8 and XeResolveSwapRedBlue_2_10_10_10.
        spv::Id swapped_8888 = bitwise_or(bitwise_or(bitwise_and(pixel, ~u32(0xFF00FF)),
                                                     shift_left(bitwise_and(pixel, 0xFF), 16)),
                                          bitwise_and(shift_right(pixel, 16), 0xFF));
        spv::Id swapped_2101010 = bitwise_or(bitwise_or(bitwise_and(pixel, ~u32(0x3FF003FF)),
                                                        shift_left(bitwise_and(pixel, 0x3FF), 20)),
                                             bitwise_and(shift_right(pixel, 20), 0x3FF));
        pixel = select(
            dest_swap,
            select(swap_8888, swapped_8888, select(swap_2101010, swapped_2101010, pixel)), pixel);
      }
    } else {
      spv::Id swap_64bpp =
          builder.createBinOp(spv::Op::OpLogicalAnd, type_bool, dest_swap,
                              format_is({xenos::ColorRenderTargetFormat::k_16_16_16_16,
                                         xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT}));
      for (u32 i = 0; i < pixels_per_thread; ++i) {
        spv::Id* pixel = &run_packed[size_t{i} * 2];
        // XeResolveSwap4PixelsRedBlue64bpp exchanges the low halves of the two dwords.
        spv::Id swapped_0 =
            bitwise_or(bitwise_and(pixel[0], ~u32(0xFFFF)), bitwise_and(pixel[1], 0xFFFF));
        spv::Id swapped_1 =
            bitwise_or(bitwise_and(pixel[1], ~u32(0xFFFF)), bitwise_and(pixel[0], 0xFFFF));
        spv::Id red_blue_0 = select(swap_64bpp, swapped_0, pixel[0]);
        spv::Id red_blue_1 = select(swap_64bpp, swapped_1, pixel[1]);
        // Then the 8in64 dword exchange, before the 32-bit swaps.
        pixel[0] = select(is_8in64, red_blue_1, red_blue_0);
        pixel[1] = select(is_8in64, red_blue_0, red_blue_1);
      }
    }
    // XeEndianSwap32.
    for (spv::Id& value : run_packed) {
      value = select(swap_bytes_in_16,
                     bitwise_or(shift_left(bitwise_and(value, 0x00FF00FF), 8),
                                shift_right(bitwise_and(value, 0xFF00FF00), 8)),
                     value);
      value = select(swap_halves_in_32, bitwise_or(shift_left(value, 16), shift_right(value, 16)),
                     value);
    }

    // XeResolveDestPixelAddress for the start of the run, mirroring GetDirectResolveDestOffset.
    spv::Id tiled_x = add(dest_x, shift_left(extract(resolve_dest_coordinate_info,
                                                     kDirectResolveDestCoordinateInfoOffsetXShift,
                                                     kDirectResolveDestCoordinateInfoOffsetBits),
                                             xenos::kResolveAlignmentPixelsLog2));
    spv::Id tiled_y = add(dest_y, shift_left(extract(resolve_dest_coordinate_info,
                                                     kDirectResolveDestCoordinateInfoOffsetYShift,
                                                     kDirectResolveDestCoordinateInfoOffsetBits),
                                             xenos::kResolveAlignmentPixelsLog2));
    u32 bytes_per_block_log2 = 2 + static_cast<u32>(format_is_64bpp);
    spv::Id dest_pitch_macro_tiles =
        extract(resolve_dest_coordinate_info, 0, kDirectResolveDestCoordinateInfoPitchBits);
    // XenosTextureTiledAddressCombine.
    auto combine = [&](spv::Id outer_inner_bytes, spv::Id bank, spv::Id pipe, spv::Id y_lsb) {
      spv::Id address =
          bitwise_or(bitwise_or(shift_left(y_lsb, 4), shift_left(pipe, 6)), shift_left(bank, 11));
      address = bitwise_or(address, bitwise_and(outer_inner_bytes, 0xF));
      address =
          bitwise_or(address, shift_left(bitwise_and(shift_right(outer_inner_bytes, 4), 0x1), 5));
      address =
          bitwise_or(address, shift_left(bitwise_and(shift_right(outer_inner_bytes, 5), 0x7), 8));
      return bitwise_or(address, shift_left(shift_right(outer_inner_bytes, 8), 12));
    };
    // XenosTextureTiledAddress2D.
    spv::Id outer_blocks_2d = shift_left(
        add(multiply(shift_right(tiled_y, 5), dest_pitch_macro_tiles), shift_right(tiled_x, 5)), 6);
    spv::Id inner_blocks_2d = bitwise_or(shift_left(bitwise_and(shift_right(tiled_y, 1), 0x7), 3),
                                         bitwise_and(tiled_x, 0x7));
    spv::Id address_2d =
        combine(shift_left(bitwise_or(outer_blocks_2d, inner_blocks_2d), bytes_per_block_log2),
                bitwise_and(shift_right(tiled_y, 4), 0x1),
                bitwise_xor(bitwise_and(shift_right(tiled_x, 3), 0x3),
                            shift_left(bitwise_and(shift_right(tiled_y, 3), 0x1), 1)),
                bitwise_and(tiled_y, 1));
    // XenosTextureTiledAddress3D, for array destinations.
    spv::Id dest_slice = extract(resolve_dest_info, kDirectResolveDestInfoSliceShift,
                                 kDirectResolveDestInfoSliceBits);
    spv::Id dest_slice_pitch_macro_tiles = shift_left(
        extract(resolve_dest_coordinate_info, kDirectResolveDestCoordinateInfoHeightShift,
                kDirectResolveDestCoordinateInfoPitchBits),
        xenos::kTextureTileWidthHeightLog2 - kDirectResolveMacroTileHeight3DLog2);
    spv::Id outer_blocks_3d = shift_left(
        add(multiply(add(multiply(shift_right(dest_slice, 2), dest_slice_pitch_macro_tiles),
                         shift_right(tiled_y, kDirectResolveMacroTileHeight3DLog2)),
                     dest_pitch_macro_tiles),
            shift_right(tiled_x, 5)),
        7);
    spv::Id inner_blocks_3d =
        bitwise_or(bitwise_or(shift_left(bitwise_and(dest_slice, 0x3), 5),
                              shift_left(bitwise_and(shift_right(tiled_y, 1), 0x3), 3)),
                   bitwise_and(tiled_x, 0x7));
    spv::Id bank_3d =
        bitwise_and(bitwise_xor(shift_right(tiled_y, 3), shift_right(dest_slice, 2)), 0x1);
    spv::Id address_3d = combine(
        shift_left(bitwise_or(outer_blocks_3d, inner_blocks_3d), bytes_per_block_log2), bank_3d,
        bitwise_xor(bitwise_and(shift_right(tiled_x, 3), 0x3), shift_left(bank_3d, 1)),
        bitwise_and(tiled_y, 1));
    spv::Id dest_address =
        add(select(builder.createBinOp(
                       spv::Op::OpINotEqual, type_bool,
                       bitwise_and(resolve_dest_info, u32(1) << kDirectResolveDestInfoIsArrayShift),
                       uconst(0)),
                   address_3d, address_2d),
            load_push_constant(kEDRAMDumpShaderPushConstantResolveDestBase));

    // Within a run, the second half is not adjacent to the first in the tiled layout.
    for (u32 block = 0; block < 2; ++block) {
      spv::Id block_address =
          block ? add(dest_address, uconst(GetDirectResolveTiledAddressXInMacroXor(
                                        pixels_per_store, bytes_per_block_log2)))
                : dest_address;
      u32 first_dword = block * pixels_per_store * dwords_per_pixel;
      id_vector_temp.clear();
      for (u32 i = 0; i < 4; ++i) {
        id_vector_temp.push_back(run_packed[first_dword + i]);
      }
      spv::Id block_value = builder.createCompositeConstruct(type_uint4, id_vector_temp);
      id_vector_temp.clear();
      // The only SSBO structure member.
      id_vector_temp.push_back(builder.makeIntConstant(0));
      id_vector_temp.push_back(
          builder.createUnaryOp(spv::Op::OpBitcast, type_int, shift_right(block_address, 4)));
      builder.createStore(block_value, builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                                 dest_buffer, id_vector_temp));
    }
    if_write.MakeEndIf();
  }

  builder.leaveFunction();
  builder.addExecutionMode(
      main_function, spv::ExecutionMode::LocalSize,
      static_cast<int>(key.direct_resolve ? kEDRAMDumpShaderResolveThreadsPerGroupX
                                          : kEDRAMDumpShaderSamplesPerGroupX),
      static_cast<int>(key.direct_resolve ? kEDRAMDumpShaderResolveThreadsPerGroupY
                                          : kEDRAMDumpShaderSamplesPerGroupY),
      1);
  spv::Instruction* entry_point =
      builder.addEntryPoint(spv::ExecutionModel::GLCompute, main_function, "main");
  // SPIR-V 1.0 needs only inputs and outputs in the entry point interface, not bindings.
  entry_point->addIdOperand(input_global_invocation_id);

  std::vector<unsigned int> shader_code;
  builder.dump(shader_code);

  return std::vector<u32>(shader_code.begin(), shader_code.end());
}

}  // namespace rex::gpu
