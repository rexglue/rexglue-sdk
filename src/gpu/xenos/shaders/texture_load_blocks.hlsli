/**
 * @file        gpu/xenos/shaders/texture_load_blocks.hlsli
 * @brief       Decompresses blocks with the weights of the console.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "texture_load.hlsli"

// LoadBlockKind in pipeline/texture/cache.cpp.
#define XE_BLOCK_DXT1 0u
#define XE_BLOCK_DXT2_3 1u
#define XE_BLOCK_DXT4_5 2u
#define XE_BLOCK_DXT3A 3u
#define XE_BLOCK_DXT3A_AS_1_1_1_1 4u
#define XE_BLOCK_DXT5A 5u
#define XE_BLOCK_DXN 6u
#define XE_BLOCK_CTX1 7u

uint XeBlockKind() { return xe_texture_load_conversion & 7u; }
// 16 bits per component, for DXT1, DXT2_3 and DXT4_5 only to keep those of linear components.
bool XeBlockIsTo16() { return (xe_texture_load_conversion & (1u << 3u)) != 0u; }
bool XeBlockIsSigned() { return (xe_texture_load_conversion & (1u << 17u)) != 0u; }

// Components have 5 fractional bits, 255 * 32 being the highest.
uint XeColorWeight(uint code) { return code < 2u ? (code == 0u ? 32u : 0u) : (code == 2u ? 21u : 11u); }

uint XeUnpack565(uint color) {
  uint3 fields = uint3(color >> 11u, color >> 5u, color) & uint3(31u, 63u, 31u);
  fields = uint3((fields.x << 3u) | (fields.x >> 2u), (fields.y << 2u) | (fields.y >> 4u),
                 (fields.z << 3u) | (fields.z >> 2u));
  return fields.x | (fields.y << 8u) | (fields.z << 16u);
}

// 8 bits per component.
uint XeDecodeColor(uint2 block, uint texel, bool is_dxt1) {
  uint end_0 = block.x & 0xFFFFu;
  uint end_1 = block.x >> 16u;
  uint code = (block.y >> (texel * 2u)) & 3u;
  uint color_0 = XeUnpack565(end_0);
  uint color_1 = XeUnpack565(end_1);
  uint weight = XeColorWeight(code);
  if (is_dxt1 && end_0 <= end_1 && code >= 2u) {
    if (code == 3u) {
      return 0u;
    }
    weight = 16u;
  }
  uint red_blue = (color_0 & 0x00FF00FFu) * weight + (color_1 & 0x00FF00FFu) * (32u - weight);
  uint green = (color_0 & 0x0000FF00u) * weight + (color_1 & 0x0000FF00u) * (32u - weight);
  return ((red_blue >> 5u) & 0x00FF00FFu) | ((green >> 5u) & 0x0000FF00u) | 0xFF000000u;
}

uint XeDecodeDXT3A(uint2 block, uint texel) {
  return (((texel < 8u ? block.x : block.y) >> ((texel & 7u) * 4u)) & 15u) * (17u * 32u);
}

uint XeDecodeDXT5A(uint2 block, uint texel) {
  uint end_0 = block.x & 0xFFu;
  uint end_1 = (block.x >> 8u) & 0xFFu;
  uint code_bit = 16u + texel * 3u;
  uint code = code_bit >= 32u ? block.y >> (code_bit - 32u) : block.x >> code_bit;
  if (code_bit > 29u && code_bit < 32u) {
    code |= block.y << (32u - code_bit);
  }
  code &= 7u;
  if (code < 2u) {
    return (code == 0u ? end_0 : end_1) * 32u;
  }
  uint weight;
  if (end_0 > end_1) {
    // 27, 23, 18, 14, 9, 5.
    weight = (0x0A974AFBu >> ((code - 2u) * 5u)) & 31u;
  } else if (code < 6u) {
    // 26, 19, 13, 6.
    weight = (0x0003367Au >> ((code - 2u) * 5u)) & 31u;
  } else {
    return code == 6u ? 0u : 255u * 32u;
  }
  return end_0 * weight + end_1 * (32u - weight);
}

uint2 XeDecodeCTX1(uint2 block, uint texel) {
  // Y before X.
  uint4 ends = uint4(block.x >> 8u, block.x, block.x >> 24u, block.x >> 16u) & 0xFFu;
  uint weight = XeColorWeight((block.y >> (texel * 2u)) & 3u);
  return ends.xy * weight + ends.zw * (32u - weight);
}

// A component of DXT3A, DXT5A, DXN or CTX1 in the host format.
uint XePackComponent(uint value, uint component) {
  bool is_gamma = XeTextureLoadIsGamma(component);
  if (is_gamma) {
    value = XeGammaToLinear10(value >> 3u);
  }
  if (!XeBlockIsTo16()) {
    if (is_gamma) {
      return (value + 8u) >> 4u;
    }
    // Nearest, but between 127 and 128 what the signed view has too.
    uint rounded = (value + 16u) >> 5u;
    return (value >> 5u) == 127u ? 127u : rounded;
  }
  bool is_float = (xe_texture_load_conversion & (1u << 18u)) != 0u;
  if (XeBlockIsSigned()) {
    int number = int(value) - (value >= 128u * 32u ? 256 * 32 : 0);
    uint magnitude = uint(abs(number));
    // Of 16384.
    int fraction = int((magnitude * 129u + (magnitude >= 64u * 32u ? 32u : 16u)) >> 5u);
    fraction = min(fraction, 16384);
    fraction = number < 0 ? -fraction : fraction;
    if (is_float) {
      return XeFloat2ToHalf(float2(float(fraction) / 16384.0, 0.0)) & 0xFFFFu;
    }
    // Multiplied by 32767 / 16384 and rounded.
    return uint(fraction * 2 - (fraction > 8192 ? 1 : 0) + (fraction < -8192 ? 1 : 0)) & 0xFFFFu;
  }
  uint one_log2 = is_gamma ? 4u : 5u;
  // Of 65536.
  uint fraction =
      min((value * 257u + ((value >> one_log2) >= 128u ? 2u : 1u) * (1u << (one_log2 - 1u))) >>
              one_log2,
          65536u);
  if (is_float) {
    return XeFloat2ToHalf(float2(float(fraction) / 65536.0, 0.0)) & 0xFFFFu;
  }
  return fraction - uint(fraction > 32768u);
}

// 16 bits from 8 bits of a component of DXT1, DXT2_3 or DXT4_5.
uint XeExpandComponent(uint value, uint component) {
  value &= 0xFFu;
  value = XeTextureLoadIsGamma(component) ? XeLinearToUNorm16(XeGammaToLinear10(value << 2u))
                                          : value * 257u;
  return (xe_texture_load_conversion & (1u << 18u)) != 0u
             ? XeFloat2ToHalf(float2(float(value) / 65535.0, 0.0)) & 0xFFFFu
             : value;
}
uint2 XeExpandColor(uint value) {
  return uint2(XeExpandComponent(value, 0u) | (XeExpandComponent(value >> 8u, 1u) << 16u),
               XeExpandComponent(value >> 16u, 2u) | (XeExpandComponent(value >> 24u, 3u) << 16u));
}

XE_TEXTURE_LOAD_MAIN {
  uint3 block = XE_TEXTURE_LOAD_THREAD;
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint kind = XeBlockKind();
  bool is_16_bytes = kind == XE_BLOCK_DXT2_3 || kind == XE_BLOCK_DXT4_5 || kind == XE_BLOCK_DXN;
  bool has_4_components = kind < XE_BLOCK_DXT3A || kind == XE_BLOCK_DXT3A_AS_1_1_1_1;
  bool has_2_components = kind == XE_BLOCK_DXN || kind == XE_BLOCK_CTX1;
  uint component_bits = XeBlockIsTo16() ? 16u : 8u;
  bool is_64_bits = has_4_components && XeBlockIsTo16();
  uint texel_bits =
      has_4_components ? 32u : has_2_components ? component_bits * 2u : component_bits;
  uint source = XeTextureLoadSourceDword(block, is_16_bytes ? 4u : 3u);
  uint4 data = uint4(XE_LOAD2(xe_texture_load_source, source), 0u, 0u);
  if (is_16_bytes) {
    data.zw = XE_LOAD2(xe_texture_load_source, source + 2u);
  }
  data = XeEndianSwap32(data, XeTextureLoadEndian());
  uint gamma = xe_texture_load_conversion >> 20u;
  for (uint row = 0u; row < 4u; ++row) {
    uint3 host_row = uint3(block.x, block.y * 4u + row, block.z);
    if (host_row.y >= xe_texture_load_height_texels) {
      return;
    }
    uint4 texels = uint4(0u, 0u, 0u, 0u);
    for (uint x = 0u; x < 4u; ++x) {
      uint texel = row * 4u + x;
      uint value;
      if (kind == XE_BLOCK_DXT3A_AS_1_1_1_1) {
        uint mask = ((texel < 8u ? data.x : data.y) >> ((texel & 7u) * 4u)) & 15u;
        value = ((mask | (mask << 7u) | (mask << 14u) | (mask << 21u)) & 0x01010101u) * 0xFFu;
      } else if (has_4_components) {
        value = XeDecodeColor(is_16_bytes ? data.zw : data.xy, texel, kind == XE_BLOCK_DXT1);
        if (kind != XE_BLOCK_DXT1) {
          uint alpha = kind == XE_BLOCK_DXT2_3 ? XeDecodeDXT3A(data.xy, texel)
                                               : XeDecodeDXT5A(data.xy, texel);
          value = (value & 0x00FFFFFFu) | ((alpha >> 5u) << 24u);
        }
        value = is_64_bits ? value : XeGammaBytesToLinear(value, gamma);
      } else {
        uint2 components;
        if (kind == XE_BLOCK_CTX1) {
          components = XeDecodeCTX1(data.xy, texel);
        } else if (kind == XE_BLOCK_DXT3A) {
          components = uint2(XeDecodeDXT3A(data.xy, texel), 0u);
        } else {
          components.x = XeDecodeDXT5A(data.xy, texel);
          components.y = kind == XE_BLOCK_DXN ? XeDecodeDXT5A(data.zw, texel) : 0u;
        }
        value = XePackComponent(components.x, 0u);
        if (has_2_components) {
          value |= XePackComponent(components.y, 1u) << component_bits;
        }
      }
      uint texel_bit = x * texel_bits;
      uint4 dwords = uint4(0u, 1u, 2u, 3u) * 32u;
      uint dword_bit = texel_bit & ~31u;
      texels |= uint4(uint(dwords.x == dword_bit), uint(dwords.y == dword_bit),
                      uint(dwords.z == dword_bit), uint(dwords.w == dword_bit)) *
                (value << (texel_bit & 31u));
    }
    uint dest = XeTextureLoadDestDword(host_row, is_64_bits ? 32u : texel_bits >> 1u,
                                       xe_texture_load_height_texels);
    if (is_64_bits) {
      XE_STORE4(xe_texture_load_dest, dest,
                uint4(XeExpandColor(texels.x), XeExpandColor(texels.y)));
      XE_STORE4(xe_texture_load_dest, dest + 4u,
                uint4(XeExpandColor(texels.z), XeExpandColor(texels.w)));
    } else if (texel_bits == 32u) {
      XE_STORE4(xe_texture_load_dest, dest, texels);
    } else if (texel_bits == 16u) {
      XE_STORE2(xe_texture_load_dest, dest, texels.xy);
    } else {
      XE_STORE(xe_texture_load_dest, dest, texels.x);
    }
  }
}
