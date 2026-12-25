// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/fxaa.cs.hlsl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_FXAA_EDGE_THRESHOLD 0.166f
#define XE_FXAA_EDGE_THRESHOLD_MIN 0.0833f
#ifdef XESL_LANGUAGE_GLSL
#define XE_FXAA_SPAN_MAX 8.0
#include "fxaa.glsli"
#else
#define XE_FXAA_EXTREME 0
#define XE_FXAA_SUBPIX 0.75f
#include "fxaa.hlsli"
#endif
