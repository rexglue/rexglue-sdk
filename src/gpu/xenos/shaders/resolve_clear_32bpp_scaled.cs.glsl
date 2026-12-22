/**
 * @file        gpu/xenos/shaders/resolve_clear_32bpp_scaled.cs.glsl
 * @brief       Clears a 32bpp color or a depth target in the EDRAM with resolution scaling.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_RESOLVE_64BPP 0
#define XE_RESOLVE_SCALED 1
#include "resolve_clear.hlsli"
