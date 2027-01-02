// Averages the samples in the mask of a multisampled color texture. A depth source gives the bits
// of the average depth and of one stencil sample.
#include "copy.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform texture2DMS xe_textures[65536];
layout(set = 1, binding = 0) uniform utexture2DMS xe_stencils[65536];

layout(location = 0) out vec4 xe_out_color;

void main() {
  vec2 offset = gl_FragCoord.xy - vec2(xe_dest_x, xe_dest_y);
  ivec2 texel =
      ivec2(vec2(xe_origin_x, xe_origin_y) + offset * vec2(xe_step_x, xe_step_y));
  if (xe_pack_depth != 0u) {
    uint code = 0u;
    for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
      code += XeGetDepthCode(texelFetch(xe_textures[xe_texture_index], texel, findLSB(mask)).r);
    }
    uint stencil = 0u;
    if (xe_texture_index_1 != 0u) {
      stencil = texelFetch(xe_stencils[xe_texture_index_1], texel, int(xe_stencil_sample)).r;
    }
    xe_out_color = XePackDepth(code / uint(bitCount(xe_sample_mask)), stencil);
    return;
  }
  vec4 color = vec4(0.0);
  for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
    color += XeClampColor(texelFetch(xe_textures[xe_texture_index], texel, findLSB(mask)));
  }
  color /= float(bitCount(xe_sample_mask));
  xe_out_color = color * xe_color_scale;
}
#else
Texture2DMS<float4> xe_textures[65536] : register(t0, space0);
Texture2DMS<uint4> xe_stencils[65536] : register(t0, space1);

float4 main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Target {
  float2 offset = xe_position.xy - float2(xe_dest_x, xe_dest_y);
  int2 texel = int2(float2(xe_origin_x, xe_origin_y) + offset * float2(xe_step_x, xe_step_y));
  if (xe_pack_depth != 0u) {
    uint code = 0u;
    [loop] for (uint depth_mask = xe_sample_mask; depth_mask != 0u; depth_mask &= depth_mask - 1u) {
      code += XeGetDepthCode(xe_textures[xe_texture_index].Load(texel, firstbitlow(depth_mask)).r);
    }
    uint stencil = 0u;
    if (xe_texture_index_1 != 0u) {
      stencil = xe_stencils[xe_texture_index_1].Load(texel, xe_stencil_sample).g;
    }
    return XePackDepth(code / countbits(xe_sample_mask), stencil);
  }
  float4 color = 0.0f;
  [loop] for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
    color += XeClampColor(xe_textures[xe_texture_index].Load(texel, firstbitlow(mask)));
  }
  color /= float(countbits(xe_sample_mask));
  return color * xe_color_scale;
}
#endif
