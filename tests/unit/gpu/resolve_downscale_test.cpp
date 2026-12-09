/**
 * @file        tests/unit/gpu/resolve_downscale_test.cpp
 * @brief       Source offsets of the resolve downscale in the group-packed resolution-scaled data.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include <rex/types.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/pipeline/texture/resolve_downscale.h"

namespace {

using rex::i32;
using rex::u32;
using rex::gpu::GetResolutionScaledGroupBlocksXLog2;
using rex::gpu::GetResolutionScaledGroupBlocksYLog2;
using rex::gpu::GetResolveDownscaleSourceOffset;

struct Scale {
  u32 x, y;
};

constexpr Scale kScales[] = {{2, 2}, {3, 3}, {2, 1}, {1, 2}, {3, 2}, {7, 7}};

// Scaled address of host block (host_x, host_y) of a 2D texture, built from the tiled address of
// its guest group: guest groups keep their tiled order, scaled by the area, and host groups and
// blocks are placed inside them.
u32 ReferenceScaledAddress(u32 host_x, u32 host_y, u32 pitch, u32 bpb_log2, Scale scale) {
  u32 bw_log2 = GetResolutionScaledGroupBlocksXLog2(bpb_log2);
  u32 bh_log2 = GetResolutionScaledGroupBlocksYLog2(bpb_log2);
  u32 host_group_x = host_x >> bw_log2;
  u32 host_group_y = host_y >> bh_log2;
  u32 guest_group_x = host_group_x / scale.x;
  u32 guest_group_y = host_group_y / scale.y;
  u32 host_group_index =
      (host_group_x - guest_group_x * scale.x) * scale.y + (host_group_y - guest_group_y * scale.y);
  u32 guest_group_address = static_cast<u32>(
      rex::xenos::GetTiledOffset2D(static_cast<i32>(guest_group_x << bw_log2),
                                   static_cast<i32>(guest_group_y << bh_log2), pitch, bpb_log2));
  u32 group_bytes = u32(1) << (bw_log2 + bh_log2 + bpb_log2);
  u32 in_host_group =
      (((host_y & ((1u << bh_log2) - 1)) << bw_log2) | (host_x & ((1u << bw_log2) - 1)))
      << bpb_log2;
  return guest_group_address * scale.x * scale.y + host_group_index * group_bytes + in_host_group;
}

// The shader's address: tile base, then the offset in the tile's scaled data.
u32 DownscaleAddress(u32 guest_offset, u32 bpb_log2, Scale scale, u32 sample_x, u32 sample_y) {
  u32 tile_size_1x = (32u * 32u) << bpb_log2;
  u32 tile_index = guest_offset / tile_size_1x;
  return tile_index * tile_size_1x * scale.x * scale.y +
         GetResolveDownscaleSourceOffset(guest_offset % tile_size_1x, bpb_log2, scale.x, scale.y,
                                         sample_x, sample_y);
}

}  // namespace

REX_TEST_CASE("Resolve downscale reads each kept sample where the scaled resolve wrote it",
              "[gpu][texture][resolve]") {
  // Two tiles across and down, so the tile base and the tile order are covered too.
  constexpr u32 kPitch = 64;
  constexpr u32 kHeight = 64;
  for (u32 bpb_log2 = 0; bpb_log2 <= 3; ++bpb_log2) {
    for (Scale scale : kScales) {
      for (bool center : {false, true}) {
        u32 sample_x = center ? scale.x / 2 : 0;
        u32 sample_y = center ? scale.y / 2 : 0;
        u32 mismatches = 0;
        for (u32 y = 0; y < kHeight; ++y) {
          for (u32 x = 0; x < kPitch; ++x) {
            u32 guest = static_cast<u32>(rex::xenos::GetTiledOffset2D(
                static_cast<i32>(x), static_cast<i32>(y), kPitch, bpb_log2));
            u32 expected = ReferenceScaledAddress(x * scale.x + sample_x, y * scale.y + sample_y,
                                                  kPitch, bpb_log2, scale);
            if (DownscaleAddress(guest, bpb_log2, scale, sample_x, sample_y) != expected) {
              ++mismatches;
            }
          }
        }
        INFO("bpb_log2 " << bpb_log2 << " scale " << scale.x << "x" << scale.y << " center "
                         << center);
        REQUIRE(mismatches == 0);
      }
    }
  }
}

REX_TEST_CASE("Every sample of a tile's scaled data belongs to exactly one 1x block",
              "[gpu][texture][resolve]") {
  for (u32 bpb_log2 = 0; bpb_log2 <= 3; ++bpb_log2) {
    for (Scale scale : kScales) {
      u32 tile_size_1x = (32u * 32u) << bpb_log2;
      u32 tile_blocks_scaled = 32u * 32u * scale.x * scale.y;
      std::vector<u32> hits(tile_blocks_scaled, 0);
      bool aligned = true;
      for (u32 rel = 0; rel < tile_size_1x; rel += u32(1) << bpb_log2) {
        for (u32 sy = 0; sy < scale.y; ++sy) {
          for (u32 sx = 0; sx < scale.x; ++sx) {
            u32 offset = GetResolveDownscaleSourceOffset(rel, bpb_log2, scale.x, scale.y, sx, sy);
            aligned = aligned && (offset & ((u32(1) << bpb_log2) - 1)) == 0;
            u32 block = offset >> bpb_log2;
            if (block < tile_blocks_scaled) {
              ++hits[block];
            }
          }
        }
      }
      INFO("bpb_log2 " << bpb_log2 << " scale " << scale.x << "x" << scale.y);
      REQUIRE(aligned);
      for (u32 hit : hits) {
        REQUIRE(hit == 1);
      }
    }
  }
}

REX_TEST_CASE("Resolve downscale no longer reads a flat per-texel expansion",
              "[gpu][texture][resolve]") {
  // 32bpp at 2x2: the 1x block at byte 4 (X = 1) keeps host block (2, 0) of the first host group,
  // 8 bytes in. A flat expansion would read byte 16, host block (4, 0), which belongs to X = 2.
  REQUIRE(GetResolveDownscaleSourceOffset(4, 2, 2, 2, 0, 0) == 8);
  // Y = 1 (byte 16 of the guest group) keeps host row 2, which is in the second host group.
  REQUIRE(GetResolveDownscaleSourceOffset(16, 2, 2, 2, 0, 0) == 128);
  // The centre sample of X = 0 at 2x2 is host (1, 1), one row of 16 blocks down.
  REQUIRE(GetResolveDownscaleSourceOffset(0, 2, 2, 2, 1, 1) == 64 + 4);
}
