/**
 * @file        tests/unit/gpu/direct_resolve_test.cpp
 * @brief       Eligibility, thread placement and addressing of resolves from host render targets
 *              straight into shared memory.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <unordered_set>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/direct_resolve.h"

namespace {

using rex::u32;
using rex::u64;
using namespace rex::gpu;
namespace xenos = rex::xenos;
namespace draw_state = rex::gpu::draw_state;
using CopyShader = draw_state::ResolveCopyShaderIndex;

/** Names the protected dump rectangle type without making a cache. */
struct DumpRectangleAccess : RenderTargetCache {
  using RenderTargetCache::ResolveCopyDumpRectangle;
};
using DumpRectangle = DumpRectangleAccess::ResolveCopyDumpRectangle;

draw_state::ResolveEDRAMLayout EDRAMInfo(u32 pitch_tiles, xenos::MSAASamples msaa, u32 base_tiles,
                                         u32 format, bool is_64bpp, bool is_depth = false) {
  draw_state::ResolveEDRAMLayout info;
  info.pitch_tiles = pitch_tiles;
  info.msaa_samples = msaa;
  info.is_depth = is_depth;
  info.base_tiles = base_tiles;
  info.format = format;
  info.format_is_64bpp = is_64bpp;
  return info;
}

DirectResolveSource Source(xenos::MSAASamples msaa, bool is_64bpp, u64 tiles,
                           bool is_depth = false) {
  DirectResolveSource source;
  source.is_depth = is_depth;
  source.msaa_samples = msaa;
  source.is_64bpp = is_64bpp;
  source.tile_count = tiles;
  return source;
}

/**
 * Builds the dump rectangle of one render target owning span-relative tiles [start, end), the way
 * RenderTargetCache::GetResolveCopyRectanglesToDump does.
 */
bool MakeRectangle(u32 start, u32 end, u32 row_length, u32 pitch, DumpRectangle& rectangle_out) {
  u32 rows_start = start / pitch;
  u32 rows_end = (end + (pitch - 1)) / pitch;
  u32 row_first_start = start - rows_start * pitch;
  if (row_first_start >= row_length) {
    if (rows_start + 1 >= rows_end) {
      return false;
    }
    ++rows_start;
    row_first_start = 0;
  }
  rectangle_out = DumpRectangle(nullptr, rows_start, rows_end - rows_start, row_first_start,
                                std::min(pitch - (rows_end * pitch - end), row_length));
  return true;
}

}  // namespace

TEST_CASE("Direct resolve field positions match the packed resolve constants",
          "[gpu][direct_resolve]") {
  draw_state::ResolveEDRAMLayout edram_info =
      EDRAMInfo(0x2A5, xenos::MSAASamples::k4X, 0x5A3, 0xB, false);
  CHECK(DirectResolveExtract(edram_info.packed, 0, xenos::kEDRAMPitchTilesBits) == 0x2A5);
  CHECK(DirectResolveExtract(edram_info.packed, kDirectResolveEDRAMInfoBaseTilesShift,
                             xenos::kEDRAMBaseTilesBits) == 0x5A3);
  CHECK(DirectResolveExtract(edram_info.packed, kDirectResolveEDRAMInfoFormatShift,
                             xenos::kRenderTargetFormatBits) == 0xB);

  draw_state::ResolveCoordinates coordinate_info;
  coordinate_info.edram_offset_x_div_8 = 9;
  coordinate_info.edram_offset_y_div_8 = 1;
  coordinate_info.width_div_8 = 0x5A5;
  coordinate_info.draw_resolution_scale_x = 3;
  CHECK(DirectResolveExtract(coordinate_info.packed, kDirectResolveCoordinateInfoOffsetXShift,
                             kDirectResolveCoordinateInfoOffsetXBits) == 9);
  CHECK(DirectResolveExtract(coordinate_info.packed, kDirectResolveCoordinateInfoOffsetYShift, 1) ==
        1);
  CHECK(DirectResolveExtract(coordinate_info.packed, kDirectResolveCoordinateInfoWidthShift,
                             kDirectResolveCoordinateInfoWidthBits) == 0x5A5);

  xenos::reg::RB_COPY_DEST_INFO dest_info{};
  dest_info.copy_dest_endian = xenos::Endian128::k8in64;
  dest_info.copy_dest_array = 1;
  dest_info.copy_dest_layer = 5;
  dest_info.copy_dest_swap = 1;
  CHECK(DirectResolveExtract(dest_info.value, 0, kDirectResolveDestInfoEndianBits) == 4);
  CHECK(DirectResolveExtract(dest_info.value, kDirectResolveDestInfoIsArrayShift, 1) == 1);
  CHECK(DirectResolveExtract(dest_info.value, kDirectResolveDestInfoSliceShift,
                             kDirectResolveDestInfoSliceBits) == 5);
  CHECK(DirectResolveExtract(dest_info.value, kDirectResolveDestInfoSwapShift, 1) == 1);

  draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
  dest_coordinate_info.pitch_aligned_div_32 = 0x155;
  dest_coordinate_info.height_aligned_div_32 = 0x2AA;
  dest_coordinate_info.offset_x_div_8 = 0xA;
  dest_coordinate_info.offset_y_div_8 = 0x5;
  dest_coordinate_info.copy_sample_select = xenos::CopySampleSelect::k3;
  CHECK(DirectResolveExtract(dest_coordinate_info.packed, 0,
                             kDirectResolveDestCoordinateInfoPitchBits) == 0x155);
  CHECK(DirectResolveExtract(dest_coordinate_info.packed,
                             kDirectResolveDestCoordinateInfoHeightShift,
                             kDirectResolveDestCoordinateInfoPitchBits) == 0x2AA);
  CHECK(DirectResolveExtract(dest_coordinate_info.packed,
                             kDirectResolveDestCoordinateInfoOffsetXShift,
                             kDirectResolveDestCoordinateInfoOffsetBits) == 0xA);
  CHECK(DirectResolveExtract(dest_coordinate_info.packed,
                             kDirectResolveDestCoordinateInfoOffsetYShift,
                             kDirectResolveDestCoordinateInfoOffsetBits) == 0x5);
  CHECK(DirectResolveExtract(dest_coordinate_info.packed,
                             kDirectResolveDestCoordinateInfoSampleSelectShift, 3) == 3);

  EDRAMDumpShaderResolveDispatchTile dispatch_tile;
  dispatch_tile.tile_x = 0x3FF;
  dispatch_tile.tile_y = 0x155;
  dispatch_tile.width_tiles = 0x2AA;
  CHECK(dispatch_tile.packed == (0x3FFu | (0x155u << xenos::kEDRAMPitchTilesBits) |
                                 (0x2AAu << (2 * xenos::kEDRAMPitchTilesBits))));
}

