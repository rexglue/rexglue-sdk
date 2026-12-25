// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve.xesli
// src/xenia/gpu/shaders/pixel_formats.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "resolve.hlsli"

// xenos::ColorFormat.
#define kXenosColorFormat_1_5_5_5 3u
#define kXenosColorFormat_5_6_5 4u
#define kXenosColorFormat_6_5_5 5u
#define kXenosColorFormat_8_8_8_8 6u
#define kXenosColorFormat_2_10_10_10 7u
#define kXenosColorFormat_8_8 10u
#define kXenosColorFormat_8_8_8_8_A 14u
#define kXenosColorFormat_4_4_4_4 15u
#define kXenosColorFormat_10_11_11 16u
#define kXenosColorFormat_11_11_10 17u
#define kXenosColorFormat_16 24u
#define kXenosColorFormat_16_16 25u
#define kXenosColorFormat_16_16_16_16 26u
#define kXenosColorFormat_16_16_FLOAT 31u
#define kXenosColorFormat_16_16_16_16_FLOAT 32u
#define kXenosColorFormat_8_8_8_8_AS_16_16_16_16 50u
#define kXenosColorFormat_2_10_10_10_AS_16_16_16_16 54u
#define kXenosColorFormat_10_11_11_AS_16_16_16_16 55u
#define kXenosColorFormat_11_11_10_AS_16_16_16_16 56u

XE_SOURCE_BUFFER(xe_resolve_edram, 0, 0);

bool XeResolveIsAverage() { return XeResolveSampleSelect() >= kXenosCopySampleSelect_01; }
uint XeResolveDestFormat() { return (xe_resolve_dest_info >> 7u) & 63u; }
bool XeResolveHasExpBias() { return (xe_resolve_dest_info & (63u << 16u)) != 0u; }
float XeResolveExpBiasFactor() {
  return asfloat(((int(xe_resolve_dest_info) << 10) >> 26 << 23) + 0x3F800000);
}

// The lowest 16_16 and 16_16_16_16 value. The range of the console is -32 to 32.
#define XE_FIXED_16_MIN -32.0

float4 XeUnpackUNorm8888(uint value) {
  return float4((uint4(value, value, value, value) >> uint4(0u, 8u, 16u, 24u)) & 255u) *
         (1.0 / 255.0);
}
float4 XeUnpackUNorm1010102(uint value) {
  return float4((uint4(value, value, value, value) >> uint4(0u, 10u, 20u, 30u)) &
                uint4(1023u, 1023u, 1023u, 3u)) *
         float4(1.0 / 1023.0, 1.0 / 1023.0, 1.0 / 1023.0, 1.0 / 3.0);
}
// Floats of 10 bits with 3 bits of exponent.
float4 XeUnpackFloat10(uint4 values) {
  uint4 zero = uint4(0u, 0u, 0u, 0u);
  uint4 codes = values & 1023u;
  uint4 mantissa = codes & 127u;
  uint4 exponent = codes >> 7u;
  uint4 shift = 7u - uint4(firstbithigh(mantissa));
  mantissa = XE_SELECT(XE_EQUAL(exponent, zero), (mantissa << shift) & 127u, mantissa);
  exponent = XE_SELECT(XE_EQUAL(exponent, zero), 1u - shift, exponent);
  return asfloat(
      XE_SELECT(XE_EQUAL(codes, zero), zero, ((exponent + 124u) << 23u) | (mantissa << 16u)));
}
float4 XeUnpackFloat1010102(uint value) {
  return float4(XeUnpackFloat10(uint4(value, value, value, value) >> uint4(0u, 10u, 20u, 0u)).xyz,
                float(value >> 30u) * (1.0 / 3.0));
}
// The high 16 bits of each value.
float4 XeUnpackFixed16(uint4 values) {
  return max(float4(XE_FIXED_16_MIN, XE_FIXED_16_MIN, XE_FIXED_16_MIN, XE_FIXED_16_MIN),
             float4(int4(values) >> 16) * (32.0 / 32767.0));
}

// Colors of the pixels of a thread.
struct XeResolveColors {
  float4 pixel_0;
  float4 pixel_1;
#if XE_RESOLVE_PIXELS == 4
  float4 pixel_2;
  float4 pixel_3;
#endif
};

