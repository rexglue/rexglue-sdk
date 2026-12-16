/**
 * @file        gpu/xenos/shaders/texture_load_linear_blocks.hlsli
 * @brief       Decompresses blocks to 16 bits per component and converts gamma to linear.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "texture_load.hlsli"

// GetLoadLinearBlockConversion in pipeline/texture/cache.cpp.
#define XE_BLOCK_DXT1 0u
#define XE_BLOCK_DXT2_3 1u
#define XE_BLOCK_DXT4_5 2u
#define XE_BLOCK_DXT3A 3u
#define XE_BLOCK_DXT5A 4u
#define XE_BLOCK_DXN 5u
#define XE_BLOCK_CTX1 6u

float3 XeUnpack565(uint color) {
  return float3(uint3(color >> 11u, color >> 5u, color) & uint3(31u, 63u, 31u)) /
         float3(31.0, 63.0, 31.0);
}

float4 XeDecodeColor(uint2 block, uint texel, bool is_dxt1) {
  uint2 ends = uint2(block.x & 0xFFFFu, block.x >> 16u);
  uint code = (block.y >> (texel * 2u)) & 3u;
  float3 color_0 = XeUnpack565(ends.x);
  float3 color_1 = XeUnpack565(ends.y);
  if (code < 2u) {
    return float4(code == 0u ? color_0 : color_1, 1.0);
  }
  if (is_dxt1 && ends.x <= ends.y) {
    return code == 2u ? float4((color_0 + color_1) * 0.5, 1.0) : float4(0.0, 0.0, 0.0, 0.0);
  }
  return float4(code == 2u ? (color_0 * 2.0 + color_1) / 3.0 : (color_0 + color_1 * 2.0) / 3.0,
                1.0);
}

float XeDecodeDXT3A(uint2 block, uint texel) {
  return float(((texel < 8u ? block.x : block.y) >> ((texel & 7u) * 4u)) & 15u) / 15.0;
}

float XeDecodeDXT5A(uint2 block, uint texel) {
  float2 ends = float2(float(block.x & 0xFFu), float((block.x >> 8u) & 0xFFu)) / 255.0;
  uint code_bit = 16u + texel * 3u;
  uint code = code_bit >= 32u ? block.y >> (code_bit - 32u) : block.x >> code_bit;
  if (code_bit > 29u && code_bit < 32u) {
    code |= block.y << (32u - code_bit);
  }
  code &= 7u;
  if (code < 2u) {
    return code == 0u ? ends.x : ends.y;
  }
  if (ends.x > ends.y) {
    return (ends.x * float(8u - code) + ends.y * float(code - 1u)) / 7.0;
  }
  if (code < 6u) {
    return (ends.x * float(6u - code) + ends.y * float(code - 1u)) / 5.0;
  }
  return code == 6u ? 0.0 : 1.0;
}

float2 XeDecodeCTX1(uint2 block, uint texel) {
  float2 end_0 = float2(float(block.x & 0xFFu), float((block.x >> 8u) & 0xFFu)) / 255.0;
  float2 end_1 = float2(float((block.x >> 16u) & 0xFFu), float(block.x >> 24u)) / 255.0;
  uint code = (block.y >> (texel * 2u)) & 3u;
  float weight = code < 2u ? float(code) : float(code - 1u) / 3.0;
  return end_0 * (1.0 - weight) + end_1 * weight;
}

XE_TEXTURE_LOAD_MAIN {
  uint3 block = XE_TEXTURE_LOAD_THREAD;
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint format = xe_texture_load_conversion & 7u;
  bool is_16_bytes =
      format == XE_BLOCK_DXT2_3 || format == XE_BLOCK_DXT4_5 || format == XE_BLOCK_DXN;
  uint source = XeTextureLoadSourceDword(block, is_16_bytes ? 4u : 3u);
  uint4 data = uint4(XE_LOAD2(xe_texture_load_source, source), 0u, 0u);
  if (is_16_bytes) {
    data.zw = XE_LOAD2(xe_texture_load_source, source + 2u);
  }
  data = XeEndianSwap32(data, XeTextureLoadEndian());
  for (uint row = 0u; row < 4u; ++row) {
    uint3 host_row = uint3(block.x, block.y * 4u + row, block.z);
    if (host_row.y >= xe_texture_load_height_texels) {
      return;
    }
    uint dest = XeTextureLoadDestDword(host_row, 32u, xe_texture_load_height_texels);
    for (uint x = 0u; x < 4u; ++x) {
      uint texel = row * 4u + x;
      float4 value = float4(0.0, 0.0, 0.0, 0.0);
      if (format == XE_BLOCK_DXT1) {
        value = XeDecodeColor(data.xy, texel, true);
      } else if (format == XE_BLOCK_DXT2_3) {
        value = float4(XeDecodeColor(data.zw, texel, false).xyz, XeDecodeDXT3A(data.xy, texel));
      } else if (format == XE_BLOCK_DXT4_5) {
        value = float4(XeDecodeColor(data.zw, texel, false).xyz, XeDecodeDXT5A(data.xy, texel));
      } else if (format == XE_BLOCK_DXT3A) {
        value = XeDecodeDXT3A(data.xy, texel) * float4(1.0, 1.0, 1.0, 1.0);
      } else if (format == XE_BLOCK_DXT5A) {
        value = XeDecodeDXT5A(data.xy, texel) * float4(1.0, 1.0, 1.0, 1.0);
      } else if (format == XE_BLOCK_DXN) {
        value =
            float2(XeDecodeDXT5A(data.xy, texel), XeDecodeDXT5A(data.zw, texel)).xyyy;
      } else {
        value = XeDecodeCTX1(data.xy, texel).xyyy;
      }
      XE_STORE2(xe_texture_load_dest, dest + x * 2u,
                XeTextureLoadPack16(XeTextureLoadGammaToLinear(value), false));
    }
  }
}
