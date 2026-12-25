// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/adaptive_quad.hs.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "tessellation.hlsli"

struct XeQuadFactors {
  float edges[4] : SV_TessFactor;
  float inside[2] : SV_InsideTessFactor;
};

// The factors of a patch are those of the edges from point 0 to 1, 1 to 2, 2 to 3 and 3 to 0. The
// first edge of the host is the one from U0V1 to U0V0, from point 3 to 0.
XeQuadFactors XePatchConstant(InputPatch<XeAdaptiveControlPoint, 4> xe_input_patch) {
  XeQuadFactors factors = (XeQuadFactors)0;
  [unroll] for (uint i = 0u; i < 4u; ++i) {
    // Clamped in the vertex shader.
    factors.edges[i] = xe_input_patch[(i + 3u) & 3u].tessellation_factor;
  }
  // The lower factor of the edges along U, then along V.
  factors.inside[0u] = min(factors.edges[1u], factors.edges[3u]);
  factors.inside[1u] = min(factors.edges[0u], factors.edges[2u]);
  return factors;
}

[domain("quad")]
[partitioning("fractional_even")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(1)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeAdaptiveControlPoint, 4> xe_input_patch,
                    uint xe_primitive_id : SV_PrimitiveID) {
  XeControlPoint output;
  uint patch_index = (xe_primitive_id + xe_vertex_index_offset) & 0xFFFFFFu;
  output.index = float(clamp(patch_index, xe_vertex_index_min_max.x, xe_vertex_index_min_max.y));
  return output;
}
