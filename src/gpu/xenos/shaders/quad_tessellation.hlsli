// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/continuous_quad.hlsli
// src/xenia/gpu/shaders/discrete_quad.hlsli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// The shaders that include this define XE_CONTROL_POINTS and XE_PARTITIONING.

#include "tessellation.hlsli"

struct XeQuadFactors {
  float edges[4] : SV_TessFactor;
  float inside[2] : SV_InsideTessFactor;
};

// Each loop reads the constant, as fxc computes a value from outside of a loop for only one of the
// instances of the fork phase.
XeQuadFactors XePatchConstant() {
  XeQuadFactors factors = (XeQuadFactors)0;
  uint i;
  [unroll] for (i = 0u; i < 4u; ++i) {
    factors.edges[i] = xe_tessellation_factor_range.y;
  }
  [unroll] for (i = 0u; i < 2u; ++i) {
    factors.inside[i] = xe_tessellation_factor_range.y;
  }
  return factors;
}

[domain("quad")]
[partitioning(XE_PARTITIONING)]
[outputtopology("triangle_cw")]
[outputcontrolpoints(XE_CONTROL_POINTS)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeControlPoint, XE_CONTROL_POINTS> xe_input_patch,
                    uint xe_control_point_id : SV_OutputControlPointID) {
  return xe_input_patch[xe_control_point_id];
}
