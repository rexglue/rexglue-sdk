/**
 * @file        gpu/xenos/shaders/texture_load_1bpp.hlsli
 * @brief       Loads blocks of 32 texels of 1 bit as 8 bits per texel.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "texture_load.hlsli"

// GetLoadBitConversion in pipeline/texture/cache.cpp.
bool XeBitsAreReversed() { return (xe_texture_load_conversion & 1u) != 0u; }
bool XeBitsAreSigned() { return (xe_texture_load_conversion & 2u) != 0u; }

uint4 XeExpandBits(uint bits) {
  uint4 nibbles = (uint4(bits, bits >> 4u, bits >> 8u, bits >> 12u)) & 15u;
  // Bit 0 of a nibble to bit 0, bit 1 to bit 8, bit 2 to bit 16, bit 3 to bit 24.
  uint4 bytes = (nibbles | (nibbles << 7u) | (nibbles << 14u) | (nibbles << 21u)) & 0x01010101u;
  // -1 and 1 as 8 bits.
  return bytes * (XeBitsAreSigned() ? 0x81u : 0xFFu);
}

XE_TEXTURE_LOAD_MAIN {
  uint3 block = XE_TEXTURE_LOAD_THREAD;
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint bits = XeEndianSwap32(
      uint4(XE_LOAD(xe_texture_load_source, XeTextureLoadSourceDword(block, 2u)), 0u, 0u, 0u),
      XeTextureLoadEndian()).x;
  if (XeBitsAreReversed()) {
    // Within each byte.
    bits = ((bits & 0x55555555u) << 1u) | ((bits >> 1u) & 0x55555555u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits >> 2u) & 0x33333333u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits >> 4u) & 0x0F0F0F0Fu);
  }
  uint dest = XeTextureLoadDestDword(block, 32u, xe_texture_load_size_blocks.y);
  XE_STORE4(xe_texture_load_dest, dest, XeExpandBits(bits & 0xFFFFu));
  XE_STORE4(xe_texture_load_dest, dest + 4u, XeExpandBits(bits >> 16u));
}
