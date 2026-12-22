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

struct XeResolveReds {
  float4 pixels_0123;
  float4 pixels_4567;
};

// The red components of 8 pixels, which are in the low bits. They are blue ones with the swap.
XeResolveReds XeResolveLoadReds(uint source) {
  uint stride = XeResolvePixelStride();
  uint4 dwords_0123 = XeResolveLoadDwords(source, stride);
  uint4 dwords_4567 = XeResolveLoadDwords(source + 4u * stride, stride);
  uint swap_shift = XeResolveDestSwap() ? 1u : 0u;
  XeResolveReds reds;
  reds.pixels_0123 = asfloat(dwords_0123);
  reds.pixels_4567 = asfloat(dwords_4567);
  XE_BRANCH if (XeResolveIs64BPP() != 0u) {
    switch (XeResolveEDRAMFormat()) {
      case kXenosColorRenderTargetFormat_16_16_16_16:
        reds.pixels_0123 = XeUnpackFixed16(dwords_0123 << 16u);
        reds.pixels_4567 = XeUnpackFixed16(dwords_4567 << 16u);
        break;
      case kXenosColorRenderTargetFormat_16_16_16_16_FLOAT:
        reds.pixels_0123 =
            float4(XeHalf2ToFloat(dwords_0123.x).x, XeHalf2ToFloat(dwords_0123.y).x,
                   XeHalf2ToFloat(dwords_0123.z).x, XeHalf2ToFloat(dwords_0123.w).x);
        reds.pixels_4567 =
            float4(XeHalf2ToFloat(dwords_4567.x).x, XeHalf2ToFloat(dwords_4567.y).x,
                   XeHalf2ToFloat(dwords_4567.z).x, XeHalf2ToFloat(dwords_4567.w).x);
        break;
      default:
        break;
    }
  } else {
    switch (XeResolveEDRAMFormat()) {
      case kXenosColorRenderTargetFormat_8_8_8_8:
      case kXenosColorRenderTargetFormat_8_8_8_8_GAMMA:
        reds.pixels_0123 = float4((dwords_0123 >> (swap_shift * 16u)) & 255u) * (1.0 / 255.0);
        reds.pixels_4567 = float4((dwords_4567 >> (swap_shift * 16u)) & 255u) * (1.0 / 255.0);
        break;
      case kXenosColorRenderTargetFormat_2_10_10_10:
      case kXenosColorRenderTargetFormat_2_10_10_10_AS_10_10_10_10:
        reds.pixels_0123 = float4((dwords_0123 >> (swap_shift * 20u)) & 1023u) * (1.0 / 1023.0);
        reds.pixels_4567 = float4((dwords_4567 >> (swap_shift * 20u)) & 1023u) * (1.0 / 1023.0);
        break;
      case kXenosColorRenderTargetFormat_2_10_10_10_FLOAT:
      case kXenosColorRenderTargetFormat_2_10_10_10_FLOAT_AS_16_16_16_16:
        reds.pixels_0123 = XeUnpackFloat10(dwords_0123 >> (swap_shift * 20u));
        reds.pixels_4567 = XeUnpackFloat10(dwords_4567 >> (swap_shift * 20u));
        break;
      case kXenosColorRenderTargetFormat_16_16:
        reds.pixels_0123 = XeUnpackFixed16(dwords_0123 << 16u);
        reds.pixels_4567 = XeUnpackFixed16(dwords_4567 << 16u);
        break;
      case kXenosColorRenderTargetFormat_16_16_FLOAT:
        reds.pixels_0123 =
            float4(XeHalf2ToFloat(dwords_0123.x).x, XeHalf2ToFloat(dwords_0123.y).x,
                   XeHalf2ToFloat(dwords_0123.z).x, XeHalf2ToFloat(dwords_0123.w).x);
        reds.pixels_4567 =
            float4(XeHalf2ToFloat(dwords_4567.x).x, XeHalf2ToFloat(dwords_4567.y).x,
                   XeHalf2ToFloat(dwords_4567.z).x, XeHalf2ToFloat(dwords_4567.w).x);
        break;
      default:
        break;
    }
  }
  return reds;
}
XeResolveReds XeResolveAdd(XeResolveReds a, XeResolveReds b) {
  a.pixels_0123 += b.pixels_0123;
  a.pixels_4567 += b.pixels_4567;
  return a;
}

// A thread copies 8 pixels.
XE_RESOLVE_MAIN {
  XE_BRANCH if (XE_RESOLVE_THREAD.x >= XeResolveWidthDiv8()) {
    return;
  }
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 3u, XE_RESOLVE_THREAD.y);
  uint is_64bpp = XeResolveIs64BPP();
  uint source = XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, is_64bpp);
  if (XeResolveDestSwap()) {
    // Blue is in the high dword of 64 bits.
    source += is_64bpp;
  }
  XeResolveReds reds = XeResolveLoadReds(source);
  float factor = XeResolveExpBiasFactor();
  uint sample_select = XeResolveSampleSelect();
  XE_BRANCH if (sample_select >= kXenosCopySampleSelect_01) {
    factor *= 0.5;
    uint next_row = source + XeResolveSampleRowStride();
    reds = XeResolveAdd(reds, XeResolveLoadReds(next_row));
    XE_BRANCH if (sample_select >= kXenosCopySampleSelect_0123) {
      factor *= 0.5;
      uint sample_stride = XeResolveSampleStride();
      reds = XeResolveAdd(reds, XeResolveLoadReds(source + sample_stride));
      reds = XeResolveAdd(reds, XeResolveLoadReds(next_row + sample_stride));
    }
  }
  uint4 scale = uint4(255u, 255u, 255u, 255u);
  uint4 red_0123 = XeToUNorm(reds.pixels_0123 * factor, float4(scale));
  uint4 red_4567 = XeToUNorm(reds.pixels_4567 * factor, float4(scale));
  XeResolveFillHalfPixel(red_0123, pixel.x);
  XE_RESOLVE_AT(xe_resolve_dest, XeResolveDestPixelAddress(pixel, 0u) >> 3u) =
      uint2(red_0123.x | (red_0123.y << 8u) | (red_0123.z << 16u) | (red_0123.w << 24u),
            red_4567.x | (red_4567.y << 8u) | (red_4567.z << 16u) | (red_4567.w << 24u));
}
