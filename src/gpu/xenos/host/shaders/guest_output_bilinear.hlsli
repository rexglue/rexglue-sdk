// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/ui/shaders/guest_output_bilinear.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "../../shaders/hlsl_glsl.hlsli"
#if XE_GUEST_OUTPUT_DITHER
#include "guest_output_dither.hlsli"
#endif

// Presenter::BilinearConstants, after the constants of guest_output_triangle_strip_rect.vs in GLSL.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform BilinearConstants {
  layout(offset = 16) int2 xe_bilinear_output_offset;
  layout(offset = 24) float2 xe_bilinear_output_size_inv;
};
layout(set = 0, binding = 0) uniform texture2D xe_bilinear_source;
layout(set = 0, binding = 1) uniform sampler xe_bilinear_sampler;
layout(location = 0) out float4 xe_color;
#define XE_SAMPLE_SOURCE(position) \
  textureLod(sampler2D(xe_bilinear_source, xe_bilinear_sampler), position, 0.0)
#else
cbuffer BilinearConstants : register(b0) {
  int2 xe_bilinear_output_offset;
  float2 xe_bilinear_output_size_inv;
};
Texture2D<float4> xe_bilinear_source : register(t0);
SamplerState xe_bilinear_sampler : register(s0);
#define XE_SAMPLE_SOURCE(position) \
  xe_bilinear_source.SampleLevel(xe_bilinear_sampler, position, 0.0f)
#endif

// The colors are not converted to linear for the filter, which would make bright text on a dark
// background too thick.
float4 XeGetBilinearColor(float2 position) {
  uint2 pixel = uint2(int2(position) - xe_bilinear_output_offset);
  float3 color = XE_SAMPLE_SOURCE((float2(pixel) + 0.5) * xe_bilinear_output_size_inv).rgb;
#if XE_GUEST_OUTPUT_DITHER
  // The target can have a float format.
  color = saturate(color + XeDitherOffset(pixel));
#endif
  return float4(color, 1.0);
}

#ifdef XESL_LANGUAGE_GLSL
void main() { xe_color = XeGetBilinearColor(gl_FragCoord.xy); }
#else
float4 main(float4 xe_position : SV_Position) : SV_Target {
  return XeGetBilinearColor(xe_position.xy);
}
#endif
