// Averages the samples in the mask of a multisampled depth texture. A 20e4 depth averages the
// stored codes.
#include "copy.hlsli"

#ifdef XESL_LANGUAGE_GLSL
layout(set = 0, binding = 0) uniform texture2DMS xe_textures[65536];

uint XeGetDepthCode(float depth) {
  // The format is linear below 2^-14.
  return depth < 6.103515625e-05 ? uint(max(depth, 0.0) * 17179869184.0)
                                 : (floatBitsToUint(depth) >> 3u) - 0x7000000u;
}

float XeGetCodeDepth(uint code) {
  return code < 0x100000u ? float(code) / 17179869184.0
                          : uintBitsToFloat((code + 0x7000000u) << 3u);
}

void main() {
  vec2 offset = gl_FragCoord.xy - vec2(xe_dest_x, xe_dest_y);
  ivec2 texel =
      ivec2(vec2(xe_origin_x, xe_origin_y) + offset * vec2(xe_step_x, xe_step_y));
  float depth = 0.0;
  uint code = 0u;
  for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
    float value = texelFetch(xe_textures[xe_texture_index], texel, findLSB(mask)).r;
    depth += value;
    code += XeGetDepthCode(value);
  }
  uint count = uint(bitCount(xe_sample_mask));
  gl_FragDepth = xe_float_depth != 0u ? XeGetCodeDepth(code / count) : depth / float(count);
}
#else
Texture2DMS<float4> xe_textures[65536] : register(t0, space0);

uint XeGetDepthCode(float depth) {
  // The format is linear below 2^-14.
  return depth < 6.103515625e-05f ? uint(max(depth, 0.0f) * 17179869184.0f)
                                  : (asuint(depth) >> 3u) - 0x7000000u;
}

float XeGetCodeDepth(uint code) {
  return code < 0x100000u ? float(code) / 17179869184.0f : asfloat((code + 0x7000000u) << 3u);
}

float main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Depth {
  float2 offset = xe_position.xy - float2(xe_dest_x, xe_dest_y);
  int2 texel = int2(float2(xe_origin_x, xe_origin_y) + offset * float2(xe_step_x, xe_step_y));
  float depth = 0.0f;
  uint code = 0u;
  [loop] for (uint mask = xe_sample_mask; mask != 0u; mask &= mask - 1u) {
    float value = xe_textures[xe_texture_index].Load(texel, firstbitlow(mask)).r;
    depth += value;
    code += XeGetDepthCode(value);
  }
  uint count = countbits(xe_sample_mask);
  return xe_float_depth != 0u ? XeGetCodeDepth(code / count) : depth / float(count);
}
#endif
