// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/clear_uint2.ps.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// Fills a target of two 32-bit integers.
cbuffer XeClearConstants : register(b0) {
  uint2 xe_clear_value;
};

uint2 main() : SV_Target { return xe_clear_value; }
