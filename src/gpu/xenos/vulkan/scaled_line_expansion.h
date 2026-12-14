/**
 * @file        gpu/xenos/vulkan/scaled_line_expansion.h
 * @brief       Quads one guest pixel wide that the line geometry shader draws for scaled lines.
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

#include <rex/types.h>

namespace rex::gpu::vulkan {

/**
 * The corners of the quad, one guest pixel wide and centered on the line, that the
 * PipelineGeometryShader::kLineList geometry shader emits for a line of a resolution-scaled draw,
 * with the same operations in the same order. Host lines are one host pixel wide.
 *
 * @param positions Clip space positions of the two vertices.
 * @param half_pixel_ndc NDC size of half a guest pixel on each axis, the
 *        point_screen_diameter_to_ndc_radius system constant.
 * @param corners_out Receives the clip space corners in triangle strip order: the two sides of
 *        the first vertex, then of the second, each first on the side of (direction y,
 *        -direction x) in screen space.
 * @return False for a line of zero length in screen space, or with a NaN, which the shader drops.
 */
inline bool ExpandScaledLine(const std::array<std::array<f32, 4>, 2>& positions,
                             const std::array<f32, 2>& half_pixel_ndc,
                             std::array<std::array<f32, 4>, 4>& corners_out) {
  // In half guest pixels, so the direction is in screen space whatever the viewport aspect.
  std::array<f32, 2> pixels[2];
  for (u32 i = 0; i < 2; ++i) {
    f32 inv_w = 1.0f / positions[i][3];
    pixels[i][0] = (positions[i][0] * inv_w) / half_pixel_ndc[0];
    pixels[i][1] = (positions[i][1] * inv_w) / half_pixel_ndc[1];
  }
  f32 direction_x = pixels[1][0] - pixels[0][0];
  f32 direction_y = pixels[1][1] - pixels[0][1];
  f32 length = std::sqrt(direction_x * direction_x + direction_y * direction_y);
  if (!(length > 0.0f)) {
    return false;
  }
  f32 inv_length = 1.0f / length;
  // Half a guest pixel along the normal, in NDC.
  f32 offset_x = (-direction_y * inv_length) * half_pixel_ndc[0];
  f32 offset_y = (direction_x * inv_length) * half_pixel_ndc[1];
  for (u32 i = 0; i < 4; ++i) {
    const std::array<f32, 4>& position = positions[i >> 1];
    // To clip space.
    f32 offset_clip_x = offset_x * position[3];
    f32 offset_clip_y = offset_y * position[3];
    corners_out[i] = {(i & 1) ? position[0] + offset_clip_x : position[0] - offset_clip_x,
                      (i & 1) ? position[1] + offset_clip_y : position[1] - offset_clip_y,
                      position[2], position[3]};
  }
  return true;
}

}  // namespace rex::gpu::vulkan
