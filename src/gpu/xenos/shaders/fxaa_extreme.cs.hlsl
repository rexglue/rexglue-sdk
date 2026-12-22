// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/fxaa_extreme.cs.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_FXAA_EXTREME 1
#define XE_FXAA_SUBPIX 1.0f
#define XE_FXAA_EDGE_THRESHOLD 0.063f
#define XE_FXAA_EDGE_THRESHOLD_MIN 0.0312f
#include "fxaa.hlsli"
