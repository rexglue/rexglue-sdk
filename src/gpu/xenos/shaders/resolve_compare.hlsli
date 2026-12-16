/**
 * @file        gpu/xenos/shaders/resolve_compare.hlsli
 * @brief       Resolves 8_8_8_8 to a bit for each component, the result of a comparison.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#define XE_RESOLVE_COMPARE
#define XE_RESOLVE_SCALED 0
#define XE_RESOLVE_EDRAM_SCALED 1
#include "resolve.hlsli"

// 4 bits, red in the lowest one. The reference is the left side of the comparison.
uint XeResolveCompareColor(uint color) {
  uint bits = 0u;
  XE_UNROLL for (uint i = 0u; i < 4u; ++i) {
    uint mask = (xe_resolve_compare_mask >> (i * 8u)) & 255u;
    uint component = (color >> (i * 8u)) & mask;
    uint reference = (xe_resolve_compare_references >> (i * 8u)) & mask;
    // The bits of xenos::CompareFunction.
    uint relation = reference < component ? 1u : (reference == component ? 2u : 4u);
    bits |= ((xe_resolve_compare_functions >> (i * 4u)) & relation) != 0u ? (1u << i) : 0u;
  }
  return bits;
}

// Each thread writes a block of 4x4 pixels.
void XeResolveCompare(uint2 block) {
  uint2 pixel = block << 2u;
  uint2 scale = XeResolveScale();
  XE_BRANCH if (pixel.x * scale.x >= XeResolveWidth()) { return; }
  uint sample_index = XeResolveFirstSample();
  uint rows[4];
  XE_UNROLL for (uint y = 0u; y < 4u; ++y) {
    rows[y] = 0u;
    XE_UNROLL for (uint x = 0u; x < 4u; ++x) {
      // The host pixel in the center of the guest one.
      uint2 host_pixel = (pixel + uint2(x, y)) * scale + (scale >> 1u);
      uint color = XE_LOAD(xe_resolve_edram, XeEdramSampleDword(host_pixel, sample_index));
      rows[y] |= XeResolveCompareColor(color) << (x * 4u);
    }
  }
  uint2 packed = uint2(rows[0] | (rows[1] << 16u), rows[2] | (rows[3] << 16u));
  uint address = xe_resolve_dest_base + XeTiledOffset2D(block + (XeResolveDestOffset() >> 2u),
                                                        XeResolveDestPitchDiv32(), 3u);
  XE_STORE2(xe_resolve_dest, address >> 2u, XeEndianSwap64(packed.xyxy, XeResolveEndian()).xy);
}

#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 32, local_size_y = 2, local_size_z = 1) in;
void main() { XeResolveCompare(gl_GlobalInvocationID.xy); }
#else
[numthreads(32, 2, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) { XeResolveCompare(thread_id.xy); }
#endif
