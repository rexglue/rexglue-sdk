// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "hlsl_glsl.hlsli"

// XE_RESOLVE_SCALED is 1 with resolution scaling, XE_RESOLVE_CLEAR is 1 in the clears.

// ResolveCopyShaderConstants and ResolveClearShaderConstants in draw_state.h.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform ResolveConstants {
#else
cbuffer ResolveConstants : register(b0) {
#endif
#if XE_RESOLVE_CLEAR
  uint2 xe_resolve_clear_value;
#endif
  uint xe_resolve_edram_info;
  uint xe_resolve_coordinate_info;
#if !XE_RESOLVE_CLEAR
  uint xe_resolve_dest_info;
  uint xe_resolve_dest_coordinate_info;
#if !XE_RESOLVE_SCALED
  uint xe_resolve_dest_base;
#endif
#endif
};

#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
#define XE_RESOLVE_MAIN void main()
#define XE_RESOLVE_THREAD gl_GlobalInvocationID
#else
#define XE_RESOLVE_MAIN [numthreads(8, 8, 1)] void main(uint3 xe_thread_id : SV_DispatchThreadID)
#define XE_RESOLVE_THREAD xe_thread_id
#endif

// xenos::MSAASamples.
#define kXenosMSAASamples_1X 0u
#define kXenosMSAASamples_4X 2u

// xenos::ColorRenderTargetFormat.
#define kXenosColorRenderTargetFormat_8_8_8_8 0u
#define kXenosColorRenderTargetFormat_8_8_8_8_GAMMA 1u
#define kXenosColorRenderTargetFormat_2_10_10_10 2u
#define kXenosColorRenderTargetFormat_2_10_10_10_FLOAT 3u
#define kXenosColorRenderTargetFormat_16_16 4u
#define kXenosColorRenderTargetFormat_16_16_16_16 5u
#define kXenosColorRenderTargetFormat_16_16_FLOAT 6u
#define kXenosColorRenderTargetFormat_16_16_16_16_FLOAT 7u
#define kXenosColorRenderTargetFormat_2_10_10_10_AS_10_10_10_10 10u
#define kXenosColorRenderTargetFormat_2_10_10_10_FLOAT_AS_16_16_16_16 12u

// xenos::CopySampleSelect.
#define kXenosCopySampleSelect_2 2u
#define kXenosCopySampleSelect_3 3u
#define kXenosCopySampleSelect_01 4u
#define kXenosCopySampleSelect_23 5u
#define kXenosCopySampleSelect_0123 6u

uint XeResolveEDRAMPitchTiles() { return xe_resolve_edram_info & 1023u; }
uint XeResolveMSAASamples() { return (xe_resolve_edram_info >> 10u) & 3u; }
bool XeResolveIsDepth() { return (xe_resolve_edram_info & (1u << 12u)) != 0u; }
uint XeResolveEDRAMBaseTiles() { return (xe_resolve_edram_info >> 13u) & 2047u; }
uint XeResolveEDRAMFormat() { return (xe_resolve_edram_info >> 24u) & 15u; }
uint XeResolveIs64BPP() { return (xe_resolve_edram_info >> 28u) & 1u; }

uint2 XeResolveScale() {
#if XE_RESOLVE_SCALED
  return uint2(xe_resolve_coordinate_info >> 16u, xe_resolve_coordinate_info >> 19u) & 7u;
#else
  return uint2(1u, 1u);
#endif
}

// The columns and rows at the left and at the top that take the pixel after them.
uint2 XeResolveHalfPixelFill() {
#if XE_RESOLVE_SCALED
  if ((xe_resolve_edram_info & (1u << 29u)) != 0u) {
    return XeResolveScale() >> 1u;
  }
#endif
  return uint2(0u, 0u);
}

uint2 XeResolveEDRAMOffset() {
  return (uint2(xe_resolve_coordinate_info & 15u, (xe_resolve_coordinate_info >> 4u) & 1u) << 3u) *
         XeResolveScale();
}
uint XeResolveWidthDiv8() {
  return ((xe_resolve_coordinate_info >> 5u) & 2047u) * XeResolveScale().x;
}

// Samples of a pixel along X and Y, 2 along Y with 2x MSAA and along both with 4x.
uint2 XeSamplesLog2(uint msaa_samples) {
  return uint2(msaa_samples >> 1u, min(msaa_samples, 1u));
}

// The dword of a sample in the EDRAM. 64bpp targets have 40x16 samples per tile.
uint XeEDRAMOffset(uint2 pixel, uint msaa_samples, bool is_depth, uint is_64bpp,
                   uint sample_index) {
  uint2 scale = XeResolveScale();
  uint2 position = (pixel << XeSamplesLog2(msaa_samples)) +
                   uint2(sample_index >> 1u, sample_index & 1u);
  uint2 tile_dwords = uint2(80u, 16u) * scale;
  uint2 tile_samples = uint2(tile_dwords.x >> is_64bpp, tile_dwords.y);
  uint2 tile = position / tile_samples;
  position -= tile * tile_samples;
  if (is_depth) {
    // The halves of a depth tile are swapped.
    uint half_tile = tile_samples.x >> 1u;
    position.x = position.x >= half_tile ? position.x - half_tile : position.x + half_tile;
  }
  uint tile_index = XeResolveEDRAMBaseTiles() + tile.y * XeResolveEDRAMPitchTiles() + tile.x;
  uint tile_size = tile_dwords.x * tile_dwords.y;
  return (tile_index * tile_size + ((position.y * tile_samples.x + position.x) << is_64bpp)) %
         (tile_size * 2048u);
}

