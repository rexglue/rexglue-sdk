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
 * Log2 of the pixels in a run of the resolution-scaled layout: the low X bits of a tiled address,
 * 8 bytes for 8bpp and 16 bytes otherwise.
 */
constexpr u32 GetResolutionScaledRunPixelsLog2(u32 bytes_per_block_log2) {
  return std::min(u32(3), 4 - std::min(bytes_per_block_log2, u32(4)));
}

/**
 * Byte offset, from the scaled data of a 32x32 tile, of the kept sample of the 1x block at
 * tile-relative byte tile_rel_bytes. Each guest run of pixels along X becomes scale_x * scale_y
 * host runs, column-major, as the scaled resolve copies write and the scaled texture loads read
 * (GetDirectResolveScaledDestOffset in pipeline/render_target/direct_resolve.h for 16bpp and up).
 * resolve_downscale.cs.glsl and resolve_downscale.cs.hlsl compute the same.
 *
 * @param pixel_size_log2 0 to 3 (1 to 8 bytes per block).
 * @param sample_x,sample_y Host block kept within each scale_x * scale_y block.
 */
constexpr u32 GetResolveDownscaleSourceOffset(u32 tile_rel_bytes, u32 pixel_size_log2, u32 scale_x,
                                              u32 scale_y, u32 sample_x, u32 sample_y) {
  u32 run_pixels_log2 = GetResolutionScaledRunPixelsLog2(pixel_size_log2);
  u32 run_bytes_log2 = run_pixels_log2 + pixel_size_log2;
  u32 run_offset = tile_rel_bytes & ~((u32(1) << run_bytes_log2) - 1);
  u32 host_x = ((tile_rel_bytes - run_offset) >> pixel_size_log2) * scale_x + sample_x;
  u32 host_run = (host_x >> run_pixels_log2) * scale_y + sample_y;
  return run_offset * scale_x * scale_y +
         (((host_run << run_pixels_log2) | (host_x & ((u32(1) << run_pixels_log2) - 1)))
          << pixel_size_log2);
}

}  // namespace rex::gpu