TEST_CASE("Direct resolve takes only bitwise copies wholly owned by matching render targets",
          "[gpu][direct_resolve]") {
  auto color = EDRAMInfo(16, xenos::MSAASamples::k1X, 0, 0, false);
  std::vector<DirectResolveSource> owned{Source(xenos::MSAASamples::k1X, false, 30),
                                         Source(xenos::MSAASamples::k1X, false, 18)};
  auto classify = [&](CopyShader shader, bool scaled, bool host,
                      const std::vector<DirectResolveSource>& sources,
                      draw_state::ResolveEDRAMLayout info, bool is_depth = false) {
    return ClassifyDirectResolve(host, shader, scaled, is_depth, info, 48, sources);
  };
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true, owned, color) ==
        DirectResolveEligibility::kEligible);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, false, owned, color) ==
        DirectResolveEligibility::kNotHostRenderTargets);
  for (CopyShader shader :
       {CopyShader::kFull8bpp, CopyShader::kFull16bpp, CopyShader::kFull32bpp,
        CopyShader::kFull64bpp, CopyShader::kFull128bpp, CopyShader::kUnknown}) {
    CHECK(classify(shader, false, true, owned, color) ==
          DirectResolveEligibility::kConvertingCopyShader);
  }
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, true, true, owned, color) ==
        DirectResolveEligibility::kResolutionScaled);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true, {}, color) ==
        DirectResolveEligibility::kNoOwnership);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true,
                 {Source(xenos::MSAASamples::k1X, false, 47)},
                 color) == DirectResolveEligibility::kPartialOwnership);

  // Every source must have the resolve's sample layout, even when the tiles add up.
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true,
                 {Source(xenos::MSAASamples::k1X, false, 30),
                  Source(xenos::MSAASamples::k2X, false, 18)},
                 color) == DirectResolveEligibility::kSourceLayoutMismatch);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true,
                 {Source(xenos::MSAASamples::k1X, true, 48)},
                 color) == DirectResolveEligibility::kSourceLayoutMismatch);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true,
                 {Source(xenos::MSAASamples::k1X, false, 48, true)},
                 color) == DirectResolveEligibility::kSourceLayoutMismatch);

  auto color_64 = EDRAMInfo(16, xenos::MSAASamples::k4X, 0, 5, true);
  CHECK(classify(CopyShader::kFast64bpp4xMSAA, false, true,
                 {Source(xenos::MSAASamples::k4X, true, 48)},
                 color_64) == DirectResolveEligibility::kEligible);

  auto depth = EDRAMInfo(16, xenos::MSAASamples::k2X, 0, 1, false, true);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true,
                 {Source(xenos::MSAASamples::k2X, false, 48, true)}, depth,
                 true) == DirectResolveEligibility::kEligible);
  CHECK(classify(CopyShader::kFast32bpp1x2xMSAA, false, true,
                 {Source(xenos::MSAASamples::k2X, false, 48)}, depth,
                 true) == DirectResolveEligibility::kSourceLayoutMismatch);

  CHECK(std::string(GetDirectResolveEligibilityName(DirectResolveEligibility::kPartialOwnership)) ==
        "partial ownership");
}

TEST_CASE("Dump rectangle tile counts add up to the span", "[gpu][direct_resolve]") {
  // A 7 tile wide span of 5 rows on a 10 tile pitch, owned by up to three render targets.
  constexpr u32 kRowLength = 7, kRows = 5, kPitch = 10;
  u32 span_end = (kRows - 1) * kPitch + kRowLength;
  for (u32 split_0 = 0; split_0 <= span_end; ++split_0) {
    for (u32 split_1 = split_0; split_1 <= span_end; split_1 += 3) {
      u64 total = 0;
      for (auto [start, end] :
           {std::pair{0u, split_0}, std::pair{split_0, split_1}, std::pair{split_1, span_end}}) {
        DumpRectangle rectangle(nullptr, 0, 0, 0, 0);
        if (start < end && MakeRectangle(start, end, kRowLength, kPitch, rectangle)) {
          u64 expected = 0;
          for (u32 tile = start; tile < end; ++tile) {
            expected += (tile % kPitch) < kRowLength;
          }
          CHECK(rectangle.GetTileCount(kRowLength) == expected);
          total += rectangle.GetTileCount(kRowLength);
        }
      }
      CHECK(total == u64{kRowLength} * kRows);
    }
  }
}

