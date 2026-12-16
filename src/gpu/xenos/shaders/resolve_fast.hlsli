/**
 * @file        gpu/xenos/shaders/resolve_fast.hlsli
 * @brief       Resolve copies of single samples without conversion.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// XE_RESOLVE_64BPP, XE_RESOLVE_4X and XE_RESOLVE_SCALED are 0 or 1.

#include "resolve.hlsli"

// Each thread copies 32 bytes in two runs.
#if XE_RESOLVE_64BPP
#define XE_RUN_PIXELS_LOG2 1u
#else
#define XE_RUN_PIXELS_LOG2 2u
#endif

uint4 XeResolveLoadRun(uint2 pixel) {
  uint edram_dword = XeEdramSampleDword(pixel, XeResolveFirstSample());
#if XE_RESOLVE_64BPP
#if XE_RESOLVE_4X
  return uint4(XE_LOAD2(xe_resolve_edram, edram_dword), XE_LOAD2(xe_resolve_edram, edram_dword + 4u));
#else
  return XE_LOAD4(xe_resolve_edram, edram_dword);
#endif
#else
#if XE_RESOLVE_4X
  return uint4(XE_LOAD(xe_resolve_edram, edram_dword), XE_LOAD(xe_resolve_edram, edram_dword + 2u),
               XE_LOAD(xe_resolve_edram, edram_dword + 4u),
               XE_LOAD(xe_resolve_edram, edram_dword + 6u));
#else
  return XE_LOAD4(xe_resolve_edram, edram_dword);
#endif
#endif
}

// Exchanges red and blue.
uint4 XeResolveSwap(uint4 pixels) {
  uint format = XeEdramFormat();
#if XE_RESOLVE_64BPP
  if (format == 5u || format == 7u) {
    pixels = (pixels & 0xFFFF0000u) | (pixels.yxwz & 0xFFFFu);
  }
#else
  if (format <= 1u) {
    pixels = (pixels & 0xFF00FF00u) | ((pixels & 0xFFu) << 16u) | ((pixels >> 16u) & 0xFFu);
  } else if (format == 2u || format == 3u || format == 10u || format == 12u) {
    pixels = (pixels & 0xC00FFC00u) | ((pixels & 0x3FFu) << 20u) | ((pixels >> 20u) & 0x3FFu);
  }
#endif
  return pixels;
}

uint4 XeResolveConvertRun(uint4 pixels) {
  XE_BRANCH if (XeResolveDestSwap()) { pixels = XeResolveSwap(pixels); }
#if XE_RESOLVE_64BPP
  return XeEndianSwap64(pixels, XeResolveEndian());
#else
  return XeEndianSwap32(pixels, XeResolveEndian());
#endif
}

void XeResolveFast(uint2 thread_id) {
  uint2 pixel = uint2(thread_id.x << (XE_RUN_PIXELS_LOG2 + 1u), thread_id.y);
  XE_BRANCH if (pixel.x >= XeResolveWidth()) { return; }
  uint run_pixels = 1u << XE_RUN_PIXELS_LOG2;
  uint2 source = pixel;
#if XE_RESOLVE_SCALED
  uint2 first_covered = XeResolveFirstCoveredPixel();
  source.y = max(source.y, first_covered.y);
#endif
  uint4 run_0 = XeResolveLoadRun(source);
  uint4 run_1 = XeResolveLoadRun(uint2(source.x + run_pixels, source.y));
#if XE_RESOLVE_SCALED
  XE_BRANCH if (pixel.x == 0u && first_covered.x != 0u) {
#if XE_RESOLVE_64BPP
    if (first_covered.x >= 2u) {
      if (first_covered.x >= 3u) {
        run_1.xy = run_1.zw;
      }
      run_0.zw = run_1.xy;
    }
    run_0.xy = run_0.zw;
#else
    if (first_covered.x >= 2u) {
      if (first_covered.x >= 3u) {
        run_0.z = run_0.w;
      }
      run_0.y = run_0.z;
    }
    run_0.x = run_0.y;
#endif
  }
#endif
#if XE_RESOLVE_64BPP
  uint dest_dword = XeResolveDestDword(pixel, 3u, XE_RUN_PIXELS_LOG2);
#else
  uint dest_dword = XeResolveDestDword(pixel, 2u, XE_RUN_PIXELS_LOG2);
#endif
  XE_STORE4(xe_resolve_dest, dest_dword, XeResolveConvertRun(run_0));
  XE_STORE4(xe_resolve_dest, dest_dword + XeResolveNextRunDwords(pixel, XE_RUN_PIXELS_LOG2),
            XeResolveConvertRun(run_1));
}

#ifdef XESL_LANGUAGE_GLSL
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
void main() { XeResolveFast(gl_GlobalInvocationID.xy); }
#else
[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) { XeResolveFast(thread_id.xy); }
#endif
