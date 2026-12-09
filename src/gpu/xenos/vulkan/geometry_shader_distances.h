/**
 * @file        gpu/xenos/vulkan/geometry_shader_distances.h
 * @brief       Clip and cull distances of Vulkan vertex and built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <string_view>

#include <rex/types.h>
#include "gpu/xenos/pipeline/shader/spirv_builder.h"

namespace rex::gpu::vulkan {

// NOLINTNEXTLINE(performance-enum-size): setting value
enum class CullDistanceEmulation {
  kOff,
  /** On hosts with clip distances but without cull distances. */
  kAuto,
  /** On every host with clip distances, for testing. */
  kAlways,
};

/** gpu.vulkan.cull_distance_emulation, off for unknown values. */
constexpr CullDistanceEmulation ParseCullDistanceEmulation(std::string_view value) {
  if (value == "auto") {
    return CullDistanceEmulation::kAuto;
  }
  if (value == "always") {
    return CullDistanceEmulation::kAlways;
  }
  return CullDistanceEmulation::kOff;
}

/** Clip and cull distance fields of a vertex shader modification. */
struct VertexDistanceModes {
  /** PA_CL_CLIP_CNTL::ucp_ena bits that are applied. */
  u32 user_clip_planes;
  bool user_clip_plane_cull;
  bool vertex_kill_and;
  bool cull_distances_as_clip;
};

/**
 * user_clip_planes is PA_CL_CLIP_CNTL::ucp_ena, or 0 with clip_disable. Vertex kill with AND
 * (vtx_kill_or clear) and cull-only user clip planes need cull distances, which hosts without them
 * can get from clip distances with emulation. Without either, vertex kill falls back to a NaN
 * position, which kills the primitive if any vertex is killed.
 */
constexpr VertexDistanceModes GetVertexDistanceModes(u32 user_clip_planes, bool ucp_cull_only,
                                                     bool vertex_kill_written, bool vtx_kill_or,
                                                     bool host_clip_distance,
                                                     bool host_cull_distance,
                                                     CullDistanceEmulation emulation) {
  VertexDistanceModes modes = {};
  bool emulate =
      host_clip_distance && (emulation == CullDistanceEmulation::kAlways ||
                             (emulation == CullDistanceEmulation::kAuto && !host_cull_distance));
  bool cull_distance = host_cull_distance || emulate;
  if (user_clip_planes) {
    if (cull_distance && (ucp_cull_only || !host_clip_distance)) {
      modes.user_clip_plane_cull = true;
    } else if (!host_clip_distance) {
      user_clip_planes = 0;
    }
  }
  modes.user_clip_planes = user_clip_planes;
  modes.vertex_kill_and = cull_distance && vertex_kill_written && !vtx_kill_or;
  modes.cull_distances_as_clip =
      emulate && ((user_clip_planes && modes.user_clip_plane_cull) || modes.vertex_kill_and);
  return modes;
}

/** Clip and cull distances of a built-in geometry shader, matching the vertex shader output. */
struct GeometryShaderDistanceCounts {
  /** Distances that clip, the only ones the geometry shader outputs. */
  u32 clip_distance_count;
  /** User clip planes in clip mode, the first clip distances, then the raw position ones. */
  u32 user_clip_distance_count;
  /** User clip plane cull distances, which come first among the culling distances. */
  u32 user_cull_distance_count;
  /** Distances that cull, tested by the geometry shader. */
  u32 cull_distance_count;
  /** Input gl_ClipDistance size, the culling distances follow with cull_distances_as_clip. */
  u32 input_clip_distance_count;
  /** Input gl_CullDistance size. */
  u32 input_cull_distance_count;
  /** Index of the first culling distance in its input array. */
  u32 input_cull_distance_first;
  /** Point lists that compute the user plane distances per expanded vertex (ps_ucp_mode). */
  bool point_recalculate_clip_distances;
  bool point_recalculate_cull_distances;
};

/**
 * raw_clip_distance_count is the raw position Z and guard band clip distances after the user ones,
 * and discard_band_cull_distances adds 4 culling distances after the vertex kill one.
 */
constexpr GeometryShaderDistanceCounts GetGeometryShaderDistanceCounts(
    bool point_list, u32 user_clip_plane_count, bool user_clip_plane_cull, bool vertex_kill_and,
    u32 point_ps_ucp_mode, bool cull_distances_as_clip, u32 raw_clip_distance_count = 0,
    bool discard_band_cull_distances = false) {
  GeometryShaderDistanceCounts counts = {};
  counts.user_clip_distance_count = user_clip_plane_cull ? 0 : user_clip_plane_count;
  counts.clip_distance_count = counts.user_clip_distance_count + raw_clip_distance_count;
  counts.user_cull_distance_count = user_clip_plane_cull ? user_clip_plane_count : 0;
  counts.cull_distance_count = counts.user_cull_distance_count + u32(vertex_kill_and) +
                               (discard_band_cull_distances ? 4 : 0);
  if (cull_distances_as_clip) {
    counts.input_clip_distance_count = counts.clip_distance_count + counts.cull_distance_count;
    counts.input_cull_distance_count = 0;
    counts.input_cull_distance_first = counts.clip_distance_count;
  } else {
    counts.input_clip_distance_count = counts.clip_distance_count;
    counts.input_cull_distance_count = counts.cull_distance_count;
    counts.input_cull_distance_first = 0;
  }
  counts.point_recalculate_clip_distances =
      point_list && counts.user_clip_distance_count && point_ps_ucp_mode >= 2;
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