TEST_CASE("Direct resolve destination offsets follow the guest tiled layout",
          "[gpu][direct_resolve]") {
  for (u32 bytes_per_block_log2 : {2u, 3u}) {
    for (bool is_array : {false, true}) {
      for (u32 slice : {0u, 1u, 3u, 4u, 6u}) {
        if (!is_array && slice) {
          continue;
        }
        draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
        dest_coordinate_info.pitch_aligned_div_32 = 5;
        dest_coordinate_info.height_aligned_div_32 = 3;
        dest_coordinate_info.offset_x_div_8 = 0xB;
        dest_coordinate_info.offset_y_div_8 = 0x6;
        xenos::reg::RB_COPY_DEST_INFO dest_info{};
        dest_info.copy_dest_array = is_array;
        dest_info.copy_dest_layer = slice;
        INFO("bpb log2 " << bytes_per_block_log2 << " array " << is_array << " slice " << slice);
        for (u32 y = 0; y < 48; ++y) {
          for (u32 x = 0; x < 64; ++x) {
            u32 tiled_x = x + 0xB * 8, tiled_y = y + 0x6 * 8;
            u32 expected =
                is_array ? static_cast<u32>(xenos::GetTiledOffset3D(
                               static_cast<rex::i32>(tiled_x), static_cast<rex::i32>(tiled_y),
                               static_cast<rex::i32>(slice), 5 * 32, 3 * 32, bytes_per_block_log2))
                         : static_cast<u32>(xenos::GetTiledOffset2D(static_cast<rex::i32>(tiled_x),
                                                                    static_cast<rex::i32>(tiled_y),
                                                                    5 * 32, bytes_per_block_log2));
            REQUIRE(GetDirectResolveDestOffset(dest_info.value, dest_coordinate_info.packed, x, y,
                                               bytes_per_block_log2) == expected);
          }
        }
      }
    }
  }
}

TEST_CASE("A direct resolve run is two aligned 16-byte stores of consecutive pixels",
          "[gpu][direct_resolve]") {
  for (bool is_64bpp : {false, true}) {
    u32 bytes_per_block_log2 = 2 + is_64bpp;
    u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp);
    u32 pixels_per_store = pixels_per_thread / 2;
    CHECK((pixels_per_store << bytes_per_block_log2) == 16);
    draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
    dest_coordinate_info.pitch_aligned_div_32 = 4;
    for (u32 y = 0; y < 64; ++y) {
      for (u32 x = 0; x < 128; x += pixels_per_thread) {
        u32 first =
            GetDirectResolveDestOffset(0, dest_coordinate_info.packed, x, y, bytes_per_block_log2);
        CHECK((first & 15) == 0);
        for (u32 i = 0; i < pixels_per_thread; ++i) {
          u32 block = i / pixels_per_store;
          u32 block_base = block ? first + GetDirectResolveTiledAddressXInMacroXor(
                                               pixels_per_store, bytes_per_block_log2)
                                 : first;
          REQUIRE(GetDirectResolveDestOffset(0, dest_coordinate_info.packed, x + i, y,
                                             bytes_per_block_log2) ==
                  block_base + ((i % pixels_per_store) << bytes_per_block_log2));
        }
      }
    }
  }
}

