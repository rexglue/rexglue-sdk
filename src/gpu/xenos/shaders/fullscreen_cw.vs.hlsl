// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/fullscreen_cw.vs.xesl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// A clockwise triangle that covers the viewport.
#ifdef XESL_LANGUAGE_GLSL
void main() {
  uvec2 corner = (uvec2(gl_VertexIndex) >> uvec2(0u, 1u)) & 1u;
  gl_Position = vec4(vec2(corner) * 4.0 - 1.0, 0.0, 1.0);
}
#else
float4 main(uint xe_vertex_id : SV_VertexID) : SV_Position {
  return float4(float2((uint2(xe_vertex_id, xe_vertex_id) >> uint2(0u, 1u)) & 1u) *
                        float2(4.0f, -4.0f) +
                    float2(-1.0f, 1.0f),
                0.0f, 1.0f);
}
#endif
