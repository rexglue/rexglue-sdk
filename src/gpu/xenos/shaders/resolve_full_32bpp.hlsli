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

uint XePackUNorm1010102(float4 color) {
  uint4 n = XeToUNorm(color, float4(1023.0, 1023.0, 1023.0, 3.0));
  return n.x | (n.y << 10u) | (n.z << 20u) | (n.w << 30u);
}
uint XePackUNorm111110(float4 color) {
  uint4 n = XeToUNorm(color, float4(2047.0, 2047.0, 1023.0, 0.0));
  return n.x | (n.y << 11u) | (n.z << 22u);
}
uint XePackUNorm101111(float4 color) {
  uint4 n = XeToUNorm(color, float4(1023.0, 2047.0, 2047.0, 0.0));
  return n.x | (n.y << 10u) | (n.z << 21u);
}
uint XePackUNorm1616(float4 color) {
  uint4 n = XeToUNorm(color, float4(65535.0, 65535.0, 0.0, 0.0));
  return n.x | (n.y << 16u);
}
uint XePackFloat1616(float4 color) { return XeFloat2ToHalf(color.xy); }

#define XE_RESOLVE_PACK(function) \
  uint4(function(colors.pixel_0), function(colors.pixel_1), function(colors.pixel_2), \
        function(colors.pixel_3))

uint4 XeResolveConvert(uint source) {
  XeResolveColors colors = XeResolveLoadColors(source);
  switch (XeResolveDestFormat()) {
    case kXenosColorFormat_8_8_8_8:
    case kXenosColorFormat_8_8_8_8_A:
    case kXenosColorFormat_8_8_8_8_AS_16_16_16_16:
      return XE_RESOLVE_PACK(XePackUNorm8888);
    case kXenosColorFormat_2_10_10_10:
    case kXenosColorFormat_2_10_10_10_AS_16_16_16_16:
      return XE_RESOLVE_PACK(XePackUNorm1010102);
    case kXenosColorFormat_10_11_11:
    case kXenosColorFormat_10_11_11_AS_16_16_16_16:
      return XE_RESOLVE_PACK(XePackUNorm111110);
    case kXenosColorFormat_11_11_10:
    case kXenosColorFormat_11_11_10_AS_16_16_16_16:
      return XE_RESOLVE_PACK(XePackUNorm101111);
    case kXenosColorFormat_16_16:
      return XE_RESOLVE_PACK(XePackUNorm1616);
    case kXenosColorFormat_16_16_FLOAT:
      return XE_RESOLVE_PACK(XePackFloat1616);
    default:
      // 32_FLOAT.
      return asuint(float4(colors.pixel_0.x, colors.pixel_1.x, colors.pixel_2.x, colors.pixel_3.x));
  }
}

// A thread copies 4 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 2u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  uint source = XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, XeResolveIs64BPP());
  uint4 pixels = XeResolveConvert(source);
  XeResolveFillHalfPixel(pixels, pixel.x);
  XE_RESOLVE_AT(xe_resolve_dest, XeResolveDestPixelAddress(pixel, 2u) >> 4u) =
      XeEndianSwap32(pixels, XeResolveDestEndian());
}
