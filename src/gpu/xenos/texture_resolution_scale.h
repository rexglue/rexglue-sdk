/**
 * @file        gpu/xenos/texture_resolution_scale.h
 * @brief       Texture fetch offsets and getWeights of draw resolution scaled textures.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cmath>

#include <rex/types.h>

namespace rex::gpu {

/**
 * The axes, bit 0 for X and bit 1 for Y, on which fetches of draw resolution scaled textures take
 * their offsets in host texels and getWeights its weights between host texels, with
 * draw_resolution_scaled_texture_offsets. On the other axes both are in guest texels.
 */
constexpr u32 GetTextureResolutionScaleAxes(bool scaled_texture_offsets,
                                            u32 draw_resolution_scale_x,
                                            u32 draw_resolution_scale_y) {
  if (!scaled_texture_offsets) {
    return 0;
  }
  return static_cast<u32>(draw_resolution_scale_x > 1) |
         (static_cast<u32>(draw_resolution_scale_y > 1) << 1);
}

/**
 * The host texel a point sampled fetch at a normalized coordinate picks on an axis of a texture
 * scaled by the axis scale, with the offset in guest texels divided by the scale when in host
 * texels, as the translators add it.
 *
 * @param offset_scale The axis scale when offsets are in host texels, 1 otherwise.
 */
inline i32 GetTexturePointSampledHostTexel(f32 coordinate, f32 guest_size, f32 offset,
                                           u32 axis_scale, u32 offset_scale) {
  const f32 offset_guest = offset * (1.0f / static_cast<f32>(offset_scale));
  const f32 coordinate_offset = coordinate + offset_guest / guest_size;
  const f32 host_texel = coordinate_offset * (guest_size * static_cast<f32>(axis_scale));
  return static_cast<i32>(std::floor(host_texel));
}

/**
 * getWeights at a normalized coordinate on an axis of a texture scaled by the axis scale,
 * frac(coordinate * size + offset) with the size in host texels when weights are between them.
 *
 * @param weight_scale The axis scale when weights are between host texels, 1 otherwise.
 */
inline f32 GetTextureWeight(f32 coordinate, f32 guest_size, f32 offset, u32 weight_scale) {
  const f32 texel = coordinate * (guest_size * static_cast<f32>(weight_scale));
  const f32 texel_offset = texel + offset;
  return texel_offset - std::floor(texel_offset);
}

}  // namespace rex::gpu
