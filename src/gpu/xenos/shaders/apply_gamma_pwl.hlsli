// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/apply_gamma_pwl.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "apply_gamma.hlsli"

// The base and the delta of 128 segments of red, green and blue.
XE_TEXTURE_BUFFER_UINT(xe_apply_gamma_ramp, 0, 0);

// base + delta * (value % 8) / 8, of 1023 * 64. The multiplication keeps the lowest 6 bits.
float XeApplyPWL(uint value, uint2 segment) {
  return saturate((float(segment.x) + float((value & 7u) * segment.y) * (1.0 / 8.0)) *
                  (1.0 / (64.0 * 1023.0)));
}

float3 XeApplyGamma(float3 color) {
  uint3 value = uint3(color * 1023.0 + 0.5);
  float3 result;
  result.r = XeApplyPWL(value.r, XE_FETCH_BUFFER(xe_apply_gamma_ramp, (value.r >> 3u) * 3u).rg);
  result.g =
      XeApplyPWL(value.g, XE_FETCH_BUFFER(xe_apply_gamma_ramp, (value.g >> 3u) * 3u + 1u).rg);
  result.b =
      XeApplyPWL(value.b, XE_FETCH_BUFFER(xe_apply_gamma_ramp, (value.b >> 3u) * 3u + 2u).rg);
  return result;
}
