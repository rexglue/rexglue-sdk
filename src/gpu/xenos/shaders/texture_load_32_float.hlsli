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
bool XeComponentsAreFloat() { return (xe_texture_load_conversion & 16u) != 0u; }
// The depth of 24_8.
bool XeComponentsAre24Bits() { return (xe_texture_load_conversion & 32u) != 0u; }

// 10 of each 16 bits are converted in texels of 64 bits.
uint XeGamma32ToLinear(uint value) {
  return XeComponentsLog2() == 1u ? (XeGammaToLinear10(value >> 22u) << 20u) |
                                        (XeGammaToLinear10((value >> 6u) & 0x3FFu) << 4u)
                                  : XeGammaBytesToLinear(value, 15u);
}

uint XeComponentToFloat(uint value, uint component) {
  bool is_gamma = XeTextureLoadIsGamma(component);
  if (XeComponentsAreFloat()) {
    return is_gamma ? XeGamma32ToLinear(value) : value;
  }
  if (XeComponentsAre24Bits()) {
    value >>= 8u;
    if (XeComponentsAreSigned()) {
      return asuint(max(float(int(value << 8u) >> 8) / 8388607.0, -1.0));
    }
    return is_gamma ? asuint(float(XeGammaBytesToLinear(value, 7u)) / (255.0 * 65536.0))
                    : asuint(float(value) / 16777215.0);
  }
  if (XeComponentsAreSigned()) {
    return asuint(max(float(int(value)) * (1.0 / 2147483647.0), -1.0));
  }
  return is_gamma ? asuint(float(XeGamma32ToLinear(value)) / (255.0 * 16777216.0))
                  : asuint(float(value) * (1.0 / 4294967295.0));
}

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
    value.x = XeComponentToFloat(value.x, 0u);
    value.y = XeComponentToFloat(value.y, 1u);
    value.z = XeComponentToFloat(value.z, 2u);
    value.w = 0x3F800000u;
  } else {
    value = XeEndianSwap32(
        XE_LOAD4(xe_texture_load_source, XeTextureLoadSourceDword(block, components_log2 + 2u)),
        XeTextureLoadEndian());
    uint component_mask = (1u << components_log2) - 1u;
    value.x = XeComponentToFloat(value.x, 0u);
    value.y = XeComponentToFloat(value.y, 1u & component_mask);
    value.z = XeComponentToFloat(value.z, 2u & component_mask);
    value.w = XeComponentToFloat(value.w, 3u & component_mask);
  }
  XE_STORE4(xe_texture_load_dest, dest, value);
}
