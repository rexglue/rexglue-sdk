/**
 * @file        gpu/xenos/shaders/resolve_fast_32bpp_1x2xmsaa_scaled.cs.glsl
 * @brief       Copies single samples of 32 bits from 1x and 2x MSAA at a draw resolution scale.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_RESOLVE_64BPP 0
#define XE_RESOLVE_4X 0
#define XE_RESOLVE_SCALED 1
#include "resolve_fast.hlsli"
