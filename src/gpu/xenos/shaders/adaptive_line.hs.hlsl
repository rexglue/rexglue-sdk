/**
 * @file        gpu/xenos/shaders/adaptive_line.hs.hlsl
 * @brief       Draws line patches, each with the tessellation factor of its edge.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// bytecode/d3d12_5_1/adaptive_line_hs.h is built with
// fxc /T hs_5_1 /E main /all_resources_bound /Qstrip_reflect /Qstrip_debug /Qstrip_priv

#include "line_tessellation.hlsli"

XeLineFactors XePatchConstant(InputPatch<XeAdaptiveControlPoint, 1> xe_input_patch) {
  // Already clamped in the vertex shader.
  return XeGetLineFactors(xe_input_patch[0].tessellation_factor);
}

[domain("isoline")]
[partitioning("fractional_even")]
[outputtopology("line")]
[outputcontrolpoints(1)]
[patchconstantfunc("XePatchConstant")]
XeControlPoint main(InputPatch<XeAdaptiveControlPoint, 1> xe_input_patch,
                    uint xe_primitive_id : SV_PrimitiveID) {
  XeControlPoint output;
  uint patch_index = (xe_primitive_id + xe_vertex_index_offset) & 0xFFFFFFu;
  output.index = float(clamp(patch_index, xe_vertex_index_min_max.x, xe_vertex_index_min_max.y));
  return output;
}