TEST_CASE("Direct resolve threads write every pixel once from the sample the copy reads",
          "[gpu][direct_resolve]") {
  struct Config {
    bool is_64bpp;
    xenos::MSAASamples msaa;
    u32 sample_select;
    u32 offset_x_div_8, offset_y_div_8;
    u32 width_div_8, height_div_8;
    u32 pitch_tiles, base_tiles;
    /** Span-relative tile where the second render target starts owning. */
    u32 split;
  };
  const Config configs[] = {
      {false, xenos::MSAASamples::k1X, 0, 0, 0, 20, 4, 16, 0, 0},
      {false, xenos::MSAASamples::k1X, 0, 9, 1, 21, 5, 4, 100, 3},
      {false, xenos::MSAASamples::k2X, 1, 3, 0, 13, 3, 8, 2040, 5},
      {false, xenos::MSAASamples::k4X, 2, 9, 1, 11, 6, 6, 37, 7},
      {false, xenos::MSAASamples::k4X, 3, 1, 0, 7, 2, 3, 0, 2},
      {true, xenos::MSAASamples::k1X, 0, 5, 1, 9, 3, 8, 64, 4},
      {true, xenos::MSAASamples::k2X, 1, 2, 0, 15, 4, 10, 2000, 11},
      {true, xenos::MSAASamples::k4X, 3, 9, 1, 6, 5, 12, 300, 9},
  };
  for (const Config& config : configs) {
    INFO("64bpp " << config.is_64bpp << " msaa " << static_cast<u32>(config.msaa) << " offset "
                  << config.offset_x_div_8 << "," << config.offset_y_div_8);
    auto edram_info =
        EDRAMInfo(config.pitch_tiles, config.msaa, config.base_tiles, 0, config.is_64bpp);
    draw_state::ResolveCoordinates coordinate_info;
    coordinate_info.edram_offset_x_div_8 = config.offset_x_div_8;
    coordinate_info.edram_offset_y_div_8 = config.offset_y_div_8;
    coordinate_info.width_div_8 = config.width_div_8;
    draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
    dest_coordinate_info.copy_sample_select =
        static_cast<xenos::CopySampleSelect>(config.sample_select);
    u32 span_base, row_length, rows;
    draw_state::GetResolveEDRAMTileSpan(edram_info, coordinate_info, config.height_div_8, span_base,
                                        row_length, rows);
    u32 span_end = (rows - 1) * config.pitch_tiles + row_length;
    REQUIRE(config.split < span_end);

    auto [tile_pixels_x, tile_pixels_y] = GetDirectResolveTilePixels(config.is_64bpp, config.msaa);
    u32 msaa_x_log2 = config.msaa >= xenos::MSAASamples::k4X;
    u32 msaa_y_log2 = config.msaa >= xenos::MSAASamples::k2X;
    u32 width = config.width_div_8 * 8, height = config.height_div_8 * 8;
    std::vector<u32> writes(static_cast<size_t>(width) * height);
    u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(config.is_64bpp);

    // Two render targets, the second with a different base and pitch.
    struct Owner {
      u32 start, end, base_tiles, pitch_tiles;
    };
    const Owner owners[] = {
        {0, config.split, config.base_tiles, config.pitch_tiles},
        {config.split, span_end, span_base + config.split - 1, config.pitch_tiles + 2},
    };
    for (const Owner& owner : owners) {
      DumpRectangle rectangle(nullptr, 0, 0, 0, 0);
      if (!MakeRectangle(owner.start, owner.end, row_length, config.pitch_tiles, rectangle)) {
        continue;
      }
      DumpRectangle::Dispatch dispatches[DumpRectangle::kMaxDispatches];
      u32 dispatch_count = rectangle.GetDispatches(config.pitch_tiles, row_length, dispatches);
      for (u32 d = 0; d < dispatch_count; ++d) {
        const DumpRectangle::Dispatch& dispatch = dispatches[d];
        EDRAMDumpShaderResolveDispatchTile dispatch_tile =
            GetDirectResolveDispatchTile(span_base + dispatch.offset, dispatch.width_tiles,
                                         config.base_tiles, config.pitch_tiles);
        auto [groups_x, groups_y] = GetDirectResolveGroupCount(
            dispatch.width_tiles, dispatch.height_tiles, config.is_64bpp, config.msaa);
        for (u32 thread_y = 0; thread_y < groups_y * kEDRAMDumpShaderResolveThreadsPerGroupY;
             ++thread_y) {
          for (u32 thread_x = 0; thread_x < groups_x * kEDRAMDumpShaderResolveThreadsPerGroupX;
               ++thread_x) {
            DirectResolveThread thread = GetDirectResolveThread(
                thread_x, thread_y, dispatch_tile, edram_info.packed, coordinate_info.packed,
                dest_coordinate_info.packed, config.height_div_8, owner.base_tiles,
                owner.pitch_tiles, config.is_64bpp, config.msaa);
            // Threads past the dispatch's tiles never write.
            bool in_dispatch =
                thread_x * pixels_per_thread < dispatch.width_tiles * tile_pixels_x &&
                thread_y < dispatch.height_tiles * tile_pixels_y;
            if (!thread.write) {
              continue;
            }
            REQUIRE(in_dispatch);
            for (u32 i = 0; i < pixels_per_thread; ++i) {
              u32 x = thread.dest_x + i, y = thread.dest_y;
              REQUIRE(x < width);
              REQUIRE(y < height);
              ++writes[static_cast<size_t>(y) * width + x];
              // The sample the fast copy reads, from the pixel alone.
              u32 sample_x = ((x + config.offset_x_div_8 * 8) << msaa_x_log2) +
                             ((config.sample_select >> 1) & 1);
              u32 sample_y =
                  ((y + config.offset_y_div_8 * 8) << msaa_y_log2) + (config.sample_select & 1);
              u32 tile_width = tile_pixels_x << msaa_x_log2;
              u32 tile_height = tile_pixels_y << msaa_y_log2;
              u32 edram_tile = config.base_tiles + (sample_y / tile_height) * config.pitch_tiles +
                               sample_x / tile_width;
              u32 span_tile = edram_tile - span_base;
              REQUIRE(span_tile >= owner.start);
              REQUIRE(span_tile < owner.end);
              u32 source_tile = edram_tile - owner.base_tiles;
              CHECK(thread.source_sample_x + (i << msaa_x_log2) ==
                    (source_tile % owner.pitch_tiles) * tile_width + sample_x % tile_width);
              CHECK(thread.source_sample_y ==
                    (source_tile / owner.pitch_tiles) * tile_height + sample_y % tile_height);
            }
          }
        }
      }
    }
    CHECK(std::all_of(writes.begin(), writes.end(), [](u32 count) { return count == 1; }));
  }
}

TEST_CASE("Direct resolve group counts cover a tile with whole runs", "[gpu][direct_resolve]") {
  // 80x16 pixels at 32bpp 1x: 10x16 threads.
  CHECK(GetDirectResolveGroupCount(1, 1, false, xenos::MSAASamples::k1X) == std::pair{2u, 2u});
  // 40x8 pixels at 32bpp 4x: 5x8 threads.
  CHECK(GetDirectResolveGroupCount(1, 1, false, xenos::MSAASamples::k4X) == std::pair{1u, 1u});
  // 40x16 pixels at 64bpp 1x: 10x16 threads.
  CHECK(GetDirectResolveGroupCount(3, 2, true, xenos::MSAASamples::k1X) == std::pair{4u, 4u});
  for (bool is_64bpp : {false, true}) {
    for (xenos::MSAASamples msaa :
         {xenos::MSAASamples::k1X, xenos::MSAASamples::k2X, xenos::MSAASamples::k4X}) {
      auto [tile_pixels_x, tile_pixels_y] = GetDirectResolveTilePixels(is_64bpp, msaa);
      CHECK(tile_pixels_x % GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp) == 0);
      CHECK(std::has_single_bit(tile_pixels_y));
    }
  }
}

