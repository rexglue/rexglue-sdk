/**
 * @file        tests/unit/gpu/guest_pixel_snap_model.h
 * @brief       CPU model of screen-aligned primitives moved to guest pixel boundaries.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cmath>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/guest_pixel_snap.h"

namespace rex::test {

using Float4 = std::array<f32, 4>;
using rex::gpu::GuestPixelSnapConstants;

/** PA_SU_VTX_CNTL with the D3D pixel center and a quantization mode. */
inline rex::xenos::reg::PA_SU_VTX_CNTL MakeVertexControl(
    bool d3d_pixel_center = true,
    rex::xenos::VertexQuantization quantization = rex::xenos::VertexQuantization::k_1_16th) {
  rex::xenos::reg::PA_SU_VTX_CNTL vtx_cntl;
  vtx_cntl.value = 0;
  vtx_cntl.pix_center =
      d3d_pixel_center ? rex::xenos::PixelCenter::kD3DZero : rex::xenos::PixelCenter::kOGLHalf;
  vtx_cntl.quant_mode = quantization;
  return vtx_cntl;
}

/** Snap constants of a guest viewport, in guest pixels, at a resolution scale. */
inline GuestPixelSnapConstants GetViewportConstants(
    i32 x, i32 y, u32 width, u32 height, u32 scale, bool half_pixel_offset = true,
    rex::xenos::reg::PA_SU_VTX_CNTL vtx_cntl = MakeVertexControl()) {
  const i32 offset[2] = {x * i32(scale), y * i32(scale)};
  const u32 extent[2] = {width * scale, height * scale};
  return rex::gpu::GetGuestPixelSnapConstants(offset, extent, scale, scale, vtx_cntl,
                                              half_pixel_offset);
}

/** The result of the snap model of one primitive. */
struct ModelSnap {
  bool snap;
  std::array<Float4, 4> positions;
  std::array<std::array<f32, 2>, 4> ndc_deltas;
  std::array<f32, 2> edge_01;
  std::array<f32, 2> edge_02;
  f32 determinant;
};

/**
 * CPU model of SPIRVGuestPixelSnap and of the D3D12 geometry shaders, one float operation per
 * statement so nothing is fused, as the shader does with NoContraction.
 */
inline ModelSnap RunModel(const GuestPixelSnapConstants& constants,
                          const std::vector<Float4>& positions) {
  const u32 vertex_count = u32(positions.size());
  ModelSnap model = {};
  std::array<std::array<f32, 2>, 4> ndc = {};
  std::array<std::array<f32, 2>, 4> quantized = {};
  std::array<std::array<f32, 2>, 4> snapped_ndc = {};
  const f32 first_pixel_bias = constants.center_offset - 0.5f;
  for (u32 i = 0; i < vertex_count; ++i) {
    for (u32 j = 0; j < 2; ++j) {
      ndc[i][j] = positions[i][j] / positions[i][3];
      f32 guest_scaled = ndc[i][j] * constants.ndc_to_guest_scale[j];
      f32 guest = guest_scaled + constants.ndc_to_guest_offset[j];
      f32 centered = guest - constants.center_offset;
      f32 steps = centered * constants.quantization;
      f32 rounded = std::nearbyint(steps);
      quantized[i][j] = rounded / constants.quantization;
      f32 biased = quantized[i][j] + first_pixel_bias;
      f32 first_pixel = std::ceil(biased);
      f32 snapped_guest = first_pixel - constants.ndc_to_guest_offset[j];
      snapped_ndc[i][j] = snapped_guest / constants.ndc_to_guest_scale[j];
      model.ndc_deltas[i][j] = snapped_ndc[i][j] - ndc[i][j];
    }
  }
  bool edge_along_x = false, edge_along_y = false;
  for (u32 i = 0; i < 3; ++i) {
    u32 a = i ? i - 1 : 0;
    u32 b = i ? 2 : 1;
    bool x_equal = quantized[a][0] == quantized[b][0];
    bool y_equal = quantized[a][1] == quantized[b][1];
    edge_along_x |= y_equal && !x_equal;
    edge_along_y |= x_equal && !y_equal;
  }
  for (u32 i = 0; i < 2; ++i) {
    model.edge_01[i] = ndc[1][i] - ndc[0][i];
    model.edge_02[i] = ndc[2][i] - ndc[0][i];
  }
  f32 cross_a = model.edge_01[0] * model.edge_02[1];
  f32 cross_b = model.edge_02[0] * model.edge_01[1];
  model.determinant = cross_a - cross_b;
  const f32 w0 = positions[0][3];
  model.snap = constants.ndc_to_guest_scale[0] != 0.0f && edge_along_x && edge_along_y &&
               model.determinant != 0.0f && positions[1][3] == w0 && positions[2][3] == w0 &&
               w0 > 0.0f;
  if (vertex_count > 3) {
    auto same = [&](u32 a, u32 b, u32 axis) { return quantized[a][axis] == quantized[b][axis]; };
    model.snap = model.snap &&
                 ((same(3, 1, 0) && same(3, 2, 1)) || (same(3, 2, 0) && same(3, 1, 1))) &&
                 positions[3][3] == w0;
  }
  for (u32 i = 0; i < vertex_count; ++i) {
    model.positions[i] = positions[i];
  }
  if (model.snap) {
    std::array<f32, 4> z = {};
    for (u32 i = 0; i < vertex_count; ++i) {
      z[i] = positions[i][2];
    }
    f32 z_01 = z[1] - z[0];
    f32 z_02 = z[2] - z[0];
    f32 gx_a = z_01 * model.edge_02[1];
    f32 gx_b = z_02 * model.edge_01[1];
    f32 gx_d = gx_a - gx_b;
    f32 gradient_x = gx_d / model.determinant;
    f32 gy_a = z_02 * model.edge_01[0];
    f32 gy_b = z_01 * model.edge_02[0];
    f32 gy_d = gy_a - gy_b;
    f32 gradient_y = gy_d / model.determinant;
    for (u32 i = 0; i < vertex_count; ++i) {
      f32 dx = gradient_x * model.ndc_deltas[i][0];
      f32 z_dx = z[i] + dx;
      f32 dy = gradient_y * model.ndc_deltas[i][1];
      model.positions[i] = {snapped_ndc[i][0] * positions[i][3],
                            snapped_ndc[i][1] * positions[i][3], z_dx + dy, positions[i][3]};
    }
  }
  return model;
}

