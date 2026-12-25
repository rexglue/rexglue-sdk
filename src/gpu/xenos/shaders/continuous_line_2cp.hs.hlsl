// Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>, BSD license in LICENSE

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
