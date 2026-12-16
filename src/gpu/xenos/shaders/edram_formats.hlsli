/**
 * @file        gpu/xenos/shaders/edram_formats.hlsli
 * @brief       Unpacks render target pixels of EDRAM and packs resolve destinations.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// xenos::ColorRenderTargetFormat.
#define XE_COLOR_RT_8_8_8_8 0u
#define XE_COLOR_RT_8_8_8_8_GAMMA 1u
#define XE_COLOR_RT_2_10_10_10 2u
#define XE_COLOR_RT_2_10_10_10_FLOAT 3u
#define XE_COLOR_RT_16_16 4u
#define XE_COLOR_RT_16_16_16_16 5u
#define XE_COLOR_RT_16_16_FLOAT 6u
#define XE_COLOR_RT_16_16_16_16_FLOAT 7u
#define XE_COLOR_RT_2_10_10_10_AS_10_10_10_10 10u
#define XE_COLOR_RT_2_10_10_10_FLOAT_AS_16_16_16_16 12u
#define XE_COLOR_RT_32_FLOAT 14u
#define XE_COLOR_RT_32_32_FLOAT 15u
// 8_8_8_8_GAMMA whose color is unpacked to 10-bit linear codes, only in the shaders.
#define XE_COLOR_RT_8_8_8_8_GAMMA_DECODED 16u

// The 10-bit linear code of a piecewise linear gamma byte, like xenos::PWLGammaByteToLinearCode.
uint XePwlGammaToLinearCode(uint gamma) {
  uint scale = gamma < 64u ? 1u : (gamma < 96u ? 2u : (gamma < 192u ? 4u : 8u));
  uint offset = gamma < 64u ? 0u : (gamma < 96u ? 64u : (gamma < 192u ? 256u : 1024u));
  uint code = gamma * scale - offset;
  return code + ((code * scale) >> 10u);
}

// The piecewise linear gamma byte of a 10-bit linear code, like xenos::LinearCodeToPWLGammaByte.
uint XeLinearCodeToPwlGamma(uint code) {
  if (code < 128u) {
    return code < 64u ? code : (code + 64u) >> 1u;
  }
  return code < 512u ? (code + 256u) >> 2u : (code + 1024u) >> 3u;
}

// A float with 3 exponent and 7 mantissa bits.
float XeFloat7e3ToFloat(uint value) {
  value &= 1023u;
  uint mantissa = value & 127u;
  uint exponent = value >> 7u;
  if (exponent == 0u) {
    // No exponent bias of the smallest normal one below the leading bit of the mantissa.
    uint leading_bit = uint(firstbithigh(mantissa));
    exponent = leading_bit - 6u;
    mantissa = (mantissa << (7u - leading_bit)) & 127u;
  }
  return value == 0u ? 0.0 : asfloat(((exponent + 124u) << 23u) | (mantissa << 16u));
}

// The two 16-bit fixed-point numbers of a dword, from -32 to 32, with the value of their lowest bit.
float2 XeFixed16ToFloat(uint value, float scale) {
  return max(float2(int2(int(value << 16u), int(value)) >> 16) * scale, float2(-32.0, -32.0));
}

// Whether pixels have more than two components, so blue and alpha.
bool XeColorFormatHasAlpha(uint format) {
  return format != XE_COLOR_RT_16_16 && format != XE_COLOR_RT_16_16_FLOAT &&
         format != XE_COLOR_RT_32_FLOAT && format != XE_COLOR_RT_32_32_FLOAT;
}

// Unpacks a pixel of 32 bits.
float4 XeUnpackColor32(uint value, uint format, float fixed16_scale) {
  float4 color = float4(0.0, 0.0, 0.0, 0.0);
  switch (format) {
    case XE_COLOR_RT_8_8_8_8:
    case XE_COLOR_RT_8_8_8_8_GAMMA:
      color = float4((uint4(value, value, value, value) >> uint4(0u, 8u, 16u, 24u)) & 255u) *
              (1.0 / 255.0);
      break;
    case XE_COLOR_RT_8_8_8_8_GAMMA_DECODED:
      color.x = float(XePwlGammaToLinearCode(value & 255u));
      color.y = float(XePwlGammaToLinearCode((value >> 8u) & 255u));
      color.z = float(XePwlGammaToLinearCode((value >> 16u) & 255u));
      color.w = float(value >> 24u) * (1.0 / 255.0);
      break;
    case XE_COLOR_RT_2_10_10_10:
    case XE_COLOR_RT_2_10_10_10_AS_10_10_10_10:
      color = float4((uint4(value, value, value, value) >> uint4(0u, 10u, 20u, 30u)) &
                     uint4(1023u, 1023u, 1023u, 3u)) *
              float4(1.0 / 1023.0, 1.0 / 1023.0, 1.0 / 1023.0, 1.0 / 3.0);
      break;
    case XE_COLOR_RT_2_10_10_10_FLOAT:
    case XE_COLOR_RT_2_10_10_10_FLOAT_AS_16_16_16_16:
      color.x = XeFloat7e3ToFloat(value);
      color.y = XeFloat7e3ToFloat(value >> 10u);
      color.z = XeFloat7e3ToFloat(value >> 20u);
      color.w = float(value >> 30u) * (1.0 / 3.0);
      break;
    case XE_COLOR_RT_16_16:
      color.xy = XeFixed16ToFloat(value, fixed16_scale);
      break;
    case XE_COLOR_RT_16_16_FLOAT:
      color.xy = XeHalf2ToFloat(value);
      break;
    default:
      color.x = asfloat(value);
      break;
  }
  return color;
}

// Unpacks a pixel of 64 bits.
float4 XeUnpackColor64(uint2 value, uint format, float fixed16_scale) {
  float4 color;
  switch (format) {
    case XE_COLOR_RT_16_16_16_16:
      color = float4(XeFixed16ToFloat(value.x, fixed16_scale),
                     XeFixed16ToFloat(value.y, fixed16_scale));
      break;
    case XE_COLOR_RT_16_16_16_16_FLOAT:
      color = float4(XeHalf2ToFloat(value.x), XeHalf2ToFloat(value.y));
      break;
    default:
      color = float4(asfloat(value.x), asfloat(value.y), 0.0, 0.0);
      break;
  }
  return color;
}

// Converts components to integers of up to 16 bits with a xenos::SurfaceNumberFormat, halves up.
uint4 XePackFixed(float4 color, uint4 bits, uint number) {
  uint4 max_unsigned = (uint4(1u, 1u, 1u, 1u) << bits) - 1u;
  float4 max_signed = float4(max_unsigned >> 1u);
  float4 value;
  switch (number) {
    case 1u:  // kSignedRepeatingFraction
      value = min(max(color, -1.0), 1.0) * max_signed;
      break;
    case 2u:  // kUnsignedInteger
      value = min(max(color, 0.0), float4(max_unsigned));
      break;
    case 3u:  // kSignedInteger
      value = min(max(color, -max_signed - 1.0), max_signed);
      break;
    default:
      value = saturate(color) * float4(max_unsigned);
      break;
  }
  return uint4(int4(floor(value + 0.5))) & max_unsigned;
}
