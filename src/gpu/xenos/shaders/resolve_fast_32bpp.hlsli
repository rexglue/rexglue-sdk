/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Builds as HLSL and as GLSL, 4x MSAA and fewer samples
 */

#include "resolve.hlsli"

XE_RESOLVE_SOURCE_VECTORS(uint4, xe_resolve_edram, 0);
XE_RESOLVE_DEST_VECTORS(uint4, xe_resolve_dest, 1);

uint4 XeResolveSwapRedBlue_8_8_8_8(uint4 pixels) {
  return (pixels & ~0xFF00FFu) | ((pixels & 0xFFu) << 16u) | ((pixels >> 16u) & 0xFFu);
}
uint4 XeResolveSwapRedBlue_2_10_10_10(uint4 pixels) {
  return (pixels & ~0x3FF003FFu) | ((pixels & 0x3FFu) << 20u) | ((pixels >> 20u) & 0x3FFu);
}
uint4 XeResolveSwapRedBlue(uint4 pixels) {
  XE_BRANCH if (XeResolveDestSwap()) {
    switch (XeResolveEDRAMFormat()) {
      case kXenosColorRenderTargetFormat_8_8_8_8:
      case kXenosColorRenderTargetFormat_8_8_8_8_GAMMA:
        pixels = XeResolveSwapRedBlue_8_8_8_8(pixels);
        break;
      case kXenosColorRenderTargetFormat_2_10_10_10:
      case kXenosColorRenderTargetFormat_2_10_10_10_FLOAT:
      case kXenosColorRenderTargetFormat_2_10_10_10_AS_10_10_10_10:
      case kXenosColorRenderTargetFormat_2_10_10_10_FLOAT_AS_16_16_16_16:
        pixels = XeResolveSwapRedBlue_2_10_10_10(pixels);
        break;
      default:
        break;
    }
  }
  return pixels;
}

// A thread copies 8 pixels.
XE_RESOLVE_MAIN {
  XE_BRANCH if (XE_RESOLVE_THREAD.x >= XeResolveWidthDiv8()) {
    return;
  }
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 3u, XE_RESOLVE_THREAD.y);
  uint4 pixels_0123;
  uint4 pixels_4567;
#if XE_RESOLVE_4X
  uint source =
      XeResolveSourceDword(pixel, kXenosMSAASamples_4X, XeResolveIsDepth(), 0u) >> 2u;
  uint source_4567 = source + 2u;
  // The halves of a depth tile are swapped. The next pixels of a thread that ends at the end of a
  // row of the tile are at its start.
  uint row = 20u * XeResolveScale().x;
  if (source_4567 % row == 0u) {
    source_4567 -= row;
  }
  uint4 samples_01 = XE_RESOLVE_AT(xe_resolve_edram, source);
  uint4 samples_23 = XE_RESOLVE_AT(xe_resolve_edram, source + 1u);
  uint4 samples_45 = XE_RESOLVE_AT(xe_resolve_edram, source_4567);
  uint4 samples_67 = XE_RESOLVE_AT(xe_resolve_edram, source_4567 + 1u);
  uint sample_select = XeResolveSampleSelect();
  XE_BRANCH if (sample_select != kXenosCopySampleSelect_2 &&
                sample_select != kXenosCopySampleSelect_3) {
    pixels_0123 = uint4(samples_01.xz, samples_23.xz);
    pixels_4567 = uint4(samples_45.xz, samples_67.xz);
  } else {
    pixels_0123 = uint4(samples_01.yw, samples_23.yw);
    pixels_4567 = uint4(samples_45.yw, samples_67.yw);
  }
#else
  uint source =
      XeResolveSourceDword(pixel, XeResolveMSAASamples(), XeResolveIsDepth(), 0u) >> 2u;
  pixels_0123 = XE_RESOLVE_AT(xe_resolve_edram, source);
  pixels_4567 = XE_RESOLVE_AT(xe_resolve_edram, source + 1u);
#endif
  XeResolveFillHalfPixel(pixels_0123, pixel.x);
  pixels_0123 = XeResolveSwapRedBlue(pixels_0123);
  pixels_4567 = XeResolveSwapRedBlue(pixels_4567);
  uint endian = XeResolveDestEndian();
  uint dest = XeResolveDestPixelAddress(pixel, 2u) >> 4u;
  XE_RESOLVE_AT(xe_resolve_dest, dest) = XeEndianSwap32(pixels_0123, endian);
  dest += XeResolveDestNextRun(pixel.x, 2u) >> 4u;
  XE_RESOLVE_AT(xe_resolve_dest, dest) = XeEndianSwap32(pixels_4567, endian);
}