XeResolveColors XeResolveAdd(XeResolveColors a, XeResolveColors b) {
  a.pixel_0 += b.pixel_0;
  a.pixel_1 += b.pixel_1;
#if XE_RESOLVE_PIXELS == 4
  a.pixel_2 += b.pixel_2;
  a.pixel_3 += b.pixel_3;
#endif
  return a;
}

// The dwords from a pixel to the next one.
uint XeResolvePixelStride() {
  return 1u << (XeResolveIs64BPP() + XeSamplesLog2(XeResolveMSAASamples()).x);
}
// The dwords from a row of samples to the next one, and from a sample to the one at its right.
uint XeResolveSampleRowStride() { return 80u * XeResolveScale().x; }
uint XeResolveSampleStride() { return 1u << XeResolveIs64BPP(); }

// One dword of each of 4 pixels.
uint4 XeResolveLoadDwords(uint source, uint stride) {
  uint4 dwords;
  XE_BRANCH if (stride == 1u) {
    dwords = XE_LOAD4(xe_resolve_edram, source);
  } else {
    dwords.x = XE_LOAD(xe_resolve_edram, source);
    dwords.y = XE_LOAD(xe_resolve_edram, source + stride);
    dwords.z = XE_LOAD(xe_resolve_edram, source + 2u * stride);
    dwords.w = XE_LOAD(xe_resolve_edram, source + 3u * stride);
  }
  return dwords;
}

#if XE_RESOLVE_PIXELS == 4
#define XE_RESOLVE_UNPACK(function) \
  colors.pixel_0 = function(dwords.x); \
  colors.pixel_1 = function(dwords.y); \
  colors.pixel_2 = function(dwords.z); \
  colors.pixel_3 = function(dwords.w)
#else
#define XE_RESOLVE_UNPACK(function) \
  colors.pixel_0 = function(dwords.x); \
  colors.pixel_1 = function(dwords.y)
#endif

float4 XeUnpackFixed1616(uint value) {
  return float4(XeUnpackFixed16(uint4(value << 16u, value, 0u, 0u)).xy, 0.0, 0.0);
}
float4 XeUnpackFloat1616(uint value) { return float4(XeHalf2ToFloat(value), 0.0, 0.0); }
float4 XeUnpackFloat32(uint value) { return float4(asfloat(value), 0.0, 0.0, 0.0); }
float4 XeUnpackFixed16161616(uint2 value) {
  return XeUnpackFixed16(value.xxyy << uint4(16u, 0u, 16u, 0u));
}
float4 XeUnpackFloat16161616(uint2 value) {
  return float4(XeHalf2ToFloat(value.x), XeHalf2ToFloat(value.y));
}
float4 XeUnpackFloat3232(uint2 value) { return float4(asfloat(value), 0.0, 0.0); }

