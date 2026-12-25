// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/ui/shaders/guest_output_triangle_strip_rect.vs.xesl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// A rectangle of 4 vertices. If the constants change, the offsets in the pixel shaders do too.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform TriangleStripRectConstants {
  vec2 xe_triangle_strip_rect_offset;
  // Can be negative.
  vec2 xe_triangle_strip_rect_size;
};

void main() {
  uvec2 corner = (uvec2(gl_VertexIndex) >> uvec2(0u, 1u)) & 1u;
  gl_Position = vec4(xe_triangle_strip_rect_offset + vec2(corner) * xe_triangle_strip_rect_size,
                     0.0, 1.0);
}
#else
cbuffer TriangleStripRectConstants : register(b0) {
  float2 xe_triangle_strip_rect_offset;
  // Can be negative.
  float2 xe_triangle_strip_rect_size;
};

float4 main(uint xe_vertex_id : SV_VertexID) : SV_Position {
  uint2 corner = (uint2(xe_vertex_id, xe_vertex_id) >> uint2(0u, 1u)) & 1u;
  return float4(xe_triangle_strip_rect_offset + float2(corner) * xe_triangle_strip_rect_size, 0.0f,
                1.0f);
}
#endif
