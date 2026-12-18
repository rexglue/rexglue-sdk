/**
 * @file        gpu/xenos/texture_resolution_scale.h
 * @brief       Axes of draw resolution scaled texture fetch offsets and getWeights.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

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

}  // namespace rex::gpu