// One sample of each pixel.
XeResolveColors XeResolveLoadSamples(uint source) {
  XeResolveColors colors;
  uint stride = XeResolvePixelStride();
  uint edram_format = XeResolveEDRAMFormat();
  XE_BRANCH if (XeResolveIs64BPP() != 0u) {
    uint4 dwords_01;
#if XE_RESOLVE_PIXELS == 4
    uint4 dwords_23;
#endif
    XE_BRANCH if (stride == 2u) {
      dwords_01 = XE_LOAD4(xe_resolve_edram, source);
#if XE_RESOLVE_PIXELS == 4
      dwords_23 = XE_LOAD4(xe_resolve_edram, source + 4u);
#endif
    } else {
      dwords_01.xy = XE_LOAD2(xe_resolve_edram, source);
      dwords_01.zw = XE_LOAD2(xe_resolve_edram, source + stride);
#if XE_RESOLVE_PIXELS == 4
      dwords_23.xy = XE_LOAD2(xe_resolve_edram, source + 2u * stride);
      dwords_23.zw = XE_LOAD2(xe_resolve_edram, source + 3u * stride);
#endif
    }
#if XE_RESOLVE_PIXELS == 4
#define XE_RESOLVE_UNPACK_64BPP(function) \
  colors.pixel_0 = function(dwords_01.xy); \
  colors.pixel_1 = function(dwords_01.zw); \
  colors.pixel_2 = function(dwords_23.xy); \
  colors.pixel_3 = function(dwords_23.zw)
#else
#define XE_RESOLVE_UNPACK_64BPP(function) \
  colors.pixel_0 = function(dwords_01.xy); \
  colors.pixel_1 = function(dwords_01.zw)
#endif
    switch (edram_format) {
      case kXenosColorRenderTargetFormat_16_16_16_16:
        XE_RESOLVE_UNPACK_64BPP(XeUnpackFixed16161616);
        break;
      case kXenosColorRenderTargetFormat_16_16_16_16_FLOAT:
        XE_RESOLVE_UNPACK_64BPP(XeUnpackFloat16161616);
        break;
      default:
        XE_RESOLVE_UNPACK_64BPP(XeUnpackFloat3232);
        break;
    }
  } else {
#if XE_RESOLVE_PIXELS == 4
    uint4 dwords = XeResolveLoadDwords(source, stride);
#else
    uint2 dwords;
    XE_BRANCH if (stride == 1u) {
      dwords = XE_LOAD2(xe_resolve_edram, source);
    } else {
      dwords.x = XE_LOAD(xe_resolve_edram, source);
      dwords.y = XE_LOAD(xe_resolve_edram, source + stride);
    }
#endif
    switch (edram_format) {
      case kXenosColorRenderTargetFormat_8_8_8_8:
      case kXenosColorRenderTargetFormat_8_8_8_8_GAMMA:
        XE_RESOLVE_UNPACK(XeUnpackUNorm8888);
        break;
      case kXenosColorRenderTargetFormat_2_10_10_10:
      case kXenosColorRenderTargetFormat_2_10_10_10_AS_10_10_10_10:
        XE_RESOLVE_UNPACK(XeUnpackUNorm1010102);
        break;
      case kXenosColorRenderTargetFormat_2_10_10_10_FLOAT:
      case kXenosColorRenderTargetFormat_2_10_10_10_FLOAT_AS_16_16_16_16:
        XE_RESOLVE_UNPACK(XeUnpackFloat1010102);
        break;
      case kXenosColorRenderTargetFormat_16_16:
        XE_RESOLVE_UNPACK(XeUnpackFixed1616);
        break;
      case kXenosColorRenderTargetFormat_16_16_FLOAT:
        XE_RESOLVE_UNPACK(XeUnpackFloat1616);
        break;
      default:
        XE_RESOLVE_UNPACK(XeUnpackFloat32);
        break;
    }
  }
  return colors;
}

// The colors of the pixels from the dword of the first sample of the first one, averaged, with the
// exponent bias and the swap of red and blue.
XeResolveColors XeResolveLoadColors(uint source) {
  XeResolveColors colors = XeResolveLoadSamples(source);
  float factor = XeResolveExpBiasFactor();
  uint sample_select = XeResolveSampleSelect();
  XE_BRANCH if (sample_select >= kXenosCopySampleSelect_01) {
    factor *= 0.5;
    uint next_row = source + XeResolveSampleRowStride();
    colors = XeResolveAdd(colors, XeResolveLoadSamples(next_row));
    XE_BRANCH if (sample_select >= kXenosCopySampleSelect_0123) {
      factor *= 0.5;
      uint sample_stride = XeResolveSampleStride();
      colors = XeResolveAdd(colors, XeResolveLoadSamples(source + sample_stride));
      colors = XeResolveAdd(colors, XeResolveLoadSamples(next_row + sample_stride));
    }
  }
  colors.pixel_0 *= factor;
  colors.pixel_1 *= factor;
#if XE_RESOLVE_PIXELS == 4
  colors.pixel_2 *= factor;
  colors.pixel_3 *= factor;
#endif
  XE_BRANCH if (XeResolveDestSwap()) {
    colors.pixel_0 = colors.pixel_0.zyxw;
    colors.pixel_1 = colors.pixel_1.zyxw;
#if XE_RESOLVE_PIXELS == 4
    colors.pixel_2 = colors.pixel_2.zyxw;
    colors.pixel_3 = colors.pixel_3.zyxw;
#endif
  }
  return colors;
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

// Each component of a color rounded to an integer after a scale.
uint4 XeToUNorm(float4 color, float4 scale) { return uint4(saturate(color) * scale + 0.5); }
uint XePackUNorm8888(float4 color) {
  uint4 n = XeToUNorm(color, float4(255.0, 255.0, 255.0, 255.0));
  return n.x | (n.y << 8u) | (n.z << 16u) | (n.w << 24u);
}
