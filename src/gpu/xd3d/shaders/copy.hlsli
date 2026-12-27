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
};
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
};
#define xe_texture_index xe_texture_indices.x
#endif
