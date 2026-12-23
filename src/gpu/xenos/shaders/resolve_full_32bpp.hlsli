// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve_full_32bpp.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_RESOLVE_PIXELS 4
#include "resolve_full.hlsli"

XE_DEST_VECTORS(uint4, xe_resolve_dest, 1);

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

// 8 bit gamma codes to 10 bit linear values and back.
uint4 XeGammaToLinear(uint4 codes) {
  uint4 values = codes;
  values = XE_SELECT(XE_GREATER_EQUAL(codes, uint4(64u, 64u, 64u, 64u)), (codes - 32u) << 1u,
                     values);
  values = XE_SELECT(XE_GREATER_EQUAL(codes, uint4(96u, 96u, 96u, 96u)),
                     ((codes - 64u) << 2u) + ((codes - 64u) >> 6u), values);
  return XE_SELECT(XE_GREATER_EQUAL(codes, uint4(192u, 192u, 192u, 192u)),
                   ((codes - 128u) << 3u) + ((codes - 128u) >> 4u), values);
}
uint4 XeLinearToGamma(uint4 values) {
  uint4 codes = values;
  codes = XE_SELECT(XE_GREATER_EQUAL(values, uint4(64u, 64u, 64u, 64u)), (values >> 1u) + 32u,
                    codes);
  codes = XE_SELECT(XE_GREATER_EQUAL(values, uint4(128u, 128u, 128u, 128u)), (values >> 2u) + 64u,
                    codes);
  return XE_SELECT(XE_GREATER_EQUAL(values, uint4(512u, 512u, 512u, 512u)), (values >> 3u) + 128u,
                   codes);
}

// One sample or the average of 8_8_8_8_GAMMA samples. The console averages linear colors and cuts
// the average to a gamma code. The convert command turns the code into a linear value.
uint4 XeResolveGamma(uint source, bool is_dest_2_10_10_10) {
  uint stride = XeResolvePixelStride();
  uint next_row = source + XeResolveSampleRowStride();
  uint4 samples_0 = XeResolveLoadDwords(source, stride);
  uint4 samples_1 = uint4(0u, 0u, 0u, 0u);
  uint4 samples_2 = uint4(0u, 0u, 0u, 0u);
  uint4 samples_3 = uint4(0u, 0u, 0u, 0u);
  uint samples_log2 = 0u;
  XE_BRANCH if (XeResolveIsAverage()) {
    samples_log2 = 1u;
    samples_1 = XeResolveLoadDwords(next_row, stride);
    XE_BRANCH if (XeResolveSampleSelect() >= kXenosCopySampleSelect_0123) {
      samples_log2 = 2u;
      samples_2 = XeResolveLoadDwords(source + 1u, stride);
      samples_3 = XeResolveLoadDwords(next_row + 1u, stride);
    }
  }
  uint4 color = uint4(0u, 0u, 0u, 0u);
  for (uint component = 0u; component < 3u; ++component) {
    uint shift = component * 8u;
    uint4 values = XeGammaToLinear((samples_0 >> shift) & 255u) +
                   XeGammaToLinear((samples_1 >> shift) & 255u) +
                   XeGammaToLinear((samples_2 >> shift) & 255u) +
                   XeGammaToLinear((samples_3 >> shift) & 255u);
    values = XeLinearToGamma(values >> samples_log2);
    if (XeResolveIsConvert()) {
      values = XeGammaToLinear(values);
      if (!is_dest_2_10_10_10) {
        // Rounds 255 / 1023 of each 10 bit value.
        values = (values * 1021u + 2048u) >> 12u;
      }
    }
    uint dest_component = XeResolveDestSwap() ? 2u - component : component;
    color |= values << (dest_component * (is_dest_2_10_10_10 ? 10u : 8u));
  }
  if (is_dest_2_10_10_10) {
    float4 alpha_sum = float4(samples_0 >> 24u) * (1.0 / 255.0) +
                       float4(samples_1 >> 24u) * (1.0 / 255.0) +
                       float4(samples_2 >> 24u) * (1.0 / 255.0) +
                       float4(samples_3 >> 24u) * (1.0 / 255.0);
    float4 average = alpha_sum * (samples_log2 == 2u ? 0.25 : (samples_log2 == 1u ? 0.5 : 1.0));
    return color | (XeToUNorm(average, float4(3.0, 3.0, 3.0, 3.0)) << 30u);
  }
  uint4 alpha = XeWiden8To10(samples_0 >> 24u) + XeWiden8To10(samples_1 >> 24u) +
                XeWiden8To10(samples_2 >> 24u) + XeWiden8To10(samples_3 >> 24u);
  return color | ((alpha >> (samples_log2 + 2u)) << 24u);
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
  bool is_dest_8_8_8_8 = dest_format == kXenosColorFormat_8_8_8_8 ||
                         dest_format == kXenosColorFormat_8_8_8_8_A ||
                         dest_format == kXenosColorFormat_8_8_8_8_AS_16_16_16_16;
  bool is_dest_2_10_10_10 = dest_format == kXenosColorFormat_2_10_10_10 ||
                            dest_format == kXenosColorFormat_2_10_10_10_AS_16_16_16_16;
  bool is_8_8_8_8 = is_dest_8_8_8_8 && edram_format == kXenosColorRenderTargetFormat_8_8_8_8;
  bool is_2_10_10_10 =
      is_dest_2_10_10_10 &&
      (edram_format == kXenosColorRenderTargetFormat_2_10_10_10 ||
       edram_format == kXenosColorRenderTargetFormat_2_10_10_10_AS_10_10_10_10);
  bool has_exp_bias = XeResolveHasExpBias();
  bool is_gamma = edram_format == kXenosColorRenderTargetFormat_8_8_8_8_GAMMA && !has_exp_bias &&
                  (XeResolveIsConvert() ? is_dest_8_8_8_8 || is_dest_2_10_10_10
                                        : is_dest_8_8_8_8 && !XeResolveDestSwap());
  // The swap of the console clears green, which the average of the codes does not cover.
  bool is_16_16_float = edram_format == kXenosColorRenderTargetFormat_16_16_FLOAT &&
                        dest_format == kXenosColorFormat_16_16_FLOAT && !XeResolveDestSwap();
  bool is_average = XeResolveIsAverage();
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
  } else if (is_average && is_16_16_float && !has_exp_bias) {
    pixels = XeResolveAverageHalves(source);
  } else if (is_gamma) {
    pixels = XeResolveGamma(source, is_dest_2_10_10_10);
  } else {
    pixels = XeResolveConvert(source);
  }
  XeResolveFillHalfPixel(pixels, pixel.x);
  XE_AT(xe_resolve_dest, XeResolveDestPixelAddress(pixel, 2u) >> 4u) =
      XeEndianSwap32(pixels, XeResolveDestEndian());
}
