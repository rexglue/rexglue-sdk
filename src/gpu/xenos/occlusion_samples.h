/**
 * @file        gpu/xenos/occlusion_samples.h
 * @brief       Conversion of host occlusion query sample counts to guest sample counts.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <limits>

#include <rex/types.h>

namespace rex::gpu {

/**
 * Converts a host occlusion sample count to guest samples, dividing by the draw resolution scale
 * with rounding. A nonzero count stays nonzero, so a draw that passed a few host samples is still
 * visible to the guest.
 *
 * @param host_samples The samples the host query counted.
 * @param scale_x The horizontal draw resolution scale, 0 is taken as 1.
 * @param scale_y The vertical draw resolution scale, 0 is taken as 1.
 * @return The guest sample count, saturated to the 32-bit guest field.
 */
constexpr u32 NormalizeOcclusionSamples(u64 host_samples, u32 scale_x, u32 scale_y) {
  if (host_samples == 0) {
    return 0;
  }
  const u64 scale = u64(std::max<u32>(scale_x, 1)) * std::max<u32>(scale_y, 1);
  // Same as (host_samples + scale / 2) / scale without overflow.
  const u64 rounded = host_samples / scale + (host_samples % scale >= scale - (scale >> 1) ? 1 : 0);
  return static_cast<u32>(std::clamp<u64>(rounded, 1, std::numeric_limits<u32>::max()));
}

}  // namespace rex::gpu
