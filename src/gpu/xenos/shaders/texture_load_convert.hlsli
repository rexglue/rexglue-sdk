// Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>, BSD license in LICENSE

// Loads texels of 8 to 64 bits with the conversions that the console does before it
// filters. The shaders that include this define XE_CONVERT_GROUP, one of the groups below, to
// compile the conversions of the kinds of that group only.

#include "texture_load.hlsli"

// TextureCache::LoadConvertGroup.
#define XE_CONVERT_GROUP_BYTES 0
#define XE_CONVERT_GROUP_WORDS 1
#define XE_CONVERT_GROUP_FLOAT 2
#define XE_CONVERT_GROUP_MPEG_EXPAND 3
#define XE_CONVERT_GROUP_TO_8 4
#define XE_CONVERT_GROUP_REORDER 5

// LoadConvertKind in pipeline/texture/cache.cpp.
#define XE_CONVERT_8 0u
#define XE_CONVERT_2_10_10_10 1u
#define XE_CONVERT_16 2u
#define XE_CONVERT_16_16_16_16 3u
#define XE_CONVERT_16_MPEG 4u
#define XE_CONVERT_16_FLOAT 5u
#define XE_CONVERT_16_EXPAND 6u
// 16 bits to 8 bits per component.
#define XE_CONVERT_1_5_5_5_TO_8 7u
#define XE_CONVERT_5_6_5_TO_8 8u
#define XE_CONVERT_6_5_5_TO_8 9u
#define XE_CONVERT_4_4_4_4_TO_8 10u
// 16 bits with the components in another order, from the lowest one.
#define XE_CONVERT_1_5_5_5_TO_ZYXW 11u
#define XE_CONVERT_5_6_5_TO_ZYX 12u
#define XE_CONVERT_6_5_5_TO_YZX 13u
#define XE_CONVERT_4_4_4_4_TO_ZYXW 14u
#define XE_CONVERT_4_4_4_4_TO_WXYZ 15u

uint XeConvertKind() { return xe_texture_load_conversion & 31u; }
uint XeConvertBytesLog2() { return (xe_texture_load_conversion >> 5u) & 3u; }
bool XeConvertIsSigned() { return (xe_texture_load_conversion & (1u << 17u)) != 0u; }
bool XeConvertIsToFloat16() { return (xe_texture_load_conversion & (1u << 18u)) != 0u; }

#if XE_CONVERT_GROUP == XE_CONVERT_GROUP_MPEG_EXPAND
uint XeConvert16(uint value, uint component) {
  if (XeConvertKind() == XE_CONVERT_16_MPEG) {
    if (XeTextureLoadIsGamma(component)) {
      // The sign of each byte.
      uint bytes = ((value >> 15u) & 1u) * 0xFF00u + ((value >> 7u) & 1u) * 0xFFu;
      return XeFractionToUNorm16(min(bytes + (bytes >> 8u) + uint(bytes != 0u), 65536u));
    }
    return uint(clamp(int(value << 16u) >> 16, -256, 255)) & 0xFFFFu;
  }
  // Fixed-point with 16 bits for the fraction.
  uint exponent = (value >> 10u) & 31u;
  if (exponent >= 30u) {
    value = (value & 0x8000u) | 0x7800u;
  } else if (exponent < 9u) {
    value &= ~((1u << (9u - max(exponent, 1u))) - 1u);
  }
  return value;
}
#elif XE_CONVERT_GROUP == XE_CONVERT_GROUP_FLOAT
uint XeConvert16(uint value, uint component) {
  if (XeTextureLoadIsGamma(component)) {
    // 10 bits are converted in texels of 64 bits.
    if (XeConvertBytesLog2() == 3u) {
      value = XeGammaToLinear10(value >> 6u) << 4u;
    } else {
      value = XeGammaBytesToLinear(value, 3u);
    }
  }
  if ((value & 0x7C00u) == 0x7C00u) {
    // Not infinite, but higher than the host can have.
    value = (value & 0x8000u) | 0x7BFFu;
  }
  return value;
}
#elif XE_CONVERT_GROUP == XE_CONVERT_GROUP_WORDS
uint XeConvert16(uint value, uint component) {
  if (XeTextureLoadIsGamma(component)) {
    // 10 bits are converted in texels of 64 bits.
    if (XeConvertBytesLog2() == 3u) {
      value = XeLinearToUNorm16(XeGammaToLinear10(value >> 6u));
    } else {
      value = XeGamma16ToLinearUNorm16(value);
    }
  }
  if (XeConvertIsToFloat16()) {
    float number = XeConvertIsSigned()
                       ? max(float(int(value << 16u) >> 16) / 32767.0, -1.0)
                       : float(value) / 65535.0;
    value = XeFloat2ToHalf(float2(number, 0.0)) & 0xFFFFu;
  }
  return value;
}
#endif

