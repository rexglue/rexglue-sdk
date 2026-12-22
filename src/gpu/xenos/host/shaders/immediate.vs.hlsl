// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/ui/shaders/immediate.vs.xesl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// Draws the vertices of the immediate drawer, whose origin is the top left corner.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform ImmediateConstants { vec2 xe_coordinate_space_size_inv; };

layout(location = 0) in vec2 xe_position;
layout(location = 1) in vec2 xe_texcoord;
layout(location = 2) in vec4 xe_color;
layout(location = 0) out vec2 xe_out_texcoord;
layout(location = 1) out vec4 xe_out_color;

void main() {
  xe_out_texcoord = xe_texcoord;
  xe_out_color = xe_color;
  gl_Position = vec4(xe_position * xe_coordinate_space_size_inv * 2.0 - 1.0, 0.0, 1.0);
}
#else
cbuffer ImmediateConstants : register(b0) {
  float2 xe_coordinate_space_size_inv;
};

struct XeImmediateOutput {
  float2 texcoord : TEXCOORD;
  float4 color : COLOR;
  float4 position : SV_Position;
};

XeImmediateOutput main(float2 xe_position : POSITION, float2 xe_texcoord : TEXCOORD,
                       float4 xe_color : COLOR) {
  XeImmediateOutput output;
  output.texcoord = xe_texcoord;
  output.color = xe_color;
  output.position =
      float4(xe_position * xe_coordinate_space_size_inv * float2(2.0f, -2.0f) - float2(1.0f, -1.0f),
             0.0f, 1.0f);
  return output;
}
#endif
