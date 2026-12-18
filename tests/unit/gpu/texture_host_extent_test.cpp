/**
 * @file        tests/unit/gpu/texture_host_extent_test.cpp
 * @brief       Host texture sizes under resolution scaling and the upload copy extents.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>

#include <rex/types.h>

#include "gpu/xenos/pipeline/texture/host_extent.h"

namespace {

using rex::u32;
using rex::gpu::ClampScaledMipCopyBoxExtent;
using rex::gpu::ClampScaledMipCopyExtent;
using rex::gpu::GetScaledMipSize;
using rex::gpu::GetTextureHostExtent;

/**
 * One axis of the load footprint of a mip that is not packed: the guest mip scaled. Reduced
 * before scaling, it differs from the host mip size in both directions.
 */
constexpr u32 GetScaledMipFootprint(u32 base_size, u32 scale, u32 level) {
  return std::max(base_size >> level, UINT32_C(1)) * scale;
}

}  // namespace

REX_TEST_CASE("A scaled resolve texture is larger on the host by the draw scale", "[gpu]") {
  auto scaled = GetTextureHostExtent(64, 32, 8, true, 3, 2);
  CHECK(scaled.width == 192);
  CHECK(scaled.height == 64);
  CHECK(scaled.depth_or_array_size == 8);

  auto unscaled = GetTextureHostExtent(64, 32, 8, false, 3, 2);
  CHECK(unscaled.width == 64);
  CHECK(unscaled.height == 32);
  CHECK(unscaled.depth_or_array_size == 8);
}

REX_TEST_CASE("A scaled mip copy is clamped to the footprint in both directions", "[gpu]") {
  // The host mip is a column larger than the footprint: 5 * 3 >> 1 = 7, (5 >> 1) * 3 = 6.
  CHECK(GetScaledMipSize(5, 3, 1) == 7);
  CHECK(GetScaledMipFootprint(5, 3, 1) == 6);
  CHECK(ClampScaledMipCopyExtent(5, 3, 1, 6) == 6);
  // The guest mip reduced to 0: the footprint of 2 is larger than the host mip of 1.
  CHECK(GetScaledMipSize(4, 2, 3) == 1);
  CHECK(GetScaledMipFootprint(4, 2, 3) == 2);
  CHECK(ClampScaledMipCopyExtent(4, 2, 3, 2) == 1);
}

REX_TEST_CASE("A scaled mip copy is never empty and never leaves the footprint or the mip",
              "[gpu]") {
  // Up to TextureCache::kMaxDrawResolutionScaleAlongAxis.
  for (u32 scale = 1; scale <= 7; ++scale) {
    for (u32 base = 1; base <= 300; ++base) {
      for (u32 level = 0; level <= 13; ++level) {
        u32 mip = GetScaledMipSize(base, scale, level);
        u32 footprint = GetScaledMipFootprint(base, scale, level);
        // Pitches are rounded up, so check an exact and a padded footprint.
        for (u32 padding : {0u, 3u}) {
          u32 extent = ClampScaledMipCopyExtent(base, scale, level, footprint + padding);
          INFO("scale " << scale << " base " << base << " level " << level << " padding "
                        << padding);
          REQUIRE(extent != 0);
          REQUIRE(extent <= footprint + padding);
          REQUIRE(extent <= mip);
          if (scale == 1) {
            REQUIRE(extent == mip);
          }
        }
      }
    }
  }
}

REX_TEST_CASE("A block-compressed scaled mip copy box stays in the footprint and the host mip",
              "[gpu]") {
  // Guest width 4 at scale 5, level 3: the footprint is RoundUpNonZero(1 * 5, 4) = 8 wide, the
  // host mip 20 >> 3 = 2, padded to one block of 4.
  CHECK(ClampScaledMipCopyBoxExtent(4, 5, 3, 8, 4) == 4);
  // A block of 1 is the plain clamp.
  CHECK(ClampScaledMipCopyBoxExtent(4, 2, 3, 2, 1) == ClampScaledMipCopyExtent(4, 2, 3, 2));
  for (u32 block : {1u, 2u, 4u}) {
    for (u32 scale = 1; scale <= 7; ++scale) {
      for (u32 base = block; base <= 256; base += block) {
        for (u32 level = 0; level <= 13; ++level) {
          u32 mip = GetScaledMipSize(base, scale, level);
          u32 mip_padded = (mip + block - 1) / block * block;
          u32 footprint = (GetScaledMipFootprint(base, scale, level) + block - 1) / block * block;
          u32 extent = ClampScaledMipCopyBoxExtent(base, scale, level, footprint, block);
          INFO("block " << block << " scale " << scale << " base " << base << " level " << level);
          REQUIRE(extent != 0);
          REQUIRE(extent % block == 0);
          REQUIRE(extent <= footprint);
          REQUIRE(extent <= mip_padded);
          REQUIRE(extent >= std::min(mip, footprint));
        }
      }
    }
  }
}
