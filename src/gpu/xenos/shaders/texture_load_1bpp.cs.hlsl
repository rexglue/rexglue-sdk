/**
 * @file        gpu/xenos/shaders/texture_load_1bpp.cs.hlsl
 * @brief       Loads blocks of 32 texels of 1 bit as 8 bits per texel.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#define XE_TEXTURE_LOAD_SCALED 0
#include "texture_load_1bpp.hlsli"
