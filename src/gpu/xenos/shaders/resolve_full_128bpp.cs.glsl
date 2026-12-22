/**
 * @file        gpu/xenos/shaders/resolve_full_128bpp.cs.glsl
 * @brief       Converts colors to 128 bits per pixel.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_RESOLVE_SCALED 0
#include "resolve_full_128bpp.hlsli"
