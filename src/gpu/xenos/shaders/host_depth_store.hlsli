// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/host_depth_store.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "hlsl_glsl.hlsli"

// XE_SAMPLES is 1, 2 or 4.

// RenderTargetCache::HostDepthStoreConstants.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform HostDepthStoreConstants {
#else
cbuffer HostDepthStoreConstants : register(b0) {
#endif
  uint xe_host_depth_store_rectangle;
  uint xe_host_depth_store_render_target;
};

// Pixel (0, 0) of the render target is at 0 in the buffer. The halves of a tile are not swapped as
// in the EDRAM, as only transfers to depth read it.
XE_DEST_VECTORS(uint4, xe_host_depth_store_dest, 0);
#if XE_SAMPLES > 1
XE_TEXTURE_2DMS(xe_host_depth_store_source, 1, 0);
#else
XE_TEXTURE_2D(xe_host_depth_store_source, 1, 0);
#endif

uint2 XeHostDepthStoreOrigin() {
  uint rectangle = xe_host_depth_store_rectangle;
  return ((uint2(rectangle, rectangle) >> uint2(0u, 10u)) & 1023u) << 3u;
}
uint XeHostDepthStoreWidthDiv8() {
  return ((xe_host_depth_store_rectangle >> 20u) & 1023u) + 1u;
}
uint XeHostDepthStorePitchTiles() { return xe_host_depth_store_render_target & 1023u; }
uint2 XeHostDepthStoreScale() {
  uint render_target = xe_host_depth_store_render_target;
  return (uint2(render_target, render_target) >> uint2(10u, 13u)) & 7u;
}
bool XeHostDepthStoreIs2XSupported() {
  return ((xe_host_depth_store_render_target >> 16u) & 1u) != 0u;
}

// The index in the buffer of 4 samples from a position in samples.
uint XeHostDepthStoreDest(uint2 position, uint2 scale) {
  uint pitch_tiles = XeHostDepthStorePitchTiles();
  uint2 tile_size = uint2(80u, 16u) * scale;
  uint2 tile = position / tile_size;
  uint tile_index = tile.y * pitch_tiles + tile.x;
  position -= tile * tile_size;
  return (tile_index * (tile_size.x * tile_size.y) + (position.y * tile_size.x + position.x)) >> 2u;
}

float XeHostDepth(int2 pixel, int x, int sample_index) {
#if XE_SAMPLES > 1
  return XE_FETCH_2DMS(xe_host_depth_store_source, pixel + int2(x, 0), sample_index).r;
#else
  return XE_FETCH_2D(xe_host_depth_store_source, pixel + int2(x, 0)).r;
#endif
}

#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
void main() {
  uint2 thread = gl_GlobalInvocationID.xy;
#else
[numthreads(8, 8, 1)] void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 thread = xe_thread_id.xy;
#endif
  // A thread stores 8 samples of a row. The rectangle has a height of whole groups.
  uint2 scale = XeHostDepthStoreScale();
  XE_BRANCH if ((thread.x >> (XE_SAMPLES >> 2u)) >= XeHostDepthStoreWidthDiv8() * scale.x) {
    return;
  }
  uint2 origin = XeHostDepthStoreOrigin() * scale;
#if XE_SAMPLES == 4
  int2 source = int2(origin + uint2(thread.x << 2u, thread.y >> 1u));
  uint dest = XeHostDepthStoreDest((uint2(source) << 1u) | (thread & 1u), scale);
  // Bit 0 of the sample is the column and bit 1 the row.
  int left = int((thread.y & 1u) << 1u);
  int right = left + 1;
  XE_AT(xe_host_depth_store_dest, dest) =
      asuint(float4(XeHostDepth(source, 0, left), XeHostDepth(source, 0, right),
                    XeHostDepth(source, 1, left), XeHostDepth(source, 1, right)));
  XE_AT(xe_host_depth_store_dest, dest + 1u) =
      asuint(float4(XeHostDepth(source, 2, left), XeHostDepth(source, 2, right),
                    XeHostDepth(source, 3, left), XeHostDepth(source, 3, right)));
#else
#if XE_SAMPLES == 2
  int2 source = int2(origin + uint2(thread.x << 3u, thread.y >> 1u));
  uint row = thread.y & 1u;
  uint dest = XeHostDepthStoreDest((uint2(source) << uint2(0u, 1u)) + uint2(0u, row), scale);
  // The top is sample 1 of 2 or sample 0 of 4 on the host, and the bottom 0 of 2 or 3 of 4.
  int index = XeHostDepthStoreIs2XSupported() ? (row != 0u ? 0 : 1) : (row != 0u ? 3 : 0);
#else
  int2 source = int2(origin + (thread << uint2(3u, 0u)));
  uint dest = XeHostDepthStoreDest(uint2(source), scale);
  int index = 0;
#endif
  XE_AT(xe_host_depth_store_dest, dest) =
      asuint(float4(XeHostDepth(source, 0, index), XeHostDepth(source, 1, index),
                    XeHostDepth(source, 2, index), XeHostDepth(source, 3, index)));
  XE_AT(xe_host_depth_store_dest, dest + 1u) =
      asuint(float4(XeHostDepth(source, 4, index), XeHostDepth(source, 5, index),
                    XeHostDepth(source, 6, index), XeHostDepth(source, 7, index)));
#endif
}
