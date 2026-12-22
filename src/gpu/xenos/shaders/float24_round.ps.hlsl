// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/float24_round.ps.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "float24.hlsli"

// Rounds the depth to the nearest 20e4 value, or to the even one of two.
uint XeRoundToFloat24(uint value) {
  value = min(value <= 0x7FFFFFFFu ? value : 0u, 0x3FFFFFF8u);
  uint denormal = ((value & 0x7FFFFFu) | 0x800000u) >> min(113u - (value >> 23u), 24u);
  value = value < 0x38800000u ? denormal : value + 0xC8000000u;
  value += 3u + ((value >> 3u) & 1u);
  return (value >> 3u) & 0xFFFFFFu;
}

// Returns half of the 20e4 value as float32.
uint XeFloat24ToHostDepth(uint value) {
  uint mantissa = value & 0xFFFFFu;
  uint exponent = value >> 20u;
  bool is_denormal = exponent == 0u;
  uint shift = 20u - firstbithigh(mantissa);
  exponent = is_denormal ? 1u - shift : exponent;
  mantissa = is_denormal ? (mantissa << shift) & 0xFFFFFu : mantissa;
  return value != 0u ? ((exponent + 111u) << 23u) | (mantissa << 3u) : 0u;
}

precise float main(XeFloat24Input xe_input) : SV_Depth {
  return asfloat(XeFloat24ToHostDepth(XeRoundToFloat24(XE_GUEST_DEPTH(xe_input))));
}
