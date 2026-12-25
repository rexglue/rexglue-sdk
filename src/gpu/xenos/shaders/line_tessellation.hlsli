// Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>, BSD license in LICENSE

// Factors of the hull shaders of tessellated lines.

#include "tessellation.hlsli"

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
