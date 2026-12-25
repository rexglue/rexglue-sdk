// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/continuous_triangle.hlsli
// src/xenia/gpu/shaders/discrete_triangle.hlsli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// The shaders that include this define XE_CONTROL_POINTS and XE_PARTITIONING.

#include "tessellation.hlsli"

struct XeTriangleFactors {
  float edges[3] : SV_TessFactor;
  float inside : SV_InsideTessFactor;
};

// Each loop reads the constant, as fxc computes a value from outside of a loop for only one of the
// instances of the fork phase.
XeTriangleFactors XePatchConstant() {
  XeTriangleFactors factors = (XeTriangleFactors)0;
  [unroll] for (uint i = 0u; i < 3u; ++i) {
    factors.edges[i] = xe_tessellation_factor_range.y;
  }
  factors.inside = xe_tessellation_factor_range.y;
  return factors;
}

[domain("tri")]
[partitioning(XE_PARTITIONING)]
[outputtopology("triangle_cw")]
[outputcontrolpoints(XE_CONTROL_POINTS)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeControlPoint, XE_CONTROL_POINTS> xe_input_patch,
                    uint xe_control_point_id : SV_OutputControlPointID) {
  return xe_input_patch[xe_control_point_id];
}
