// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/adaptive_triangle.hs.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "tessellation.hlsli"

struct XeTriangleFactors {
  float edges[3] : SV_TessFactor;
  float inside : SV_InsideTessFactor;
};

// The factors of a patch are those of the edges from point 0 to 1, 1 to 2 and 2 to 0. The edges of
// the host are U0 from point 1 to 2, V0 from 2 to 0 and W0 from 0 to 1.
XeTriangleFactors XePatchConstant(InputPatch<XeAdaptiveControlPoint, 3> xe_input_patch) {
  XeTriangleFactors factors = (XeTriangleFactors)0;
  [unroll] for (uint i = 0u; i < 3u; ++i) {
    // Clamped in the vertex shader.
    factors.edges[i] = xe_input_patch[(i + 1u) % 3u].tessellation_factor;
  }
  factors.inside = min(min(factors.edges[0u], factors.edges[1u]), factors.edges[2u]);
  return factors;
}

[domain("tri")]
[partitioning("fractional_even")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(1)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeAdaptiveControlPoint, 3> xe_input_patch,
                    uint xe_primitive_id : SV_PrimitiveID) {
  XeControlPoint output;
  uint patch_index = (xe_primitive_id + xe_vertex_index_offset) & 0xFFFFFFu;
  output.index = float(clamp(patch_index, xe_vertex_index_min_max.x, xe_vertex_index_min_max.y));
  return output;
}