TEST_CASE("Direct resolve swaps red and blue and endianness like the fast copy",
          "[gpu][direct_resolve]") {
  using Format = xenos::ColorRenderTargetFormat;
  constexpr u32 kPixel = 0x8899AABB;
  CHECK(SwapDirectResolveRedBlue32bpp(kPixel, static_cast<u32>(Format::k_8_8_8_8), true) ==
        0x88BBAA99);
  CHECK(SwapDirectResolveRedBlue32bpp(kPixel, static_cast<u32>(Format::k_8_8_8_8_GAMMA), true) ==
        0x88BBAA99);
  CHECK(SwapDirectResolveRedBlue32bpp(kPixel, static_cast<u32>(Format::k_8_8_8_8), false) ==
        kPixel);
  // 2_10_10_10 swaps the 10-bit fields at bits 0 and 20.
  constexpr u32 kPacked = (2u << 30) | (0x3A5u << 20) | (0x0F0u << 10) | 0x15Au;
  for (Format format :
       {Format::k_2_10_10_10, Format::k_2_10_10_10_FLOAT, Format::k_2_10_10_10_AS_10_10_10_10,
        Format::k_2_10_10_10_FLOAT_AS_16_16_16_16}) {
    CHECK(SwapDirectResolveRedBlue32bpp(kPacked, static_cast<u32>(format), true) ==
          ((2u << 30) | (0x15Au << 20) | (0x0F0u << 10) | 0x3A5u));
  }
  for (Format format : {Format::k_16_16, Format::k_16_16_FLOAT, Format::k_32_FLOAT}) {
    CHECK(SwapDirectResolveRedBlue32bpp(kPixel, static_cast<u32>(format), true) == kPixel);
  }
  CHECK(SwapDirectResolveRedBlue64bpp(0x22221111, 0x44443333,
                                      static_cast<u32>(Format::k_16_16_16_16),
                                      true) == std::pair{0x22223333u, 0x44441111u});
  CHECK(SwapDirectResolveRedBlue64bpp(0x22221111, 0x44443333,
                                      static_cast<u32>(Format::k_32_32_FLOAT),
                                      true) == std::pair{0x22221111u, 0x44443333u});

  constexpr u32 kValue = 0x11223344;
  CHECK(SwapDirectResolveEndian32(kValue, xenos::Endian128::kNone) == kValue);
  CHECK(SwapDirectResolveEndian32(kValue, xenos::Endian128::k8in16) == 0x22114433);
  CHECK(SwapDirectResolveEndian32(kValue, xenos::Endian128::k8in32) == std::byteswap(kValue));
  CHECK(SwapDirectResolveEndian32(kValue, xenos::Endian128::k16in32) == 0x33441122);
  CHECK(SwapDirectResolveEndian32(kValue, xenos::Endian128::k8in64) == kValue);
  CHECK(SwapDirectResolveEndian32(kValue, xenos::Endian128::k8in128) == kValue);
  u64 value_64 = 0x8877665544332211;
  u64 swapped_64 = std::byteswap(value_64);
  CHECK(SwapDirectResolveEndian64(static_cast<u32>(value_64), static_cast<u32>(value_64 >> 32),
                                  xenos::Endian128::k8in64) ==
        std::pair{static_cast<u32>(swapped_64), static_cast<u32>(swapped_64 >> 32)});
  CHECK(SwapDirectResolveEndian64(0x11223344, 0x55667788, xenos::Endian128::k8in32) ==
        std::pair{0x44332211u, 0x88776655u});
}

TEST_CASE("Scaled resolves go direct only with the scaled layout allowed",
          "[gpu][direct_resolve][resolution_scale]") {
  auto color = EDRAMInfo(16, xenos::MSAASamples::k1X, 0, 0, false);
  std::vector<DirectResolveSource> owned{Source(xenos::MSAASamples::k1X, false, 48)};
  CHECK(ClassifyDirectResolve(true, CopyShader::kFast32bpp1x2xMSAA, true, false, color, 48,
                              owned) == DirectResolveEligibility::kResolutionScaled);
  CHECK(ClassifyDirectResolve(true, CopyShader::kFast32bpp1x2xMSAA, true, false, color, 48, owned,
                              true) == DirectResolveEligibility::kEligible);
  // The other reasons still apply.
  CHECK(ClassifyDirectResolve(true, CopyShader::kFull32bpp, true, false, color, 48, owned, true) ==
        DirectResolveEligibility::kConvertingCopyShader);
  std::vector<DirectResolveSource> partial{Source(xenos::MSAASamples::k1X, false, 47)};
  CHECK(ClassifyDirectResolve(true, CopyShader::kFast32bpp1x2xMSAA, true, false, color, 48, partial,
                              true) == DirectResolveEligibility::kPartialOwnership);
  CHECK(ClassifyDirectResolve(false, CopyShader::kFast32bpp1x2xMSAA, true, false, color, 48, owned,
                              true) == DirectResolveEligibility::kNotHostRenderTargets);
}

namespace {

/** Resolution scales the scaled layout tests cover, up to the largest the texture cache allows. */
constexpr std::pair<u32, u32> kScales[] = {{1, 1}, {2, 2}, {3, 3}, {2, 1}, {1, 2},
                                           {3, 2}, {4, 4}, {5, 3}, {7, 7}};

u32 GuestTiledOffset(bool is_array, u32 slice, u32 x, u32 y, u32 pitch, u32 height,
                     u32 bytes_per_block_log2) {
  return is_array ? static_cast<u32>(xenos::GetTiledOffset3D(
                        static_cast<rex::i32>(x), static_cast<rex::i32>(y),
                        static_cast<rex::i32>(slice), pitch, height, bytes_per_block_log2))
                  : static_cast<u32>(xenos::GetTiledOffset2D(static_cast<rex::i32>(x),
                                                             static_cast<rex::i32>(y), pitch,
                                                             bytes_per_block_log2));
}

}  // namespace

