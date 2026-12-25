// From Xenia, https://github.com/has207/xenia-edge
// src/xenia/gpu/shaders/resolve_downscale.cs.slang
// Copyright 2025 Ben Vanik, BSD license in LICENSE
// Modified by Rien Gupta, 2026

// Compute shader to downscale scaled resolve buffer data back to 1x resolution.
// Operates on 32x32 tiled data format used by Xbox 360.
// Each thread handles one output pixel (one 32x32 tile = 1024 threads).
//
// By default, picks the top-left pixel of each scale_x * scale_y block.
// When xe_downscale_half_pixel_offset is set, samples from (scale/2, scale/2)
// within each block to compensate for the half-pixel offset becoming a
// full-pixel offset at higher resolutions.
//
// The scaled data is not a flat scale_x * scale_y expansion of each texel. Each
// guest run of pixels along X (8 bytes for 8bpp, 16 otherwise) becomes
// scale_x * scale_y host runs, column-major, as the scaled resolve copies write
// it. GetResolveDownscaleSourceOffset in pipeline/texture/resolve_downscale.h is
// the same calculation.

#include "hlsl_glsl.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform ResolveDownscaleConstants {
#else
cbuffer XeResolveDownscaleConstants : register(b0) {
#endif
  uint xe_downscale_scale_x;         // 1 to kMaxDrawResolutionScaleAlongAxis
  uint xe_downscale_scale_y;         // 1 to kMaxDrawResolutionScaleAlongAxis
  uint xe_downscale_pixel_size_log2; // 0=8bit, 1=16bit, 2=32bit, 3=64bit
  uint xe_downscale_tile_count;      // Number of 32x32 tiles to process
#ifdef XESL_LANGUAGE_GLSL
  uint xe_downscale_source_offset_bytes;  // Direct3D 12 offsets the source view instead
#endif
  // When non-zero, apply half-pixel offset correction by sampling from
  // (scale/2, scale/2) within each scaled block instead of (0, 0).
  // This compensates for the D3D9-style half-pixel offset used by Xbox 360
  // games, which at Nx resolution scaling shifts rendered content by
  // (N/2, N/2) host pixels.
  uint xe_downscale_half_pixel_offset;
};

XE_SOURCE_BUFFER(xe_resolve_source, 0, 0);
XE_DEST_BUFFER(xe_resolve_dest, 0, 1);

// Groupshared memory for coalescing sub-32-bit writes
// Max tile size at 1x is 32*32*8 bytes = 8KB for 64-bit pixels
// We only need this for 8-bit and 16-bit where we coalesce to 32-bit stores
#ifdef XESL_LANGUAGE_GLSL
shared uint gs_tile_data[32 * 32];
#define XE_GROUP_BARRIER barrier()
#define XE_ATOMIC_OR(dest, value) atomicOr(dest, value)
#else
groupshared uint gs_tile_data[32 * 32];
#define XE_GROUP_BARRIER GroupMemoryBarrierWithGroupSync()
#define XE_ATOMIC_OR(dest, value) InterlockedOr(dest, value)
#endif

// Offset in the scaled data of a tile of the kept sample of the 1x block at
// tile-relative byte tile_rel_bytes.
uint XeDownscaleSourceOffset(uint tile_rel_bytes, uint pixel_size_log2,
                             uint scale_x, uint scale_y, uint sample_x,
                             uint sample_y) {
  uint run_pixels_log2 = min(3u, 4u - pixel_size_log2);
  uint run_bytes_log2 = run_pixels_log2 + pixel_size_log2;
  uint run_offset = tile_rel_bytes & ~((1u << run_bytes_log2) - 1u);
  uint host_x =
      ((tile_rel_bytes - run_offset) >> pixel_size_log2) * scale_x + sample_x;
  uint host_run = (host_x >> run_pixels_log2) * scale_y + sample_y;
  return run_offset * scale_x * scale_y +
         (((host_run << run_pixels_log2) |
           (host_x & ((1u << run_pixels_log2) - 1u)))
          << pixel_size_log2);
}

