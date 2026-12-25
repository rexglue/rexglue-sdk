// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/apply_gamma_table.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "apply_gamma.hlsli"

// 256 entries with blue in bits 0 to 9, green in 10 to 19 and red in 20 to 29.
XE_TEXTURE_BUFFER(xe_apply_gamma_ramp, 0, 0);

float3 XeApplyGamma(float3 color) {
  uint3 value = uint3(color * 255.0 + 0.5);
  float3 result;
  result.r = XE_FETCH_BUFFER(xe_apply_gamma_ramp, value.r).b;
  result.g = XE_FETCH_BUFFER(xe_apply_gamma_ramp, value.g).g;
  result.b = XE_FETCH_BUFFER(xe_apply_gamma_ramp, value.b).r;
  return result;
}
