/**
 * @file        gpu/xenos/texture_tri_clamp.h
 * @brief       The trilinear threshold of a texture fetch constant, on the CPU.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

/** tri_clamp of fetch constant word 5 (GPUTRICLAMP: normal, 1/6, 1/4, 3/8). */
constexpr u32 kTextureTriClampShift = 3;
constexpr u32 kTextureTriClampBits = 2;
/** mip_filter of fetch constant word 3. */
constexpr u32 kTextureMipFilterShift = 23;
constexpr u32 kTextureMipFilterBits = 2;

/** The LOD range within which a level is sampled alone, on each side of it, per tri_clamp. */
constexpr std::array<f32, 4> kTextureTriClampThresholds = {0.0f, 1.0f / 6.0f, 0.25f, 0.375f};
/** 1 / (1 - 2t) and t / (1 - 2t) for the threshold t of each tri_clamp. */
constexpr std::array<f32, 4> kTextureTriClampScales = {1.0f, 1.5f, 2.0f, 4.0f};
constexpr std::array<f32, 4> kTextureTriClampOffsets = {0.0f, 0.25f, 0.5f, 1.5f};

/**
 * The LOD a trilinear threshold leaves: within the threshold t of a level, that level, and between
 * level + t and level + 1 - t, the fraction remapped linearly from [t, 1 - t] to [0, 1].
 */
inline f32 GetTriClampLOD(f32 lod, u32 tri_clamp) {
  tri_clamp &= (UINT32_C(1) << kTextureTriClampBits) - 1;
  f32 level = std::floor(lod);
  f32 weight = std::clamp(
      (lod - level) * kTextureTriClampScales[tri_clamp] - kTextureTriClampOffsets[tri_clamp], 0.0f,
      1.0f);
  return level + weight;
}

/**
 * The tri_clamp of a fetch: that of the fetch constant when the mip filter, the instruction's or
 * else the fetch constant's, is linear, 0 otherwise.
 */
inline u32 GetTextureFetchTriClamp(const xenos::TextureFetch& fetch,
                                   xenos::TextureFilter instr_mip_filter) {
  xenos::TextureFilter mip_filter = instr_mip_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.mip_filter
                                        : instr_mip_filter;
  return mip_filter == xenos::TextureFilter::kLinear ? fetch.tri_clamp : 0;
}

/** The LOD of gradients clamped to this before the threshold, keeping it finite. */
constexpr f32 kTextureTriClampGradientLODMax = 32.0f;

/**
 * The factor gradients take so that the LOD the host computes from them, lod, lands on the LOD the
 * threshold leaves. An LOD outside +-kTextureTriClampGradientLODMax or NaN keeps the gradients.
 */
inline f32 GetTriClampGradientScale(f32 lod, u32 tri_clamp) {
  if (!(std::abs(lod) <= kTextureTriClampGradientLODMax)) {
    return 1.0f;
  }
  return std::exp2(GetTriClampLOD(lod, tri_clamp) - lod);
}

}  // namespace rex::gpu