// Thread group processes one 32x32 tile worth of output
#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 32, local_size_y = 32, local_size_z = 1) in;
void main() {
  uint tile_index = gl_WorkGroupID.x;
  uint row = gl_LocalInvocationID.y;
  uint column = gl_LocalInvocationID.x;
#else
[numthreads(32, 32, 1)]
void main(uint3 xe_group_id : SV_GroupID, uint3 xe_thread_id_in_group : SV_GroupThreadID) {
  uint tile_index = xe_group_id.x;
  uint row = xe_thread_id_in_group.y;
  uint column = xe_thread_id_in_group.x;
#endif

  // Early out if beyond tile count
  XE_BRANCH if (tile_index >= xe_downscale_tile_count) {
    return;
  }

  uint pixel_index = row * 32u + column;  // 0-1023

  uint pixel_size = 1u << xe_downscale_pixel_size_log2;
  uint tile_size_1x = 32u * 32u * pixel_size;
  uint scale_xy = xe_downscale_scale_x * xe_downscale_scale_y;
  uint tile_size_scaled = tile_size_1x * scale_xy;

  // Sample to keep in each scaled block: (0, 0), or (scale/2, scale/2) to
  // compensate for the D3D9-style half-pixel offset shifting content by
  // (N/2, N/2) pixels at Nx resolution.
  uint sample_x = 0u;
  uint sample_y = 0u;
  XE_BRANCH if (xe_downscale_half_pixel_offset != 0u && scale_xy > 1u) {
    sample_x = xe_downscale_scale_x >> 1u;
    sample_y = xe_downscale_scale_y >> 1u;
  }

  uint src_offset =
      tile_index * tile_size_scaled +
      XeDownscaleSourceOffset(pixel_index * pixel_size,
                              xe_downscale_pixel_size_log2,
                              xe_downscale_scale_x, xe_downscale_scale_y,
                              sample_x, sample_y);
#ifdef XESL_LANGUAGE_GLSL
  src_offset += xe_downscale_source_offset_bytes;
#endif

  // Destination offset in 1x buffer
  uint dst_offset = tile_index * tile_size_1x +
                    pixel_index * pixel_size;

  // Copy pixel based on size
  XE_BRANCH switch (xe_downscale_pixel_size_log2) {
    case 0u: {  // 8-bit - use groupshared to coalesce 4 bytes into 32-bit writes
      // Load the byte value
      uint byte_val = (XE_LOAD(xe_resolve_source, src_offset >> 2u) >>
                       ((src_offset & 3u) * 8u)) & 0xFFu;

      // Each group of 4 threads packs into one uint
      uint pack_index = pixel_index >> 2u;   // Which uint (0-255)
      uint byte_pos = pixel_index & 3u;     // Which byte in uint (0-3)

      // Pack byte into shared memory uint using atomics within group
      uint contribution = byte_val << (byte_pos * 8u);
      if (byte_pos == 0u) {
        gs_tile_data[pack_index] = contribution;
      }
      XE_GROUP_BARRIER;
      if (byte_pos != 0u) {
        XE_ATOMIC_OR(gs_tile_data[pack_index], contribution);
      }
      XE_GROUP_BARRIER;

      // First thread of each 4 writes the packed uint
      if (byte_pos == 0u) {
        XE_STORE(xe_resolve_dest, tile_index * (32u * 32u / 4u) + pack_index,
                 gs_tile_data[pack_index]);
      }
      break;
    }
    case 1u: {  // 16-bit - use groupshared to coalesce 2 shorts into 32-bit writes
      // Load the short value
      uint short_val = (XE_LOAD(xe_resolve_source, src_offset >> 2u) >>
                        ((src_offset & 2u) * 8u)) & 0xFFFFu;

      // Each group of 2 threads packs into one uint
      uint pack_index = pixel_index >> 1u;   // Which uint (0-511)
      uint short_pos = pixel_index & 1u;    // Which short in uint (0-1)

      // Pack short into shared memory
      uint contribution = short_val << (short_pos * 16u);
      if (short_pos == 0u) {
        gs_tile_data[pack_index] = contribution;
      }
      XE_GROUP_BARRIER;
      if (short_pos != 0u) {
        XE_ATOMIC_OR(gs_tile_data[pack_index], contribution);
      }
      XE_GROUP_BARRIER;

      // First thread of each 2 writes the packed uint
      if (short_pos == 0u) {
        XE_STORE(xe_resolve_dest, tile_index * (32u * 32u * 2u / 4u) + pack_index,
                 gs_tile_data[pack_index]);
      }
      break;
    }
    case 2u: {  // 32-bit - direct copy
      XE_STORE(xe_resolve_dest, dst_offset >> 2u, XE_LOAD(xe_resolve_source, src_offset >> 2u));
      break;
    }
    case 3u: {  // 64-bit - direct copy
      XE_STORE2(xe_resolve_dest, dst_offset >> 2u, XE_LOAD2(xe_resolve_source, src_offset >> 2u));
      break;
    }
  }
}
