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

#include <rex/assert.h>
#include <rex/hash.h>
#include <rex/types.h>
#include "gpu/xenos/pipeline/shader/spirv_translator.h"

namespace rex::gpu::vulkan {

// NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
enum class PipelineGeometryShader : u32 {
  kNone,
  kPointList,
  kRectangleList,
  kQuadList,
  /**
   * Only in geometry shader keys, for triangles of a single quad with
   * PipelineDescription::guest_pixel_snap.
   */
  kSnappedTriangles,
  /**
   * Only in geometry shader keys, for lines with PipelineDescription::wide_lines, one guest pixel
   * wide as ExpandScaledLine in scaled_line_expansion.h.
   */
  kLineList,
};

union GeometryShaderKey {
  u32 key;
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
    /** The culling distances are input after the clip distances in gl_ClipDistance. */
    u32 cull_distances_as_clip : 1;
    /** Raw position clip and cull distances, see SPIRVShaderTranslator::Modification. */
    u32 z_clip_distances : 1;
    u32 guard_band_clip_distances : 1;
    u32 discard_band_cull_distances : 1;
    /** Moves the edges of screen-aligned rectangles and triangles to guest pixel boundaries. */
    u32 guest_pixel_snap : 1;
    /**
     * Every vertex gets the Flat copies of the interpolators, which follow the other inputs, from
     * the first input vertex, or from the last with provoking_vertex_last.
     */
    u32 flat_interpolator_copies : 1;
    /** PA_SU_SC_MODE_CNTL::provoking_vtx_last, which quads are split by too. */
    u32 provoking_vertex_last : 1;
  };

  GeometryShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

  using Hasher = rex::KeyHasher<GeometryShaderKey>;
  bool operator==(const GeometryShaderKey& other_key) const { return key == other_key.key; }
  bool operator!=(const GeometryShaderKey& other_key) const { return !(*this == other_key); }
};

/**
 * Builds the SPIR-V of a built-in primitive expansion geometry shader. Uses the SPIR-V version and
 * the float controls of features.
 */
std::vector<unsigned int> BuildGeometryShader(GeometryShaderKey key,
                                              const SPIRVShaderTranslator::Features& features);

}  // namespace rex::gpu::vulkan