TEST_CASE("Scaled direct resolve keeps each host pixel in the scaled bytes of its guest block",
          "[gpu][direct_resolve][resolution_scale]") {
  for (u32 bytes_per_block_log2 : {2u, 3u}) {
    for (bool is_array : {false, true}) {
      for (auto [scale_x, scale_y] : kScales) {
        u32 slice = is_array ? 5 : 0;
        draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
        dest_coordinate_info.pitch_aligned_div_32 = 3;
        dest_coordinate_info.height_aligned_div_32 = 2;
        dest_coordinate_info.offset_x_div_8 = 0x5;
        dest_coordinate_info.offset_y_div_8 = 0x3;
        xenos::reg::RB_COPY_DEST_INFO dest_info{};
        dest_info.copy_dest_array = is_array;
        dest_info.copy_dest_layer = slice;
        INFO("bpb log2 " << bytes_per_block_log2 << " array " << is_array << " scale " << scale_x
                         << "x" << scale_y);
        u32 area = scale_x * scale_y;
        u32 bytes_per_block = u32(1) << bytes_per_block_log2;
        // Every host pixel of a 32x16 guest area: inside its guest 16-byte block's scaled bytes,
        // block aligned, and each slot taken once.
        std::unordered_set<u32> hits;
        for (u32 y = 0; y < 16 * scale_y; ++y) {
          for (u32 x = 0; x < 32 * scale_x; ++x) {
            u32 offset =
                GetDirectResolveScaledDestOffset(dest_info.value, dest_coordinate_info.packed, x, y,
                                                 bytes_per_block_log2, scale_x, scale_y);
            u32 guest =
                GuestTiledOffset(is_array, slice, x / scale_x + 0x5 * 8, y / scale_y + 0x3 * 8,
                                 3 * 32, 2 * 32, bytes_per_block_log2);
            u32 guest_block_scaled = (guest & ~u32(15)) * area;
            REQUIRE(offset >= guest_block_scaled);
            REQUIRE(offset < guest_block_scaled + 16 * area);
            REQUIRE((offset & (bytes_per_block - 1)) == 0);
            REQUIRE(hits.insert(offset).second);
          }
        }
        if (scale_x == 1 && scale_y == 1) {
          for (u32 y = 0; y < 16; ++y) {
            for (u32 x = 0; x < 32; ++x) {
              REQUIRE(GetDirectResolveScaledDestOffset(dest_info.value, dest_coordinate_info.packed,
                                                       x, y, bytes_per_block_log2, 1, 1) ==
                      GetDirectResolveDestOffset(dest_info.value, dest_coordinate_info.packed, x, y,
                                                 bytes_per_block_log2));
            }
          }
        }
      }
    }
  }
}

TEST_CASE("Scaled direct resolve places host blocks like the scaled copy and texture load",
          "[gpu][direct_resolve][resolution_scale]") {
  // The prebuilt scaled fast copies and scaled texture loads place host 16-byte block (bx, by) of
  // a guest 16-byte block at (bx * scale_y + by) * 16, column-major, pixels along X inside.
  draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
  dest_coordinate_info.pitch_aligned_div_32 = 1;
  u32 info = dest_coordinate_info.packed;
  // 32bpp at 2x2: guest pixels 0-3 of row 0 are host blocks (0,0) (0,1) (1,0) (1,1).
  CHECK(GetDirectResolveScaledDestOffset(0, info, 0, 0, 2, 2, 2) == 0);
  CHECK(GetDirectResolveScaledDestOffset(0, info, 0, 1, 2, 2, 2) == 16);
  CHECK(GetDirectResolveScaledDestOffset(0, info, 4, 0, 2, 2, 2) == 32);
  CHECK(GetDirectResolveScaledDestOffset(0, info, 5, 1, 2, 2, 2) == 52);
  // Host pixel 8 is guest pixel 4, the next guest block, 32 guest bytes on.
  CHECK(GetDirectResolveScaledDestOffset(0, info, 8, 0, 2, 2, 2) == 32 * 4);
  // Guest row 1 is 16 guest bytes on.
  CHECK(GetDirectResolveScaledDestOffset(0, info, 0, 2, 2, 2, 2) == 16 * 4);
  // 64bpp at 3x1: two pixels per block, guest pixels 0-1 are host pixels 0-5.
  CHECK(GetDirectResolveScaledDestOffset(0, info, 2, 0, 3, 3, 1) == 16);
  CHECK(GetDirectResolveScaledDestOffset(0, info, 5, 0, 3, 3, 1) == 40);
  CHECK(GetDirectResolveScaledDestOffset(0, info, 6, 0, 3, 3, 1) == 32 * 3);
}

TEST_CASE("A scaled direct resolve run is two 16-byte stores at the distance the shaders add",
          "[gpu][direct_resolve][resolution_scale]") {
  for (bool is_64bpp : {false, true}) {
    u32 bytes_per_block_log2 = 2 + is_64bpp;
    u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp);
    u32 pixels_per_store = pixels_per_thread / 2;
    for (bool is_array : {false, true}) {
      for (auto [scale_x, scale_y] : kScales) {
        INFO("64bpp " << is_64bpp << " array " << is_array << " scale " << scale_x << "x"
                      << scale_y);
        draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
        dest_coordinate_info.pitch_aligned_div_32 = 4;
        dest_coordinate_info.height_aligned_div_32 = 2;
        dest_coordinate_info.offset_x_div_8 = 3;
        dest_coordinate_info.offset_y_div_8 = 1;
        xenos::reg::RB_COPY_DEST_INFO dest_info{};
        dest_info.copy_dest_array = is_array;
        dest_info.copy_dest_layer = 2;
        u32 offset_x = 3 * 8 * scale_x;
        for (u32 y = 0; y < 8 * scale_y; ++y) {
          for (u32 x = 0; x < 96 * scale_x; x += pixels_per_thread) {
            u32 first =
                GetDirectResolveScaledDestOffset(dest_info.value, dest_coordinate_info.packed, x, y,
                                                 bytes_per_block_log2, scale_x, scale_y);
            REQUIRE((first & 15) == 0);
            // The shaders take the host block within the guest block from the absolute position.
            u32 host_block_x = (x + offset_x) >> (4 - bytes_per_block_log2);
            u32 distance =
                GetDirectResolveScaledSecondBlockDistance(host_block_x % scale_x, scale_x, scale_y);
            for (u32 i = 0; i < pixels_per_thread; ++i) {
              u32 block_base = i / pixels_per_store ? first + distance : first;
              REQUIRE(GetDirectResolveScaledDestOffset(dest_info.value, dest_coordinate_info.packed,
                                                       x + i, y, bytes_per_block_log2, scale_x,
                                                       scale_y) ==
                      block_base + ((i % pixels_per_store) << bytes_per_block_log2));
            }
          }
        }
      }
    }
  }
}

