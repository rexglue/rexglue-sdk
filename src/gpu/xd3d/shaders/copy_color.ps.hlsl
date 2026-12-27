// Copies a region of a color texture. A count of 2 or more averages that many source texels in each
// direction, otherwise the source is filtered. A depth source gives the bits of its nearest texel.
#include "copy.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform texture2D xe_textures[65536];
layout(set = 1, binding = 0) uniform utexture2D xe_stencils[65536];
layout(set = 3, binding = 0) uniform sampler xe_samplers[1024];

layout(location = 0) out vec4 xe_out_color;

void main() {
  vec2 offset = gl_FragCoord.xy - vec2(xe_dest_x, xe_dest_y);
  vec2 origin = vec2(xe_origin_x, xe_origin_y);
  if (xe_pack_depth != 0u) {
    ivec2 texel = ivec2(origin + offset * vec2(xe_step_x, xe_step_y));
    uint stencil = 0u;
    if (xe_texture_index_1 != 0u) {
      stencil = texelFetch(xe_stencils[xe_texture_index_1], texel, 0).r;
    }
    xe_out_color = XePackDepth(
        XeGetDepthCode(texelFetch(xe_textures[xe_texture_index], texel, 0).r), stencil);
    return;
  }
  vec4 color = vec4(0.0);
  if (xe_sample_count >= 2u) {
    ivec2 base = ivec2(xe_origin_x, xe_origin_y) + ivec2(offset) * int(xe_sample_count);
    for (uint y = 0u; y < xe_sample_count; ++y) {
      for (uint x = 0u; x < xe_sample_count; ++x) {
        color += XeClampColor(texelFetch(xe_textures[xe_texture_index], base + ivec2(x, y), 0));
      }
    }
    color /= float(xe_sample_count * xe_sample_count);
  } else {
    vec2 uv = (origin + offset * vec2(xe_step_x, xe_step_y)) /
              vec2(xe_source_width, xe_source_height);
    color = XeClampColor(textureLod(sampler2D(xe_textures[xe_texture_index], xe_samplers[0]), uv, 0.0));
  }
  xe_out_color = color * xe_color_scale;
}
#else
Texture2D<float4> xe_textures[65536] : register(t0, space0);
Texture2D<uint4> xe_stencils[65536] : register(t0, space1);
SamplerState xe_samplers[1024] : register(s0, space3);

float4 main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Target {
  float2 offset = xe_position.xy - float2(xe_dest_x, xe_dest_y);
  float2 origin = float2(xe_origin_x, xe_origin_y);
  if (xe_pack_depth != 0u) {
    int3 texel = int3(int2(origin + offset * float2(xe_step_x, xe_step_y)), 0);
    uint stencil = 0u;
    if (xe_texture_index_1 != 0u) {
      stencil = xe_stencils[xe_texture_index_1].Load(texel).g;
    }
    return XePackDepth(XeGetDepthCode(xe_textures[xe_texture_index].Load(texel).r), stencil);
  }
  float4 color = 0.0f;
  if (xe_sample_count >= 2u) {
    int2 base = int2(xe_origin_x, xe_origin_y) + int2(offset) * int(xe_sample_count);
    [loop] for (uint y = 0u; y < xe_sample_count; ++y) {
      [loop] for (uint x = 0u; x < xe_sample_count; ++x) {
        color += XeClampColor(xe_textures[xe_texture_index].Load(int3(base + int2(x, y), 0)));
      }
    }
    color /= float(xe_sample_count * xe_sample_count);
  } else {
    float2 uv = (origin + offset * float2(xe_step_x, xe_step_y)) /
                float2(xe_source_width, xe_source_height);
    color = XeClampColor(xe_textures[xe_texture_index].SampleLevel(xe_samplers[0], uv, 0.0f));
  }
  return color * xe_color_scale;
}
#endif
