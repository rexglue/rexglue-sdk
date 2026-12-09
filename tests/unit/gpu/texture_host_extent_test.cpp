/**
 * @file        tests/unit/gpu/texture_host_extent_test.cpp
 * @brief       Host texture sizes under resolution scaling, upload copy extents and generated mips.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <set>

#include <rex/types.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/pipeline/texture/host_extent.h"

namespace {

using rex::u32;
using rex::gpu::ClampScaledMipCopyBoxExtent;
using rex::gpu::ClampScaledMipCopyExtent;
using rex::gpu::GetFirstLevelRun;
using rex::gpu::GetLevelRangeMask;
using rex::gpu::GetScaledMipFootprint;
using rex::gpu::GetScaledMipGeneration;
using rex::gpu::GetScaledMipGenerationMask;
using rex::gpu::GetScaledMipSize;
using rex::gpu::GetTextureHostExtent;

constexpr u32 kMipAddress = 0x00200000;

/** A tiled 32bpp 2D texture with packed mips. */
rex::xenos::GuestTextureLayout MakeLayout(u32 size, u32 max_level) {
  return rex::xenos::GetGuestTextureLayout(rex::xenos::DataDimension::k2DOrStacked, size >> 5, size,
                                           size, 1, true, rex::xenos::TextureFormat::k_8_8_8_8,
                                           true, true, max_level);
}

/** The generated levels when the stored mips in `resolved` hold scaled resolves. */
u32 Generated(const rex::xenos::GuestTextureLayout& layout, u32 max_level,
              const std::set<u32>& resolved) {
  return GetScaledMipGenerationMask(layout, max_level, kMipAddress, [&](u32 start, u32 length) {
    REQUIRE(length != 0);
    for (u32 stored : resolved) {
      if (start == kMipAddress + layout.mip_offsets_bytes[stored]) {
        return true;
      }
    }
    return false;
  });
}

}  // namespace

REX_TEST_CASE("A scaled resolve texture is larger on the host by the draw scale",
              "[gpu][texture_cache][resolution_scale]") {
  auto scaled = GetTextureHostExtent(64, 32, 8, true, 3, 2);
  CHECK(scaled.width == 192);
  CHECK(scaled.height == 64);
  CHECK(scaled.depth_or_array_size == 8);

  auto unscaled = GetTextureHostExtent(64, 32, 8, false, 3, 2);
  CHECK(unscaled.width == 64);
  CHECK(unscaled.height == 32);
  CHECK(unscaled.depth_or_array_size == 8);
}

