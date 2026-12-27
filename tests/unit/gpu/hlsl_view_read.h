/**
 * @file        tests/unit/gpu/hlsl_view_read.h
 * @brief       A vertex shader that reads integer texture views through one uint4 table.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

namespace rex::test {

/** The width in texels of every view the shader reads. */
inline constexpr rex::u32 kViewReadWidth = 4;
/** The height in texels of every view the shader reads. */
inline constexpr rex::u32 kViewReadHeight = 2;

/**
 * Vertex n reads texel n % 8 of the view at descriptor index n / 8, row after row, and writes the
 * bits of the four components to the first texture coordinate.
 */
inline constexpr const char* kViewReadVertexShader = R"(
#ifdef __METAL_VERSION__
#define g_ViewTable g_ExactTexture2DDescriptorHeap
#else
#ifdef __spirv__
[[vk::binding(1, 0)]]
#endif
Texture2D<uint4> g_ViewTable[] : register(t0, space5);
#endif
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 oTexCoord0 : TEXCOORD0)
{
    int3 texel = int3(id & 3u, (id >> 2) & 1u, 0);
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    oTexCoord0 = asfloat(g_ViewTable[NonUniformResourceIndex(id >> 3)].Load(texel));
}
)";

}  // namespace rex::test
