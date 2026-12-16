/**
 * @file        gpu/xenos/shaders/resolve_full_16bpp.cs.hlsl
 * @brief       Resolves to formats of 16 bits.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#define XE_RESOLVE_DEST_BPP 16
#define XE_RESOLVE_SCALED 0
#include "resolve_full.hlsli"
