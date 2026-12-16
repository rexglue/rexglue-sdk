/**
 * @file        gpu/xenos/shaders/resolve_compare.cs.glsl
 * @brief       Resolves 8_8_8_8 to a bit for each component, the result of a comparison.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#include "resolve_compare.hlsli"
