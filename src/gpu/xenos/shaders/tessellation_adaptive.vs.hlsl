// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/tessellation_adaptive.vs.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "hlsl_glsl.hlsli"
#include "tessellation.hlsli"

// The index buffer holds the factor of an edge as a float. The range is 1 higher too.
XeAdaptiveControlPoint main(uint xe_edge_factor : SV_VertexID) {
  XeAdaptiveControlPoint output;
  uint factor = XeEndianSwap32(uint4(xe_edge_factor, 0u, 0u, 0u), xe_vertex_index_endian).x;
  output.tessellation_factor = clamp(asfloat(factor) + 1.0f, xe_tessellation_factor_range.x,
                                     xe_tessellation_factor_range.y);
  return output;
}
