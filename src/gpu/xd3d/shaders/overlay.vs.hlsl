// Draws the vertices of the overlays, whose origin is the top left corner.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform XeOverlayConstants {
  layout(offset = 24) uint xe_texture_index;
  uint xe_unused_index_1;
  uint xe_unused_index_2;
  uint xe_unused_index_3;
  float xe_scale_x;
  float xe_scale_y;
  float xe_translate_x;
  float xe_translate_y;
};

layout(location = 0) in vec2 xe_position;
layout(location = 1) in vec2 xe_texcoord;
layout(location = 2) in vec4 xe_color;
layout(location = 0) out vec2 xe_out_texcoord;
layout(location = 1) out vec4 xe_out_color;

void main() {
  xe_out_texcoord = xe_texcoord;
  xe_out_color = xe_color;
  vec2 position = xe_position * vec2(xe_scale_x, xe_scale_y) +
                  vec2(xe_translate_x, xe_translate_y);
  gl_Position = vec4(position.x, -position.y, 0.0, 1.0);
}
#else
cbuffer XeOverlayConstants : register(b3, space10) {
  uint4 xe_texture_indices;
  float2 xe_scale;
  float2 xe_translate;
};

struct XeOverlayOutput {
  float2 texcoord : TEXCOORD0;
  float4 color : COLOR0;
  float4 position : SV_Position;
};

XeOverlayOutput main(float2 xe_position : POSITION, float2 xe_texcoord : TEXCOORD,
                     float4 xe_color : COLOR) {
  XeOverlayOutput output;
  output.texcoord = xe_texcoord;
  output.color = xe_color;
  output.position = float4(xe_position * xe_scale + xe_translate, 0.0f, 1.0f);
  return output;
}
#endif
