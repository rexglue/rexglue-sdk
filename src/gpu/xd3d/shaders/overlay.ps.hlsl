// Multiplies the texture of an overlay by its color.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform XeOverlayConstants {
  layout(offset = 24) uint xe_texture_index;
};

layout(set = 0, binding = 0) uniform texture2D xe_textures[65536];
layout(set = 3, binding = 0) uniform sampler xe_samplers[1024];

layout(location = 0) in vec2 xe_texcoord;
layout(location = 1) in vec4 xe_color;
layout(location = 0) out vec4 xe_out_color;

void main() {
  xe_out_color = xe_color * textureLod(sampler2D(xe_textures[xe_texture_index], xe_samplers[0]),
                                       xe_texcoord, 0.0);
}
#else
cbuffer XeOverlayConstants : register(b3, space10) {
  uint4 xe_texture_indices;
};

Texture2D<float4> xe_textures[65536] : register(t0, space0);
SamplerState xe_samplers[1024] : register(s0, space3);

float4 main(float2 xe_texcoord : TEXCOORD0, float4 xe_color : COLOR0,
            float4 xe_position : SV_Position) : SV_Target {
  return xe_color * xe_textures[xe_texture_indices.x].SampleLevel(xe_samplers[0], xe_texcoord, 0.0f);
}
#endif
