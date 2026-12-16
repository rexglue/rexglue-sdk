/**
 * @file        gpu/xenos/shaders/texture_load_signed_blocks.hlsli
 * @brief       Decompresses signed DXN, DXT5A and DXT3A_AS_1_1_1_1 blocks to 8 bits per component.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "texture_load.hlsli"

// The conversions of signed blocks in pipeline/texture/cache.cpp.
bool XeBlocksAreDXN() { return (xe_texture_load_conversion & 1u) != 0u; }
bool XeBlocksAre1111() { return (xe_texture_load_conversion & 2u) != 0u; }
bool XeComponentsAreReversed() { return (xe_texture_load_conversion & 4u) != 0u; }

int XeSignExtend8(uint value) { return int(value << 24u) >> 24; }

uint XeToSNorm8(float value) {
  return uint(int(value >= 0.0f ? value + 0.5f : value - 0.5f)) & 0xFFu;
}

// Four texels of a row as 8 bits each, for a block with the low word first.
uint XeDXT5ARow(uint2 block, uint row) {
  int2 ends = max(int2(XeSignExtend8(block.x), XeSignExtend8(block.x >> 8u)), int2(-127, -127));
  bool has_8_steps = ends.x > ends.y;
  uint codes;
  if (row == 0u) {
    codes = block.x >> 16u;
  } else if (row == 1u) {
    codes = (block.x >> 28u) | (block.y << 4u);
  } else {
    codes = block.y >> (row == 2u ? 8u : 20u);
  }
  uint result = 0u;
  for (uint i = 0u; i < 4u; ++i) {
    uint code = (codes >> (3u * i)) & 7u;
    float value;
    if (code < 2u) {
      value = float(code == 0u ? ends.x : ends.y);
    } else if (has_8_steps) {
      value = float(ends.x * int(8u - code) + ends.y * int(code - 1u)) / 7.0f;
    } else if (code < 6u) {
      value = float(ends.x * int(6u - code) + ends.y * int(code - 1u)) / 5.0f;
    } else {
      value = code == 6u ? -127.0f : 127.0f;
    }
    result |= XeToSNorm8(value) << (8u * i);
  }
  return result;
}

// The low or the high two texels of two rows of 8 bits as 8 + 8 bits.
uint XeInterleave8(uint x, uint y, uint shift) {
  x >>= shift;
  y >>= shift;
  return (x & 0xFFu) | ((x & 0xFF00u) << 8u) | ((y & 0xFFu) << 8u) | ((y & 0xFF00u) << 16u);
}

XE_TEXTURE_LOAD_MAIN {
  uint3 block = XE_TEXTURE_LOAD_THREAD;
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint source = XeTextureLoadSourceDword(block, XeBlocksAreDXN() ? 4u : 3u);
  uint4 data = uint4(XE_LOAD2(xe_texture_load_source, source), 0u, 0u);
  if (XeBlocksAreDXN()) {
    data.zw = XE_LOAD2(xe_texture_load_source, source + 2u);
  }
  data = XeEndianSwap32(data, XeTextureLoadEndian());
  uint bytes_per_row = XeBlocksAre1111() ? 16u : XeBlocksAreDXN() ? 8u : 4u;
  for (uint row = 0u; row < 4u; ++row) {
    uint3 host_row = uint3(block.x, block.y * 4u + row, block.z);
    if (host_row.y >= xe_texture_load_height_texels) {
      return;
    }
    uint dest = XeTextureLoadDestDword(host_row, bytes_per_row, xe_texture_load_height_texels);
    if (XeBlocksAre1111()) {
      uint bits = (row < 2u ? data.x : data.y) >> ((row & 1u) * 16u);
      uint4 texels = uint4(bits, bits >> 4u, bits >> 8u, bits >> 12u) & 15u;
      if (XeComponentsAreReversed()) {
        texels = ((texels & 5u) << 1u) | ((texels >> 1u) & 5u);
        texels = ((texels & 3u) << 2u) | (texels >> 2u);
      }
      texels = (texels | (texels << 7u) | (texels << 14u) | (texels << 21u)) & 0x01010101u;
      // -1 as 8 bits.
      XE_STORE4(xe_texture_load_dest, dest, texels * 0x81u);
    } else if (XeBlocksAreDXN()) {
      uint x = XeDXT5ARow(data.xy, row);
      uint y = XeDXT5ARow(data.zw, row);
      XE_STORE2(xe_texture_load_dest, dest,
                uint2(XeInterleave8(x, y, 0u), XeInterleave8(x, y, 16u)));
    } else {
      XE_STORE(xe_texture_load_dest, dest, XeDXT5ARow(data.xy, row));
    }
  }
}
