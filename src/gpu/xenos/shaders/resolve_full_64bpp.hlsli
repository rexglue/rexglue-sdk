// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve_full_64bpp.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_RESOLVE_PIXELS 4
#include "resolve_full.hlsli"

XE_DEST_VECTORS(uint4, xe_resolve_dest, 1);

uint2 XePackUNorm16161616(float4 color) {
  uint4 n = XeToUNorm(color, float4(65535.0, 65535.0, 65535.0, 65535.0));
  return n.xz | (n.yw << 16u);
}
uint2 XePackFloat16161616(float4 color) {
  return uint2(XeFloat2ToHalf(color.xy), XeFloat2ToHalf(color.zw));
}

void XeResolveConvert(uint source, out uint4 pixels_01, out uint4 pixels_23) {
  XeResolveColors colors = XeResolveLoadColors(source);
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
}

// The average of 16 bit float samples in their own format, one dword of each of 4 pixels. The
// console averages the codes as signed integers and cuts the averages of samples in a row.
uint4 XeAverageHalves(uint4 a, uint4 b, int rounding) {
  int4 low = ((int4(a << 16u) >> 16) + (int4(b << 16u) >> 16) + rounding) >> 1;
  int4 high = ((int4(a) >> 16) + (int4(b) >> 16) + rounding) >> 1;
  return (uint4(low) & 0xFFFFu) | (uint4(high) << 16u);
}
uint4 XeResolveAverageHalves(uint source) {
  uint stride = XeResolvePixelStride();
  uint next_row = source + XeResolveSampleRowStride();
  uint4 top = XeResolveLoadDwords(source, stride);
  uint4 bottom = XeResolveLoadDwords(next_row, stride);
  XE_BRANCH if (XeResolveSampleSelect() >= kXenosCopySampleSelect_0123) {
    uint sample_stride = XeResolveSampleStride();
    top = XeAverageHalves(top, XeResolveLoadDwords(source + sample_stride, stride), 0);
    bottom = XeAverageHalves(bottom, XeResolveLoadDwords(next_row + sample_stride, stride), 0);
  }
  return XeAverageHalves(top, bottom, 1);
}

// The average of 16_16_16_16_FLOAT samples in their own format.
void XeResolveAverageFloat16161616(uint source, out uint4 pixels_01, out uint4 pixels_23) {
  uint4 red_green = XeResolveAverageHalves(source);
  uint4 blue_alpha = XeResolveAverageHalves(source + 1u);
  if (XeResolveDestSwap()) {
    uint4 red = red_green & 0xFFFFu;
    red_green = (red_green & 0xFFFF0000u) | (blue_alpha & 0xFFFFu);
    blue_alpha = (blue_alpha & 0xFFFF0000u) | red;
  }
  pixels_01 = uint4(red_green.x, blue_alpha.x, red_green.y, blue_alpha.y);
  pixels_23 = uint4(red_green.z, blue_alpha.z, red_green.w, blue_alpha.w);
}

// A thread copies 4 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 2u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  uint source = XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, XeResolveIs64BPP());
  uint4 pixels_01;
  uint4 pixels_23;
  XE_BRANCH if (XeResolveIsAverage() && !XeResolveHasExpBias() &&
                XeResolveEDRAMFormat() == kXenosColorRenderTargetFormat_16_16_16_16_FLOAT &&
                XeResolveDestFormat() == kXenosColorFormat_16_16_16_16_FLOAT) {
    XeResolveAverageFloat16161616(source, pixels_01, pixels_23);
  } else {
    XeResolveConvert(source, pixels_01, pixels_23);
  }
  XeResolveFillHalfPixel64(pixels_01, pixels_23, pixel.x);
  uint endian = XeResolveDestEndian();
  uint dest = XeResolveDestPixelAddress(pixel, 3u) >> 4u;
  XE_AT(xe_resolve_dest, dest) = XeEndianSwap64(pixels_01, endian);
  dest += XeResolveDestNextRun(pixel.x, 3u) >> 4u;
  XE_AT(xe_resolve_dest, dest) = XeEndianSwap64(pixels_23, endian);
}
