/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Builds as HLSL and as GLSL
 */

#define XE_RESOLVE_PIXELS 4
#include "resolve_full.hlsli"

XE_RESOLVE_DEST_VECTORS(uint2, xe_resolve_dest, 1);

uint XePackUNorm5551(float4 color) {
  uint4 n = XeToUNorm(color, float4(31.0, 31.0, 31.0, 1.0));
  return n.x | (n.y << 5u) | (n.z << 10u) | (n.w << 15u);
}
uint XePackUNorm565(float4 color) {
  uint4 n = XeToUNorm(color, float4(31.0, 63.0, 31.0, 0.0));
  return n.x | (n.y << 5u) | (n.z << 11u);
}
uint XePackUNorm556(float4 color) {
  uint4 n = XeToUNorm(color, float4(31.0, 31.0, 63.0, 0.0));
  return n.x | (n.y << 5u) | (n.z << 10u);
}
uint XePackUNorm88(float4 color) {
  uint4 n = XeToUNorm(color, float4(255.0, 255.0, 0.0, 0.0));
  return n.x | (n.y << 8u);
}
uint XePackUNorm4444(float4 color) {
  uint4 n = XeToUNorm(color, float4(15.0, 15.0, 15.0, 15.0));
  return n.x | (n.y << 4u) | (n.z << 8u) | (n.w << 12u);
}
uint XePackUNorm16(float4 color) {
  return XeToUNorm(color, float4(65535.0, 0.0, 0.0, 0.0)).x;
}

#define XE_RESOLVE_PACK(function) \
  uint4(function(colors.pixel_0), function(colors.pixel_1), function(colors.pixel_2), \
        function(colors.pixel_3))

// A thread copies 4 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 2u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  XeResolveColors colors = XeResolveLoadColors(
      XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, XeResolveIs64BPP()));
  uint4 pixels;
  switch (XeResolveDestFormat()) {
    case kXenosColorFormat_1_5_5_5:
      pixels = XE_RESOLVE_PACK(XePackUNorm5551);
      break;
    case kXenosColorFormat_5_6_5:
      pixels = XE_RESOLVE_PACK(XePackUNorm565);
      break;
    case kXenosColorFormat_6_5_5:
      pixels = XE_RESOLVE_PACK(XePackUNorm556);
      break;
    case kXenosColorFormat_8_8:
      pixels = XE_RESOLVE_PACK(XePackUNorm88);
      break;
    case kXenosColorFormat_4_4_4_4:
      pixels = XE_RESOLVE_PACK(XePackUNorm4444);
      break;
    case kXenosColorFormat_16:
      pixels = XE_RESOLVE_PACK(XePackUNorm16);
      break;
    default: {
      // 16_FLOAT.
      uint2 halves = uint2(XeFloat2ToHalf(float2(colors.pixel_0.x, colors.pixel_1.x)),
                           XeFloat2ToHalf(float2(colors.pixel_2.x, colors.pixel_3.x)));
      pixels = uint4(halves.x & 0xFFFFu, halves.x >> 16u, halves.y & 0xFFFFu, halves.y >> 16u);
      break;
    }
  }
  XeResolveFillHalfPixel(pixels, pixel.x);
  uint2 result = pixels.xz | (pixels.yw << 16u);
  if (XeResolveDestEndian() == 1u) {
    result = ((result & 0x00FF00FFu) << 8u) | ((result & 0xFF00FF00u) >> 8u);
  }
  XE_RESOLVE_AT(xe_resolve_dest, XeResolveDestPixelAddress(pixel, 1u) >> 3u) = result;
}
