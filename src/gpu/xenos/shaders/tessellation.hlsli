// Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>, BSD license in LICENSE

// Constants and signatures of the tessellation shaders.

// Where DXBCShaderTranslator::SystemConstants has them.
cbuffer xe_system_cbuffer : register(b0) {
  float2 xe_tessellation_factor_range : packoffset(c0.y);
  uint xe_vertex_index_endian : packoffset(c1.x);
  uint xe_vertex_index_offset : packoffset(c1.y);
  uint2 xe_vertex_index_min_max : packoffset(c1.z);
};

struct XeControlPoint {
  float index : XEVERTEXID;
};

struct XeAdaptiveControlPoint {
  float tessellation_factor : XETESSFACTOR;
};
