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
 * @modified    Rien Gupta, 2026 - Split out of gpu/xenos/d3d12/pipeline_cache.h
 */

#pragma once

#include <vector>

#include <rex/assert.h>
#include <rex/hash.h>
#include <rex/types.h>

namespace rex::gpu::d3d12 {

// NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
enum class PipelineGeometryShader : u32 {
  kNone,
  kPointList,
  kRectangleList,
  kQuadList,
  /** Lines one guest pixel wide, as ExpandScaledLine in scaled_line_expansion.h. */
  kLineList,
  /**
   * Only in geometry shader keys, for triangles of a single quad with
   * PipelineDescription::guest_pixel_snap.
   */
  kSnappedTriangles,
};

union GeometryShaderKey {
  u64 key;
  struct {
    PipelineGeometryShader type : 3;
    u32 interpolator_count : 5;
    u32 user_clip_plane_count : 3;
    u32 user_clip_plane_cull : 1;
    u32 has_vertex_kill_and : 1;
    u32 has_point_size : 1;
    u32 has_point_coordinates : 1;
    /** PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives. */
    u32 point_ps_ucp_mode : 2;
    /** Raw position clip and cull distances, see DXBCShaderTranslator::Modification. */
    u32 z_clip_distances : 1;
    u32 guard_band_clip_distances : 1;
    u32 discard_band_cull_distances : 1;
    /** Moves the edges of screen-aligned rectangles and triangles to guest pixel boundaries. */
    u32 guest_pixel_snap : 1;
    /**
     * Vectors of the interpolators that every vertex takes from the first one, or from the last
     * with provoking_vertex_last, for flat shading.
     */
    u32 interpolators_flat : 16;
    /** PA_SU_SC_MODE_CNTL::provoking_vtx_last, which quads are split by too. */
    u32 provoking_vertex_last : 1;
  };

  GeometryShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

  using Hasher = rex::KeyHasher<GeometryShaderKey>;
  bool operator==(const GeometryShaderKey& other_key) const { return key == other_key.key; }
  bool operator!=(const GeometryShaderKey& other_key) const { return !(*this == other_key); }
};

/** Builds the DXBC container of a built-in primitive expansion geometry shader. */
std::vector<u32> BuildGeometryShader(GeometryShaderKey key);

}  // namespace rex::gpu::d3d12
