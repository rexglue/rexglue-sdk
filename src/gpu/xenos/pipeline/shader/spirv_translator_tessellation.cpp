/**
 * @file        gpu/xenos/pipeline/shader/spirv_translator_tessellation.cpp
 * @brief       Registers of continuous mode tessellation evaluation shaders on Vulkan.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xenos/pipeline/shader/spirv_translator.h"

#include <array>
#include <utility>

#include <SPIRV/GLSL.std.450.h>

namespace rex::gpu {

void SPIRVShaderTranslator::StartGuestTessEvalShader(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  const auto store = [this](u32 register_index, u32 component, spv::Id value) {
    if (register_index >= GetRegisterCount()) {
      return;
    }
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<int>(register_index)));
    id_vector_temp_.push_back(builder_->makeIntConstant(static_cast<int>(component)));
    builder_->createStore(value, builder_->createAccessChain(spv::StorageClassFunction,
                                                             var_main_registers_, id_vector_temp_));
  };
  const auto load_system_constant = [this](int index) {
    id_vector_temp_.clear();
    id_vector_temp_.push_back(builder_->makeIntConstant(index));
    return builder_->createLoad(
        builder_->createAccessChain(spv::StorageClassUniform, uniform_system_constants_,
                                    id_vector_temp_),
        spv::NoPrecision);
  };
  const spv::Id step = load_system_constant(kSystemConstantTessellationFactorRangeMin);
  const spv::Id segments = load_system_constant(kSystemConstantTessellationFactorRangeMax);
  const spv::Id tess_coord = builder_->createLoad(input_tess_coord_, spv::NoPrecision);
  const spv::Id patch_indices =
      builder_->createLoad(input_patch_control_point_indices_, spv::NoPrecision);
  const auto coordinate = [&](u32 component) {
    return builder_->createCompositeExtract(tess_coord, type_float, component);
  };
  const auto control_point_index = [&](u32 component) {
    return builder_->createCompositeExtract(patch_indices, type_float, component);
  };
  const auto constant = [this](f32 value) { return builder_->makeFloatConstant(value); };
  const auto add = [this](spv::Id a, spv::Id b) {
    return builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float, a, b);
  };
  const auto subtract = [this](spv::Id a, spv::Id b) {
    return builder_->CreateNoContractionBinOp(spv::OpFSub, type_float, a, b);
  };
  const auto multiply = [this](spv::Id a, spv::Id b) {
    return builder_->CreateNoContractionBinOp(spv::OpFMul, type_float, a, b);
  };
  const auto select = [this](spv::Id condition, spv::Id if_true, spv::Id if_false) {
    return builder_->createTriOp(spv::OpSelect, type_float, condition, if_true, if_false);
  };
  const auto round = [this](spv::Id value) {
    return builder_->CreateUnaryBuiltinCall(type_float, ext_inst_glsl_std_450_, GLSLstd450RoundEven,
                                            value);
  };

  if (IsDiscreteTriangleTessEvalShader()) {
    const auto equal = [this](spv::Id a, spv::Id b) {
      return builder_->createBinOp(spv::OpFOrdEqual, type_bool, a, b);
    };
    const auto less = [this](spv::Id a, spv::Id b) {
      return builder_->createBinOp(spv::OpFOrdLessThan, type_bool, a, b);
    };
    const auto either = [this](spv::Id a, spv::Id b) {
      return builder_->createBinOp(spv::OpLogicalOr, type_bool, a, b);
    };
    const spv::Id zero = constant(0.0f);
    const spv::Id one = constant(1.0f);
    // A row of points has as many segments as its number. In each segment of the host's edge, every
    // other row goes on by one point, so a cell between two rows is one triangle for either
    // diagonal.
    const spv::Id row = round(multiply(coordinate(0), segments));
    const spv::Id along = round(
        multiply(coordinate(1), subtract(multiply(segments, constant(2.0f)), constant(1.0f))));
    const spv::Id rows_left = subtract(segments, row);
    spv::Id column = builder_->CreateUnaryBuiltinCall(
        type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
        add(multiply(subtract(along, rows_left), constant(0.5f)), constant(0.5f)));
    column = select(less(column, zero), zero, column);
    column = select(less(row, column), row, column);
    std::array<spv::Id, 3> weights{column, subtract(row, column), rows_left};
    std::array<spv::Id, 3> indices{control_point_index(2), control_point_index(1),
                                   control_point_index(0)};
    std::array<spv::Id, 3> corners;
    std::array<spv::Id, 3> edges;
    for (u32 i = 0; i < 3; ++i) {
      corners[i] = equal(weights[i], segments);
    }
    const spv::Id corner = either(either(corners[0], corners[1]), corners[2]);
    for (u32 i = 0; i < 3; ++i) {
      edges[i] =
          builder_->createBinOp(spv::OpLogicalAnd, type_bool, equal(weights[i], zero),
                                builder_->createUnaryOp(spv::OpLogicalNot, type_bool, corner));
    }
    // Between two corners, 2 is the third one, and 1 the nearer one or else the first of the two.
    const spv::Id edge = either(either(edges[0], edges[1]), edges[2]);
    for (std::array<spv::Id, 3>* const values : {&weights, &indices}) {
      const std::array<spv::Id, 3> original = *values;
      for (u32 i = 0; i < 3; ++i) {
        (*values)[i] = select(edges[1], original[(i + 2) % 3],
                              select(edges[0], original[(i + 1) % 3], original[i]));
      }
    }
    const spv::Id swap =
        builder_->createBinOp(spv::OpLogicalAnd, type_bool, edge, less(weights[1], weights[0]));
    for (std::array<spv::Id, 3>* const values : {&weights, &indices}) {
      const spv::Id first = (*values)[0];
      (*values)[0] = select(swap, (*values)[1], first);
      (*values)[1] = select(swap, first, (*values)[1]);
    }
    const spv::Id x = multiply(weights[0], step);
    const spv::Id left = subtract(one, x);
    const spv::Id y = select(edge, left, multiply(weights[1], step));
    const std::array<spv::Id, 3> places{x, y, subtract(left, y)};
    for (u32 i = 0; i < 3; ++i) {
      store(0, i, select(corner, select(corners[i], one, zero), places[i]));
      store(1, i, indices[2 - i]);
    }
    return;
  }

  // The place of a point from its number from a corner, up to the middle.
  const auto get_position = [&](spv::Id point) {
    return select(builder_->createBinOp(spv::OpFOrdEqual, type_bool, add(point, point), segments),
                  constant(0.5f), multiply(point, step));
  };

  if (host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainCPIndexed ||
      host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed) {
    const bool patch =
        host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed;
    std::array<spv::Id, 3> weights;
    std::array<spv::Id, 3> indices;
    for (u32 i = 0; i < 3; ++i) {
      weights[i] = coordinate(2 - i);
      indices[i] = patch ? constant(static_cast<f32>(2 - i)) : control_point_index(2 - i);
    }
    // Sort to X >= Z >= Y, odd is whether an odd number of pairs was swapped.
    spv::Id odd = builder_->makeBoolConstant(false);
    for (const auto& [first, second] :
         {std::pair<u32, u32>{0, 1}, std::pair<u32, u32>{0, 2}, std::pair<u32, u32>{2, 1}}) {
      const spv::Id swap =
          builder_->createBinOp(spv::OpFOrdLessThan, type_bool, weights[first], weights[second]);
      odd = builder_->createBinOp(spv::OpLogicalNotEqual, type_bool, odd, swap);
      for (std::array<spv::Id, 3>* const values : {&weights, &indices}) {
        const spv::Id a = (*values)[first];
        const spv::Id b = (*values)[second];
        (*values)[first] = select(swap, b, a);
        (*values)[second] = select(swap, a, b);
      }
    }
    // The number of the ring from the edge, and of the point along it from the corner.
    const spv::Id ring =
        get_position(round(multiply(multiply(weights[1], constant(1.5f)), segments)));
    const spv::Id along = get_position(
        round(multiply(add(weights[2], multiply(weights[1], constant(0.5f))), segments)));
    // Two thirds of the place of the ring, truncated to 17 bits.
    const spv::Id y = multiply(builder_->CreateUnaryBuiltinCall(
                                   type_float, ext_inst_glsl_std_450_, GLSLstd450Floor,
                                   add(multiply(ring, constant(0x1p18f / 3.0f)), constant(0.1f))),
                               constant(0x1p-17f));
    const spv::Id z = subtract(along, multiply(y, constant(0.5f)));
    store(0, 0, subtract(subtract(constant(1.0f), y), z));
    store(0, 1, y);
    store(0, 2, z);
    if (patch) {
      // 0 to 2 for the nearest corner, plus 4 with the order of the other two swapped.
      store(1, 0, control_point_index(0));
      store(1, 1,
            add(subtract(constant(2.0f), indices[0]), select(odd, constant(4.0f), constant(0.0f))));
    } else {
      for (u32 i = 0; i < 3; ++i) {
        store(1, i, indices[2 - i]);
      }
    }
    return;
  }

  const bool line =
      host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainCPIndexed ||
      host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainPatchIndexed;
  std::array<spv::Id, 2> positions{};
  std::array<spv::Id, 2> nearer_to_1{};
  for (u32 i = 0; i < (line ? 1u : 2u); ++i) {
    const spv::Id point = round(multiply(coordinate(i), segments));
    const spv::Id opposite = subtract(segments, point);
    nearer_to_1[i] = builder_->createBinOp(spv::OpFOrdLessThan, type_bool, opposite, point);
    positions[i] = get_position(select(nearer_to_1[i], opposite, point));
  }
  switch (host_vertex_shader_type) {
    case Shader::HostVertexShaderType::kLineDomainCPIndexed:
      store(0, 0, positions[0]);
      store(0, 1, select(nearer_to_1[0], control_point_index(1), control_point_index(0)));
      store(0, 2, select(nearer_to_1[0], control_point_index(0), control_point_index(1)));
      break;
    case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
      store(0, 0, positions[0]);
      store(0, 1, select(nearer_to_1[0], constant(1.0f), constant(0.0f)));
      store(0, 2, control_point_index(0));
      break;
    case Shader::HostVertexShaderType::kQuadDomainCPIndexed: {
      std::array<spv::Id, 4> indices;
      for (u32 i = 0; i < 4; ++i) {
        indices[i] = select(nearer_to_1[0], control_point_index(i ^ 1), control_point_index(i));
      }
      store(0, 0, positions[0]);
      store(0, 1, positions[1]);
      store(0, 2, select(nearer_to_1[1], indices[3], indices[0]));
      for (u32 i = 0; i < 3; ++i) {
        store(1, i, select(nearer_to_1[1], indices[(1 + i) ^ 3], indices[1 + i]));
      }
      break;
    }
    case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
      store(0, 0, control_point_index(0));
      store(0, 1, positions[0]);
      store(0, 2, positions[1]);
      store(1, 0,
            select(nearer_to_1[1], select(nearer_to_1[0], constant(2.0f), constant(3.0f)),
                   select(nearer_to_1[0], constant(1.0f), constant(0.0f))));
      break;
    default:
      REX_UNHANDLED_CASE(host_vertex_shader_type);
      break;
  }
}

}  // namespace rex::gpu
