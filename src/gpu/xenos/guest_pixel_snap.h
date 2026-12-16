/**
 * @file        gpu/xenos/guest_pixel_snap.h
 * @brief       Guest pixel mapping of draws whose screen-aligned edges move to guest pixels.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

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

}  // namespace rex::gpu
