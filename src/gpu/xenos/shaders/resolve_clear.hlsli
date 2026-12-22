// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/resolve_clear_32bpp.xesli
// src/xenia/gpu/shaders/resolve_clear_64bpp.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_RESOLVE_CLEAR 1
#include "resolve.hlsli"

XE_DEST_VECTORS(uint4, xe_resolve_edram, 0);

// A thread clears 8 samples.
XE_RESOLVE_MAIN {
  uint2 samples_log2 = XeSamplesLog2(XeResolveMSAASamples());
  XE_BRANCH if (XE_RESOLVE_THREAD.x >= XeResolveWidthDiv8() << samples_log2.x) {
    return;
  }
  uint2 position = uint2(XE_RESOLVE_THREAD.x << 3u, XE_RESOLVE_THREAD.y) +
                   (XeResolveEDRAMOffset() << samples_log2);
#if XE_RESOLVE_64BPP
  uint dest = XeEDRAMOffset(position, kXenosMSAASamples_1X, false, 1u, 0u) >> 2u;
  uint4 value = xe_resolve_clear_value.xyxy;
  XE_AT(xe_resolve_edram, dest + 2u) = value;
  XE_AT(xe_resolve_edram, dest + 3u) = value;
#else
  uint dest = XeEDRAMOffset(position, kXenosMSAASamples_1X, XeResolveIsDepth(), 0u, 0u) >> 2u;
  uint4 value = xe_resolve_clear_value.xxxx;
#endif
  XE_AT(xe_resolve_edram, dest) = value;
  XE_AT(xe_resolve_edram, dest + 1u) = value;
}
