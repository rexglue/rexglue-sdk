/**
 * @file        gpu/xenos/shaders/line_tessellation.hlsli
 * @brief       Constants and signatures of the hull shaders of tessellated lines.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Where DXBCShaderTranslator::SystemConstants has them.
cbuffer xe_system_cbuffer : register(b0) {
  float2 xe_tessellation_factor_range : packoffset(c0.y);
  uint xe_vertex_index_offset : packoffset(c1.y);
  uint2 xe_vertex_index_min_max : packoffset(c1.z);
};

struct XeControlPoint {
  float index : XEVERTEXID;
};

struct XeAdaptiveControlPoint {
  float tessellation_factor : XETESSFACTOR;
};

// The density factor, the number of isolines, then the detail factor, the segments of each.
struct XeLineFactors {
  float edges[2] : SV_TessFactor;
};

// A line is one isoline, split by the factor of its only edge.
XeLineFactors XeGetLineFactors(float tessellation_factor) {
  XeLineFactors factors;
  factors.edges[0] = 1.0f;
  factors.edges[1] = tessellation_factor;
  return factors;
}
