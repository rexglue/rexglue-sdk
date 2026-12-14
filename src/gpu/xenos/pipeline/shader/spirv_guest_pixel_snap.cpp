/**
 * @file        gpu/xenos/pipeline/shader/spirv_guest_pixel_snap.cpp
 * @brief       Screen-aligned primitive edges moved to guest pixel boundaries at resolution scale.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xenos/pipeline/shader/spirv_guest_pixel_snap.h"

#include <iterator>
#include <vector>

#include <SPIRV/GLSL.std.450.h>

#include <rex/assert.h>

namespace rex::gpu {

SPIRVGuestPixelSnap::SPIRVGuestPixelSnap(SPIRVBuilder& builder, spv::Id ext_inst_glsl_std_450,
                                         const GuestPixelSnapSPIRVConstants& constants,
                                         u32 vertex_count, const std::array<spv::Id, 4>& positions)
    : builder_(builder), vertex_count_(vertex_count) {
  REX_ASSERT(vertex_count == 3 || vertex_count == 4);
  type_bool_ = builder.makeBoolType();
  type_float_ = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float_, 2);
  type_float4_ = builder.makeVectorType(type_float_, 4);
  spv::Id type_bool4 = builder.makeVectorType(type_bool_, 4);
  spv::Id const_float_0 = builder.makeFloatConstant(0.0f);

  spv::Id quantization = builder.smearScalar(spv::NoPrecision, constants.quantization, type_float2);
  spv::Id center_offset =
      builder.smearScalar(spv::NoPrecision, constants.center_offset, type_float2);
  // The first pixel covered from an edge is the first with the center at or past it.
  spv::Id first_pixel_bias = builder.smearScalar(
      spv::NoPrecision,
      builder.CreateNoContractionBinOp(spv::OpFSub, type_float_, constants.center_offset,
                                       builder.makeFloatConstant(0.5f)),
      type_float2);

  std::array<spv::Id, 4> w = {};
  std::array<spv::Id, 4> ndc = {};
  std::array<spv::Id, 4> quantized = {};
  std::array<spv::Id, 4> snapped_ndc = {};
  std::vector<unsigned int> xy_swizzle = {0, 1};
  for (u32 i = 0; i < vertex_count; ++i) {
    w[i] = builder.createCompositeExtract(positions[i], type_float_, 3);
    ndc[i] = builder.CreateNoContractionBinOp(
        spv::OpFDiv, type_float2,
        builder.createRvalueSwizzle(spv::NoPrecision, type_float2, positions[i], xy_swizzle),
        builder.smearScalar(spv::NoPrecision, w[i], type_float2));
    spv::Id guest_position = builder.CreateNoContractionBinOp(
        spv::OpFAdd, type_float2,
        builder.CreateNoContractionBinOp(spv::OpFMul, type_float2, ndc[i],
                                         constants.ndc_to_guest_scale),
        constants.ndc_to_guest_offset);
    // Positions are quantized without the half pixel offset.
    quantized[i] = builder.CreateNoContractionBinOp(
        spv::OpFDiv, type_float2,
        builder.CreateUnaryBuiltinCall(
            type_float2, ext_inst_glsl_std_450, GLSLstd450RoundEven,
            builder.CreateNoContractionBinOp(
                spv::OpFMul, type_float2,
                builder.CreateNoContractionBinOp(spv::OpFSub, type_float2, guest_position,
                                                 center_offset),
                quantization)),
        quantization);
    spv::Id first_pixel = builder.CreateUnaryBuiltinCall(
        type_float2, ext_inst_glsl_std_450, GLSLstd450Ceil,
        builder.CreateNoContractionBinOp(spv::OpFAdd, type_float2, quantized[i], first_pixel_bias));
    snapped_ndc[i] = builder.CreateNoContractionBinOp(
        spv::OpFDiv, type_float2,
        builder.CreateNoContractionBinOp(spv::OpFSub, type_float2, first_pixel,
                                         constants.ndc_to_guest_offset),
        constants.ndc_to_guest_scale);
    ndc_deltas_[i] =
        builder.CreateNoContractionBinOp(spv::OpFSub, type_float2, snapped_ndc[i], ndc[i]);
  }
  auto component = [&](spv::Id vector, u32 index) {
    return builder.createCompositeExtract(vector, type_float_, index);
  };
  auto equal = [&](spv::Id a, spv::Id b) {
    return builder.createBinOp(spv::OpFOrdEqual, type_bool_, a, b);
  };
  auto logical_and = [&](spv::Id a, spv::Id b) {
    return builder.createBinOp(spv::OpLogicalAnd, type_bool_, a, b);
  };

  // An edge between two of vertices 0, 1 and 2 along each axis.
  spv::Id edge_along_x = spv::NoResult;
  spv::Id edge_along_y = spv::NoResult;
  for (u32 i = 0; i < 3; ++i) {
    u32 vertex_a = i ? i - 1 : 0;
    u32 vertex_b = i ? 2 : 1;
    spv::Id x_equal = equal(component(quantized[vertex_a], 0), component(quantized[vertex_b], 0));
    spv::Id y_equal = equal(component(quantized[vertex_a], 1), component(quantized[vertex_b], 1));
    spv::Id along_x =
        logical_and(y_equal, builder.createUnaryOp(spv::OpLogicalNot, type_bool_, x_equal));
    spv::Id along_y =
        logical_and(x_equal, builder.createUnaryOp(spv::OpLogicalNot, type_bool_, y_equal));
    edge_along_x = edge_along_x != spv::NoResult
                       ? builder.createBinOp(spv::OpLogicalOr, type_bool_, edge_along_x, along_x)
                       : along_x;
    edge_along_y = edge_along_y != spv::NoResult
                       ? builder.createBinOp(spv::OpLogicalOr, type_bool_, edge_along_y, along_y)
                       : along_y;
  }

  // Values change linearly in the NDC at an equal W, at the gradient from the edges 01 and 02.
  spv::Id edge_01 = builder.CreateNoContractionBinOp(spv::OpFSub, type_float2, ndc[1], ndc[0]);
  spv::Id edge_02 = builder.CreateNoContractionBinOp(spv::OpFSub, type_float2, ndc[2], ndc[0]);
  for (u32 i = 0; i < 2; ++i) {
    edge_01_[i] = component(edge_01, i);
    edge_02_[i] = component(edge_02, i);
  }
  determinant_ = builder.CreateNoContractionBinOp(
      spv::OpFSub, type_float_,
      builder.CreateNoContractionBinOp(spv::OpFMul, type_float_, edge_01_[0], edge_02_[1]),
      builder.CreateNoContractionBinOp(spv::OpFMul, type_float_, edge_02_[0], edge_01_[1]));

  const spv::Id snap_conditions[] = {
      builder.createBinOp(spv::OpFOrdNotEqual, type_bool_,
                          component(constants.ndc_to_guest_scale, 0), const_float_0),
      edge_along_x,
      edge_along_y,
      builder.createBinOp(spv::OpFOrdNotEqual, type_bool_, determinant_, const_float_0),
      equal(w[1], w[0]),
      equal(w[2], w[0]),
      builder.createBinOp(spv::OpFOrdGreaterThan, type_bool_, w[0], const_float_0),
  };
  snap_ = snap_conditions[0];
  for (size_t i = 1; i < std::size(snap_conditions); ++i) {
    snap_ = logical_and(snap_, snap_conditions[i]);
  }
  if (vertex_count > 3) {
    auto same = [&](u32 vertex_a, u32 vertex_b, u32 axis) {
      return equal(component(quantized[vertex_a], axis), component(quantized[vertex_b], axis));
    };
    spv::Id completes_rectangle =
        builder.createBinOp(spv::OpLogicalOr, type_bool_, logical_and(same(3, 1, 0), same(3, 2, 1)),
                            logical_and(same(3, 2, 0), same(3, 1, 1)));
    snap_ = logical_and(snap_, logical_and(completes_rectangle, equal(w[3], w[0])));
  }

  std::array<spv::Id, 4> z = {};
  for (u32 i = 0; i < vertex_count; ++i) {
    z[i] = component(positions[i], 2);
  }
  SnapValues(type_float_, z);
  spv::Id position_snap = builder.smearScalar(spv::NoPrecision, snap_, type_bool4);
  for (u32 i = 0; i < vertex_count; ++i) {
    std::vector<spv::Id> snapped_position;
    snapped_position.reserve(4);
    for (u32 j = 0; j < 2; ++j) {
      snapped_position.push_back(builder.CreateNoContractionBinOp(
          spv::OpFMul, type_float_, component(snapped_ndc[i], j), w[i]));
    }
    snapped_position.push_back(z[i]);
    snapped_position.push_back(w[i]);
    snapped_positions_[i] = builder.createTriOp(
        spv::OpSelect, type_float4_, position_snap,
        builder.createCompositeConstruct(type_float4_, snapped_position), positions[i]);
  }
}

std::array<spv::Id, 2> SPIRVGuestPixelSnap::GetGradients(
    spv::Id type, const std::array<spv::Id, 3>& values) const {
  auto smear = [&](spv::Id scalar) { return builder_.smearScalar(spv::NoPrecision, scalar, type); };
  spv::Id value_edge_01 =
      builder_.CreateNoContractionBinOp(spv::OpFSub, type, values[1], values[0]);
  spv::Id value_edge_02 =
      builder_.CreateNoContractionBinOp(spv::OpFSub, type, values[2], values[0]);
  auto cross = [&](spv::Id value_a, spv::Id ndc_b, spv::Id value_b, spv::Id ndc_a) {
    return builder_.CreateNoContractionBinOp(
        spv::OpFDiv, type,
        builder_.CreateNoContractionBinOp(
            spv::OpFSub, type,
            builder_.CreateNoContractionBinOp(spv::OpFMul, type, value_a, smear(ndc_b)),
            builder_.CreateNoContractionBinOp(spv::OpFMul, type, value_b, smear(ndc_a))),
        smear(determinant_));
  };
  return {cross(value_edge_01, edge_02_[1], value_edge_02, edge_01_[1]),
          cross(value_edge_02, edge_01_[0], value_edge_01, edge_02_[0])};
}

spv::Id SPIRVGuestPixelSnap::SnapValue(spv::Id type, const std::array<spv::Id, 2>& gradients,
                                       spv::Id value, spv::Id ndc_delta) const {
  auto smear = [&](spv::Id scalar) { return builder_.smearScalar(spv::NoPrecision, scalar, type); };
  spv::Id snapped_value = builder_.CreateNoContractionBinOp(
      spv::OpFAdd, type,
      builder_.CreateNoContractionBinOp(
          spv::OpFAdd, type, value,
          builder_.CreateNoContractionBinOp(
              spv::OpFMul, type, gradients[0],
              smear(builder_.createCompositeExtract(ndc_delta, type_float_, 0)))),
      builder_.CreateNoContractionBinOp(
          spv::OpFMul, type, gradients[1],
          smear(builder_.createCompositeExtract(ndc_delta, type_float_, 1))));
  int component_count = builder_.getNumTypeComponents(type);
  spv::Id condition =
      component_count > 1
          ? builder_.smearScalar(spv::NoPrecision, snap_,
                                 builder_.makeVectorType(type_bool_, component_count))
          : snap_;
  return builder_.createTriOp(spv::OpSelect, type, condition, snapped_value, value);
}

void SPIRVGuestPixelSnap::SnapValues(spv::Id type, std::array<spv::Id, 4>& values) const {
  std::array<spv::Id, 2> gradients = GetGradients(type, {values[0], values[1], values[2]});
  for (u32 i = 0; i < vertex_count_; ++i) {
    values[i] = SnapValue(type, gradients, values[i], ndc_deltas_[i]);
  }
}

}  // namespace rex::gpu
