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

#pragma once

#include <vector>

#include <rex/types.h>
#include "gpu/xenos/pipeline/geometry_shader.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"

namespace rex::gpu::vulkan {

/**
 * Builds the SPIR-V of a built-in primitive expansion geometry shader. Uses the SPIR-V version and
 * the float controls of features.
 */
std::vector<unsigned int> BuildGeometryShader(GeometryShaderKey key,
                                              const SPIRVShaderTranslator::Features& features);

/**
 * Builds the bool condition for culling a primitive by its input cull distances
 * [distance_first, distance_end) over vertex_count vertices: any one distance negative at every
 * vertex. is_negative(distance, vertex) returns the bool id of that distance being negative.
 * Returns spv::NoResult for an empty range.
 */
template <typename IsNegative>
spv::Id BuildPrimitiveCullCondition(SPIRVBuilder& builder, u32 distance_first, u32 distance_end,
                                    u32 vertex_count, IsNegative&& is_negative) {
  spv::Id type_bool = builder.makeBoolType();
  spv::Id cull_condition = spv::NoResult;
  for (u32 i = distance_first; i < distance_end; ++i) {
    spv::Id distance_cull_condition = spv::NoResult;
    for (u32 j = 0; j < vertex_count; ++j) {
      spv::Id cull_distance_is_negative = is_negative(i, j);
      if (distance_cull_condition != spv::NoResult) {
        distance_cull_condition = builder.createBinOp(
            spv::Op::OpLogicalAnd, type_bool, distance_cull_condition, cull_distance_is_negative);
      } else {
        distance_cull_condition = cull_distance_is_negative;
      }
    }
    if (distance_cull_condition == spv::NoResult) {
      continue;
    }
    if (cull_condition != spv::NoResult) {
      cull_condition = builder.createBinOp(spv::Op::OpLogicalOr, type_bool, cull_condition,
                                           distance_cull_condition);
    } else {
      cull_condition = distance_cull_condition;
    }
  }
  return cull_condition;
}

}  // namespace rex::gpu::vulkan
