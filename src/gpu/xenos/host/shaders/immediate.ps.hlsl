// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/ui/shaders/immediate.ps.xesl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// Multiplies the texture by the color.
#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform sampler2D xe_immediate_texture;

layout(location = 0) in vec2 xe_texcoord;
layout(location = 1) in vec4 xe_color;
layout(location = 0) out vec4 xe_out_color;

void main() { xe_out_color = xe_color * textureLod(xe_immediate_texture, xe_texcoord, 0.0); }
#else
Texture2D<float4> xe_immediate_texture : register(t0);
SamplerState xe_immediate_sampler : register(s0);

float4 main(float2 xe_texcoord : TEXCOORD, float4 xe_color : COLOR) : SV_Target {
  return xe_color * xe_immediate_texture.SampleLevel(xe_immediate_sampler, xe_texcoord, 0.0f);
}
#endif
