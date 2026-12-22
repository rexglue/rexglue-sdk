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

// The average of samples of 8_8_8_8 and 2_10_10_10 targets in their own format. The console sums
// 10 bits of each component and cuts the average. Red and blue are in one dword of each sum, green
// and alpha in the other.
uint4 XeWiden8To10(uint4 values) { return (values << 2u) + ((values >> 6u) & 0x00030003u); }
void XeResolveAddSamples(uint4 samples, bool is_2_10_10_10, inout uint4 red_blue,
                         inout uint4 green_alpha) {
  if (is_2_10_10_10) {
    red_blue += samples & 0x3FF003FFu;
    green_alpha += (samples >> 10u) & 0x003003FFu;
  } else {
    red_blue += XeWiden8To10(samples & 0x00FF00FFu);
    green_alpha += XeWiden8To10((samples >> 8u) & 0x00FF00FFu);
  }
}
uint4 XeResolveAverageUNorm(uint source, bool is_2_10_10_10) {
  uint stride = XeResolvePixelStride();
  uint next_row = source + XeResolveSampleRowStride();
  uint4 red_blue = uint4(0u, 0u, 0u, 0u);
  uint4 green_alpha = uint4(0u, 0u, 0u, 0u);
  XeResolveAddSamples(XeResolveLoadDwords(source, stride), is_2_10_10_10, red_blue, green_alpha);
  XeResolveAddSamples(XeResolveLoadDwords(next_row, stride), is_2_10_10_10, red_blue, green_alpha);
  uint samples_log2 = 1u;
  XE_BRANCH if (XeResolveSampleSelect() >= kXenosCopySampleSelect_0123) {
    samples_log2 = 2u;
    XeResolveAddSamples(XeResolveLoadDwords(source + 1u, stride), is_2_10_10_10, red_blue,
                        green_alpha);
    XeResolveAddSamples(XeResolveLoadDwords(next_row + 1u, stride), is_2_10_10_10, red_blue,
                        green_alpha);
  }
  bool swap_red_blue = XeResolveDestSwap();
  if (is_2_10_10_10) {
    red_blue = (red_blue >> samples_log2) & 0x3FF003FFu;
    if (swap_red_blue) {
      red_blue = (red_blue >> 20u) | (red_blue << 20u);
    }
    // 2 bits are 341 times as much in 10.
    uint4 alpha = ((green_alpha >> 20u) * 341u) >> (samples_log2 + 8u);
    return red_blue | (((green_alpha >> samples_log2) & 0x3FFu) << 10u) | (alpha << 30u);
  }
  red_blue = (red_blue >> (samples_log2 + 2u)) & 0x00FF00FFu;
  if (swap_red_blue) {
    red_blue = (red_blue >> 16u) | (red_blue << 16u);
  }
  return red_blue | (((green_alpha >> (samples_log2 + 2u)) & 0x00FF00FFu) << 8u);
}

// 8_8_8_8 pixels times the exponent bias. The console rounds to the nearest value and exact halves
// down, and 255 is 256 in a shift to the right.
uint4 XeResolveBiasUNorm8888(uint4 pixels) {
  int exp_bias = int(xe_resolve_dest_info << 10u) >> 26;
  uint left = uint(clamp(exp_bias, 0, 8));
  uint right = uint(clamp(-exp_bias, 0, 9));
  uint below_half = right != 0u ? (1u << (right - 1u)) - 1u : 0u;
  uint4 result = uint4(0u, 0u, 0u, 0u);
  for (uint shift = 0u; shift < 32u; shift += 8u) {
    uint4 values = (pixels >> shift) & 255u;
    if (right != 0u) {
      values = (values + ((values + 1u) >> 8u) + below_half) >> right;
    } else {
      values = min(values << left, uint4(255u, 255u, 255u, 255u));
    }
    result |= values << shift;
  }
  return result;
}

// A thread copies 4 pixels.
XE_RESOLVE_MAIN {
  uint2 pixel = uint2(XE_RESOLVE_THREAD.x << 2u, XE_RESOLVE_THREAD.y);
  XE_BRANCH if (pixel.x >= XeResolveWidthDiv8() << 3u) {
    return;
  }
  uint source = XeResolveSourceDword(pixel, XeResolveMSAASamples(), false, XeResolveIs64BPP());
  uint4 pixels;
  uint edram_format = XeResolveEDRAMFormat();
  uint dest_format = XeResolveDestFormat();
  bool is_8_8_8_8 = edram_format == kXenosColorRenderTargetFormat_8_8_8_8 &&
                    (dest_format == kXenosColorFormat_8_8_8_8 ||
                     dest_format == kXenosColorFormat_8_8_8_8_A ||
                     dest_format == kXenosColorFormat_8_8_8_8_AS_16_16_16_16);
  bool is_2_10_10_10 =
      (edram_format == kXenosColorRenderTargetFormat_2_10_10_10 ||
       edram_format == kXenosColorRenderTargetFormat_2_10_10_10_AS_10_10_10_10) &&
      (dest_format == kXenosColorFormat_2_10_10_10 ||
       dest_format == kXenosColorFormat_2_10_10_10_AS_16_16_16_16);
  bool has_exp_bias = (xe_resolve_dest_info & (63u << 16u)) != 0u;
  bool is_average = XeResolveSampleSelect() >= kXenosCopySampleSelect_01;
  XE_BRANCH if (is_8_8_8_8 && has_exp_bias && !is_average) {
    pixels = XeResolveLoadDwords(source, XeResolvePixelStride());
    if (XeResolveDestSwap()) {
      pixels = (pixels & 0xFF00FF00u) | ((pixels >> 16u) & 0xFFu) | ((pixels & 0xFFu) << 16u);
    }
    pixels = XeResolveBiasUNorm8888(pixels);
  } else if (is_average && (is_8_8_8_8 || (is_2_10_10_10 && !has_exp_bias))) {
    pixels = XeResolveAverageUNorm(source, is_2_10_10_10);
    if (has_exp_bias) {
      pixels = XeResolveBiasUNorm8888(pixels);
    }
  } else {
    pixels = XeResolveConvert(source);
  }
  XeResolveFillHalfPixel(pixels, pixel.x);
  XE_RESOLVE_AT(xe_resolve_dest, XeResolveDestPixelAddress(pixel, 2u) >> 4u) =
      XeEndianSwap32(pixels, XeResolveDestEndian());
}