TEST_CASE(
    "Scaled direct resolve threads write every host pixel once from the sample the copy reads",
    "[gpu][direct_resolve][resolution_scale]") {
  struct Config {
    bool is_64bpp;
    xenos::MSAASamples msaa;
    u32 sample_select;
    u32 offset_x_div_8, offset_y_div_8;
    u32 width_div_8, height_div_8;
    u32 pitch_tiles, base_tiles;
    u32 split;
    u32 scale_x, scale_y;
    bool fill;
  };
  const Config configs[] = {
      {false, xenos::MSAASamples::k1X, 0, 0, 0, 20, 4, 16, 0, 0, 2, 2, true},
      {false, xenos::MSAASamples::k1X, 0, 9, 1, 21, 5, 4, 100, 3, 3, 3, true},
      {false, xenos::MSAASamples::k2X, 1, 3, 0, 13, 3, 8, 2040, 5, 3, 2, true},
      {false, xenos::MSAASamples::k4X, 2, 9, 1, 11, 6, 6, 37, 7, 2, 2, false},
      {false, xenos::MSAASamples::k4X, 3, 1, 0, 7, 2, 3, 0, 2, 7, 7, true},
      {true, xenos::MSAASamples::k1X, 0, 5, 1, 9, 3, 8, 64, 4, 1, 2, true},
      {true, xenos::MSAASamples::k2X, 1, 2, 0, 15, 4, 10, 2000, 11, 2, 1, true},
      {true, xenos::MSAASamples::k4X, 3, 9, 1, 6, 5, 12, 300, 9, 4, 4, true},
  };
  for (const Config& config : configs) {
    INFO("64bpp " << config.is_64bpp << " msaa " << static_cast<u32>(config.msaa) << " scale "
                  << config.scale_x << "x" << config.scale_y << " fill " << config.fill);
    auto edram_info =
        EDRAMInfo(config.pitch_tiles, config.msaa, config.base_tiles, 0, config.is_64bpp);
    edram_info.fill_half_pixel_offset = config.fill;
    draw_state::ResolveCoordinates coordinate_info;
    coordinate_info.edram_offset_x_div_8 = config.offset_x_div_8;
    coordinate_info.edram_offset_y_div_8 = config.offset_y_div_8;
    coordinate_info.width_div_8 = config.width_div_8;
    coordinate_info.draw_resolution_scale_x = config.scale_x;
    coordinate_info.draw_resolution_scale_y = config.scale_y;
    draw_state::ResolveCopyDestCoordinates dest_coordinate_info;
    dest_coordinate_info.copy_sample_select =
        static_cast<xenos::CopySampleSelect>(config.sample_select);
    u32 span_base, row_length, rows;
    draw_state::GetResolveEDRAMTileSpan(edram_info, coordinate_info, config.height_div_8, span_base,
                                        row_length, rows);
    u32 span_end = (rows - 1) * config.pitch_tiles + row_length;
    REQUIRE(config.split < span_end);

    auto [tile_pixels_x, tile_pixels_y] =
        GetDirectResolveTilePixels(config.is_64bpp, config.msaa, config.scale_x, config.scale_y);
    u32 msaa_x_log2 = config.msaa >= xenos::MSAASamples::k4X;
    u32 msaa_y_log2 = config.msaa >= xenos::MSAASamples::k2X;
    u32 tile_width = tile_pixels_x << msaa_x_log2;
    u32 tile_height = tile_pixels_y << msaa_y_log2;
    u32 width = config.width_div_8 * 8 * config.scale_x;
    u32 height = config.height_div_8 * 8 * config.scale_y;
    u32 fill_x = GetDirectResolveFillExtent(config.scale_x, config.fill);
    u32 fill_y = GetDirectResolveFillExtent(config.scale_y, config.fill);
    std::vector<u32> writes(static_cast<size_t>(width) * height);
    u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(config.is_64bpp);

    struct Owner {
      u32 start, end, base_tiles, pitch_tiles;
    };
    const Owner owners[] = {
        {0, config.split, config.base_tiles, config.pitch_tiles},
        {config.split, span_end, span_base + config.split - 1, config.pitch_tiles + 2},
    };
    for (const Owner& owner : owners) {
      DumpRectangle rectangle(nullptr, 0, 0, 0, 0);
      if (!MakeRectangle(owner.start, owner.end, row_length, config.pitch_tiles, rectangle)) {
        continue;
      }
      DumpRectangle::Dispatch dispatches[DumpRectangle::kMaxDispatches];
      u32 dispatch_count = rectangle.GetDispatches(config.pitch_tiles, row_length, dispatches);
      for (u32 d = 0; d < dispatch_count; ++d) {
        const DumpRectangle::Dispatch& dispatch = dispatches[d];
        EDRAMDumpShaderResolveDispatchTile dispatch_tile =
            GetDirectResolveDispatchTile(span_base + dispatch.offset, dispatch.width_tiles,
                                         config.base_tiles, config.pitch_tiles);
        auto [groups_x, groups_y] =
            GetDirectResolveGroupCount(dispatch.width_tiles, dispatch.height_tiles, config.is_64bpp,
                                       config.msaa, config.scale_x, config.scale_y);
        for (u32 thread_y = 0; thread_y < groups_y * kEDRAMDumpShaderResolveThreadsPerGroupY;
             ++thread_y) {
          for (u32 thread_x = 0; thread_x < groups_x * kEDRAMDumpShaderResolveThreadsPerGroupX;
               ++thread_x) {
            DirectResolveThread thread = GetDirectResolveThread(
                thread_x, thread_y, dispatch_tile, edram_info.packed, coordinate_info.packed,
                dest_coordinate_info.packed, config.height_div_8, owner.base_tiles,
                owner.pitch_tiles, config.is_64bpp, config.msaa, config.scale_x, config.scale_y);
            if (!thread.write) {
              continue;
            }
            REQUIRE(thread_x * pixels_per_thread < dispatch.width_tiles * tile_pixels_x);
            REQUIRE(thread_y < dispatch.height_tiles * tile_pixels_y);
            REQUIRE(thread.dest_x % pixels_per_thread == 0);
            REQUIRE(thread.fill_bias_y == GetDirectResolveFillBias(thread.dest_y, fill_y));
            for (u32 i = 0; i < pixels_per_thread; ++i) {
              u32 x = thread.dest_x + i, y = thread.dest_y;
              REQUIRE(x < width);
              REQUIRE(y < height);
              ++writes[static_cast<size_t>(y) * width + x];
              // The run's max(fill_x, i) is the general fill of each pixel.
              REQUIRE(std::max(thread.fill_x, i) - i == GetDirectResolveFillBias(x, fill_x));
              // The scaled copy: the band reads the first pixel past it, then the sample is found
              // in the scaled EDRAM tiles.
              u32 source_x = std::max(x, fill_x), source_y = std::max(y, fill_y);
              u32 sample_x =
                  ((source_x + config.offset_x_div_8 * 8 * config.scale_x) << msaa_x_log2) +
                  ((config.sample_select >> 1) & 1);
              u32 sample_y =
                  ((source_y + config.offset_y_div_8 * 8 * config.scale_y) << msaa_y_log2) +
                  (config.sample_select & 1);
              u32 edram_tile = config.base_tiles + (sample_y / tile_height) * config.pitch_tiles +
                               sample_x / tile_width;
              u32 span_tile = edram_tile - span_base;
              REQUIRE(span_tile >= owner.start);
              REQUIRE(span_tile < owner.end);
              u32 source_tile = edram_tile - owner.base_tiles;
              u32 expected_x =
                  (source_tile % owner.pitch_tiles) * tile_width + sample_x % tile_width;
              u32 expected_y =
                  (source_tile / owner.pitch_tiles) * tile_height + sample_y % tile_height;
              // The shaders add the fill to the pixel, keeping the run's sample index.
              CHECK((thread.source_sample_x >> msaa_x_log2) + std::max(thread.fill_x, i) ==
                    expected_x >> msaa_x_log2);
              u32 sample_mask_x = (u32(1) << msaa_x_log2) - 1;
              u32 sample_mask_y = (u32(1) << msaa_y_log2) - 1;
              CHECK((thread.source_sample_x & sample_mask_x) == (expected_x & sample_mask_x));
              CHECK((thread.source_sample_y >> msaa_y_log2) + thread.fill_bias_y ==
                    expected_y >> msaa_y_log2);
              CHECK((thread.source_sample_y & sample_mask_y) == (expected_y & sample_mask_y));
            }
          }
        }
      }
    }
    CHECK(std::all_of(writes.begin(), writes.end(), [](u32 count) { return count == 1; }));
  }
}

