/**
 * @file        kernel/shim/function.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <string_view>

#include <rex/ppc/hook.h>
#include <rex/kernel/shim.h>

namespace rex::kernel::shim {

/**
 * The functions whose address the XD3D renderer requires in [shim], or 0 when the title does not
 * contain the function.
 */
inline constexpr std::array<std::string_view, 29> kXD3DRequiredFunctions = {
    "Direct3D_CreateDevice",
    "D3DDevice_Swap",
    "D3DDevice_CreateTexture",
    "D3DDevice_CreateSurface",
    "D3DDevice_CreateVertexBuffer",
    "D3DDevice_CreateIndexBuffer",
    "D3DDevice_CreateVertexShader",
    "D3DDevice_CreatePixelShader",
    "D3DDevice_CreateVertexDeclaration",
    "D3DDevice_SetTexture",
    "D3DDevice_SetStreamSource",
    "D3DDevice_SetIndices",
    "D3DDevice_SetVertexShader",
    "D3DDevice_SetPixelShader",
    "D3DDevice_SetVertexDeclaration",
    "D3DDevice_SetRenderTarget",
    "D3DDevice_SetDepthStencilSurface",
    "D3DDevice_SetViewport",
    "D3DDevice_Clear",
    "D3DDevice_DrawVertices",
    "D3DDevice_DrawIndexedVertices",
    "D3DDevice_Resolve",
    "D3DDevice_SetRenderState_ZEnable",
    "D3DDevice_SetRenderState_StencilEnable",
    "D3DDevice_SetRenderState_ColorWriteEnable",
    "D3DDevice_SetRenderState_ColorWriteEnable1",
    "D3DDevice_SetRenderState_ColorWriteEnable2",
    "D3DDevice_SetRenderState_ColorWriteEnable3",
    "D3DDevice_SetRenderState_AlphaBlendEnable",
};
static_assert(std::ranges::all_of(kXD3DRequiredFunctions, IsRegistered),
              "kXD3DRequiredFunctions: a name is not in the shim registry");

}  // namespace rex::kernel::shim

namespace rex::kernel::xd3d {

/** A Direct3D shim that runs on a thread, linked to the shim it interrupted. */
struct ShimFrame;

/** Returns the innermost Direct3D shim running on the calling thread, null for none. */
ShimFrame* GetShimFrame() noexcept;

/**
 * Replaces the shim chain of the calling thread.
 *
 * @param frame The innermost frame of the chain, null for none.
 */
void SetShimFrame(ShimFrame* frame) noexcept;

}  // namespace rex::kernel::xd3d

/**
 * Defines a shim function and its hook symbol `rexshim_<NAME>` at namespace scope. The name must
 * be in the shim registry.
 *
 * @param ... The parameter list.
 *
 * @code
 * REX_SHIM_FN(memcpy, void*, void* dst, const void* src, u32 count) {
 *   return std::memcpy(dst, src, count);
 * }
 * @endcode
 */
#define REX_SHIM_FN(NAME, RET, ...)                                          \
  static_assert(::rex::kernel::shim::IsRegistered(#NAME),                    \
                "REX_SHIM_FN(" #NAME "): name is not in the shim registry"); \
  static RET NAME##_shim(__VA_ARGS__);                                       \
  REX_HOOK(rexshim_##NAME, NAME##_shim)                                      \
  static RET NAME##_shim(__VA_ARGS__)

/**
 * Defines a shim function that reads the PPC context.
 *
 * @code
 * REX_SHIM_FN_RAW(SwitchToFiber) {
 *   ctx.r3.u64 = 0;
 * }
 * @endcode
 */
#define REX_SHIM_FN_RAW(NAME)                                                    \
  static_assert(::rex::kernel::shim::IsRegistered(#NAME),                        \
                "REX_SHIM_FN_RAW(" #NAME "): name is not in the shim registry"); \
  REX_HOOK_RAW(rexshim_##NAME)
