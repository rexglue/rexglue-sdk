/**
 * @file        gpu/xenos/pipeline/texture/host_extent.h
 * @brief       Host texture sizes under resolution scaling and the upload copy extents.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>

#include <rex/math.h>
#include <rex/types.h>

namespace rex::gpu {

struct TextureHostExtent {
  u32 width;
  u32 height;
  u32 depth_or_array_size;
};

/** The host size of a texture: scaled resolves are larger by the draw resolution scale. */
constexpr TextureHostExtent GetTextureHostExtent(u32 width, u32 height, u32 depth_or_array_size,
                                                 bool scaled_resolve, u32 scale_x, u32 scale_y) {
  if (scaled_resolve) {
    width *= scale_x;
    height *= scale_y;
  }
  return {width, height, depth_or_array_size};
}

/** One axis of a host mip: the scaled base reduced to the level, at least 1. */
constexpr u32 GetScaledMipSize(u32 base_size, u32 scale, u32 level) {
  return std::max((base_size * scale) >> level, UINT32_C(1));
}

/**
 * One axis of the load footprint of a mip that is not packed: the guest mip scaled. Reduced
 * before scaling, it differs from the host mip size in both directions.
 */
constexpr u32 GetScaledMipFootprint(u32 base_size, u32 scale, u32 level) {
  return std::max(base_size >> level, UINT32_C(1)) * scale;
}

/** One axis of an upload copy: the host mip clamped to what the footprint holds. */
constexpr u32 ClampScaledMipCopyExtent(u32 base_size, u32 scale, u32 level, u32 footprint) {
  return std::min(GetScaledMipSize(base_size, scale, level), footprint);
}

/**
 * One axis of an upload copy box, rounded up to the host block. The footprint is a multiple of
 * the block, so the box stays in it and in the block-padded host mip. A block of 1 is the clamp.
 */
constexpr u32 ClampScaledMipCopyBoxExtent(u32 base_size, u32 scale, u32 level, u32 footprint,
                                          u32 block) {
  return std::min(RoundUp(ClampScaledMipCopyExtent(base_size, scale, level, footprint), block),
                  footprint);
}

}  // namespace rex::gpu
