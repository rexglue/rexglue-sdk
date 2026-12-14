/**
 * @file        gpu/xenos/pipeline/shader/spirv_guest_pixel_snap.h
 * @brief       Screen-aligned primitive edges moved to guest pixel boundaries at resolution scale.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include "gpu/xenos/pipeline/shader/spirv_builder.h"

namespace rex::gpu {

/**
 * System constant values for snapping a draw's primitives to guest pixels. The guest pixel position
 * of a point, with the half pixel offset, is NDC * ndc_to_guest_scale + ndc_to_guest_offset. All
 * zero when the draw is not snapped.
 */
struct GuestPixelSnapConstants {
  f32 ndc_to_guest_scale[2];
  f32 ndc_to_guest_offset[2];
  /** Vertex position quantization steps per pixel. */
  f32 quantization;
  /** The half pixel offset in the guest positions, 0.5 or 0. */
  f32 center_offset;
};

/**
 * Snap constants for a host viewport, in pixels of the scaled render target. Draws without
 * resolution scaling are not snapped.
 */
inline GuestPixelSnapConstants GetGuestPixelSnapConstants(const i32 (&viewport_xy_offset)[2],
                                                          const u32 (&viewport_xy_extent)[2],
                                                          u32 draw_resolution_scale_x,
                                                          u32 draw_resolution_scale_y,
                                                          xenos::reg::PA_SU_VTX_CNTL pa_su_vtx_cntl,
                                                          bool half_pixel_offset) {
  GuestPixelSnapConstants constants = {};
  if (draw_resolution_scale_x <= 1 && draw_resolution_scale_y <= 1) {
    return constants;
  }
  for (u32 i = 0; i < 2; ++i) {
    f32 axis_scale = static_cast<f32>(i ? draw_resolution_scale_y : draw_resolution_scale_x);
    f32 half_extent = static_cast<f32>(viewport_xy_extent[i]) * 0.5f;
    constants.ndc_to_guest_scale[i] = half_extent / axis_scale;
    constants.ndc_to_guest_offset[i] =
        (static_cast<f32>(viewport_xy_offset[i]) + half_extent) / axis_scale;
  }
  constants.quantization =
      static_cast<f32>(UINT32_C(16) >> static_cast<u32>(pa_su_vtx_cntl.quant_mode));
  if (half_pixel_offset && pa_su_vtx_cntl.pix_center == xenos::PixelCenter::kD3DZero) {
    constants.center_offset = 0.5f;
  }
  return constants;
}

/** SPIR-V ids of the loaded GuestPixelSnapConstants. */
struct GuestPixelSnapSPIRVConstants {
  /** float2. */
  spv::Id ndc_to_guest_scale;
  /** float2. */
  spv::Id ndc_to_guest_offset;
  /** float. */
  spv::Id quantization;
  /** float. */
  spv::Id center_offset;
};

/**
 * Moves the vertices of a screen-aligned primitive to guest pixel boundaries, covering the guest
 * pixels whose centers are inside it rather than the host pixels. Snaps when vertices 0, 1 and 2
 * have a horizontal and a vertical edge, a vertex 3 completes the rectangle, all W are equal and
 * positive, and the scale is nonzero. Values are extrapolated along the plane of their values at
 * vertices 0, 1 and 2, so they stay the same at every point.
 */
class SPIRVGuestPixelSnap {
 public:
  /** positions are the float4 clip space positions of vertex_count, 3 or 4, vertices. */
  SPIRVGuestPixelSnap(SPIRVBuilder& builder, spv::Id ext_inst_glsl_std_450,
                      const GuestPixelSnapSPIRVConstants& constants, u32 vertex_count,
                      const std::array<spv::Id, 4>& positions);

  /** bool, whether the primitive is snapped. */
  spv::Id GetSnap() const { return snap_; }
  /** float4, the snapped position of a vertex, or its original one. */
  spv::Id GetPosition(u32 vertex) const { return snapped_positions_[vertex]; }
  /** float2, the change of the NDC of a vertex when snapped. */
  spv::Id GetNDCDelta(u32 vertex) const { return ndc_deltas_[vertex]; }

  /** Gradients along the NDC X and Y of a float or float4 value from vertices 0, 1 and 2. */
  std::array<spv::Id, 2> GetGradients(spv::Id type, const std::array<spv::Id, 3>& values) const;
  /** A float or float4 value moved by an NDC delta when snapped, or the original value. */
  spv::Id SnapValue(spv::Id type, const std::array<spv::Id, 2>& gradients, spv::Id value,
                    spv::Id ndc_delta) const;
  /** Snaps a float or float4 value at each of the vertices. */
  void SnapValues(spv::Id type, std::array<spv::Id, 4>& values) const;

 private:
  SPIRVBuilder& builder_;
  u32 vertex_count_;
  spv::Id type_bool_;
  spv::Id type_float_;
  spv::Id type_float4_;
  spv::Id snap_ = spv::NoResult;
  std::array<spv::Id, 2> edge_01_ = {};
  std::array<spv::Id, 2> edge_02_ = {};
  spv::Id determinant_ = spv::NoResult;
  std::array<spv::Id, 4> ndc_deltas_ = {};
  std::array<spv::Id, 4> snapped_positions_ = {};
};

}  // namespace rex::gpu
