// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve_full_128bpp.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_RESOLVE_PIXELS 2
#include "resolve_full.hlsli"

XE_DEST_VECTORS(uint4, xe_resolve_dest, 1);

// A thread copies 2 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 1u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  uint fill = XeResolveHalfPixelFill().x;
  XeResolveColors colors = XeResolveLoadColors(
      XeResolveSourceDword(uint2(max(pixel.x, fill), pixel.y), XeResolveMSAASamples(), false,
                           XeResolveIs64BPP()));
  // The first pixel is the one to stretch over the columns to fill, for example pixel 3 for the
  // pixels 0 to 2.
  XE_BRANCH if (pixel.x < fill) {
    colors.pixel_1 = colors.pixel_0;
  }
  uint endian = XeResolveDestEndian();
  uint dest = XeResolveDestPixelAddress(pixel, 4u) >> 4u;
  XE_AT(xe_resolve_dest, dest) = XeEndianSwap128(asuint(colors.pixel_0), endian);
  dest += XeResolveDestNextRun(pixel.x, 4u) >> 4u;
  XE_AT(xe_resolve_dest, dest) = XeEndianSwap128(asuint(colors.pixel_1), endian);
}