#if XE_CONVERT_GROUP != XE_CONVERT_GROUP_TO_8
// A source dword from the dword of the texels it is in.
uint XeConvertDword(uint value, uint dword_index) {
#if XE_CONVERT_GROUP == XE_CONVERT_GROUP_BYTES
  uint bytes_log2 = XeConvertBytesLog2();
  uint bytes = xe_texture_load_conversion >> 20u;
  if (bytes_log2 < 2u) {
    bytes = bytes_log2 == 0u ? (bytes & 1u) * 15u : (bytes & 3u) * 5u;
  }
  if ((bytes & 15u) == 0u) {
    return value;
  }
  if (XeConvertKind() == XE_CONVERT_8) {
    return XeGammaBytesToLinear(value, bytes);
  }
  // With a gamma component, the console takes all of them from the bytes.
  value = XeGammaBytesToLinear(value, bytes);
  return ((value & 0xFFu) << 2u) | ((value & 0xFF00u) << 4u) | ((value & 0xFF0000u) << 6u) |
         (value & 0xC0000000u);
#elif XE_CONVERT_GROUP == XE_CONVERT_GROUP_REORDER
  uint kind = XeConvertKind();
  if (kind == XE_CONVERT_1_5_5_5_TO_ZYXW) {
    return (value & 0x83E083E0u) | ((value & 0x001F001Fu) << 10u) | ((value >> 10u) & 0x001F001Fu);
  }
  if (kind == XE_CONVERT_5_6_5_TO_ZYX) {
    return (value & 0x07E007E0u) | ((value & 0x001F001Fu) << 11u) | ((value >> 11u) & 0x001F001Fu);
  }
  if (kind == XE_CONVERT_6_5_5_TO_YZX) {
    return ((value >> 5u) & 0x07FF07FFu) | ((value & 0x001F001Fu) << 11u);
  }
  if (kind == XE_CONVERT_4_4_4_4_TO_ZYXW) {
    return (value & 0xF0F0F0F0u) | ((value & 0x000F000Fu) << 8u) | ((value >> 8u) & 0x000F000Fu);
  }
  return ((value & 0x0FFF0FFFu) << 4u) | ((value >> 12u) & 0x000F000Fu);
#else
  uint bytes_log2 = XeConvertBytesLog2();
  uint component = bytes_log2 == 3u ? (dword_index & 1u) * 2u : 0u;
  return XeConvert16(value & 0xFFFFu, component) |
         (XeConvert16(value >> 16u, bytes_log2 == 1u ? 0u : component + 1u) << 16u);
#endif
}
#endif

#if XE_CONVERT_GROUP == XE_CONVERT_GROUP_TO_8
uint XeExpand5(uint value) { return ((value & 31u) << 3u) | ((value >> 2u) & 7u); }
uint XeExpand6(uint value) { return ((value & 63u) << 2u) | ((value >> 4u) & 3u); }

uint XeConvertTo8(uint value) {
  uint kind = XeConvertKind();
  uint4 components;
  if (kind == XE_CONVERT_4_4_4_4_TO_8) {
    components = (uint4(value, value >> 4u, value >> 8u, value >> 12u) & 15u) * 17u;
  } else {
    components.x = XeExpand5(value);
    if (kind == XE_CONVERT_5_6_5_TO_8) {
      components.y = XeExpand6(value >> 5u);
      components.z = XeExpand5(value >> 11u);
      components.w = components.z;
    } else {
      components.y = XeExpand5(value >> 5u);
      if (kind == XE_CONVERT_6_5_5_TO_8) {
        components.z = XeExpand6(value >> 10u);
        components.w = components.z;
      } else {
        components.z = XeExpand5(value >> 10u);
        components.w = ((value >> 15u) & 1u) * 255u;
      }
    }
  }
  return XeGammaBytesToLinear(
      components.x | (components.y << 8u) | (components.z << 16u) | (components.w << 24u),
      xe_texture_load_conversion >> 20u);
}
#endif

XE_TEXTURE_LOAD_MAIN {
  uint bytes_log2 = XeConvertBytesLog2();
  // TextureCache::LoadShaderInfo::guest_x_blocks_per_thread_log2.
#if XE_CONVERT_GROUP == XE_CONVERT_GROUP_TO_8
  uint texels_log2 = 2u;
#else
  uint texels_log2 = min(3u, 4u - bytes_log2);
#endif
  uint3 block =
      uint3(XE_TEXTURE_LOAD_THREAD.x << texels_log2, XE_TEXTURE_LOAD_THREAD.yz);
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint source = XeTextureLoadSourceDword(block, bytes_log2);
#if XE_CONVERT_GROUP == XE_CONVERT_GROUP_TO_8
  uint4 data = uint4(XE_LOAD2(xe_texture_load_source, source), 0u, 0u);
  data = XeEndianSwap32(data, XeTextureLoadEndian());
  uint dest = XeTextureLoadDestDword(block, 4u, xe_texture_load_size_blocks.y);
  data = uint4(XeConvertTo8(data.x & 0xFFFFu), XeConvertTo8(data.x >> 16u),
               XeConvertTo8(data.y & 0xFFFFu), XeConvertTo8(data.y >> 16u));
  XE_STORE4(xe_texture_load_dest, dest, data);
#else
  bool is_2_dwords = bytes_log2 == 0u;
  uint4 data = uint4(0u, 0u, 0u, 0u);
  XE_BRANCH if (is_2_dwords) {
    data.xy = XE_LOAD2(xe_texture_load_source, source);
  } else {
    data = XE_LOAD4(xe_texture_load_source, source);
  }
  data = XeEndianSwap32(data, XeTextureLoadEndian());
  uint dest =
      XeTextureLoadDestDword(block, 1u << bytes_log2, xe_texture_load_size_blocks.y);
  data.x = XeConvertDword(data.x, 0u);
  data.y = XeConvertDword(data.y, 1u);
  XE_BRANCH if (is_2_dwords) {
    XE_STORE2(xe_texture_load_dest, dest, data.xy);
  } else {
    data.z = XeConvertDword(data.z, 2u);
    data.w = XeConvertDword(data.w, 3u);
    XE_STORE4(xe_texture_load_dest, dest, data);
  }
#endif
}
