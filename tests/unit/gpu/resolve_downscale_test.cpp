/**
 * @file        tests/unit/gpu/resolve_downscale_test.cpp
 * @brief       Source offsets of the resolve downscale in the resolution-scaled data.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/direct_resolve.h"
#include "gpu/xenos/pipeline/texture/resolve_downscale.h"

namespace {

using rex::i32;
using rex::u32;
using rex::gpu::GetDirectResolveScaledDestOffset;
using rex::gpu::GetResolveDownscaleCenterSample;
using rex::gpu::GetResolveDownscaleSourceOffset;

struct Scale {
  u32 x, y;
};

constexpr Scale kScales[] = {{2, 2}, {3, 3}, {2, 1}, {1, 2}, {3, 2}, {7, 7}};

// Scaled address of host pixel (host_x, host_y) of a 2D texture as the prebuilt scaled resolve
// copies write it and the scaled texture loads read it: runs of 8 (8bpp and 16bpp), 4 (32bpp) or 2
// (64bpp) pixels along X, scale_x * scale_y host runs per guest run, column-major, at the guest
// run's tiled address times the scale area.
u32 ReferenceScaledAddress(u32 host_x, u32 host_y, u32 pitch, u32 bpb_log2, Scale scale) {
  u32 run_log2 = bpb_log2 == 0 ? 3 : 4 - bpb_log2;
  u32 host_run_x = host_x >> run_log2;
  u32 guest_run_x = host_run_x / scale.x;
  u32 guest_y = host_y / scale.y;
  u32 host_run_in_guest =
      (host_run_x - guest_run_x * scale.x) * scale.y + (host_y - guest_y * scale.y);
  u32 guest_run_address = static_cast<u32>(rex::xenos::GetTiledOffset2D(
      static_cast<i32>(guest_run_x << run_log2), static_cast<i32>(guest_y), pitch, bpb_log2));
  return guest_run_address * scale.x * scale.y +
         (((host_run_in_guest << run_log2) | (host_x & ((1u << run_log2) - 1))) << bpb_log2);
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
  rex::gpu::draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
  dest_coordinate_info.pitch_aligned_div_32 = kPitch / 32;
  dest_coordinate_info.height_aligned_div_32 = kHeight / 32;
  for (u32 bpb_log2 = 0; bpb_log2 <= 3; ++bpb_log2) {
    for (Scale scale : kScales) {
      for (bool center : {false, true}) {
        u32 sample_x = center ? GetResolveDownscaleCenterSample(scale.x) : 0;
        u32 sample_y = center ? GetResolveDownscaleCenterSample(scale.y) : 0;
        u32 mismatches = 0;
        u32 direct_mismatches = 0;
        for (u32 y = 0; y < kHeight; ++y) {
          for (u32 x = 0; x < kPitch; ++x) {
            u32 guest = static_cast<u32>(rex::xenos::GetTiledOffset2D(
                static_cast<i32>(x), static_cast<i32>(y), kPitch, bpb_log2));
            u32 host_x = x * scale.x + sample_x;
            u32 host_y = y * scale.y + sample_y;
            u32 address = DownscaleAddress(guest, bpb_log2, scale, sample_x, sample_y);
            if (address != ReferenceScaledAddress(host_x, host_y, kPitch, bpb_log2, scale)) {
              ++mismatches;
            }
            // The scaled direct resolve writes the same layout (16bpp and up).
            if (bpb_log2 &&
                address != GetDirectResolveScaledDestOffset(0, dest_coordinate_info.packed, host_x,
                                                            host_y, bpb_log2, scale.x, scale.y)) {
              ++direct_mismatches;
            }
          }
        }
        INFO("bpb_log2 " << bpb_log2 << " scale " << scale.x << "x" << scale.y << " center "
                         << center);
        REQUIRE(mismatches == 0);
        REQUIRE(direct_mismatches == 0);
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

REX_TEST_CASE("Resolve downscale reads the column-major host runs of each guest run",
              "[gpu][texture][resolve]") {
  // 32bpp at 2x2. X = 1 keeps host pixel 2, in the first host run, 8 bytes in.
  REQUIRE(GetResolveDownscaleSourceOffset(4, 2, 2, 2, 0, 0) == 8);
  // Y = 1 (guest byte 16) is the next guest run, 16 * 4 scaled bytes on.
  REQUIRE(GetResolveDownscaleSourceOffset(16, 2, 2, 2, 0, 0) == 64);
  // X = 2 keeps host pixel 4, in the third host run (column 1, row 0).
  REQUIRE(GetResolveDownscaleSourceOffset(8, 2, 2, 2, 0, 0) == 32);
  // The centre sample of X = 0 is host (1, 1), in the second host run (column 0, row 1).
  REQUIRE(GetResolveDownscaleSourceOffset(0, 2, 2, 2, 1, 1) == 16 + 4);
  // 8bpp runs are 8 bytes: X = 4 at 2x1 keeps host pixel 8, the first of the second host run.
  REQUIRE(GetResolveDownscaleSourceOffset(4, 0, 2, 1, 0, 0) == 8);
}

REX_TEST_CASE("The center sample kept by a downscale is the first past the pixel center",
              "[gpu][texture][resolve]") {
  CHECK(GetResolveDownscaleCenterSample(1) == 0);
  CHECK(GetResolveDownscaleCenterSample(2) == 1);
  CHECK(GetResolveDownscaleCenterSample(3) == 2);
  CHECK(GetResolveDownscaleCenterSample(4) == 2);
  CHECK(GetResolveDownscaleCenterSample(5) == 3);
  CHECK(GetResolveDownscaleCenterSample(7) == 4);
}

REX_TEST_CASE("Downscale plans of runs keep their pixel sizes, tiles and ends",
              "[gpu][texture][resolve]") {
  using rex::gpu::GetResolveDownscaleRunPlan;
  // 64bpp: one whole 8 KB tile and the last page from a tile written apart.
  auto plan = GetResolveDownscaleRunPlan(3 * 4096, 3, 2, 2, true);
  CHECK(plan.setup.pixel_size_log2 == 3);
  CHECK(plan.setup.scale_x == 2);
  CHECK(plan.setup.scale_y == 2);
  CHECK(plan.setup.source_offset == 0);
  CHECK(plan.setup.half_pixel_offset == 1);
  CHECK(plan.tile_count == 1);
  CHECK(plan.remainder == 4096);
  // 128bpp as 8-byte pairs at 1 x 4, from the 16-byte host pixel (1, 1), the fourth.
  plan = GetResolveDownscaleRunPlan(3 * 4096, 4, 2, 2, true);
  CHECK(plan.setup.pixel_size_log2 == 3);
  CHECK(plan.setup.scale_x == 1);
  CHECK(plan.setup.scale_y == 4);
  CHECK(plan.setup.source_offset == 3 * 16);
  CHECK(plan.setup.half_pixel_offset == 0);
  CHECK(plan.tile_count == 1);
  CHECK(plan.remainder == 4096);
  // 32bpp tiles are 4 KB.
  plan = GetResolveDownscaleRunPlan(3 * 4096, 2, 3, 3, false);
  CHECK(plan.setup.half_pixel_offset == 0);
  CHECK(plan.tile_count == 3);
  CHECK(plan.remainder == 0);
}

REX_TEST_CASE("A downscale plan writes the kept sample of every pixel of a run",
              "[gpu][texture][resolve]") {
  constexpr u32 kPage = 4096;
  for (u32 pixel_size_log2 = 0; pixel_size_log2 <= 4; ++pixel_size_log2) {
    for (Scale scale : kScales) {
      for (bool center : {false, true}) {
        for (u32 run_pages : {1u, 2u, 3u}) {
          // The run starts a page into the scaled data, not at a tile boundary.
          const u32 run_start = kPage;
          const u32 run_length = run_pages * kPage;
          const u32 area = scale.x * scale.y;
          auto plan = rex::gpu::GetResolveDownscaleRunPlan(run_length, pixel_size_log2, scale.x,
                                                           scale.y, center);
          const auto& setup = plan.setup;
          const u32 tile_size = rex::gpu::GetResolveDownscaleTileSize(setup.pixel_size_log2);
          std::vector<rex::u8> scaled(size_t{run_start + run_length + tile_size} * area);
          for (size_t i = 0; i < scaled.size(); ++i) {
            u32 v = static_cast<u32>(i) * 2654435761u;
            scaled[i] = static_cast<rex::u8>((v >> 24) ^ (v >> 13));
          }
          // The shader writing one tile from the scaled data at scaled_base.
          auto run_tile = [&](u32 scaled_base, rex::u8* dest) {
            const u32 shader_pixel_size = u32(1) << setup.pixel_size_log2;
            u32 sample_x = 0, sample_y = 0;
            if (setup.half_pixel_offset && setup.scale_x * setup.scale_y > 1) {
              sample_x = GetResolveDownscaleCenterSample(setup.scale_x);
              sample_y = GetResolveDownscaleCenterSample(setup.scale_y);
            }
            for (u32 rel = 0; rel < tile_size; rel += shader_pixel_size) {
              u32 source =
                  scaled_base + setup.source_offset +
                  GetResolveDownscaleSourceOffset(rel, setup.pixel_size_log2, setup.scale_x,
                                                  setup.scale_y, sample_x, sample_y);
              for (u32 i = 0; i < shader_pixel_size; ++i) {
                dest[rel + i] = scaled[source + i];
              }
            }
          };
          std::vector<rex::u8> run_1x(run_length);
          for (u32 tile = 0; tile < plan.tile_count; ++tile) {
            run_tile((run_start + tile * tile_size) * area,
                     run_1x.data() + size_t{tile} * tile_size);
          }
          if (plan.remainder) {
            std::vector<rex::u8> overflow(tile_size);
            u32 whole = plan.tile_count * tile_size;
            run_tile((run_start + whole) * area, overflow.data());
            std::copy_n(overflow.begin(), plan.remainder, run_1x.begin() + whole);
          }
          REQUIRE(plan.tile_count * tile_size + plan.remainder == run_length);
          // Each pixel has the bytes of the center host pixel or 0 of the scaled layout.
          const u32 pixel_size = u32(1) << pixel_size_log2;
          const u32 run_bytes = pixel_size_log2 ? 16 : 8;
          const u32 run_pixels = run_bytes >> pixel_size_log2;
          const u32 keep_x = center ? GetResolveDownscaleCenterSample(scale.x) : 0;
          const u32 keep_y = center ? GetResolveDownscaleCenterSample(scale.y) : 0;
          u32 mismatches = 0;
          for (u32 offset = 0; offset < run_length; offset += pixel_size) {
            u32 address = run_start + offset;
            u32 guest_run = address & ~(run_bytes - 1);
            u32 host_x = ((address - guest_run) >> pixel_size_log2) * scale.x + keep_x;
            u32 host_run = host_x / run_pixels * scale.y + keep_y;
            u32 source = guest_run * area +
                         ((host_run * run_pixels + host_x % run_pixels) << pixel_size_log2);
            for (u32 i = 0; i < pixel_size; ++i) {
              mismatches += run_1x[offset + i] != scaled[source + i];
            }
          }
          INFO("pixel_size_log2 " << pixel_size_log2 << " scale " << scale.x << "x" << scale.y
                                  << " center " << center << " pages " << run_pages);
          REQUIRE(mismatches == 0);
        }
      }
    }
  }
}