/** Model of SPIRVGuestPixelSnap::SnapValues for a scalar. */
inline std::array<f32, 4> ModelSnapValues(const ModelSnap& model, std::array<f32, 4> values,
                                          u32 vertex_count) {
  if (!model.snap) {
    return values;
  }
  f32 v_01 = values[1] - values[0];
  f32 v_02 = values[2] - values[0];
  f32 gx_a = v_01 * model.edge_02[1];
  f32 gx_b = v_02 * model.edge_01[1];
  f32 gx_d = gx_a - gx_b;
  f32 gradient_x = gx_d / model.determinant;
  f32 gy_a = v_02 * model.edge_01[0];
  f32 gy_b = v_01 * model.edge_02[0];
  f32 gy_d = gy_a - gy_b;
  f32 gradient_y = gy_d / model.determinant;
  for (u32 i = 0; i < vertex_count; ++i) {
    f32 dx = gradient_x * model.ndc_deltas[i][0];
    f32 v_dx = values[i] + dx;
    f32 dy = gradient_y * model.ndc_deltas[i][1];
    values[i] = v_dx + dy;
  }
  return values;
}

/** Clip space position of a guest pixel position, with the half pixel offset, at W. */
inline Float4 GuestToClip(const GuestPixelSnapConstants& c, f32 x, f32 y, f32 z = 0.5f,
                          f32 w = 1.0f) {
  f32 ndc_x = (x - c.ndc_to_guest_offset[0]) / c.ndc_to_guest_scale[0];
  f32 ndc_y = (y - c.ndc_to_guest_offset[1]) / c.ndc_to_guest_scale[1];
  return {ndc_x * w, ndc_y * w, z * w, w};
}

/** A guest rectangle strip UL, UR, LL, LR at whole guest pixels with the half pixel offset. */
inline std::vector<Float4> RectangleStrip(const GuestPixelSnapConstants& c, f32 left, f32 top,
                                          f32 right, f32 bottom, f32 w = 1.0f) {
  return {GuestToClip(c, left, top, 0.25f, w), GuestToClip(c, right, top, 0.5f, w),
          GuestToClip(c, left, bottom, 0.375f, w), GuestToClip(c, right, bottom, 0.625f, w)};
}

}  // namespace rex::test