TEST_CASE("Scaled direct resolve tiles hold whole runs",
          "[gpu][direct_resolve][resolution_scale]") {
  // 240x48 host pixels at 32bpp 1x and 3x3: 30x48 threads.
  CHECK(GetDirectResolveGroupCount(1, 1, false, xenos::MSAASamples::k1X, 3, 3) ==
        std::pair{4u, 6u});
  for (bool is_64bpp : {false, true}) {
    for (xenos::MSAASamples msaa :
         {xenos::MSAASamples::k1X, xenos::MSAASamples::k2X, xenos::MSAASamples::k4X}) {
      for (auto [scale_x, scale_y] : kScales) {
        auto [tile_pixels_x, tile_pixels_y] =
            GetDirectResolveTilePixels(is_64bpp, msaa, scale_x, scale_y);
        auto [unscaled_x, unscaled_y] = GetDirectResolveTilePixels(is_64bpp, msaa);
        CHECK(tile_pixels_x == unscaled_x * scale_x);
        CHECK(tile_pixels_y == unscaled_y * scale_y);
        CHECK(tile_pixels_x % GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp) == 0);
        // The fill band is inside the first run and the first tile.
        CHECK(GetDirectResolveFillExtent(scale_x, true) <
              GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp));
        CHECK(GetDirectResolveFillExtent(scale_y, true) < tile_pixels_y);
      }
    }
  }
  CHECK(GetDirectResolveFillExtent(7, false) == 0);
  CHECK(GetDirectResolveFillExtent(7, true) == 3);
  CHECK(GetDirectResolveFillBias(0, 3) == 3);
  CHECK(GetDirectResolveFillBias(2, 3) == 1);
  CHECK(GetDirectResolveFillBias(3, 3) == 0);
  CHECK(GetDirectResolveFillBias(UINT32_MAX, 3) == 0);
}
