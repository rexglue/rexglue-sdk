// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/tessellation_indexed.vs.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "hlsl_glsl.hlsli"
#include "tessellation.hlsli"

XeControlPoint main(uint xe_vertex_id : SV_VertexID) {
  XeControlPoint output;
  uint index = XeEndianSwap32(uint4(xe_vertex_id, 0u, 0u, 0u), xe_vertex_index_endian).x;
  // The console takes 24 bits of the index.
  index = (index + xe_vertex_index_offset) & 0xFFFFFFu;
  output.index = float(clamp(index, xe_vertex_index_min_max.x, xe_vertex_index_min_max.y));
  return output;
}