#if !XE_RESOLVE_CLEAR

uint XeResolveDestEndian() { return xe_resolve_dest_info & 7u; }
bool XeResolveDestSwap() { return (xe_resolve_dest_info & (1u << 24u)) != 0u; }
uint XeResolveSampleSelect() { return (xe_resolve_dest_coordinate_info >> 28u) & 7u; }
bool XeResolveIsConvert() { return (xe_resolve_dest_coordinate_info & (1u << 31u)) != 0u; }

// The first sample of a pixel that is read.
uint XeResolveFirstSample() {
  uint sample_select = XeResolveSampleSelect();
  if (sample_select <= kXenosCopySampleSelect_3) {
    return sample_select;
  }
  return sample_select == kXenosCopySampleSelect_23 ? 2u : 0u;
}

// The dword of the first sample of a pixel in the EDRAM.
uint XeResolveSourceDword(uint2 pixel, uint msaa_samples, bool is_depth, uint is_64bpp) {
  return XeEDRAMOffset(
      uint2(pixel.x, max(pixel.y, XeResolveHalfPixelFill().y)) + XeResolveEDRAMOffset(),
      msaa_samples, is_depth, is_64bpp, XeResolveFirstSample());
}

// The byte of a pixel in the destination. Scaled, each run of pixels next to each other in guest
// memory becomes scale.x * scale.y host runs that go down first.
uint XeResolveDestPixelAddress(uint2 pixel, uint bytes_per_pixel_log2) {
  uint2 scale = XeResolveScale();
  uint2 offset = uint2(xe_resolve_dest_coordinate_info >> 20u,
                       xe_resolve_dest_coordinate_info >> 24u) & 15u;
  uint2 position = pixel + (offset << 3u) * scale;
#if XE_RESOLVE_SCALED
  uint run_log2 = min(4u - bytes_per_pixel_log2, 3u);
  uint2 host_run = uint2(position.x >> run_log2, position.y);
  uint2 guest_run = host_run / scale;
  uint2 in_guest_run = host_run - guest_run * scale;
  uint in_run = position.x & ((1u << run_log2) - 1u);
  position = uint2(guest_run.x << run_log2, guest_run.y);
#endif
  uint pitch_div_32 = xe_resolve_dest_coordinate_info & 1023u;
  uint address;
  XE_BRANCH if ((xe_resolve_dest_info & (1u << 3u)) != 0u) {
    address = XeTiledOffset3D(uint3(position, (xe_resolve_dest_info >> 4u) & 7u), pitch_div_32,
                              (xe_resolve_dest_coordinate_info >> 10u) & 1023u,
                              bytes_per_pixel_log2);
  } else {
    address = XeTiledOffset2D(position, pitch_div_32, bytes_per_pixel_log2);
  }
#if XE_RESOLVE_SCALED
  return address * (scale.x * scale.y) +
         ((((in_guest_run.x * scale.y + in_guest_run.y) << run_log2) + in_run)
          << bytes_per_pixel_log2);
#else
  return address + xe_resolve_dest_base;
#endif
}

// The bytes from an even run of pixels to the odd one after it.
uint XeResolveDestNextRun(uint pixel_x, uint bytes_per_pixel_log2) {
  return XeTiledNextRun(pixel_x, bytes_per_pixel_log2, XeResolveScale());
}

// Stretches the pixel after the columns to fill over the first pixels.
void XeResolveFillHalfPixel(inout uint4 pixels, uint pixel_x) {
#if XE_RESOLVE_SCALED
  uint fill = XeResolveHalfPixelFill().x;
  XE_BRANCH if (pixel_x == 0u && fill != 0u) {
    if (fill >= 2u) {
      if (fill >= 3u) {
        pixels.z = pixels.w;
      }
      pixels.y = pixels.z;
    }
    pixels.x = pixels.y;
  }
#endif
}
void XeResolveFillHalfPixel64(inout uint4 pixels_01, inout uint4 pixels_23, uint pixel_x) {
#if XE_RESOLVE_SCALED
  uint fill = XeResolveHalfPixelFill().x;
  XE_BRANCH if (pixel_x == 0u && fill != 0u) {
    if (fill >= 2u) {
      if (fill >= 3u) {
        pixels_23.xy = pixels_23.zw;
      }
      pixels_01.zw = pixels_23.xy;
    }
    pixels_01.xy = pixels_01.zw;
  }
#endif
}

#endif
