/**
 * @file        gpu/xenos/shaders/texture_load_packed.hlsli
 * @brief       Loads up to 4 bit fields of 16 or 32 bits as 4 components of 16 bits.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "texture_load.hlsli"

// GetLoadPackedConversion in pipeline/texture/cache.cpp. The fields follow each other from the lowest bit.
uint XePackedFieldBits(uint component) {
  return (xe_texture_load_conversion >> (component << 2u)) & 15u;
}
uint XePackedBytesLog2() { return ((xe_texture_load_conversion >> 16u) & 1u) + 1u; }
bool XePackedIsSigned() { return (xe_texture_load_conversion & (1u << 17u)) != 0u; }
bool XePackedSwapsYZ() { return (xe_texture_load_conversion & (1u << 19u)) != 0u; }
// The console keeps 16 bits of linear components.
bool XePackedIsTo16() { return (xe_texture_load_conversion & (1u << 24u)) != 0u; }

float XeUnpackField(uint field, uint bits) {
  if (bits == 0u) {
    return 0.0;
  }
  uint unused_bits = 32u - bits;
  if (!XePackedIsSigned()) {
    return float((field << unused_bits) >> unused_bits) / float((1u << bits) - 1u);
  }
  // The lowest value is below -1 and is clamped. A single bit is 0 or -1 of 8 bits.
  float value = float(int(field << unused_bits) >> int(unused_bits));
  return max(value / (bits == 1u ? 127.0 : float((1u << (bits - 1u)) - 1u)), -1.0);
}

float XeUnpackGamma(uint texel, uint component, uint field_start, uint bits) {
  if (XePackedIsTo16()) {
    uint field = (texel >> field_start) & ((1u << bits) - 1u);
    uint value;
    if (XePackedFieldBits(3u) != 0u) {
      // To 1020ths, as 8 bits are.
      field = bits == 10u ? field - (field >> 8u) : field * (bits == 2u ? 340u : 4u);
      value = XeLinearToUNorm16(XeGammaToLinear10(field));
    } else {
      value = XeGamma16ToLinearUNorm16(field << (16u - bits));
    }
    return float(value) / 65535.0;
  }
  // The console converts the bytes of the texel whatever its fields are.
  return float(XeGammaToLinear8((texel >> (component * 8u)) & 0xFFu) << (bits - 8u)) /
         float((1u << bits) - 1u);
}

uint2 XeUnpackTexel(uint texel) {
  float4 value;
  uint bits = XePackedFieldBits(0u);
  value.x = XeUnpackField(texel, bits);
  uint field_start = bits;
  bits = XePackedFieldBits(1u);
  value.y = XeUnpackField(texel >> field_start, bits);
  field_start += bits;
  bits = XePackedFieldBits(2u);
  value.z = XeUnpackField(texel >> field_start, bits);
  field_start += bits;
  bits = XePackedFieldBits(3u);
  // A shift by 32 is not defined.
  value.w = XeUnpackField(texel >> min(field_start, 31u), bits);
  // Components that are not stored repeat the last one that is.
  if (XePackedFieldBits(1u) == 0u) {
    value.y = value.x;
  }
  if (XePackedFieldBits(2u) == 0u) {
    value.z = value.y;
  }
  if (bits == 0u) {
    value.w = value.z;
  }
  if (XePackedSwapsYZ()) {
    value = value.xzyw;
  }
  uint start_y = XePackedFieldBits(0u);
  uint start_z = start_y + XePackedFieldBits(1u);
  if (XeTextureLoadIsGamma(0u)) {
    value.x = XeUnpackGamma(texel, 0u, 0u, XePackedFieldBits(0u));
  }
  if (XeTextureLoadIsGamma(1u)) {
    value.y = XeUnpackGamma(texel, 1u, start_y, XePackedFieldBits(1u));
  }
  if (XeTextureLoadIsGamma(2u)) {
    value.z = XeUnpackGamma(texel, 2u, start_z, XePackedFieldBits(2u));
  }
  if (bits != 0u && XeTextureLoadIsGamma(3u)) {
    value.w = XeUnpackGamma(texel, 3u, start_z + XePackedFieldBits(2u), bits);
  }
  return XeTextureLoadPack16(value, XePackedIsSigned());
}

XE_TEXTURE_LOAD_MAIN {
  uint3 block = uint3(XE_TEXTURE_LOAD_THREAD.x << 2u, XE_TEXTURE_LOAD_THREAD.yz);
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint bytes_log2 = XePackedBytesLog2();
  uint source = XeTextureLoadSourceDword(block, bytes_log2);
  uint4 texels = uint4(0u, 0u, 0u, 0u);
  XE_BRANCH if (bytes_log2 == 2u) {
    texels = XE_LOAD4(xe_texture_load_source, source);
  } else {
    texels.xy = XE_LOAD2(xe_texture_load_source, source);
  }
  texels = XeEndianSwap32(texels, XeTextureLoadEndian());
  if (bytes_log2 == 1u) {
    texels = uint4(texels.x & 0xFFFFu, texels.x >> 16u, texels.y & 0xFFFFu, texels.y >> 16u);
  }
  uint dest = XeTextureLoadDestDword(block, 8u, xe_texture_load_size_blocks.y);
  XE_STORE4(xe_texture_load_dest, dest, uint4(XeUnpackTexel(texels.x), XeUnpackTexel(texels.y)));
  XE_STORE4(xe_texture_load_dest, dest + 4u,
            uint4(XeUnpackTexel(texels.z), XeUnpackTexel(texels.w)));
}
