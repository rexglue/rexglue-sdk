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

XE_RESOLVE_DEST_VECTORS(uint4, xe_resolve_dest, 1);

uint2 XePackUNorm16161616(float4 color) {
  uint4 n = XeToUNorm(color, float4(65535.0, 65535.0, 65535.0, 65535.0));
  return n.xz | (n.yw << 16u);
}
uint2 XePackFloat16161616(float4 color) {
  return uint2(XeFloat2ToHalf(color.xy), XeFloat2ToHalf(color.zw));
}

// A thread copies 4 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 2u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  XeResolveColors colors = XeResolveLoadColors(
      XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, XeResolveIs64BPP()));
  uint4 pixels_01;
  uint4 pixels_23;
  switch (XeResolveDestFormat()) {
    case kXenosColorFormat_16_16_16_16:
      pixels_01 = uint4(XePackUNorm16161616(colors.pixel_0), XePackUNorm16161616(colors.pixel_1));
      pixels_23 = uint4(XePackUNorm16161616(colors.pixel_2), XePackUNorm16161616(colors.pixel_3));
      break;
    case kXenosColorFormat_16_16_16_16_FLOAT:
      pixels_01 = uint4(XePackFloat16161616(colors.pixel_0), XePackFloat16161616(colors.pixel_1));
      pixels_23 = uint4(XePackFloat16161616(colors.pixel_2), XePackFloat16161616(colors.pixel_3));
      break;
    default:
      // 32_32_FLOAT.
      pixels_01 = asuint(float4(colors.pixel_0.xy, colors.pixel_1.xy));
      pixels_23 = asuint(float4(colors.pixel_2.xy, colors.pixel_3.xy));
      break;
  }
  XeResolveFillHalfPixel64(pixels_01, pixels_23, pixel.x);
  uint endian = XeResolveDestEndian();
  uint dest = XeResolveDestPixelAddress(pixel, 3u) >> 4u;
  XE_RESOLVE_AT(xe_resolve_dest, dest) = XeEndianSwap64(pixels_01, endian);
  dest += XeResolveDestNextRun(pixel.x, 3u) >> 4u;
  XE_RESOLVE_AT(xe_resolve_dest, dest) = XeEndianSwap64(pixels_23, endian);
}
