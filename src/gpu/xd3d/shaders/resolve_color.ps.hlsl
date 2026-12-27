// Averages the samples in the mask of a multisampled color texture.
#include "copy.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform texture2DMS xe_textures[65536];

layout(location = 0) out vec4 xe_out_color;

void main() {
  vec2 offset = gl_FragCoord.xy - vec2(xe_dest_x, xe_dest_y);
  ivec2 texel =
      ivec2(vec2(xe_origin_x, xe_origin_y) + offset * vec2(xe_step_x, xe_step_y));
  vec4 color = vec4(0.0);
  for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
    vec4 value = texelFetch(xe_textures[xe_texture_index], texel, findLSB(mask));
    color += xe_clamp_color != 0u ? vec4(clamp(value.rgb, 0.0, 31.875), value.a) : value;
  }
  color /= float(bitCount(xe_sample_mask));
  xe_out_color = color * xe_color_scale;
}
#else
Texture2DMS<float4> xe_textures[65536] : register(t0, space0);

float4 main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Target {
  float2 offset = xe_position.xy - float2(xe_dest_x, xe_dest_y);
  int2 texel = int2(float2(xe_origin_x, xe_origin_y) + offset * float2(xe_step_x, xe_step_y));
  float4 color = 0.0f;
  [loop] for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
    float4 value = xe_textures[xe_texture_index].Load(texel, firstbitlow(mask));
    color += xe_clamp_color != 0u ? float4(clamp(value.rgb, 0.0f, 31.875f), value.a) : value;
  }
  color /= float(countbits(xe_sample_mask));
  return color * xe_color_scale;
}
#endif
