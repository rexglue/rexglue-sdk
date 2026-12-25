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
 * @modified    Rien Gupta, 2026 - Split out of gpu/xenos/vulkan/pipeline_cache.cpp
 */

#include "gpu/xenos/vulkan/builtin_geometry_shader.h"

#include "gpu/xenos/draw_state.h"

#include <array>
#include <bit>
#include <format>
#include <memory>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/geometry_shader_distances.h"

namespace rex::gpu::vulkan {

std::vector<unsigned int> BuildGeometryShader(GeometryShaderKey key,
                                              const SPIRVShaderTranslator::Features& features) {
  std::vector<spv::Id> id_vector_temp;
  std::vector<unsigned int> uint_vector_temp;

  spv::ExecutionMode input_primitive_execution_mode = static_cast<spv::ExecutionMode>(0);
  u32 input_primitive_vertex_count = 0;
  spv::ExecutionMode output_primitive_execution_mode = static_cast<spv::ExecutionMode>(0);
  u32 output_max_vertices = 0;
  switch (key.type) {
    case PipelineGeometryShader::kPointList:
      input_primitive_execution_mode = spv::ExecutionMode::InputPoints;
      input_primitive_vertex_count = 1;
      output_primitive_execution_mode = spv::ExecutionMode::OutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kRectangleList:
      input_primitive_execution_mode = spv::ExecutionMode::Triangles;
      input_primitive_vertex_count = 3;
      output_primitive_execution_mode = spv::ExecutionMode::OutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kQuadList:
      input_primitive_execution_mode = spv::ExecutionMode::InputLinesAdjacency;
      input_primitive_vertex_count = 4;
      output_primitive_execution_mode = spv::ExecutionMode::OutputTriangleStrip;
      output_max_vertices = 4;
      break;
    default:
      REX_UNHANDLED_CASE(key.type);
  }

  const GeometryShaderDistanceCounts distance_counts = GetGeometryShaderDistanceCounts(
      key.type == PipelineGeometryShader::kPointList, key.user_clip_plane_count,
      key.user_clip_plane_cull != 0, key.has_vertex_kill_and != 0, key.point_ps_ucp_mode,
      key.cull_distances_as_clip != 0);
  u32 clip_distance_count = distance_counts.clip_distance_count;
  u32 user_cull_distance_count = distance_counts.user_cull_distance_count;
  u32 cull_distance_count = distance_counts.cull_distance_count;
  u32 input_clip_distance_count = distance_counts.input_clip_distance_count;
  u32 input_cull_distance_count = distance_counts.input_cull_distance_count;
  u32 input_cull_distance_first = distance_counts.input_cull_distance_first;
  bool point_recalculate_clip_distances = distance_counts.point_recalculate_clip_distances;
  bool point_recalculate_cull_distances = distance_counts.point_recalculate_cull_distances;

  spv::SpvBuildLogger builder_logger;
  const unsigned int spirv_version = features.spirv_version;
  spv::SpvBuildLogger* builder_logger_ptr =
      spirv_version == spv::Spv_1_0 ? &builder_logger : nullptr;
  SPIRVBuilder builder(spirv_version, (SPIRVShaderTranslator::kSPIRVMagicToolID << 16) | 1,
                       builder_logger_ptr);
  builder.addCapability(spv::Capability::Geometry);
  if (input_clip_distance_count) {
    builder.addCapability(spv::Capability::ClipDistance);
  }
  if (input_cull_distance_count) {
    builder.addCapability(spv::Capability::CullDistance);
  }
  bool denorm_flush_to_zero_float32 = features.denorm_flush_to_zero_float32;
  bool signed_zero_inf_nan_preserve_float32 = features.signed_zero_inf_nan_preserve_float32;
  bool rounding_mode_rte_float32 = features.rounding_mode_rte_float32;
  if (spirv_version < spv::Spv_1_4) {
    if (denorm_flush_to_zero_float32 || signed_zero_inf_nan_preserve_float32 ||
        rounding_mode_rte_float32) {
      builder.addExtension("SPV_KHR_float_controls");
    }
  }
  builder.setMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
  builder.setSource(spv::SourceLanguage::Unknown, 0);

  std::vector<spv::Id> main_interface;

  spv::Id type_void = builder.makeVoidType();
  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_bool4 = builder.makeVectorType(type_bool, 4);
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float, 2);
  spv::Id type_float3 = builder.makeVectorType(type_float, 3);
  spv::Id type_float4 = builder.makeVectorType(type_float, 4);
  spv::Id type_float4_array_6 =
      builder.makeArrayType(type_float4, builder.makeUintConstant(6), sizeof(f32) * 4);
  builder.addDecoration(type_float4_array_6, spv::Decoration::ArrayStride, sizeof(f32) * 4);
  spv::Id type_clip_distances =
      clip_distance_count
          ? builder.makeArrayType(type_float, builder.makeUintConstant(clip_distance_count), 0)
          : spv::NoType;
  spv::Id type_in_clip_distances =
      input_clip_distance_count == clip_distance_count
          ? type_clip_distances
          : builder.makeArrayType(type_float, builder.makeUintConstant(input_clip_distance_count),
                                  0);
  spv::Id type_cull_distances =
      input_cull_distance_count
          ? builder.makeArrayType(type_float, builder.makeUintConstant(input_cull_distance_count),
                                  0)
          : spv::NoType;

