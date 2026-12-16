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

/** 1x bytes in a 32x32 tile, the data a group of the downscale shaders writes. */
constexpr u32 GetResolveDownscaleTileSize(u32 pixel_size_log2) {
  return (u32(32) * u32(32)) << pixel_size_log2;
}

/**
 * Column or row of the sample kept with the center, the first past it. Along an odd scale the
 * middle one is at the center itself, where the interpolation error of the host may have put a
 * position that the game floors into the previous pixel. The shaders compute the same.
 */
constexpr u32 GetResolveDownscaleCenterSample(u32 scale) {
  return std::min((scale + 1) >> 1, scale - 1);
}

/** Downscale shader constants keeping one sample of each pixel of a resolve. */
struct ResolveDownscaleSetup {
  /** 0 to 3, the shaders' pixel size. */
  u32 pixel_size_log2;
  u32 scale_x;
  u32 scale_y;
  /** Added to the offset of the scaled data. */
  u32 source_offset;
  /** The shaders keep the center sample instead of (0, 0) when set. */
  u32 half_pixel_offset;
};

/**
 * Constants keeping the center sample of each pixel when sample_center, otherwise (0, 0). A 16-byte
 * pixel is a run of its own in the scaled layout, so its kept sample is a pair of 8-byte pixels at
 * a scale of 1 x (scale_x * scale_y), at a fixed offset.
 *
 * @param pixel_size_log2 0 to 4 (1 to 16 bytes per pixel).
 */
constexpr ResolveDownscaleSetup GetResolveDownscaleSetup(u32 pixel_size_log2, u32 scale_x,
                                                         u32 scale_y, bool sample_center) {
  if (pixel_size_log2 < 4) {
    return {pixel_size_log2, scale_x, scale_y, 0, u32(sample_center)};
  }
  u32 sample = sample_center ? GetResolveDownscaleCenterSample(scale_x) * scale_y +
                                   GetResolveDownscaleCenterSample(scale_y)
                             : 0;
  return {3, 1, scale_x * scale_y, sample << 4, 0};
}

/** Downscale of a run of whole pages of scaled resolve data. */
struct ResolveDownscaleRunPlan {
  ResolveDownscaleSetup setup;
  /** Tiles written in place from the start of the run. */
  u32 tile_count;
  /** Bytes at the end past the whole tiles, taken from the start of one more tile written apart. */
  u32 remainder;
};

/** @param length_unscaled A multiple of 4 KB. */
constexpr ResolveDownscaleRunPlan GetResolveDownscaleRunPlan(u32 length_unscaled,
                                                             u32 pixel_size_log2, u32 scale_x,
                                                             u32 scale_y, bool sample_center) {
  ResolveDownscaleSetup setup =
      GetResolveDownscaleSetup(pixel_size_log2, scale_x, scale_y, sample_center);
  u32 tile_size = GetResolveDownscaleTileSize(setup.pixel_size_log2);
  return {setup, length_unscaled / tile_size, length_unscaled % tile_size};
}

}  // namespace rex::gpu
