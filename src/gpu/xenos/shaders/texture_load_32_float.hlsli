/**
 * @file        gpu/xenos/shaders/texture_load_32_float.hlsli
 * @brief       Loads 32-bit integers, or 3 floats, as 32-bit floats.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "texture_load.hlsli"

// GetLoadInteger32Conversion in pipeline/texture/cache.cpp.
uint XeComponentsLog2() { return xe_texture_load_conversion & 3u; }
bool XeComponentsAreSigned() { return (xe_texture_load_conversion & 4u) != 0u; }
// 3 floats, which only linear textures can have.
bool XeIsFloat3() { return (xe_texture_load_conversion & 8u) != 0u; }

XE_TEXTURE_LOAD_MAIN {
  uint components_log2 = XeComponentsLog2();
  uint3 block =
      uint3(XE_TEXTURE_LOAD_THREAD.x << (2u - components_log2), XE_TEXTURE_LOAD_THREAD.yz);
  if (!XeTextureLoadIsInBounds(block)) {
    return;
  }
  uint dest =
      XeTextureLoadDestDword(block, 4u << components_log2, xe_texture_load_size_blocks.y);
  uint4 value;
  XE_BRANCH if (XeIsFloat3()) {
    uint source = ((block.z * xe_texture_load_guest_z_stride_block_rows_aligned + block.y) *
                       xe_texture_load_guest_pitch_aligned +
                   block.x * 12u + xe_texture_load_guest_offset) >>
                  2u;
    value.xy = XE_LOAD2(xe_texture_load_source, source);
    value.z = XE_LOAD(xe_texture_load_source, source + 2u);
    value.w = 0u;
    value = XeEndianSwap32(value, XeTextureLoadEndian());
    value.w = 0x3F800000u;
  } else {
    value = XeEndianSwap32(
        XE_LOAD4(xe_texture_load_source, XeTextureLoadSourceDword(block, components_log2 + 2u)),
        XeTextureLoadEndian());
    if (XeComponentsAreSigned()) {
      value = asuint(max(float4(int4(value)) * (1.0 / 2147483647.0), float4(-1.0, -1.0, -1.0, -1.0)));
    } else {
      value = asuint(float4(value) * (1.0 / 4294967295.0));
    }
  }
  XE_STORE4(xe_texture_load_dest, dest, value);
}
