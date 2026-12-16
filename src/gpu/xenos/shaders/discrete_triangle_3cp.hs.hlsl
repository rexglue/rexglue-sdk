/**
 * @file        gpu/xenos/shaders/discrete_triangle_3cp.hs.hlsl
 * @brief       Draws discretely tessellated triangles from their three vertices.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// bytecode/d3d12_5_1/discrete_triangle_3cp_hs.h is built with
// fxc /T hs_5_1 /E main /all_resources_bound /Qstrip_reflect /Qstrip_debug /Qstrip_priv

#include "tessellation.hlsli"

struct XeQuadFactors {
  float edges[4] : SV_TessFactor;
  float inside[2] : SV_InsideTessFactor;
};

// A quad that the domain shader folds into rows of triangles.
XeQuadFactors XePatchConstant() {
  float rows = xe_tessellation_factor_range.y;
  float along_rows = rows * 2.0f - 1.0f;
  XeQuadFactors factors;
  factors.edges[0] = along_rows;
  factors.edges[1] = rows;
  factors.edges[2] = along_rows;
  factors.edges[3] = rows;
  factors.inside[0] = rows;
  factors.inside[1] = along_rows;
  return factors;
}

[domain("quad")]
[partitioning("integer")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeControlPoint, 3> xe_input_patch,
                    uint xe_control_point_id : SV_OutputControlPointID) {
  return xe_input_patch[xe_control_point_id];
}
