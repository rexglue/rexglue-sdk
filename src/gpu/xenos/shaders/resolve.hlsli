/**
 * @file        gpu/xenos/shaders/resolve.hlsli
 * @brief       Constants, EDRAM addresses and destination addresses of the resolve copy shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "hlsl_glsl.hlsli"

// Whether EDRAM has a draw resolution scale, 0 or 1 like that of the destination.
#ifndef XE_RESOLVE_EDRAM_SCALED
#define XE_RESOLVE_EDRAM_SCALED XE_RESOLVE_SCALED
#endif

// draw_state::ResolveCopyShaderConstants, without dest_base when XE_RESOLVE_SCALED is 1.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform ResolveConstants {
#else
cbuffer ResolveConstants : register(b0) {
#endif
  uint xe_resolve_edram_info;
  uint xe_resolve_coordinate_info;
  uint xe_resolve_dest_info;
  uint xe_resolve_dest_coordinate_info;
#if !XE_RESOLVE_SCALED
  uint xe_resolve_dest_base;
#endif
#ifdef XE_RESOLVE_COMPARE
  uint xe_resolve_compare_functions;
  uint xe_resolve_compare_references;
  uint xe_resolve_compare_mask;
#endif
};

XE_SOURCE_BUFFER(xe_resolve_edram, 0, 0);
XE_DEST_BUFFER(xe_resolve_dest, 1, 0);

#define XE_EDRAM_TILE_COUNT 2048u

// draw_state::ResolveEDRAMLayout.
uint XeEdramPitchTiles() { return xe_resolve_edram_info & 1023u; }
uint XeEdramMsaaSamples() { return (xe_resolve_edram_info >> 10u) & 3u; }
bool XeEdramIsDepth() { return (xe_resolve_edram_info & (1u << 12u)) != 0u; }
uint XeEdramBaseTiles() { return (xe_resolve_edram_info >> 13u) & 2047u; }
uint XeEdramFormat() { return (xe_resolve_edram_info >> 24u) & 15u; }
uint XeEdramFormatIs64bpp() { return (xe_resolve_edram_info >> 28u) & 1u; }
bool XeEdramDecodePwlGamma() { return (xe_resolve_edram_info & (1u << 30u)) != 0u; }
bool XeEdramFixed16S5_10() { return (xe_resolve_edram_info & (1u << 31u)) != 0u; }

// draw_state::ResolveCoordinates.
uint2 XeResolveScale() {
#if XE_RESOLVE_EDRAM_SCALED
  return uint2(xe_resolve_coordinate_info >> 16u, xe_resolve_coordinate_info >> 19u) & 7u;
#else
  return uint2(1u, 1u);
#endif
}
uint2 XeResolveEdramOffset() {
  return uint2(xe_resolve_coordinate_info & 15u, (xe_resolve_coordinate_info >> 4u) & 1u)
         << 3u;
}
// Averages 8_8_8_8 and 2_10_10_10 as 10-bit integers.
bool XeResolveAverageIntegers() { return (xe_resolve_coordinate_info & (1u << 22u)) != 0u; }
// The width in host pixels.
uint XeResolveWidth() {
  return (((xe_resolve_coordinate_info >> 5u) & 2047u) << 3u) * XeResolveScale().x;
}
// The rows and columns before this pixel repeat it, as a half-pixel offset left them uncovered.
uint2 XeResolveFirstCoveredPixel() {
#if XE_RESOLVE_SCALED
  if ((xe_resolve_edram_info & (1u << 29u)) != 0u) {
    return XeResolveScale() >> 1u;
  }
#endif
  return uint2(0u, 0u);
}

// xenos::reg::RB_COPY_DEST_INFO.
uint XeResolveEndian() { return xe_resolve_dest_info & 7u; }
bool XeResolveDestIsArray() { return (xe_resolve_dest_info & 8u) != 0u; }
uint XeResolveDestLayer() { return (xe_resolve_dest_info >> 4u) & 7u; }
uint XeResolveDestFormat() { return (xe_resolve_dest_info >> 7u) & 63u; }
uint XeResolveDestNumber() { return (xe_resolve_dest_info >> 13u) & 7u; }
float XeResolveExpBiasFactor() {
  // A signed 6-bit exponent.
  uint exp_bias = ((xe_resolve_dest_info >> 16u) & 63u) ^ 32u;
  return asfloat((exp_bias + (127u - 32u)) << 23u);
}
bool XeResolveDestSwap() { return (xe_resolve_dest_info & (1u << 24u)) != 0u; }

// draw_state::ResolveCopyDestCoordinates.
uint XeResolveDestPitchDiv32() { return xe_resolve_dest_coordinate_info & 1023u; }
uint XeResolveDestHeightDiv32() { return (xe_resolve_dest_coordinate_info >> 10u) & 1023u; }
uint2 XeResolveDestOffset() {
  return (uint2(xe_resolve_dest_coordinate_info >> 20u, xe_resolve_dest_coordinate_info >> 24u) &
          15u)
         << 3u;
}
// xenos::CopySampleSelect.
uint XeResolveSampleSelect() { return (xe_resolve_dest_coordinate_info >> 28u) & 7u; }

// The first sample that a xenos::CopySampleSelect takes.
uint XeResolveFirstSample() {
  uint sample_select = XeResolveSampleSelect();
  return sample_select <= 3u ? sample_select : (sample_select == 5u ? 2u : 0u);
}

// The dwords from a pixel to the next one along X in EDRAM.
uint XeEdramPixelStrideDwords() {
  return 1u << (XeEdramFormatIs64bpp() + (XeEdramMsaaSamples() >= 2u ? 1u : 0u));
}

// The dword in EDRAM of a sample of a host pixel relative to the resolved area.
uint XeEdramSampleDword(uint2 pixel, uint sample_index) {
  uint is_64bpp = XeEdramFormatIs64bpp();
  uint2 scale = XeResolveScale();
  uint msaa_samples = XeEdramMsaaSamples();
  uint2 position = pixel + XeResolveEdramOffset() * scale;
  position.x = (position.x << (msaa_samples >= 2u ? 1u : 0u)) + (sample_index >> 1u);
  position.y = (position.y << (msaa_samples >= 1u ? 1u : 0u)) + (sample_index & 1u);
  uint2 tile_size = uint2(80u >> is_64bpp, 16u) * scale;
  uint2 tile = position / tile_size;
  uint2 in_tile = position - tile * tile_size;
  if (XeEdramIsDepth()) {
    // The halves of depth tiles are swapped.
    uint half_width = tile_size.x >> 1u;
    in_tile.x = in_tile.x >= half_width ? in_tile.x - half_width : in_tile.x + half_width;
  }
  uint tile_dwords = 80u * 16u * scale.x * scale.y;
  uint tile_index = XeEdramBaseTiles() + tile.y * XeEdramPitchTiles() + tile.x;
  return (tile_index * tile_dwords + ((in_tile.y * tile_size.x + in_tile.x) << is_64bpp)) %
         (XE_EDRAM_TILE_COUNT * tile_dwords);
}

uint XeResolveDestTiledOffset(uint2 position, uint bytes_per_pixel_log2) {
  uint offset;
  XE_BRANCH if (XeResolveDestIsArray()) {
    offset = XeTiledOffset3D(uint3(position, XeResolveDestLayer()), XeResolveDestPitchDiv32(),
                             XeResolveDestHeightDiv32(), bytes_per_pixel_log2);
  } else {
    offset = XeTiledOffset2D(position, XeResolveDestPitchDiv32(), bytes_per_pixel_log2);
  }
  return offset;
}

// The dword in the destination of a host pixel relative to the resolved area. The pixels of a run
// of 1 << run_pixels_log2 along X are next to each other. Scaled, each guest run becomes
// scale.x * scale.y host runs that go down first.
uint XeResolveDestDword(uint2 pixel, uint bytes_per_pixel_log2, uint run_pixels_log2) {
#if XE_RESOLVE_SCALED
  uint2 scale = XeResolveScale();
  uint2 position = pixel + XeResolveDestOffset() * scale;
  uint2 host_run = uint2(position.x >> run_pixels_log2, position.y);
  uint2 guest_run = host_run / scale;
  uint2 in_guest_run = host_run - guest_run * scale;
  uint address = XeResolveDestTiledOffset(uint2(guest_run.x << run_pixels_log2, guest_run.y),
                                          bytes_per_pixel_log2) *
                     (scale.x * scale.y) +
                 ((in_guest_run.x * scale.y + in_guest_run.y)
                  << (run_pixels_log2 + bytes_per_pixel_log2)) +
                 ((position.x & ((1u << run_pixels_log2) - 1u)) << bytes_per_pixel_log2);
#else
  uint address =
      xe_resolve_dest_base +
      XeResolveDestTiledOffset(pixel + XeResolveDestOffset(), bytes_per_pixel_log2);
#endif
  return address >> 2u;
}

// The dwords from a run that starts 8 pixels of a guest row, or half of them for 64 bits per pixel,
// to the next one.
uint XeResolveNextRunDwords(uint2 pixel, uint run_pixels_log2) {
#if XE_RESOLVE_SCALED
  uint2 scale = XeResolveScale();
  // The destination offset is a multiple of 2 guest runs.
  uint in_guest_run = (pixel.x >> run_pixels_log2) % scale.x;
  return in_guest_run + 1u == scale.x
             ? (8u * scale.x - in_guest_run * 4u) * scale.y
             : 4u * scale.y;
#else
  return 8u;
#endif
}
