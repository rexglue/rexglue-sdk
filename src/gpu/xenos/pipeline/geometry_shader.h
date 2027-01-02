/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @file        gpu/xenos/pipeline/geometry_shader.h
 * @brief       Keys and clip and cull distances of the built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */
#pragma once

#include <rex/assert.h>
#include <rex/bit.h>
#include <rex/hash.h>
#include <rex/math.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

namespace rex::gpu {

// NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
enum class PipelineGeometryShader : u32 {
  kNone,
  kPointList,
  kRectangleList,
  kQuadList,
};

/** Key of a built-in geometry shader. A host leaves the fields of the other translator zero. */
union GeometryShaderKey {
  u64 key;
  struct {
    PipelineGeometryShader type : 2;
    u32 interpolator_count : 5;
    u32 user_clip_plane_count : 3;
    u32 user_clip_plane_cull : 1;
    u32 has_vertex_kill_and : 1;
    u32 has_point_size : 1;
    u32 has_point_coordinates : 1;
    /** PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives. */
    u32 point_ps_ucp_mode : 2;
    /** PA_SU_SC_MODE_CNTL::provoking_vtx_last, which quads are split by too. */
    u32 provoking_vertex_last : 1;
    /**
     * DXBC. Vectors of the interpolators that every vertex takes from the first input vertex, or
     * from the last with provoking_vertex_last, for flat shading.
     */
    u32 interpolators_flat : 16;
    /** SPIR-V. The culling distances are input after the clip distances in gl_ClipDistance. */
    u32 cull_distances_as_clip : 1;
    /**
     * SPIR-V. Every vertex gets the Flat copies of the interpolators, which follow the other
     * inputs, from the first input vertex, or from the last with provoking_vertex_last.
     */
    u32 flat_interpolator_copies : 1;
  };

  GeometryShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

  using Hasher = rex::KeyHasher<GeometryShaderKey>;
  bool operator==(const GeometryShaderKey& other_key) const { return key == other_key.key; }
  bool operator!=(const GeometryShaderKey& other_key) const { return !(*this == other_key); }
};

/**
 * Returns the geometry shader of a host primitive type, for draws without tessellation.
 *
 * @param host_primitive_type Primitive type of the processed draw.
 * @return The geometry shader, kNone when the host draws the type without one.
 */
constexpr PipelineGeometryShader GetGeometryShaderType(xenos::PrimitiveType host_primitive_type) {
  switch (host_primitive_type) {
    case xenos::PrimitiveType::kPointList:
      return PipelineGeometryShader::kPointList;
    case xenos::PrimitiveType::kRectangleList:
      return PipelineGeometryShader::kRectangleList;
    case xenos::PrimitiveType::kQuadList:
      return PipelineGeometryShader::kQuadList;
    default:
      return PipelineGeometryShader::kNone;
  }
}

/**
 * Returns a key with the fields that both translator modifications fill.
 *
 * @tparam Modification Modification of the DXBC or the SPIR-V translator.
 * @param type Geometry shader of the draw, not kNone.
 * @param provoking_vertex_last True when the last vertex is the provoking one.
 * @param has_point_size True when the vertex shader outputs the point size.
 * @param vertex_shader_modification Modification of the vertex shader.
 * @param pixel_shader_modification Modification of the pixel shader.
 * @return The key.
 */
template <typename Modification>
GeometryShaderKey GetCommonGeometryShaderKey(PipelineGeometryShader type,
                                             bool provoking_vertex_last, bool has_point_size,
                                             const Modification& vertex_shader_modification,
                                             const Modification& pixel_shader_modification) {
  GeometryShaderKey key;
  key.type = type;
  key.interpolator_count = rex::BitCount(vertex_shader_modification.vertex.interpolator_mask);
  key.user_clip_plane_count = vertex_shader_modification.vertex.user_clip_plane_count;
  key.user_clip_plane_cull = vertex_shader_modification.vertex.user_clip_plane_cull;
  key.has_vertex_kill_and = vertex_shader_modification.vertex.vertex_kill_and;
  key.has_point_size = static_cast<u32>(has_point_size);
  key.has_point_coordinates = pixel_shader_modification.pixel.param_gen_point;
  key.point_ps_ucp_mode = vertex_shader_modification.vertex.point_ps_ucp_mode;
  key.provoking_vertex_last = static_cast<u32>(provoking_vertex_last);
  return key;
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
 * user_clip_planes is draw_state::GetUserClipPlanes of the draw. Vertex kill with AND
 * (vtx_kill_or clear) and cull-only user clip planes need cull distances, which hosts without them
 * get from clip distances. Without either, vertex kill falls back to a NaN position, which kills
 * the primitive if any vertex is killed.
 */
constexpr VertexDistanceModes GetVertexDistanceModes(u32 user_clip_planes, bool ucp_cull_only,
                                                     bool vertex_kill_written, bool vtx_kill_or,
                                                     bool host_clip_distance,
                                                     bool host_cull_distance) {
  VertexDistanceModes modes = {};
  bool emulate = host_clip_distance && !host_cull_distance;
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

constexpr GeometryShaderDistanceCounts GetGeometryShaderDistanceCounts(
    bool point_list, u32 user_clip_plane_count, bool user_clip_plane_cull, bool vertex_kill_and,
    u32 point_ps_ucp_mode, bool cull_distances_as_clip) {
  GeometryShaderDistanceCounts counts = {};
  counts.clip_distance_count = user_clip_plane_cull ? 0 : user_clip_plane_count;
  counts.user_cull_distance_count = user_clip_plane_cull ? user_clip_plane_count : 0;
  counts.cull_distance_count = counts.user_cull_distance_count + u32(vertex_kill_and);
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
      point_list && counts.clip_distance_count && point_ps_ucp_mode >= 2;
  counts.point_recalculate_cull_distances =
      point_list && counts.user_cull_distance_count && point_ps_ucp_mode >= 3;
  return counts;
}

}  // namespace rex::gpu
