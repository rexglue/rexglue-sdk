/**
 * @file        gpu/xenos/shaders/texture_load_packed_scaled.cs.glsl
 * @brief       Loads up to 4 bit fields of 16 or 32 bits as 4 components of 16 bits.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_TEXTURE_LOAD_SCALED 1
#include "texture_load_packed.hlsli"
