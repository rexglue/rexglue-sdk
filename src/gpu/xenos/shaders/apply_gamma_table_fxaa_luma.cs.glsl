/**
 * @file        gpu/xenos/shaders/apply_gamma_table_fxaa_luma.cs.glsl
 * @brief       Applies the gamma ramp of 256 entries, with luma for FXAA in alpha.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require

#define XE_APPLY_GAMMA_PWL 0
#define XE_APPLY_GAMMA_FXAA_LUMA 1
#define XE_APPLY_GAMMA_PIXEL 0
#include "apply_gamma.hlsli"
