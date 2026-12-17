/**
 * @file        gpu/xenos/shaders/texture_load_32_float_scaled.cs.hlsl
 * @brief       Loads 32-bit integers, or 3 floats, as 32-bit floats.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#define XE_TEXTURE_LOAD_SCALED 1
#include "texture_load_32_float.hlsli"
