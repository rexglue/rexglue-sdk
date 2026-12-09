/**
 * @file        gpu/xenos/pipeline/texture/resolve_downscale.h
 * @brief       Where the resolve downscale shaders read each kept sample of the scaled data.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Log2 of the bytes of a guest group of resolution-scaled data: the low 7 bits of a tiled
 * address, or 6 for 8 bytes per block (bit 6 is X[3] and X[2] is beyond it).
 */
constexpr u32 GetResolutionScaledGuestGroupSizeLog2(u32 bytes_per_block_log2) {
  return bytes_per_block_log2 <= 2 ? 7 : 6;
}

/** Log2 of the width of a host group in blocks. */
constexpr u32 GetResolutionScaledGroupBlocksXLog2(u32 bytes_per_block_log2) {
  return bytes_per_block_log2 >= 3 ? 5 - bytes_per_block_log2 : 4;
}

/** Log2 of the height of a host group in blocks. */
constexpr u32 GetResolutionScaledGroupBlocksYLog2(u32 bytes_per_block_log2) {
  return 3 - std::min(bytes_per_block_log2, u32(2));
}

/**
 * Byte offset, from the scaled data of a 32x32 tile, of the kept sample of the 1x block at
 * tile-relative byte tile_rel_bytes. A guest group holds scale_x * scale_y host groups stored
 * column-major, with the blocks of each host group row-major. resolve_downscale.cs.glsl and
 * resolve_downscale.cs.hlsl compute the same.
 *
 * @param pixel_size_log2 0 to 3 (1 to 8 bytes per block).
 * @param sample_x,sample_y Host block kept within each scale_x * scale_y block.
 */
constexpr u32 GetResolveDownscaleSourceOffset(u32 tile_rel_bytes, u32 pixel_size_log2, u32 scale_x,
                                              u32 scale_y, u32 sample_x, u32 sample_y) {
  u32 group_size_log2 = GetResolutionScaledGuestGroupSizeLog2(pixel_size_log2);
  u32 group_index = tile_rel_bytes >> group_size_log2;
  u32 block_index = (tile_rel_bytes & ((u32(1) << group_size_log2) - 1)) >> pixel_size_log2;
  u32 px, py;
  switch (pixel_size_log2) {
    case 0:
      // X0 X1 X2 Y1 Y0 Y2 X3.
      px = (block_index & 7) | (((block_index >> 6) & 1) << 3);
      py = ((block_index >> 4) & 1) | (((block_index >> 3) & 1) << 1) |
           (((block_index >> 5) & 1) << 2);
      break;
    case 1:
      // X0 X1 X2 Y0 Y1 X3.
      px = (block_index & 7) | (((block_index >> 5) & 1) << 3);
      py = (block_index >> 3) & 3;
      break;
    case 2:
      // X0 X1 Y0 X2 X3.
      px = (block_index & 3) | (((block_index >> 3) & 3) << 2);
      py = (block_index >> 2) & 1;
      break;
    default:
      // X0 Y0 X1.
      px = (block_index & 1) | (((block_index >> 2) & 1) << 1);
      py = (block_index >> 1) & 1;
      break;
  }
  u32 group_blocks_x_log2 = GetResolutionScaledGroupBlocksXLog2(pixel_size_log2);
  u32 group_blocks_y_log2 = GetResolutionScaledGroupBlocksYLog2(pixel_size_log2);
  u32 host_x = px * scale_x + sample_x;
  u32 host_y = py * scale_y + sample_y;
  u32 host_group_index =
      (host_x >> group_blocks_x_log2) * scale_y + (host_y >> group_blocks_y_log2);
  u32 group_width_bytes_log2 = group_blocks_x_log2 + pixel_size_log2;
  u32 offset_in_group =
      (host_group_index << (group_width_bytes_log2 + group_blocks_y_log2)) |
      ((host_y & ((u32(1) << group_blocks_y_log2) - 1)) << group_width_bytes_log2) |
      ((host_x & ((u32(1) << group_blocks_x_log2) - 1)) << pixel_size_log2);
  return ((group_index * scale_x * scale_y) << group_size_log2) + offset_in_group;
}

}  // namespace rex::gpu
