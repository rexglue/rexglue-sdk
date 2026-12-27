// Copies the first sample in the mask of a multisampled depth texture.
#include "copy.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform texture2DMS xe_textures[65536];

void main() {
  vec2 offset = gl_FragCoord.xy - vec2(xe_dest_x, xe_dest_y);
  ivec2 texel =
      ivec2(vec2(xe_origin_x, xe_origin_y) + offset * vec2(xe_step_x, xe_step_y));
  gl_FragDepth = texelFetch(xe_textures[xe_texture_index], texel, findLSB(xe_sample_mask)).r;
}
#else
Texture2DMS<float4> xe_textures[65536] : register(t0, space0);

float main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Depth {
  float2 offset = xe_position.xy - float2(xe_dest_x, xe_dest_y);
  int2 texel = int2(float2(xe_origin_x, xe_origin_y) + offset * float2(xe_step_x, xe_step_y));
  return xe_textures[xe_texture_index].Load(texel, firstbitlow(xe_sample_mask)).r;
}
#endif
