/**
 * @file        gpu/xenos/shaders/resolve_full_128bpp_scaled.cs.glsl
 * @brief       Converts colors to 128 bits per pixel with resolution scaling.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_RESOLVE_SCALED 1
#include "resolve_full_128bpp.hlsli"
