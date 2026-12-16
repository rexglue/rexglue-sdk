/**
 * @file        gpu/xenos/shaders/resolve_full.hlsli
 * @brief       Resolve copies that average samples and convert formats.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// XE_RESOLVE_DEST_BPP is 8, 16, 32, 64 or 128. XE_RESOLVE_SCALED is 0 or 1.

#include "resolve.hlsli"
#include "edram_formats.hlsli"

#if XE_RESOLVE_DEST_BPP == 8
#define XE_THREAD_PIXELS_LOG2 3u
#define XE_THREAD_PIXELS 8u
#define XE_BYTES_PER_PIXEL_LOG2 0u
#define XE_RUN_PIXELS_LOG2 3u
#elif XE_RESOLVE_DEST_BPP == 16
#define XE_THREAD_PIXELS_LOG2 2u
#define XE_THREAD_PIXELS 4u
#define XE_BYTES_PER_PIXEL_LOG2 1u
#define XE_RUN_PIXELS_LOG2 3u
#elif XE_RESOLVE_DEST_BPP == 32
#define XE_THREAD_PIXELS_LOG2 2u
#define XE_THREAD_PIXELS 4u
#define XE_BYTES_PER_PIXEL_LOG2 2u
#define XE_RUN_PIXELS_LOG2 2u
#elif XE_RESOLVE_DEST_BPP == 64
#define XE_THREAD_PIXELS_LOG2 2u
#define XE_THREAD_PIXELS 4u
#define XE_BYTES_PER_PIXEL_LOG2 3u
#define XE_RUN_PIXELS_LOG2 1u
#else
#define XE_THREAD_PIXELS_LOG2 1u
#define XE_THREAD_PIXELS 2u
#define XE_BYTES_PER_PIXEL_LOG2 4u
#define XE_RUN_PIXELS_LOG2 0u
#endif

// How colors are converted, the same for the whole copy.
struct XeResolveConversion {
  uint source_format;
  bool source_is_64bpp;
  bool decode_gamma;
  bool encode_gamma;
  uint sample_count;
  // The value of the lowest bit of 16-bit fixed-point components.
  float fixed16_scale;
  // Applied to the sum of the samples.
  float factor;
};

XeResolveConversion XeResolveGetConversion() {
  XeResolveConversion conversion;
  conversion.source_format = XeEdramFormat();
  conversion.source_is_64bpp = XeEdramFormatIs64bpp() != 0u;
  conversion.decode_gamma =
      XeEdramDecodePwlGamma() && conversion.source_format == XE_COLOR_RT_8_8_8_8_GAMMA;
  conversion.encode_gamma = false;
  if (conversion.decode_gamma) {
    conversion.source_format = XE_COLOR_RT_8_8_8_8_GAMMA_DECODED;
    uint dest_format = XeResolveDestFormat();
    conversion.encode_gamma = XeResolveDestNumber() == 0u &&
                              (dest_format == 6u || dest_format == 14u || dest_format == 50u);
  }
  conversion.fixed16_scale = XeEdramFixed16S5_10() ? (1.0 / 1024.0) : (32.0 / 32767.0);
  uint sample_select = XeResolveSampleSelect();
  conversion.sample_count = sample_select >= 6u ? 4u : (sample_select >= 4u ? 2u : 1u);
  conversion.factor = XeResolveExpBiasFactor() * (1.0 / float(conversion.sample_count));
  return conversion;
}

// The color of a pixel from the dword of its first sample, averaged and with the exponent bias.
float4 XeResolveLoadColor(uint edram_dword, XeResolveConversion conversion) {
  float4 color = float4(0.0, 0.0, 0.0, 0.0);
  uint is_64bpp = XeEdramFormatIs64bpp();
  uint row_dwords = 80u * XeResolveScale().x;
  // Samples go down first. Averages of two take the samples in a column.
  XE_LOOP for (uint i = 0u; i < conversion.sample_count; ++i) {
    uint sample_dword = edram_dword + (i & 1u) * row_dwords + ((i >> 1u) << is_64bpp);
    float4 sample_color;
    XE_BRANCH if (conversion.source_is_64bpp) {
      sample_color = XeUnpackColor64(XE_LOAD2(xe_resolve_edram, sample_dword),
                                     conversion.source_format, conversion.fixed16_scale);
    } else {
      sample_color = XeUnpackColor32(XE_LOAD(xe_resolve_edram, sample_dword),
                                     conversion.source_format, conversion.fixed16_scale);
    }
    color = i == 0u ? sample_color : color + sample_color;
  }
  color *= conversion.factor;
  XE_BRANCH if (conversion.decode_gamma) {
    if (conversion.encode_gamma) {
      uint3 codes = uint3(min(max(color.xyz, 0.0), 1023.0));
      color.x = float(XeLinearCodeToPwlGamma(codes.x)) * (1.0 / 255.0);
      color.y = float(XeLinearCodeToPwlGamma(codes.y)) * (1.0 / 255.0);
      color.z = float(XeLinearCodeToPwlGamma(codes.z)) * (1.0 / 255.0);
    } else {
      color.xyz *= 1.0 / 1023.0;
    }
  }
  return color;
}

uint4 XeResolvePackFixed(float4 color, uint4 bits) {
  return XePackFixed(color, bits, XeResolveDestNumber());
}

#if XE_RESOLVE_DEST_BPP == 8

// 4 pixels of the destination from the channels that they take.
uint XeResolvePack8(float4 values) {
  uint4 packed = XeResolvePackFixed(values, uint4(8u, 8u, 8u, 8u));
  return packed.x | (packed.y << 8u) | (packed.z << 16u) | (packed.w << 24u);
}

#elif XE_RESOLVE_DEST_BPP == 16

uint XeResolvePack16(float4 color) {
  uint value;
  uint4 packed;
  // xenos::TextureFormat.
  switch (XeResolveDestFormat()) {
    case 3u:  // k_1_5_5_5
      packed = XeResolvePackFixed(color, uint4(5u, 5u, 5u, 1u));
      value = packed.x | (packed.y << 5u) | (packed.z << 10u) | (packed.w << 15u);
      break;
    case 4u:  // k_5_6_5
      packed = XeResolvePackFixed(color, uint4(5u, 6u, 5u, 0u));
      value = packed.x | (packed.y << 5u) | (packed.z << 11u);
      break;
    case 5u:  // k_6_5_5
      packed = XeResolvePackFixed(color, uint4(5u, 5u, 6u, 0u));
      value = packed.x | (packed.y << 5u) | (packed.z << 10u);
      break;
    case 10u:  // k_8_8
      packed = XeResolvePackFixed(color, uint4(8u, 8u, 0u, 0u));
      value = packed.x | (packed.y << 8u);
      break;
    case 15u:  // k_4_4_4_4
      packed = XeResolvePackFixed(color, uint4(4u, 4u, 4u, 4u));
      value = packed.x | (packed.y << 4u) | (packed.z << 8u) | (packed.w << 12u);
      break;
    case 24u:  // k_16
      value = XeResolvePackFixed(color, uint4(16u, 0u, 0u, 0u)).x;
      break;
    default:  // k_16_FLOAT
      value = XeFloat2ToHalf(float2(color.x, 0.0));
      break;
  }
  return value;
}

#elif XE_RESOLVE_DEST_BPP == 32

uint XeResolvePack32(float4 color) {
  uint value;
  uint4 packed;
  // xenos::TextureFormat.
  switch (XeResolveDestFormat()) {
    case 6u:   // k_8_8_8_8
    case 14u:  // k_8_8_8_8_A
    case 50u:  // k_8_8_8_8_AS_16_16_16_16
      packed = XeResolvePackFixed(color, uint4(8u, 8u, 8u, 8u));
      value = packed.x | (packed.y << 8u) | (packed.z << 16u) | (packed.w << 24u);
      break;
    case 7u:   // k_2_10_10_10
    case 54u:  // k_2_10_10_10_AS_16_16_16_16
      packed = XeResolvePackFixed(color, uint4(10u, 10u, 10u, 2u));
      value = packed.x | (packed.y << 10u) | (packed.z << 20u) | (packed.w << 30u);
      break;
    case 16u:  // k_10_11_11
    case 55u:  // k_10_11_11_AS_16_16_16_16
      packed = XeResolvePackFixed(color, uint4(11u, 11u, 10u, 0u));
      value = packed.x | (packed.y << 11u) | (packed.z << 22u);
      break;
    case 17u:  // k_11_11_10
    case 56u:  // k_11_11_10_AS_16_16_16_16
      packed = XeResolvePackFixed(color, uint4(10u, 11u, 11u, 0u));
      value = packed.x | (packed.y << 10u) | (packed.z << 21u);
      break;
    case 13u:  // k_16_16_EDRAM
    case 25u:  // k_16_16
      packed = XeResolvePackFixed(color, uint4(16u, 16u, 0u, 0u));
      value = packed.x | (packed.y << 16u);
      break;
    case 31u:  // k_16_16_FLOAT
      value = XeFloat2ToHalf(color.xy);
      break;
    default:  // k_32_FLOAT
      value = asuint(color.x);
      break;
  }
  return value;
}

// The average of every sample of a pixel as 10-bit integers, truncated, in the format of the source.
uint XeResolveAveragePixel32(uint edram_dword, bool is_2_10_10_10, uint sample_count, bool swap) {
  uint row_dwords = 80u * XeResolveScale().x;
  uint4 sum = uint4(0u, 0u, 0u, 0u);
  XE_LOOP for (uint i = 0u; i < sample_count; ++i) {
    uint value = XE_LOAD(xe_resolve_edram, edram_dword + (i & 1u) * row_dwords + (i >> 1u));
    if (is_2_10_10_10) {
      sum += uint4(value & 1023u, (value >> 10u) & 1023u, (value >> 20u) & 1023u,
                   (value >> 30u) * 341u);
    } else {
      uint4 bytes = uint4(value & 255u, (value >> 8u) & 255u, (value >> 16u) & 255u, value >> 24u);
      sum += (bytes << 2u) | (bytes >> 6u);
    }
  }
  sum >>= sample_count >> 1u;
  if (swap) {
    sum = sum.zyxw;
  }
  return is_2_10_10_10 ? (sum.x | (sum.y << 10u) | (sum.z << 20u) | ((sum.w >> 8u) << 30u))
                       : ((sum.x >> 2u) | ((sum.y >> 2u) << 8u) | ((sum.z >> 2u) << 16u) |
                          ((sum.w >> 2u) << 24u));
}

#elif XE_RESOLVE_DEST_BPP == 64

uint2 XeResolvePack64(float4 color) {
  uint2 value;
  uint4 packed;
  // xenos::TextureFormat.
  switch (XeResolveDestFormat()) {
    case 21u:  // k_16_16_16_16_EDRAM
    case 26u:  // k_16_16_16_16
      packed = XeResolvePackFixed(color, uint4(16u, 16u, 16u, 16u));
      value = uint2(packed.x | (packed.y << 16u), packed.z | (packed.w << 16u));
      break;
    case 32u:  // k_16_16_16_16_FLOAT
      value = uint2(XeFloat2ToHalf(color.xy), XeFloat2ToHalf(color.zw));
      break;
    default:  // k_32_32_FLOAT
      value = asuint(color.xy);
      break;
  }
  return value;
}

#endif

void XeResolveFull(uint2 thread_id) {
  uint2 pixel = uint2(thread_id.x << XE_THREAD_PIXELS_LOG2, thread_id.y);
  XE_BRANCH if (pixel.x >= XeResolveWidth()) { return; }
  XeResolveConversion conversion = XeResolveGetConversion();
  uint2 first_covered = XeResolveFirstCoveredPixel();
  uint edram_dword =
      XeEdramSampleDword(uint2(pixel.x, max(pixel.y, first_covered.y)), XeResolveFirstSample());
  uint pixel_stride = XeEdramPixelStrideDwords();
  bool swap = XeResolveDestSwap();
#if XE_RESOLVE_DEST_BPP == 8
  bool has_alpha = XeColorFormatHasAlpha(conversion.source_format);
#endif

#if XE_RESOLVE_DEST_BPP == 32
  bool average_integers = XeResolveAverageIntegers();
  uint4 averages = uint4(0u, 0u, 0u, 0u);
#endif
  float4 colors[XE_THREAD_PIXELS];
  XE_UNROLL for (uint i = 0u; i < XE_THREAD_PIXELS; ++i) {
    uint source_dword = edram_dword + (max(pixel.x + i, first_covered.x) - pixel.x) * pixel_stride;
#if XE_RESOLVE_DEST_BPP == 32
    XE_BRANCH if (average_integers) {
      averages[i] = XeResolveAveragePixel32(
          source_dword, conversion.source_format != XE_COLOR_RT_8_8_8_8, conversion.sample_count,
          swap);
      colors[i] = float4(0.0, 0.0, 0.0, 0.0);
      continue;
    }
#endif
    float4 color = XeResolveLoadColor(source_dword, conversion);
#if XE_RESOLVE_DEST_BPP == 8
    // k_8 is the format of both L8 and A8 textures, and the swap selects alpha.
    if (swap) {
      color.x = has_alpha ? color.w : XeResolveExpBiasFactor();
    }
    colors[i] = color;
#else
    colors[i] = swap ? color.zyxw : color;
#endif
  }

  uint dest_dword = XeResolveDestDword(pixel, XE_BYTES_PER_PIXEL_LOG2, XE_RUN_PIXELS_LOG2);
  uint endian = XeResolveEndian();
#if XE_RESOLVE_DEST_BPP == 8
  XE_STORE2(xe_resolve_dest, dest_dword,
            uint2(XeResolvePack8(float4(colors[0].x, colors[1].x, colors[2].x, colors[3].x)),
                  XeResolvePack8(float4(colors[4].x, colors[5].x, colors[6].x, colors[7].x))));
#elif XE_RESOLVE_DEST_BPP == 16
  uint2 packed = uint2(XeResolvePack16(colors[0]) | (XeResolvePack16(colors[1]) << 16u),
                       XeResolvePack16(colors[2]) | (XeResolvePack16(colors[3]) << 16u));
  // Only k8in16 moves bytes within 16 bits.
  XE_STORE2(xe_resolve_dest, dest_dword,
            XeEndianSwap32(packed.xyxy, endian == 1u ? 1u : 0u).xy);
#elif XE_RESOLVE_DEST_BPP == 32
  uint4 packed = averages;
  XE_BRANCH if (!average_integers) {
    packed = uint4(XeResolvePack32(colors[0]), XeResolvePack32(colors[1]),
                   XeResolvePack32(colors[2]), XeResolvePack32(colors[3]));
  }
  XE_STORE4(xe_resolve_dest, dest_dword, XeEndianSwap32(packed, endian));
#elif XE_RESOLVE_DEST_BPP == 64
  uint4 packed_0 = uint4(XeResolvePack64(colors[0]), XeResolvePack64(colors[1]));
  uint4 packed_1 = uint4(XeResolvePack64(colors[2]), XeResolvePack64(colors[3]));
  XE_STORE4(xe_resolve_dest, dest_dword, XeEndianSwap64(packed_0, endian));
  XE_STORE4(xe_resolve_dest, dest_dword + XeResolveNextRunDwords(pixel, XE_RUN_PIXELS_LOG2),
            XeEndianSwap64(packed_1, endian));
#else
  XE_STORE4(xe_resolve_dest, dest_dword, XeEndianSwap128(asuint(colors[0]), endian));
  XE_STORE4(xe_resolve_dest, dest_dword + XeResolveNextRunDwords(pixel, XE_RUN_PIXELS_LOG2),
            XeEndianSwap128(asuint(colors[1]), endian));
#endif
}

#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
void main() { XeResolveFull(gl_GlobalInvocationID.xy); }
#else
[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) { XeResolveFull(thread_id.xy); }
#endif
