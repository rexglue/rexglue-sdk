// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve_fast_64bpp_1x2xmsaa.xesli
// src/xenia/gpu/shaders/resolve_fast_64bpp_4xmsaa.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "resolve.hlsli"

#if XE_RESOLVE_4X
XE_SOURCE_VECTORS(uint2, xe_resolve_edram, 0);
#else
XE_SOURCE_VECTORS(uint4, xe_resolve_edram, 0);
#endif
XE_DEST_VECTORS(uint4, xe_resolve_dest, 1);

void XeResolveSwap4PixelsRedBlue64bpp(inout uint4 pixels_01, inout uint4 pixels_23) {
  uint edram_format = XeResolveEDRAMFormat();
  XE_BRANCH if (XeResolveDestSwap() &&
                (edram_format == kXenosColorRenderTargetFormat_16_16_16_16 ||
                 edram_format == kXenosColorRenderTargetFormat_16_16_16_16_FLOAT)) {
    pixels_01 = (pixels_01 & ~0xFFFFu) | (pixels_01.yxwz & 0xFFFFu);
    pixels_23 = (pixels_23 & ~0xFFFFu) | (pixels_23.yxwz & 0xFFFFu);
  }
}

// A thread copies 4 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 2u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  uint4 pixels_01;
  uint4 pixels_23;
#if XE_RESOLVE_4X
  uint source = XeResolveSourceDword(pixel, kXenosMSAASamples_4X, false, 1u) >> 1u;
  pixels_01.xy = XE_AT(xe_resolve_edram, source);
  pixels_01.zw = XE_AT(xe_resolve_edram, source + 2u);
  pixels_23.xy = XE_AT(xe_resolve_edram, source + 4u);
  pixels_23.zw = XE_AT(xe_resolve_edram, source + 6u);
#else
  uint source = XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, 1u) >> 2u;
  pixels_01 = XE_AT(xe_resolve_edram, source);
  pixels_23 = XE_AT(xe_resolve_edram, source + 1u);
#endif
  XeResolveFillHalfPixel64(pixels_01, pixels_23, pixel.x);
  XeResolveSwap4PixelsRedBlue64bpp(pixels_01, pixels_23);
  uint endian = XeResolveDestEndian();
  uint dest = XeResolveDestPixelAddress(pixel, 3u) >> 4u;
  XE_AT(xe_resolve_dest, dest) = XeEndianSwap64(pixels_01, endian);
  dest += XeResolveDestNextRun(pixel.x, 3u) >> 4u;
  XE_AT(xe_resolve_dest, dest) = XeEndianSwap64(pixels_23, endian);
}
