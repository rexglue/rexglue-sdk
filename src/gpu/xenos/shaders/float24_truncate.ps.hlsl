// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/float24_truncate.ps.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "float24.hlsli"

// Truncates the depth to a 20e4 value, which is never higher.
precise float main(XeFloat24Input xe_input) : SV_DepthLessEqual {
  precise uint depth = XE_GUEST_DEPTH(xe_input);
  // 2^-34 is the lowest 20e4 value. From 2^-14 the mantissa has 3 bits less than that of float32,
  // and one less for each lower exponent.
  if (depth >= 0x2E800000u) {
    uint exponent = (depth >> 23u) & 0xFFu;
    uint shift = asuint(max(116 - asint(exponent), 3));
    depth = depth >> shift << shift;
  } else {
    depth = 0u;
  }
  return asfloat(depth) * 0.5f;
}
