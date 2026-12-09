/**
 * @file        gpu/xenos/pipeline/texture/host_extent.h
 * @brief       Host texture sizes under resolution scaling, upload copy extents and generated mips.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <bit>

#include <rex/math.h>
#include <rex/types.h>
#include <rex/xenos/texture.h>

namespace rex::gpu {

struct TextureHostExtent {
  u32 width;
  u32 height;
  u32 depth_or_array_size;
};

/** The host size of a texture: scaled resolves are larger by the draw resolution scale. */
constexpr TextureHostExtent GetTextureHostExtent(u32 width, u32 height, u32 depth_or_array_size,
                                                 bool scaled_resolve, u32 scale_x, u32 scale_y) {
  if (scaled_resolve) {
    width *= scale_x;
    height *= scale_y;
  }
  return {width, height, depth_or_array_size};
}

/** One axis of a host mip: the scaled base reduced to the level, at least 1. */
constexpr u32 GetScaledMipSize(u32 base_size, u32 scale, u32 level) {
  return std::max((base_size * scale) >> level, UINT32_C(1));
}

/**
 * One axis of the load footprint of a mip that is not packed: the guest mip scaled. Reduced
 * before scaling, it differs from the host mip size in both directions.
 */
constexpr u32 GetScaledMipFootprint(u32 base_size, u32 scale, u32 level) {
  return std::max(base_size >> level, UINT32_C(1)) * scale;
}

/** One axis of an upload copy: the host mip clamped to what the footprint holds. */
constexpr u32 ClampScaledMipCopyExtent(u32 base_size, u32 scale, u32 level, u32 footprint) {
  return std::min(GetScaledMipSize(base_size, scale, level), footprint);
}

/**
 * One axis of an upload copy box, rounded up to the host block. The footprint is a multiple of
 * the block, so the box stays in it and in the block-padded host mip. A block of 1 is the clamp.
 */
constexpr u32 ClampScaledMipCopyBoxExtent(u32 base_size, u32 scale, u32 level, u32 footprint,
                                          u32 block) {
  return std::min(RoundUp(ClampScaledMipCopyExtent(base_size, scale, level, footprint), block),
                  footprint);
}

/** The host extents of one generated mip and of the level above it that it is made from. */
struct ScaledMipGeneration {
  u32 src_width;
  u32 src_height;
  u32 src_depth;
  u32 dst_width;
  u32 dst_height;
  u32 dst_depth;
};

/** Generating host mip `level` (at least 1) from `level - 1` of a scaled texture. */
constexpr ScaledMipGeneration GetScaledMipGeneration(u32 width, u32 height, u32 depth, u32 scale_x,
                                                     u32 scale_y, u32 level) {
  return {GetScaledMipSize(width, scale_x, level - 1), GetScaledMipSize(height, scale_y, level - 1),
          GetScaledMipSize(depth, 1, level - 1),       GetScaledMipSize(width, scale_x, level),
          GetScaledMipSize(height, scale_y, level),    GetScaledMipSize(depth, 1, level)};
}

/** A mask of the levels from `first` to `last`. */
constexpr u32 GetLevelRangeMask(u32 first, u32 last) {
  return (UINT32_C(2) << last) - (UINT32_C(1) << first);
}

/** The lowest run of consecutive levels in a mask, false when the mask is empty. */
constexpr bool GetFirstLevelRun(u32 mask, u32& first, u32& last) {
  if (!mask) {
    return false;
  }
  first = static_cast<u32>(std::countr_zero(mask));
  last = first + static_cast<u32>(std::countr_one(mask >> first)) - 1;
  return true;
}

/**
 * The mips of a scaled texture to generate from the level above each, as a mask of levels: those
 * of the stored mips whose guest memory holds no scaled resolve. Resolved mips load, even below
 * one that is generated. The levels of the packed tail share one range, so they load or are
 * generated together.
 *
 * @param mip_address Guest address of the mips.
 * @param is_resolved Takes the guest start and length of a stored mip.
 */
template <typename IsResolved>
u32 GetScaledMipGenerationMask(const xenos::GuestTextureLayout& layout, u32 max_level,
                               u32 mip_address, IsResolved&& is_resolved) {
  u32 mask = 0;
  if (!max_level) {
    return mask;
  }
  u32 stored_first = std::min(UINT32_C(1), layout.packed_level);
  u32 stored_last = std::min(max_level, layout.packed_level);
  for (u32 stored = stored_first; stored <= stored_last; ++stored) {
    if (!is_resolved(mip_address + layout.mip_offsets_bytes[stored],
                     layout.mips[stored].level_data_extent_bytes)) {
      mask |= GetLevelRangeMask(std::max(stored, UINT32_C(1)),
                                stored == layout.packed_level ? max_level : stored);
    }
  }
  return mask;
}

}  // namespace rex::gpu
