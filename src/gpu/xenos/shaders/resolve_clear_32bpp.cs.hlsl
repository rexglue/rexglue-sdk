/**
 * @file        gpu/xenos/shaders/resolve_clear_32bpp.cs.hlsl
 * @brief       Clears a 32bpp color or a depth target in the EDRAM.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#define XE_RESOLVE_64BPP 0
#define XE_RESOLVE_SCALED 0
#include "resolve_clear.hlsli"
