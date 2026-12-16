/**
 * @file        gpu/xenos/shaders/resolve_full_128bpp_scaled.cs.glsl
 * @brief       Resolves to formats of 128 bits at a draw resolution scale.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_RESOLVE_DEST_BPP 128
#define XE_RESOLVE_SCALED 1
#include "resolve_full.hlsli"
