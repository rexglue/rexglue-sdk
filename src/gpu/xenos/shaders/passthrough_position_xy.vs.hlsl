// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/passthrough_position_xy.vs.xesl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// Draws the vertices at their positions.
#ifdef XESL_LANGUAGE_GLSL
layout(location = 0) in vec2 xe_position;

void main() { gl_Position = vec4(xe_position, 0.0, 1.0); }
#else
float4 main(float2 xe_position : POSITION) : SV_Position {
  return float4(xe_position, 0.0f, 1.0f);
}
#endif
