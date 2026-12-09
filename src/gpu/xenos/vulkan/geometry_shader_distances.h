/**
 * @file        gpu/xenos/vulkan/geometry_shader_distances.h
 * @brief       Clip and cull distances of the Vulkan built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>
#include "gpu/xenos/pipeline/shader/spirv_builder.h"

namespace rex::gpu::vulkan {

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
            spv::OpLogicalAnd, type_bool, distance_cull_condition, cull_distance_is_negative);
      } else {
        distance_cull_condition = cull_distance_is_negative;
      }
    }
    if (distance_cull_condition == spv::NoResult) {
      continue;
    }
    if (cull_condition != spv::NoResult) {
      cull_condition =
          builder.createBinOp(spv::OpLogicalOr, type_bool, cull_condition, distance_cull_condition);
    } else {
      cull_condition = distance_cull_condition;
    }
  }
  return cull_condition;
}

}  // namespace rex::gpu::vulkan
