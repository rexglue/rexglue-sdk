// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/float24_round.ps.hlsl
// src/xenia/gpu/shaders/float24_truncate.ps.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// The outputs of the guest vertex shader before the position.
struct XeFloat24Input {
  float4 interpolators[16] : TEXCOORD0;
  float3 point_parameters : TEXCOORD16;
  sample float4 position : SV_Position;
};

// The guest range of 0 to 1 is 0 to 0.5 on the host, which holds every 20e4 value.
#define XE_GUEST_DEPTH(input) asuint(saturate((input).position.z * 2.0f))
