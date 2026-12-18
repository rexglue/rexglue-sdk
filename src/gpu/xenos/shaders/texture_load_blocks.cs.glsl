/**
 * @file        gpu/xenos/shaders/texture_load_blocks.cs.glsl
 * @brief       Decompresses blocks with the weights of the console.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#version 460
#extension GL_GOOGLE_include_directive : require

#define XE_TEXTURE_LOAD_SCALED 0
#include "texture_load_blocks.hlsli"
