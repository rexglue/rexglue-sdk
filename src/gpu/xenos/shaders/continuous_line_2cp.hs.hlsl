/**
 * @file        gpu/xenos/shaders/continuous_line_2cp.hs.hlsl
 * @brief       Draws continuously tessellated lines from their two vertices.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// bytecode/d3d12_5_1/continuous_line_2cp_hs.h is built with
// fxc /T hs_5_1 /E main /all_resources_bound /Qstrip_reflect /Qstrip_debug /Qstrip_priv

#include "line_tessellation.hlsli"

XeLineFactors XePatchConstant() { return XeGetLineFactors(xe_tessellation_factor_range.y); }

[domain("isoline")]
[partitioning("fractional_even")]
[outputtopology("line")]
[outputcontrolpoints(2)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeControlPoint, 2> xe_input_patch,
                    uint xe_control_point_id : SV_OutputControlPointID) {
  return xe_input_patch[xe_control_point_id];
}
