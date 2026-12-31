// The root constants of the resolve copies. The texture indices come first, as in every pass.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform XeCopyConstants {
  layout(offset = 24) uint xe_texture_index;
  uint xe_texture_index_1;
  uint xe_texture_index_2;
  uint xe_texture_index_3;
  int xe_origin_x;
  int xe_origin_y;
  float xe_step_x;
  float xe_step_y;
  int xe_dest_x;
  int xe_dest_y;
  float xe_color_scale;
  float xe_source_width;
  float xe_source_height;
  uint xe_sample_count;
  uint xe_clamp_color;
  uint xe_sample_mask;
  uint xe_float_depth;
  uint xe_pack_depth;
  uint xe_swap_red_blue;
  uint xe_stencil_sample;
};

// The value that 2_10_10_10_FLOAT stores for a color, without the rounding of red, green and blue.
vec4 XeClampColor(vec4 color) {
  return xe_clamp_color != 0u ? vec4(clamp(color.rgb, 0.0, 31.875),
                                     floor(clamp(color.a, 0.0, 1.0) * 3.0 + 0.5) / 3.0)
                              : color;
}

// The 24 bits that a depth surface stores.
uint XeGetDepthCode(float depth) {
  if (xe_float_depth == 0u) {
    return uint(roundEven(clamp(depth, 0.0, 1.0) * 16777215.0));
  }
  // The 20e4 format is linear below 2^-14.
  return depth < 6.103515625e-05 ? uint(max(depth, 0.0) * 17179869184.0)
                                 : (floatBitsToUint(depth) >> 3u) - 0x7000000u;
}

// The 8_8_8_8 color with the bits of a depth and a stencil value.
vec4 XePackDepth(uint code, uint stencil) {
  vec4 color = vec4(uvec4(stencil, code, code >> 8u, code >> 16u) & 0xFFu) / 255.0;
  return xe_swap_red_blue != 0u ? color.bgra : color;
}
#else
cbuffer XeCopyConstants : register(b3, space10) {
  uint4 xe_texture_indices;
  int xe_origin_x;
  int xe_origin_y;
  float xe_step_x;
  float xe_step_y;
  int xe_dest_x;
  int xe_dest_y;
  float xe_color_scale;
  float xe_source_width;
  float xe_source_height;
  uint xe_sample_count;
  uint xe_clamp_color;
  uint xe_sample_mask;
  uint xe_float_depth;
  uint xe_pack_depth;
  uint xe_swap_red_blue;
  uint xe_stencil_sample;
};
#define xe_texture_index xe_texture_indices.x
#define xe_texture_index_1 xe_texture_indices.y

// The value that 2_10_10_10_FLOAT stores for a color, without the rounding of red, green and blue.
float4 XeClampColor(float4 color) {
  return xe_clamp_color != 0u ? float4(clamp(color.rgb, 0.0f, 31.875f),
                                       floor(saturate(color.a) * 3.0f + 0.5f) / 3.0f)
                              : color;
}

// The 24 bits that a depth surface stores.
uint XeGetDepthCode(float depth) {
  if (xe_float_depth == 0u) {
    return uint(round(saturate(depth) * 16777215.0f));
  }
  // The 20e4 format is linear below 2^-14.
  return depth < 6.103515625e-05f ? uint(max(depth, 0.0f) * 17179869184.0f)
                                  : (asuint(depth) >> 3u) - 0x7000000u;
}

// The 8_8_8_8 color with the bits of a depth and a stencil value.
float4 XePackDepth(uint code, uint stencil) {
  float4 color = float4(uint4(stencil, code, code >> 8u, code >> 16u) & 0xFFu) / 255.0f;
  return xe_swap_red_blue != 0u ? color.bgra : color;
}
#endif