REX_TEST_CASE("A scaled mip copy is clamped to the footprint in both directions",
              "[gpu][texture_cache][resolution_scale]") {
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
              "[gpu][texture_cache][resolution_scale]") {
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
              "[gpu][texture_cache][resolution_scale]") {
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

REX_TEST_CASE("A generated scaled mip is made from the scaled level above it",
              "[gpu][texture_cache][resolution_scale]") {
  // 5 * 3 = 15 columns reduce to 7, 4 * 2 = 8 rows to 4.
  auto mip = GetScaledMipGeneration(5, 4, 1, 3, 2, 1);
  CHECK(mip.src_width == 15);
  CHECK(mip.src_height == 8);
  CHECK(mip.src_depth == 1);
  CHECK(mip.dst_width == 7);
  CHECK(mip.dst_height == 4);
  CHECK(mip.dst_depth == 1);
  // The depth of a 3D texture is not scaled.
  auto mip_3d = GetScaledMipGeneration(64, 32, 8, 2, 2, 2);
  CHECK(mip_3d.src_width == 64);
  CHECK(mip_3d.src_height == 32);
  CHECK(mip_3d.src_depth == 4);
  CHECK(mip_3d.dst_width == 32);
  CHECK(mip_3d.dst_height == 16);
  CHECK(mip_3d.dst_depth == 2);

  for (u32 scale = 1; scale <= 4; ++scale) {
    for (u32 base = 1; base <= 300; ++base) {
      for (u32 level = 1; level <= 13; ++level) {
        auto generated = GetScaledMipGeneration(base, base, base, scale, scale, level);
        INFO("scale " << scale << " base " << base << " level " << level);
        // Each level halves the one above it, as the host image mip chain does.
        REQUIRE(generated.dst_width == std::max(generated.src_width >> 1, UINT32_C(1)));
        REQUIRE(generated.dst_depth == std::max(generated.src_depth >> 1, UINT32_C(1)));
        REQUIRE(generated.src_width == GetScaledMipSize(base, scale, level - 1));
        REQUIRE(generated.dst_width == GetScaledMipSize(base, scale, level));
      }
    }
  }
}

REX_TEST_CASE("Scaled mips are generated where no resolve wrote the stored mip",
              "[gpu][texture_cache][resolution_scale]") {
  // 256x256: levels 1 to 3 are stored alone, 4 to 8 share the packed tail.
  auto layout = MakeLayout(256, 8);
  REQUIRE(layout.packed_level == 4);
  CHECK(Generated(layout, 8, {}) == 0b1'1111'1110);
  CHECK(Generated(layout, 8, {1}) == 0b1'1111'1100);
  CHECK(Generated(layout, 8, {1, 2}) == 0b1'1111'1000);
  CHECK(Generated(layout, 8, {1, 2, 3}) == 0b1'1111'0000);
  CHECK(Generated(layout, 8, {1, 2, 3, 4}) == 0);
  // Resolved mips below a missing one still load.
  CHECK(Generated(layout, 8, {2, 3, 4}) == 0b10);
  CHECK(Generated(layout, 8, {2, 3}) == 0b1'1111'0010);
  CHECK(Generated(layout, 8, {1, 3}) == 0b1'1111'0100);
  // Only the levels the texture uses are looked at.
  auto layout_2 = MakeLayout(256, 2);
  CHECK(Generated(layout_2, 2, {1, 2}) == 0);
  CHECK(Generated(layout_2, 2, {1}) == 0b100);
}

REX_TEST_CASE("A packed tail at level 0 holds all mips, which load or generate together",
              "[gpu][texture_cache][resolution_scale]") {
  auto layout = MakeLayout(16, 4);
  REQUIRE(layout.packed_level == 0);
  CHECK(Generated(layout, 4, {}) == 0b1'1110);
  CHECK(Generated(layout, 4, {0}) == 0);
  // Without mips nothing is generated.
  auto base_only = MakeLayout(256, 0);
  CHECK(Generated(base_only, 0, {}) == 0);
}

REX_TEST_CASE("Level masks split into runs of consecutive levels",
              "[gpu][texture_cache][resolution_scale]") {
  CHECK(GetLevelRangeMask(0, 0) == 0b1);
  CHECK(GetLevelRangeMask(1, 8) == 0b1'1111'1110);
  CHECK(GetLevelRangeMask(13, 13) == UINT32_C(1) << 13);
  CHECK(GetLevelRangeMask(0, 31) == UINT32_MAX);
  // No levels when the first is past the last, as for a load of neither base nor mips.
  CHECK(GetLevelRangeMask(1, 0) == 0);
  u32 first = 99, last = 99;
  CHECK_FALSE(GetFirstLevelRun(0, first, last));
  CHECK(first == 99);
  CHECK(GetFirstLevelRun(0b1'1100'1101, first, last));
  CHECK(first == 0);
  CHECK(last == 0);
  CHECK(GetFirstLevelRun(0b1'1100'1100, first, last));
  CHECK(first == 2);
  CHECK(last == 3);
  CHECK(GetFirstLevelRun(0b1'1100'0000, first, last));
  CHECK(first == 6);
  CHECK(last == 8);
  CHECK(GetFirstLevelRun(UINT32_MAX, first, last));
  CHECK(first == 0);
  CHECK(last == 31);
  // Every run of every 9-level mask, taken in order, gives the mask back.
  for (u32 mask = 0; mask < (UINT32_C(1) << 9); ++mask) {
    u32 rest = mask, rebuilt = 0, previous_last = 0;
    bool any = false;
    while (GetFirstLevelRun(rest, first, last)) {
      REQUIRE(first <= last);
      if (any) {
        // Runs are separated by at least one level not in the mask.
        REQUIRE(first > previous_last + 1);
      }
      REQUIRE((rest & GetLevelRangeMask(first, last)) == GetLevelRangeMask(first, last));
      rest &= ~GetLevelRangeMask(first, last);
      rebuilt |= GetLevelRangeMask(first, last);
      previous_last = last;
      any = true;
    }
    REQUIRE(rebuilt == mask);
  }
}