  enum PointConstant : u8 {
    kPointConstantConstantDiameter,
    kPointConstantScreenDiameterToNdcRadius,
    kPointConstantNdcScale,
    kPointConstantNdcOffset,
    kPointConstantUserClipPlanes,
    kPointConstantCount,
  };
  spv::Id type_system_constants = spv::NoType;
  if (key.type == PipelineGeometryShader::kPointList) {
    id_vector_temp.clear();
    id_vector_temp.resize(kPointConstantCount);
    id_vector_temp[kPointConstantConstantDiameter] = type_float2;
    id_vector_temp[kPointConstantScreenDiameterToNdcRadius] = type_float2;
    id_vector_temp[kPointConstantNdcScale] = type_float3;
    id_vector_temp[kPointConstantNdcOffset] = type_float3;
    id_vector_temp[kPointConstantUserClipPlanes] = type_float4_array_6;
    type_system_constants = builder.makeStructType(id_vector_temp, {}, "XeSystemConstants");
    builder.addMemberName(type_system_constants, kPointConstantConstantDiameter,
                          "point_constant_diameter");
    builder.addMemberDecoration(type_system_constants, kPointConstantConstantDiameter,
                                spv::Decoration::Offset,
                                static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants,
                                                          point_constant_diameter)));
    builder.addMemberName(type_system_constants, kPointConstantScreenDiameterToNdcRadius,
                          "point_screen_diameter_to_ndc_radius");
    builder.addMemberDecoration(type_system_constants, kPointConstantScreenDiameterToNdcRadius,
                                spv::Decoration::Offset,
                                static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants,
                                                          point_screen_diameter_to_ndc_radius)));
    builder.addMemberName(type_system_constants, kPointConstantNdcScale, "ndc_scale");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantNdcScale, spv::Decoration::Offset,
        static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants, ndc_scale)));
    builder.addMemberName(type_system_constants, kPointConstantNdcOffset, "ndc_offset");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantNdcOffset, spv::Decoration::Offset,
        static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants, ndc_offset)));
    builder.addMemberName(type_system_constants, kPointConstantUserClipPlanes, "user_clip_planes");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantUserClipPlanes, spv::Decoration::Offset,
        static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants, user_clip_planes)));
  }
  spv::Id uniform_system_constants = spv::NoResult;
  if (type_system_constants != spv::NoType) {
    builder.addDecoration(type_system_constants, spv::Decoration::Block);
    uniform_system_constants =
        builder.createVariable(spv::NoPrecision, spv::StorageClass::Uniform, type_system_constants,
                               "xe_uniform_system_constants");
    builder.addDecoration(uniform_system_constants, spv::Decoration::DescriptorSet,
                          static_cast<int>(SPIRVShaderTranslator::kDescriptorSetConstants));
    builder.addDecoration(uniform_system_constants, spv::Decoration::Binding,
                          static_cast<int>(SPIRVShaderTranslator::kConstantBufferSystem));
    // Before SPIR-V 1.4, the entry point interface lists only Input and Output variables.
    if (spirv_version >= spv::Spv_1_4) {
      main_interface.push_back(uniform_system_constants);
    }
  }

  spv::Id const_input_primitive_vertex_count =
      builder.makeUintConstant(input_primitive_vertex_count);

  id_vector_temp.clear();
  i32 member_in_gl_per_vertex_position = static_cast<i32>(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_in_gl_per_vertex_position =
      builder.makeIntConstant(member_in_gl_per_vertex_position);
  i32 member_in_gl_per_vertex_clip_distance = -1;
  spv::Id const_member_in_gl_per_vertex_clip_distance = spv::NoResult;
  if (input_clip_distance_count) {
    member_in_gl_per_vertex_clip_distance = static_cast<i32>(id_vector_temp.size());
    id_vector_temp.push_back(type_in_clip_distances);
    const_member_in_gl_per_vertex_clip_distance =
        builder.makeIntConstant(member_in_gl_per_vertex_clip_distance);
  }
  i32 member_in_gl_per_vertex_cull_distance = -1;
  if (input_cull_distance_count) {
    member_in_gl_per_vertex_cull_distance = static_cast<i32>(id_vector_temp.size());
    id_vector_temp.push_back(type_cull_distances);
  }
  spv::Id type_struct_in_gl_per_vertex = builder.makeStructType(id_vector_temp, {}, "gl_PerVertex");
  builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_position,
                        "gl_Position");
  builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_position,
                              spv::Decoration::BuiltIn, static_cast<int>(spv::BuiltIn::Position));
  if (input_clip_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
                                spv::Decoration::BuiltIn,
                                static_cast<int>(spv::BuiltIn::ClipDistance));
  }
  if (input_cull_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
                          "gl_CullDistance");
    builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
                                spv::Decoration::BuiltIn,
                                static_cast<int>(spv::BuiltIn::CullDistance));
  }
  builder.addDecoration(type_struct_in_gl_per_vertex, spv::Decoration::Block);
  spv::Id type_array_in_gl_per_vertex =
      builder.makeArrayType(type_struct_in_gl_per_vertex, const_input_primitive_vertex_count, 0);
  spv::Id in_gl_per_vertex = builder.createVariable(spv::NoPrecision, spv::StorageClass::Input,
                                                    type_array_in_gl_per_vertex, "gl_in");
  main_interface.push_back(in_gl_per_vertex);
  // The input clip distances that clip, as the output gl_ClipDistance type.
  auto load_input_clip_distances = [&](spv::Id vertex_index) {
    if (input_clip_distance_count == clip_distance_count) {
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_index);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
      return builder.createLoad(
          builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
    }
    std::vector<spv::Id> clip_distances;
    clip_distances.reserve(clip_distance_count);
    for (u32 i = 0; i < clip_distance_count; ++i) {
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_index);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
      id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(i)));
      clip_distances.push_back(builder.createLoad(
          builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision));
    }
    return builder.createCompositeConstruct(type_clip_distances, clip_distances);
  };

  u32 output_location = 0;

  std::array<spv::Id, xenos::kMaxInterpolators> out_interpolators;
  for (u32 i = 0; i < key.interpolator_count; ++i) {
    spv::Id out_interpolator =
        builder.createVariable(spv::NoPrecision, spv::StorageClass::Output, type_float4,
                               std::format("xe_out_interpolator_{}", i).c_str());
    out_interpolators[i] = out_interpolator;
    builder.addDecoration(out_interpolator, spv::Decoration::Location,
                          static_cast<int>(output_location));
    builder.addDecoration(out_interpolator, spv::Decoration::Invariant);
    main_interface.push_back(out_interpolator);
    ++output_location;
  }

  spv::Id out_point_coordinates = spv::NoResult;
  if (key.has_point_coordinates) {
    out_point_coordinates = builder.createVariable(spv::NoPrecision, spv::StorageClass::Output,
                                                   type_float2, "xe_out_point_coordinates");
    builder.addDecoration(out_point_coordinates, spv::Decoration::Location,
                          static_cast<int>(output_location));
    builder.addDecoration(out_point_coordinates, spv::Decoration::Invariant);
    main_interface.push_back(out_point_coordinates);
    ++output_location;
  }

  const u32 flat_interpolator_count =
      key.flat_interpolator_copies
          ? static_cast<u32>(std::popcount(
                features.GetFlatInterpolatorCopyMask((UINT32_C(1) << key.interpolator_count) - 1)))
          : 0;
  std::array<spv::Id, xenos::kMaxInterpolators> out_flat_interpolators;
  for (u32 i = 0; i < flat_interpolator_count; ++i) {
    out_flat_interpolators[i] =
        builder.createVariable(spv::NoPrecision, spv::StorageClass::Output, type_float4,
                               std::format("xe_out_interpolator_flat_{}", i).c_str());
    builder.addDecoration(out_flat_interpolators[i], spv::Decoration::Location,
                          static_cast<int>(output_location));
    builder.addDecoration(out_flat_interpolators[i], spv::Decoration::Invariant);
    main_interface.push_back(out_flat_interpolators[i]);
    ++output_location;
  }

  u32 input_location = 0;

  std::array<spv::Id, xenos::kMaxInterpolators> in_interpolators;
  for (u32 i = 0; i < key.interpolator_count; ++i) {
    spv::Id in_interpolator = builder.createVariable(
        spv::NoPrecision, spv::StorageClass::Input,
        builder.makeArrayType(type_float4, const_input_primitive_vertex_count, 0),
        std::format("xe_in_interpolator_{}", i).c_str());
    in_interpolators[i] = in_interpolator;
    builder.addDecoration(in_interpolator, spv::Decoration::Location,
                          static_cast<int>(input_location));
    main_interface.push_back(in_interpolator);
    ++input_location;
  }

  spv::Id in_point_size = spv::NoResult;
  if (key.has_point_size) {
    in_point_size = builder.createVariable(
        spv::NoPrecision, spv::StorageClass::Input,
        builder.makeArrayType(type_float, const_input_primitive_vertex_count, 0),
        "xe_in_point_size");
    builder.addDecoration(in_point_size, spv::Decoration::Location,
                          static_cast<int>(input_location));
    main_interface.push_back(in_point_size);
    ++input_location;
  }

  std::array<spv::Id, xenos::kMaxInterpolators> in_flat_interpolators;
  for (u32 i = 0; i < flat_interpolator_count; ++i) {
    in_flat_interpolators[i] = builder.createVariable(
        spv::NoPrecision, spv::StorageClass::Input,
        builder.makeArrayType(type_float4, const_input_primitive_vertex_count, 0),
        std::format("xe_in_interpolator_flat_{}", i).c_str());
    builder.addDecoration(in_flat_interpolators[i], spv::Decoration::Location,
                          static_cast<int>(input_location));
    main_interface.push_back(in_flat_interpolators[i]);
    ++input_location;
  }

  id_vector_temp.clear();
  i32 member_out_gl_per_vertex_position = static_cast<i32>(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_out_gl_per_vertex_position =
      builder.makeIntConstant(member_out_gl_per_vertex_position);
  i32 member_out_gl_per_vertex_clip_distance = -1;
  spv::Id const_member_out_gl_per_vertex_clip_distance = spv::NoResult;
  if (clip_distance_count) {
    member_out_gl_per_vertex_clip_distance = static_cast<i32>(id_vector_temp.size());
    id_vector_temp.push_back(type_clip_distances);
    const_member_out_gl_per_vertex_clip_distance =
        builder.makeIntConstant(member_out_gl_per_vertex_clip_distance);
  }
  spv::Id type_struct_out_gl_per_vertex =
      builder.makeStructType(id_vector_temp, {}, "gl_PerVertex");
  builder.addMemberName(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_position,
                        "gl_Position");
  builder.addMemberDecoration(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_position,
                              spv::Decoration::BuiltIn, static_cast<int>(spv::BuiltIn::Position));
  if (clip_distance_count) {
    builder.addMemberName(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(type_struct_out_gl_per_vertex,
                                member_out_gl_per_vertex_clip_distance, spv::Decoration::BuiltIn,
                                static_cast<int>(spv::BuiltIn::ClipDistance));
  }
  builder.addDecoration(type_struct_out_gl_per_vertex, spv::Decoration::Block);
  spv::Id out_gl_per_vertex = builder.createVariable(spv::NoPrecision, spv::StorageClass::Output,
                                                     type_struct_out_gl_per_vertex, "");
  builder.addDecoration(out_gl_per_vertex, spv::Decoration::Invariant);
  main_interface.push_back(out_gl_per_vertex);

  std::vector<spv::Id> main_param_types;
  std::vector<std::vector<spv::Decoration>> main_precisions;
  spv::Block* main_entry;
  spv::Function* main_function =
      builder.makeFunctionEntry(spv::NoPrecision, type_void, "main", spv::LinkageType::Max,
                                main_param_types, main_precisions, &main_entry);
  spv::Instruction* entry_point =
      builder.addEntryPoint(spv::ExecutionModel::Geometry, main_function, "main");
  for (spv::Id interface_id : main_interface) {
    entry_point->addIdOperand(interface_id);
  }
  builder.addExecutionMode(main_function, input_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionMode::Invocations, 1);
  builder.addExecutionMode(main_function, output_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionMode::OutputVertices,
                           static_cast<int>(output_max_vertices));
  if (denorm_flush_to_zero_float32) {
    builder.addCapability(spv::Capability::DenormFlushToZero);
    builder.addExecutionMode(main_function, spv::ExecutionMode::DenormFlushToZero, 32);
  }
  if (signed_zero_inf_nan_preserve_float32) {
    builder.addCapability(spv::Capability::SignedZeroInfNanPreserve);
    builder.addExecutionMode(main_function, spv::ExecutionMode::SignedZeroInfNanPreserve, 32);
  }
  if (rounding_mode_rte_float32) {
    builder.addCapability(spv::Capability::RoundingModeRTE);
    builder.addExecutionMode(main_function, spv::ExecutionMode::RoundingModeRTE, 32);
  }

  // After every OpEmitVertex all output variables are undefined.

  // Discard the primitive when any vertex position is NaN, which emulates vertex kill with OR.
  for (u32 i = 0; i < input_primitive_vertex_count; ++i) {
    id_vector_temp.clear();
    id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(i)));
    id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
    spv::Id position_is_nan = builder.createUnaryOp(
        spv::Op::OpAny, type_bool,
        builder.createUnaryOp(
            spv::Op::OpIsNan, type_bool4,
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex,
                                                         id_vector_temp),
                               spv::NoPrecision)));
    spv::Block& discard_predecessor = *builder.getBuildPoint();
    spv::Block& discard_then_block = builder.makeNewBlock();
    spv::Block& discard_merge_block = builder.makeNewBlock();
    builder.createSelectionMerge(&discard_merge_block, spv::SelectionControlMask::DontFlatten);
    {
      std::unique_ptr<spv::Instruction> branch_conditional_op(
          std::make_unique<spv::Instruction>(spv::Op::OpBranchConditional));
      branch_conditional_op->addIdOperand(position_is_nan);
      branch_conditional_op->addIdOperand(discard_then_block.getId());
      branch_conditional_op->addIdOperand(discard_merge_block.getId());
      branch_conditional_op->addImmediateOperand(1);
      branch_conditional_op->addImmediateOperand(2);
      discard_predecessor.addInstruction(std::move(branch_conditional_op));
    }
    discard_then_block.addPredecessor(&discard_predecessor);
    discard_merge_block.addPredecessor(&discard_predecessor);
    builder.setBuildPoint(&discard_then_block);
    builder.createNoResultOp(spv::Op::OpReturn);
    builder.setBuildPoint(&discard_merge_block);
  }

  // Cull if any one cull distance is < 0 at every vertex. Point lists with ps_ucp_mode 3 compute
  // user cull plane distances per expanded vertex later. Rectangle lists test only their 3 input
  // vertices, not the derived v3, so one inside a user plane only at v3 is culled (as on D3D12).
  if (cull_distance_count) {
    // With cull_distances_as_clip they follow the clip distances in gl_ClipDistance.
    spv::Id const_member_in_gl_per_vertex_cull_distance =
        builder.makeIntConstant(input_cull_distance_count ? member_in_gl_per_vertex_cull_distance
                                                          : member_in_gl_per_vertex_clip_distance);
    spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
    spv::Id cull_condition = spv::NoResult;
    u32 cull_distance_start = point_recalculate_cull_distances ? user_cull_distance_count : 0;
    if (cull_distance_start < cull_distance_count) {
      cull_condition = BuildPrimitiveCullCondition(
          builder, cull_distance_start, cull_distance_count, input_primitive_vertex_count,
          [&](u32 i, u32 j) {
            id_vector_temp.clear();
            id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(j)));
            id_vector_temp.push_back(const_member_in_gl_per_vertex_cull_distance);
            id_vector_temp.push_back(
                builder.makeIntConstant(static_cast<i32>(input_cull_distance_first + i)));
            return builder.createBinOp(
                spv::Op::OpFOrdLessThan, type_bool,
                builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input,
                                                             in_gl_per_vertex, id_vector_temp),
                                   spv::NoPrecision),
                const_float_0);
          });
      REX_ASSERT(cull_condition != spv::NoResult);
      spv::Block& discard_predecessor = *builder.getBuildPoint();
      spv::Block& discard_then_block = builder.makeNewBlock();
      spv::Block& discard_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&discard_merge_block, spv::SelectionControlMask::DontFlatten);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::Op::OpBranchConditional));
        branch_conditional_op->addIdOperand(cull_condition);
        branch_conditional_op->addIdOperand(discard_then_block.getId());
        branch_conditional_op->addIdOperand(discard_merge_block.getId());
        branch_conditional_op->addImmediateOperand(1);
        branch_conditional_op->addImmediateOperand(2);
        discard_predecessor.addInstruction(std::move(branch_conditional_op));
      }
      discard_then_block.addPredecessor(&discard_predecessor);
      discard_merge_block.addPredecessor(&discard_predecessor);
      builder.setBuildPoint(&discard_then_block);
      builder.createNoResultOp(spv::Op::OpReturn);
      builder.setBuildPoint(&discard_merge_block);
    }
  }

  // After every OpEmitVertex all output variables are undefined, so the copies are written again.
  auto emit_vertex = [&]() {
    const spv::Id flat_vertex_index = builder.makeIntConstant(
        key.provoking_vertex_last ? static_cast<i32>(input_primitive_vertex_count - 1) : 0);
    for (u32 i = 0; i < flat_interpolator_count; ++i) {
      id_vector_temp.clear();
      id_vector_temp.push_back(flat_vertex_index);
      builder.createStore(
          builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input,
                                                       in_flat_interpolators[i], id_vector_temp),
                             spv::NoPrecision),
          out_flat_interpolators[i]);
    }
    builder.createNoResultOp(spv::Op::OpEmitVertex);
  };

  switch (key.type) {
    case PipelineGeometryShader::kPointList: {
      // Expand the point sprite with left to right, top to bottom UVs.

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_float_0 = builder.makeFloatConstant(0.0f);

      id_vector_temp.clear();
      id_vector_temp.push_back(
          builder.makeIntConstant(static_cast<i32>(kPointConstantConstantDiameter)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_guest_diameter_x =
          builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision);
      id_vector_temp.back() = const_int_1;
      spv::Id point_guest_diameter_y =
          builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision);
      if (key.has_point_size) {
        // Nonnegative means the translated vertex shader wrote it, the header default is -1.0.
        id_vector_temp.clear();
        id_vector_temp.push_back(const_int_0);
        spv::Id point_vertex_diameter = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_point_size, id_vector_temp),
            spv::NoPrecision);
        spv::Id point_vertex_diameter_written = builder.createBinOp(
            spv::Op::OpFOrdGreaterThanEqual, type_bool, point_vertex_diameter, const_float_0);
        point_guest_diameter_x =
            builder.createTriOp(spv::Op::OpSelect, type_float, point_vertex_diameter_written,
                                point_vertex_diameter, point_guest_diameter_x);
        point_guest_diameter_y =
            builder.createTriOp(spv::Op::OpSelect, type_float, point_vertex_diameter_written,
                                point_vertex_diameter, point_guest_diameter_y);
      }

      // Zero size points are discarded early, point lists may run as compute with memexport.
      spv::Id point_size_not_zero =
          builder.createBinOp(spv::Op::OpLogicalAnd, type_bool,
                              builder.createBinOp(spv::Op::OpFOrdGreaterThan, type_bool,
                                                  point_guest_diameter_x, const_float_0),
                              builder.createBinOp(spv::Op::OpFOrdGreaterThan, type_bool,
                                                  point_guest_diameter_y, const_float_0));
      spv::Block& point_size_zero_predecessor = *builder.getBuildPoint();
      spv::Block& point_size_zero_then_block = builder.makeNewBlock();
      spv::Block& point_size_zero_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&point_size_zero_merge_block,
                                   spv::SelectionControlMask::DontFlatten);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::Op::OpBranchConditional));
        branch_conditional_op->addIdOperand(point_size_not_zero);
        branch_conditional_op->addIdOperand(point_size_zero_merge_block.getId());
        branch_conditional_op->addIdOperand(point_size_zero_then_block.getId());
        branch_conditional_op->addImmediateOperand(2);
        branch_conditional_op->addImmediateOperand(1);
        point_size_zero_predecessor.addInstruction(std::move(branch_conditional_op));
      }
      point_size_zero_then_block.addPredecessor(&point_size_zero_predecessor);
      point_size_zero_merge_block.addPredecessor(&point_size_zero_predecessor);
      builder.setBuildPoint(&point_size_zero_then_block);
      builder.createNoResultOp(spv::Op::OpReturn);
      builder.setBuildPoint(&point_size_zero_merge_block);

      // Convert the diameter in guest screen coordinates to NDC radius, then to clip space by W.
      id_vector_temp.clear();
      id_vector_temp.push_back(
          builder.makeIntConstant(static_cast<i32>(kPointConstantScreenDiameterToNdcRadius)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_radius_x = builder.CreateNoContractionBinOp(
          spv::Op::OpFMul, type_float, point_guest_diameter_x,
          builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.back() = const_int_1;
      spv::Id point_radius_y = builder.CreateNoContractionBinOp(
          spv::Op::OpFMul, type_float, point_guest_diameter_y,
          builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.clear();
      id_vector_temp.push_back(const_int_0);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id point_position = builder.createLoad(
          builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
      spv::Id point_w = builder.createCompositeExtract(point_position, type_float, 3);
      point_radius_x =
          builder.CreateNoContractionBinOp(spv::Op::OpFMul, type_float, point_radius_x, point_w);
      point_radius_y =
          builder.CreateNoContractionBinOp(spv::Op::OpFMul, type_float, point_radius_y, point_w);

      std::array<spv::Id, xenos::kMaxInterpolators> point_interpolators;
      id_vector_temp.clear();
      id_vector_temp.push_back(const_int_0);
      for (u32 i = 0; i < key.interpolator_count; ++i) {
        point_interpolators[i] =
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input,
                                                         in_interpolators[i], id_vector_temp),
                               spv::NoPrecision);
      }
      spv::Id point_x = builder.createCompositeExtract(point_position, type_float, 0);
      spv::Id point_y = builder.createCompositeExtract(point_position, type_float, 1);
      std::array<spv::Id, 2> point_edge_x, point_edge_y;
      for (u32 i = 0; i < 2; ++i) {
        spv::Op point_radius_add_op = i ? spv::Op::OpFAdd : spv::Op::OpFSub;
        point_edge_x[i] = builder.CreateNoContractionBinOp(point_radius_add_op, type_float, point_x,
                                                           point_radius_x);
        point_edge_y[i] = builder.CreateNoContractionBinOp(point_radius_add_op, type_float, point_y,
                                                           point_radius_y);
      };
      spv::Id point_z = builder.createCompositeExtract(point_position, type_float, 2);
      spv::Id point_clip_distances = spv::NoResult;
      std::vector<spv::Id> point_user_clip_planes;
      point_user_clip_planes.reserve(clip_distance_count);
      spv::Id point_ndc_scale = spv::NoResult;
      spv::Id point_ndc_offset = spv::NoResult;
      if (point_recalculate_clip_distances || point_recalculate_cull_distances) {
        id_vector_temp.clear();
        id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(kPointConstantNdcScale)));
        point_ndc_scale =
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                         uniform_system_constants, id_vector_temp),
                               spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(
            builder.makeIntConstant(static_cast<i32>(kPointConstantNdcOffset)));
        point_ndc_offset =
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Uniform,
                                                         uniform_system_constants, id_vector_temp),
                               spv::NoPrecision);
        u32 point_user_clip_plane_count =
            point_recalculate_cull_distances ? user_cull_distance_count : clip_distance_count;
        for (u32 i = 0; i < point_user_clip_plane_count; ++i) {
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.makeIntConstant(static_cast<i32>(kPointConstantUserClipPlanes)));
          id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(i)));
          point_user_clip_planes.push_back(builder.createLoad(
              builder.CreateAccessChain(spv::StorageClass::Uniform, uniform_system_constants,
                                        id_vector_temp),
              spv::NoPrecision));
        }
      } else if (clip_distance_count) {
        point_clip_distances = load_input_clip_distances(const_int_0);
      }

      if (point_recalculate_cull_distances) {
        std::array<spv::Id, 4> point_guest_positions;
        for (u32 i = 0; i < 4; ++i) {
          u32 point_vertex_x = i >> 1;
          u32 point_vertex_y = i & 1;
          id_vector_temp.clear();
          id_vector_temp.push_back(point_edge_x[point_vertex_x]);
          id_vector_temp.push_back(point_edge_y[point_vertex_y]);
          id_vector_temp.push_back(point_z);
          id_vector_temp.push_back(point_w);
          spv::Id point_vertex_position =
              builder.createCompositeConstruct(type_float4, id_vector_temp);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 2));
          spv::Id point_vertex_position_xyz =
              builder.createCompositeConstruct(type_float3, id_vector_temp);
          spv::Id point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::Op::OpFSub, type_float3, point_vertex_position_xyz,
              builder.CreateNoContractionBinOp(spv::Op::OpVectorTimesScalar, type_float3,
                                               point_ndc_offset, point_w));
          point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::Op::OpFDiv, type_float3, point_guest_position_xyz, point_ndc_scale);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 2));
          id_vector_temp.push_back(point_w);
          point_guest_positions[i] = builder.createCompositeConstruct(type_float4, id_vector_temp);
        }
        spv::Id point_cull_condition = spv::NoResult;
        for (u32 i = 0; i < user_cull_distance_count; ++i) {
          spv::Id point_plane_cull_condition = spv::NoResult;
          for (u32 j = 0; j < 4; ++j) {
            spv::Id point_distance_is_negative = builder.createBinOp(
                spv::Op::OpFOrdLessThan, type_bool,
                builder.createBinOp(spv::Op::OpDot, type_float, point_guest_positions[j],
                                    point_user_clip_planes[i]),
                const_float_0);
            if (point_plane_cull_condition != spv::NoResult) {
              point_plane_cull_condition =
                  builder.createBinOp(spv::Op::OpLogicalAnd, type_bool, point_plane_cull_condition,
                                      point_distance_is_negative);
            } else {
              point_plane_cull_condition = point_distance_is_negative;
            }
          }
          if (point_cull_condition != spv::NoResult) {
            point_cull_condition = builder.createBinOp(
                spv::Op::OpLogicalOr, type_bool, point_cull_condition, point_plane_cull_condition);
          } else {
            point_cull_condition = point_plane_cull_condition;
          }
        }
        REX_ASSERT(point_cull_condition != spv::NoResult);
        spv::Block& point_cull_predecessor = *builder.getBuildPoint();
        spv::Block& point_cull_then_block = builder.makeNewBlock();
        spv::Block& point_cull_merge_block = builder.makeNewBlock();
        builder.createSelectionMerge(&point_cull_merge_block,
                                     spv::SelectionControlMask::DontFlatten);
        {
          std::unique_ptr<spv::Instruction> branch_conditional_op(
              std::make_unique<spv::Instruction>(spv::Op::OpBranchConditional));
          branch_conditional_op->addIdOperand(point_cull_condition);
          branch_conditional_op->addIdOperand(point_cull_then_block.getId());
          branch_conditional_op->addIdOperand(point_cull_merge_block.getId());
          branch_conditional_op->addImmediateOperand(1);
          branch_conditional_op->addImmediateOperand(2);
          point_cull_predecessor.addInstruction(std::move(branch_conditional_op));
        }
        point_cull_then_block.addPredecessor(&point_cull_predecessor);
        point_cull_merge_block.addPredecessor(&point_cull_predecessor);
        builder.setBuildPoint(&point_cull_then_block);
        builder.createNoResultOp(spv::Op::OpReturn);
        builder.setBuildPoint(&point_cull_merge_block);
      }

      for (u32 i = 0; i < 4; ++i) {
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(point_interpolators[j], out_interpolators[j]);
        }
        // Top left, bottom left, top right, bottom right order, face winding is ignored for points.
        u32 point_vertex_x = i >> 1;
        u32 point_vertex_y = i & 1;
        if (key.has_point_coordinates) {
          id_vector_temp.clear();
          id_vector_temp.push_back(builder.makeFloatConstant(static_cast<f32>(point_vertex_x)));
          id_vector_temp.push_back(builder.makeFloatConstant(static_cast<f32>(point_vertex_y)));
          builder.createStore(builder.makeCompositeConstant(type_float2, id_vector_temp),
                              out_point_coordinates);
        }
        id_vector_temp.clear();
        id_vector_temp.push_back(point_edge_x[point_vertex_x]);
        id_vector_temp.push_back(point_edge_y[point_vertex_y]);
        id_vector_temp.push_back(point_z);
        id_vector_temp.push_back(point_w);
        spv::Id point_vertex_position =
            builder.createCompositeConstruct(type_float4, id_vector_temp);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(point_vertex_position,
                            builder.CreateAccessChain(spv::StorageClass::Output, out_gl_per_vertex,
                                                      id_vector_temp));
        if (point_recalculate_clip_distances) {
          // Convert host clip space back to guest clip space before applying user clip planes.
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 2));
          spv::Id point_vertex_position_xyz =
              builder.createCompositeConstruct(type_float3, id_vector_temp);
          spv::Id point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::Op::OpFSub, type_float3, point_vertex_position_xyz,
              builder.CreateNoContractionBinOp(spv::Op::OpVectorTimesScalar, type_float3,
                                               point_ndc_offset, point_w));
          point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::Op::OpFDiv, type_float3, point_guest_position_xyz, point_ndc_scale);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 2));
          id_vector_temp.push_back(point_w);
          spv::Id point_guest_position =
              builder.createCompositeConstruct(type_float4, id_vector_temp);
          for (u32 j = 0; j < clip_distance_count; ++j) {
            id_vector_temp.clear();
            id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
            id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(j)));
            builder.createStore(
                builder.createBinOp(spv::Op::OpDot, type_float, point_guest_position,
                                    point_user_clip_planes[j]),
                builder.CreateAccessChain(spv::StorageClass::Output, out_gl_per_vertex,
                                          id_vector_temp));
          }
        } else if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(point_clip_distances,
                              builder.CreateAccessChain(spv::StorageClass::Output,
                                                        out_gl_per_vertex, id_vector_temp));
        }
        emit_vertex();
      }
      builder.createNoResultOp(spv::Op::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kRectangleList: {
      // The longest edge picks the strip order 0123, 1203 or 2013 with v3 = -v0 + v1 + v2.

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_int_2 = builder.makeIntConstant(2);
      spv::Id const_int_3 = builder.makeIntConstant(3);

      // Squared edge lengths, [0] is 12, [1] is 20, [2] is 01.
      spv::Id edge_lengths[3];
      id_vector_temp.resize(3);
      id_vector_temp[1] = const_member_in_gl_per_vertex_position;
      for (u32 i = 0; i < 3; ++i) {
        id_vector_temp[0] = builder.makeIntConstant(static_cast<i32>((1 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_0_x = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_0_y = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = builder.makeIntConstant(static_cast<i32>((2 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_1_x = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_1_y = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        spv::Id edge_x = builder.createBinOp(spv::Op::OpFSub, type_float, edge_1_x, edge_0_x);
        spv::Id edge_y = builder.createBinOp(spv::Op::OpFSub, type_float, edge_1_y, edge_0_y);
        edge_lengths[i] =
            builder.createBinOp(spv::Op::OpFAdd, type_float,
                                builder.createBinOp(spv::Op::OpFMul, type_float, edge_x, edge_x),
                                builder.createBinOp(spv::Op::OpFMul, type_float, edge_y, edge_y));
      }

      spv::Id vertex_indices[3];
      vertex_indices[0] = builder.createTriOp(
          spv::Op::OpSelect, type_int,
          builder.createBinOp(spv::Op::OpLogicalAnd, type_bool,
                              builder.createBinOp(spv::Op::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[0], edge_lengths[1]),
                              builder.createBinOp(spv::Op::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[0], edge_lengths[2])),
          const_int_0,
          builder.createTriOp(spv::Op::OpSelect, type_int,
                              builder.createBinOp(spv::Op::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[1], edge_lengths[2]),
                              const_int_1, const_int_2));
      for (u32 i = 1; i < 3; ++i) {
        spv::Id vertex_index_without_wrapping =
            builder.createBinOp(spv::Op::OpIAdd, type_int, vertex_indices[0],
                                builder.makeIntConstant(static_cast<i32>(i)));
        vertex_indices[i] =
            builder.createTriOp(spv::Op::OpSelect, type_int,
                                builder.createBinOp(spv::Op::OpSLessThan, type_bool,
                                                    vertex_index_without_wrapping, const_int_3),
                                vertex_index_without_wrapping,
                                builder.createBinOp(spv::Op::OpISub, type_int,
                                                    vertex_index_without_wrapping, const_int_3));
      }

      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero = builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      for (u32 i = 0; i < 3; ++i) {
        spv::Id vertex_index = vertex_indices[i];
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input,
                                                           in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero, out_point_coordinates);
        }
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(vertex_position,
                            builder.CreateAccessChain(spv::StorageClass::Output, out_gl_per_vertex,
                                                      id_vector_temp));
        if (clip_distance_count) {
          spv::Id vertex_clip_distances = load_input_clip_distances(vertex_index);
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(vertex_clip_distances,
                              builder.CreateAccessChain(spv::StorageClass::Output,
                                                        out_gl_per_vertex, id_vector_temp));
        }
        emit_vertex();
      }

      for (u32 i = 0; i < key.interpolator_count; ++i) {
        spv::Id in_interpolator = in_interpolators[i];
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        spv::Id vertex_interpolator_v0 = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_interpolator, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_interpolator_v01 = builder.CreateNoContractionBinOp(
            spv::Op::OpFSub, type_float4,
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input, in_interpolator,
                                                         id_vector_temp),
                               spv::NoPrecision),
            vertex_interpolator_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_interpolator_v3 = builder.CreateNoContractionBinOp(
            spv::Op::OpFAdd, type_float4, vertex_interpolator_v01,
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input, in_interpolator,
                                                         id_vector_temp),
                               spv::NoPrecision));
        builder.createStore(vertex_interpolator_v3, out_interpolators[i]);
      }
      if (key.has_point_coordinates) {
        builder.createStore(const_point_coordinates_zero, out_point_coordinates);
      }
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_indices[0]);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id vertex_position_v0 = builder.createLoad(
          builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
      id_vector_temp[0] = vertex_indices[1];
      spv::Id vertex_position_v01 = builder.CreateNoContractionBinOp(
          spv::Op::OpFSub, type_float4,
          builder.createLoad(
              builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision),
          vertex_position_v0);
      id_vector_temp[0] = vertex_indices[2];
      spv::Id vertex_position_v3 = builder.CreateNoContractionBinOp(
          spv::Op::OpFAdd, type_float4, vertex_position_v01,
          builder.createLoad(
              builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision));
      id_vector_temp.clear();
      id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
      builder.createStore(
          vertex_position_v3,
          builder.CreateAccessChain(spv::StorageClass::Output, out_gl_per_vertex, id_vector_temp));
      for (u32 i = 0; i < clip_distance_count; ++i) {
        spv::Id const_int_i = builder.makeIntConstant(static_cast<i32>(i));
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        spv::Id vertex_clip_distance_v0 = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_clip_distance_v01 = builder.CreateNoContractionBinOp(
            spv::Op::OpFSub, type_float,
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex,
                                                         id_vector_temp),
                               spv::NoPrecision),
            vertex_clip_distance_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_clip_distance_v3 = builder.CreateNoContractionBinOp(
            spv::Op::OpFAdd, type_float, vertex_clip_distance_v01,
            builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex,
                                                         id_vector_temp),
                               spv::NoPrecision));
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        builder.createStore(vertex_clip_distance_v3,
                            builder.CreateAccessChain(spv::StorageClass::Output, out_gl_per_vertex,
                                                      id_vector_temp));
      }
      emit_vertex();
      builder.createNoResultOp(spv::Op::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kQuadList: {
      const std::array<u32, 4> quad_strip_order =
          draw_state::GetQuadStripOrder(key.provoking_vertex_last);
      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero = builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      for (u32 i = 0; i < 4; ++i) {
        spv::Id const_vertex_index = builder.makeIntConstant(static_cast<i32>(quad_strip_order[i]));
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.CreateAccessChain(spv::StorageClass::Input,
                                                           in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero, out_point_coordinates);
        }
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.CreateAccessChain(spv::StorageClass::Input, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(vertex_position,
                            builder.CreateAccessChain(spv::StorageClass::Output, out_gl_per_vertex,
                                                      id_vector_temp));
        if (clip_distance_count) {
          spv::Id vertex_clip_distances = load_input_clip_distances(const_vertex_index);
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(vertex_clip_distances,
                              builder.CreateAccessChain(spv::StorageClass::Output,
                                                        out_gl_per_vertex, id_vector_temp));
        }
        emit_vertex();
      }
      builder.createNoResultOp(spv::Op::OpEndPrimitive);
    } break;

    default:
      REX_UNHANDLED_CASE(key.type);
  }

  builder.leaveFunction();

  std::vector<unsigned int> shader_code;
  builder.dump(shader_code);
  return shader_code;
}

}  // namespace rex::gpu::vulkan
