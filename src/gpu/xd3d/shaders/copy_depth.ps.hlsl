// Copies a region of a depth texture, with the nearest source texel for each pixel.
#include "copy.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform texture2D xe_textures[65536];

void main() {
  vec2 offset = gl_FragCoord.xy - vec2(xe_dest_x, xe_dest_y);
  vec2 position = vec2(xe_origin_x, xe_origin_y) + offset * vec2(xe_step_x, xe_step_y);
  gl_FragDepth = texelFetch(xe_textures[xe_texture_index], ivec2(position), 0).r;
}
#else
Texture2D<float4> xe_textures[65536] : register(t0, space0);

float main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Depth {
  float2 offset = xe_position.xy - float2(xe_dest_x, xe_dest_y);
  float2 position = float2(xe_origin_x, xe_origin_y) + offset * float2(xe_step_x, xe_step_y);
  return xe_textures[xe_texture_index].Load(int3(int2(position), 0)).r;
}
#endif
