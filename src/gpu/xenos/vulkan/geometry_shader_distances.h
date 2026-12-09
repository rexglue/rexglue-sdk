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

/** Clip and cull distances of a built-in geometry shader, matching the vertex shader output. */
struct GeometryShaderDistanceCounts {
  u32 clip_distance_count;
  /** User clip plane cull distances, which come first in the cull distance array. */
  u32 user_cull_distance_count;
  u32 cull_distance_count;
  /** Point lists that compute the user plane distances per expanded vertex (ps_ucp_mode). */
  bool point_recalculate_clip_distances;
  bool point_recalculate_cull_distances;
};

constexpr GeometryShaderDistanceCounts GetGeometryShaderDistanceCounts(bool point_list,
                                                                       u32 user_clip_plane_count,
                                                                       bool user_clip_plane_cull,
                                                                       bool vertex_kill_and,
                                                                       u32 point_ps_ucp_mode) {
  GeometryShaderDistanceCounts counts = {};
  counts.clip_distance_count = user_clip_plane_cull ? 0 : user_clip_plane_count;
  counts.user_cull_distance_count = point_list && user_clip_plane_cull ? user_clip_plane_count : 0;
  counts.cull_distance_count = counts.user_cull_distance_count + u32(vertex_kill_and);
  counts.point_recalculate_clip_distances =
      point_list && counts.clip_distance_count && point_ps_ucp_mode >= 2;
  counts.point_recalculate_cull_distances =
      point_list && counts.user_cull_distance_count && point_ps_ucp_mode >= 3;
  return counts;
}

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
