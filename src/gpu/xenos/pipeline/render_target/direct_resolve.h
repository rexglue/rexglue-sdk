/**
 * @file        gpu/xenos/pipeline/render_target/direct_resolve.h
 * @brief       Which resolves can go from host render targets straight into shared memory, and
 *              the addressing the direct resolve shaders compute.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <span>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"

namespace rex::gpu {

/** Whether a resolve can skip the EDRAM buffer round trip, and if not, why. */
enum class DirectResolveEligibility : u8 {
  kEligible,
  /** The EDRAM buffer holds the real data on this path. */
  kNotHostRenderTargets,
  /** The copy converts formats or averages samples, which the direct shaders do not do. */
  kConvertingCopyShader,
  /** Resolution scaled, and direct resolves into the scaled layout are off. */
  kResolutionScaled,
  /** No render target owns any of the source tiles. */
  kNoOwnership,
  /**
   * A source render target's sample layout differs from the one the resolve reads EDRAM with, so
   * its bits only line up after the round trip.
   */
  kSourceLayoutMismatch,
  /** Part of the source is owned by no render target, and the round trip copies EDRAM there. */
  kPartialOwnership,
};

inline const char* GetDirectResolveEligibilityName(DirectResolveEligibility eligibility) {
  switch (eligibility) {
    case DirectResolveEligibility::kEligible:
      return "eligible";
    case DirectResolveEligibility::kNotHostRenderTargets:
      return "not host render targets";
    case DirectResolveEligibility::kConvertingCopyShader:
      return "converting copy shader";
    case DirectResolveEligibility::kResolutionScaled:
      return "resolution scaled";
    case DirectResolveEligibility::kNoOwnership:
      return "no ownership";
    case DirectResolveEligibility::kSourceLayoutMismatch:
      return "source layout mismatch";
    case DirectResolveEligibility::kPartialOwnership:
      return "partial ownership";
  }
  return "unknown";
}

/** One render target owning part of a resolve's source tiles. */
struct DirectResolveSource {
  bool is_depth = false;
  xenos::MSAASamples msaa_samples = xenos::MSAASamples::k1X;
  bool is_64bpp = false;
  /** Tiles of the resolve's span this render target owns. */
  u64 tile_count = 0;
};

/** Whether the copy shader is a bitwise one, the only kind the direct shaders reproduce. */
constexpr bool IsDirectResolveCopyShader(draw_state::ResolveCopyShaderIndex copy_shader) {
  switch (copy_shader) {
    case draw_state::ResolveCopyShaderIndex::kFast32bpp1x2xMSAA:
    case draw_state::ResolveCopyShaderIndex::kFast32bpp4xMSAA:
    case draw_state::ResolveCopyShaderIndex::kFast64bpp1x2xMSAA:
    case draw_state::ResolveCopyShaderIndex::kFast64bpp4xMSAA:
      return true;
    default:
      return false;
  }
}

/**
 * Decides whether a resolve can read its source render targets straight into shared memory.
 *
 * Formats within one sample layout may differ, as the fast copy is bitwise and only picks a red
 * and blue swap from the resolve's format, which the direct shaders do the same way.
 *
 * @param edram_info Layout of the resolve source, ResolveRequest::depth_edram_info or
 *        color_edram_info.
 * @param span_tiles Tiles of ResolveRequest::GetCopyEDRAMTileSpan, row length times rows.
 * @param sources Render targets owning tiles of the span.
 * @param scaled_layout Whether a resolution scaled resolve may be written in the scaled layout.
 */
inline DirectResolveEligibility ClassifyDirectResolve(
    bool host_render_targets, draw_state::ResolveCopyShaderIndex copy_shader,
    bool resolution_scaled, bool is_depth, draw_state::ResolveEDRAMLayout edram_info,
    u64 span_tiles, std::span<const DirectResolveSource> sources, bool scaled_layout = false) {
  if (!host_render_targets) {
    return DirectResolveEligibility::kNotHostRenderTargets;
  }
  if (!IsDirectResolveCopyShader(copy_shader)) {
    return DirectResolveEligibility::kConvertingCopyShader;
  }
  if (resolution_scaled && !scaled_layout) {
    return DirectResolveEligibility::kResolutionScaled;
  }
  if (sources.empty()) {
    return DirectResolveEligibility::kNoOwnership;
  }
  bool is_64bpp = !is_depth && edram_info.format_is_64bpp;
  u64 owned_tiles = 0;
  for (const DirectResolveSource& source : sources) {
    if (source.is_depth != is_depth || source.msaa_samples != edram_info.msaa_samples ||
        source.is_64bpp != is_64bpp) {
      return DirectResolveEligibility::kSourceLayoutMismatch;
    }
    owned_tiles += source.tile_count;
  }
  if (owned_tiles != span_tiles) {
    return DirectResolveEligibility::kPartialOwnership;
  }
  return DirectResolveEligibility::kEligible;
}

/** Positions of the packed resolve constant fields the direct shaders extract. */
inline constexpr u32 kDirectResolveEDRAMInfoBaseTilesShift =
    xenos::kEDRAMPitchTilesBits + xenos::kMSAASamplesBits + 1;
inline constexpr u32 kDirectResolveEDRAMInfoFormatShift =
    kDirectResolveEDRAMInfoBaseTilesShift + xenos::kEDRAMBaseTilesBits;
/** ResolveEDRAMLayout::fill_half_pixel_offset, after the format and the 64bpp flag. */
inline constexpr u32 kDirectResolveEDRAMInfoFillHalfPixelOffsetShift =
    kDirectResolveEDRAMInfoFormatShift + xenos::kRenderTargetFormatBits + 1;
inline constexpr u32 kDirectResolveCoordinateInfoOffsetXShift = 0;
inline constexpr u32 kDirectResolveCoordinateInfoOffsetXBits = 4;
inline constexpr u32 kDirectResolveCoordinateInfoOffsetYShift = 4;
inline constexpr u32 kDirectResolveCoordinateInfoWidthShift = 5;
inline constexpr u32 kDirectResolveCoordinateInfoWidthBits =
    xenos::kResolveSizeBits - xenos::kResolveAlignmentPixelsLog2;
inline constexpr u32 kDirectResolveDestInfoEndianBits = 3;
inline constexpr u32 kDirectResolveDestInfoIsArrayShift = 3;
inline constexpr u32 kDirectResolveDestInfoSliceShift = 4;
inline constexpr u32 kDirectResolveDestInfoSliceBits = 3;
inline constexpr u32 kDirectResolveDestInfoSwapShift = 24;
inline constexpr u32 kDirectResolveDestCoordinateInfoPitchBits =
    xenos::kTexture2DCubeMaxWidthHeightLog2 + 2 - xenos::kTextureTileWidthHeightLog2;
inline constexpr u32 kDirectResolveDestCoordinateInfoHeightShift =
    kDirectResolveDestCoordinateInfoPitchBits;
inline constexpr u32 kDirectResolveDestCoordinateInfoOffsetBits =
    7 - xenos::kResolveAlignmentPixelsLog2;
inline constexpr u32 kDirectResolveDestCoordinateInfoOffsetXShift =
    2 * kDirectResolveDestCoordinateInfoPitchBits;
inline constexpr u32 kDirectResolveDestCoordinateInfoOffsetYShift =
    kDirectResolveDestCoordinateInfoOffsetXShift + kDirectResolveDestCoordinateInfoOffsetBits;
inline constexpr u32 kDirectResolveDestCoordinateInfoSampleSelectShift =
    kDirectResolveDestCoordinateInfoOffsetYShift + kDirectResolveDestCoordinateInfoOffsetBits;
/** Rows of a 3D macro tile, XENOS_TEXTURE_MACRO_TILE_HEIGHT_3D_LOG2. */
inline constexpr u32 kDirectResolveMacroTileHeight3DLog2 = 4;

constexpr u32 DirectResolveExtract(u32 value, u32 shift, u32 bits) {
  return (value >> shift) & ((u32(1) << bits) - 1);
}

/** Host pixels a source tile covers along X and Y for a sample layout and resolution scale. */
constexpr std::pair<u32, u32> GetDirectResolveTilePixels(bool is_64bpp,
                                                         xenos::MSAASamples msaa_samples,
                                                         u32 scale_x = 1, u32 scale_y = 1) {
  return {((xenos::kEDRAMTileWidthSamples >> static_cast<u32>(is_64bpp)) >>
           static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X)) *
              scale_x,
          (xenos::kEDRAMTileHeightSamples >>
           static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X)) *
              scale_y};
}

/** Group counts of a direct resolve dispatch over a rectangle of tiles. */
constexpr std::pair<u32, u32> GetDirectResolveGroupCount(u32 width_tiles, u32 height_tiles,
                                                         bool is_64bpp,
                                                         xenos::MSAASamples msaa_samples,
                                                         u32 scale_x = 1, u32 scale_y = 1) {
  auto [tile_pixels_x, tile_pixels_y] =
      GetDirectResolveTilePixels(is_64bpp, msaa_samples, scale_x, scale_y);
  u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp);
  u32 threads_x = (width_tiles * tile_pixels_x + (pixels_per_thread - 1)) / pixels_per_thread;
  return {(threads_x + (kEDRAMDumpShaderResolveThreadsPerGroupX - 1)) /
              kEDRAMDumpShaderResolveThreadsPerGroupX,
          (height_tiles * tile_pixels_y + (kEDRAMDumpShaderResolveThreadsPerGroupY - 1)) /
              kEDRAMDumpShaderResolveThreadsPerGroupY};
}

/**
 * Where a dispatch starting at an (unwrapped) EDRAM tile is in the resolve's tile grid.
 *
 * @param width_tiles Width of the dispatch in tiles.
 * @param edram_base_tiles ResolveEDRAMLayout::base_tiles of the resolve.
 * @param pitch_tiles ResolveEDRAMLayout::pitch_tiles of the resolve.
 */
inline EDRAMDumpShaderResolveDispatchTile GetDirectResolveDispatchTile(u32 dispatch_first_tile,
                                                                       u32 width_tiles,
                                                                       u32 edram_base_tiles,
                                                                       u32 pitch_tiles) {
  u32 relative = dispatch_first_tile - edram_base_tiles;
  EDRAMDumpShaderResolveDispatchTile dispatch_tile;
  dispatch_tile.tile_x = relative % pitch_tiles;
  dispatch_tile.tile_y = relative / pitch_tiles;
  dispatch_tile.width_tiles = width_tiles;
  return dispatch_tile;
}

/** XenosTextureTiledAddressCombine of the guest tiled layout. */
constexpr u32 CombineDirectResolveTiledAddress(u32 outer_inner_bytes, u32 bank, u32 pipe,
                                               u32 y_lsb) {
  return (y_lsb << 4) | (pipe << 6) | (bank << 11) | (outer_inner_bytes & 0xF) |
         (((outer_inner_bytes >> 4) & 0x1) << 5) | (((outer_inner_bytes >> 5) & 0x7) << 8) |
         (outer_inner_bytes >> 8 << 12);
}

/** The tiled address step for x blocks along X within a macro tile. */
constexpr u32 GetDirectResolveTiledAddressXInMacroXor(u32 x, u32 bytes_per_block_log2) {
  return CombineDirectResolveTiledAddress((x & 0x7) << bytes_per_block_log2, 0, (x >> 3) & 0x3, 0);
}

/**
 * Byte offset of a destination texture pixel in the guest tiled layout, 2D or the slice of an
 * array (XenosTextureTiledAddress2D/3D).
 */
constexpr u32 GetDirectResolveTiledOffset(u32 dest_info, u32 dest_coordinate_info, u32 x, u32 y,
                                          u32 bytes_per_block_log2) {
  u32 pitch_macro_tiles =
      DirectResolveExtract(dest_coordinate_info, 0, kDirectResolveDestCoordinateInfoPitchBits);
  if (dest_info & (u32(1) << kDirectResolveDestInfoIsArrayShift)) {
    u32 slice = DirectResolveExtract(dest_info, kDirectResolveDestInfoSliceShift,
                                     kDirectResolveDestInfoSliceBits);
    u32 slice_pitch_macro_tiles =
        DirectResolveExtract(dest_coordinate_info, kDirectResolveDestCoordinateInfoHeightShift,
                             kDirectResolveDestCoordinateInfoPitchBits)
        << (xenos::kTextureTileWidthHeightLog2 - kDirectResolveMacroTileHeight3DLog2);
    u32 outer_blocks =
        (((slice >> 2) * slice_pitch_macro_tiles + (y >> kDirectResolveMacroTileHeight3DLog2)) *
             pitch_macro_tiles +
         (x >> 5))
        << 7;
    u32 inner_blocks = ((slice & 0x3) << 5) | (((y >> 1) & 0x3) << 3) | (x & 0x7);
    u32 bank = ((y >> 3) ^ (slice >> 2)) & 0x1;
    return CombineDirectResolveTiledAddress((outer_blocks | inner_blocks) << bytes_per_block_log2,
                                            bank, ((x >> 3) & 0x3) ^ (bank << 1), y & 1);
  }
  u32 outer_blocks = ((y >> 5) * pitch_macro_tiles + (x >> 5)) << 6;
  u32 inner_blocks = (((y >> 1) & 0x7) << 3) | (x & 0x7);
  return CombineDirectResolveTiledAddress((outer_blocks | inner_blocks) << bytes_per_block_log2,
                                          (y >> 4) & 0x1,
                                          ((x >> 3) & 0x3) ^ (((y >> 3) & 0x1) << 1), y & 1);
}

/**
 * Byte offset of a destination pixel from the destination base, as the direct shaders compute it
 * (XeResolveDestPixelAddress without resolution scaling).
 *
 * @param dest_x Pixel relative to the resolve rectangle.
 */
constexpr u32 GetDirectResolveDestOffset(u32 dest_info, u32 dest_coordinate_info, u32 dest_x,
                                         u32 dest_y, u32 bytes_per_block_log2) {
  u32 x = dest_x +
          (DirectResolveExtract(dest_coordinate_info, kDirectResolveDestCoordinateInfoOffsetXShift,
                                kDirectResolveDestCoordinateInfoOffsetBits)
           << xenos::kResolveAlignmentPixelsLog2);
  u32 y = dest_y +
          (DirectResolveExtract(dest_coordinate_info, kDirectResolveDestCoordinateInfoOffsetYShift,
                                kDirectResolveDestCoordinateInfoOffsetBits)
           << xenos::kResolveAlignmentPixelsLog2);
  return GetDirectResolveTiledOffset(dest_info, dest_coordinate_info, x, y, bytes_per_block_log2);
}

/**
 * Byte offset of a host destination pixel from the destination base in the resolution-scaled
 * layout the scaled resolve copies write and the scaled texture loads read. Each 16-byte block of
 * the guest tiled layout becomes scale_x * scale_y host 16-byte blocks, column-major, each holding
 * a 16-byte run of host pixels along X.
 *
 * @param dest_x Host pixel relative to the resolve rectangle.
 */
constexpr u32 GetDirectResolveScaledDestOffset(u32 dest_info, u32 dest_coordinate_info, u32 dest_x,
                                               u32 dest_y, u32 bytes_per_block_log2, u32 scale_x,
                                               u32 scale_y) {
  u32 x = dest_x +
          (DirectResolveExtract(dest_coordinate_info, kDirectResolveDestCoordinateInfoOffsetXShift,
                                kDirectResolveDestCoordinateInfoOffsetBits)
           << xenos::kResolveAlignmentPixelsLog2) *
              scale_x;
  u32 y = dest_y +
          (DirectResolveExtract(dest_coordinate_info, kDirectResolveDestCoordinateInfoOffsetYShift,
                                kDirectResolveDestCoordinateInfoOffsetBits)
           << xenos::kResolveAlignmentPixelsLog2) *
              scale_y;
  u32 pixels_per_block_log2 = 4 - bytes_per_block_log2;
  u32 host_block_x = x >> pixels_per_block_log2;
  u32 guest_block_x = host_block_x / scale_x;
  u32 guest_y = y / scale_y;
  u32 host_block_in_guest =
      (host_block_x - guest_block_x * scale_x) * scale_y + (y - guest_y * scale_y);
  return GetDirectResolveTiledOffset(dest_info, dest_coordinate_info,
                                     guest_block_x << pixels_per_block_log2, guest_y,
                                     bytes_per_block_log2) *
             (scale_x * scale_y) +
         (((host_block_in_guest << pixels_per_block_log2) |
           (x & ((u32(1) << pixels_per_block_log2) - 1)))
          << bytes_per_block_log2);
}

/**
 * Distance from the first to the second 16-byte block of a run in the scaled layout. The run
 * starts on an even host block, so when it leaves the guest block it enters the next one of the
 * same row, 32 guest bytes on.
 *
 * @param host_block_in_guest_x Host block of the run's start within its guest block along X.
 */
constexpr u32 GetDirectResolveScaledSecondBlockDistance(u32 host_block_in_guest_x, u32 scale_x,
                                                        u32 scale_y) {
  return (host_block_in_guest_x + 1 == scale_x ? 16 * (scale_x + 1) : 16) * scale_y;
}

/** Host pixels on the left or top of a scaled resolve that the half pixel offset fill covers. */
constexpr u32 GetDirectResolveFillExtent(u32 scale, bool fill_half_pixel_offset) {
  return fill_half_pixel_offset ? scale >> 1 : 0;
}

/**
 * How far past a destination pixel the half pixel offset fill reads the source, so the pixels in
 * the band take the first one past it, as the scaled resolve copies do.
 */
constexpr u32 GetDirectResolveFillBias(u32 dest, u32 fill_extent) {
  return dest < fill_extent ? fill_extent - dest : 0;
}

/** What one direct resolve thread does, as the shaders compute it. */
struct DirectResolveThread {
  /** Whether the run is inside the dispatch and the resolve rectangle, and is stored. */
  bool write = false;
  /** First pixel of the run, relative to the resolve rectangle, in host pixels. */
  u32 dest_x = 0;
  u32 dest_y = 0;
  /** Unwrapped EDRAM tile of the run. */
  u32 edram_tile_index = 0;
  /** Source render target sample of the run's first pixel, before the half pixel offset fill. */
  u32 source_sample_x = 0;
  u32 source_sample_y = 0;
  /**
   * Half pixel offset fill: the run's pixel i reads source pixel max(fill_x, i) of the run, and
   * the row is fill_bias_y further down.
   */
  u32 fill_x = 0;
  u32 fill_bias_y = 0;
};

/**
 * Places a direct resolve thread of a dispatch, mirroring the shaders.
 *
 * @param source_base_tiles Base tile of the source render target.
 * @param source_pitch_tiles Pitch of the source render target in tiles.
 * @param scale_x,scale_y Draw resolution scale, for the scaled destination layout.
 */
constexpr DirectResolveThread GetDirectResolveThread(
    u32 thread_x, u32 thread_y, EDRAMDumpShaderResolveDispatchTile dispatch_tile, u32 edram_info,
    u32 coordinate_info, u32 dest_coordinate_info, u32 height_div_8, u32 source_base_tiles,
    u32 source_pitch_tiles, bool is_64bpp, xenos::MSAASamples msaa_samples, u32 scale_x = 1,
    u32 scale_y = 1) {
  auto [tile_pixels_x, tile_pixels_y] =
      GetDirectResolveTilePixels(is_64bpp, msaa_samples, scale_x, scale_y);
  u32 msaa_x_log2 = static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X);
  u32 msaa_y_log2 = static_cast<u32>(msaa_samples >= xenos::MSAASamples::k2X);
  u32 run_x = thread_x * GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp);
  u32 tile_x = dispatch_tile.tile_x + run_x / tile_pixels_x;
  u32 tile_y = dispatch_tile.tile_y + thread_y / tile_pixels_y;
  u32 pixel_in_tile_x = run_x % tile_pixels_x;
  u32 pixel_in_tile_y = thread_y % tile_pixels_y;
  DirectResolveThread thread;
  // Pixels before the rectangle wrap around and fail the comparison.
  thread.dest_x = tile_x * tile_pixels_x + pixel_in_tile_x -
                  (DirectResolveExtract(coordinate_info, kDirectResolveCoordinateInfoOffsetXShift,
                                        kDirectResolveCoordinateInfoOffsetXBits)
                   << xenos::kResolveAlignmentPixelsLog2) *
                      scale_x;
  thread.dest_y =
      tile_y * tile_pixels_y + pixel_in_tile_y -
      (DirectResolveExtract(coordinate_info, kDirectResolveCoordinateInfoOffsetYShift, 1)
       << xenos::kResolveAlignmentPixelsLog2) *
          scale_y;
  // The groups round the dispatch up, and runs past its tiles belong to other dispatches.
  thread.write =
      run_x < dispatch_tile.width_tiles * tile_pixels_x &&
      thread.dest_x < (DirectResolveExtract(coordinate_info, kDirectResolveCoordinateInfoWidthShift,
                                            kDirectResolveCoordinateInfoWidthBits)
                       << xenos::kResolveAlignmentPixelsLog2) *
                          scale_x &&
      thread.dest_y < (height_div_8 << xenos::kResolveAlignmentPixelsLog2) * scale_y;
  bool fill = DirectResolveExtract(edram_info, kDirectResolveEDRAMInfoFillHalfPixelOffsetShift, 1);
  // Runs start at a multiple of their length from the rectangle, so only the first is in the band.
  thread.fill_x =
      GetDirectResolveFillBias(thread.dest_x, GetDirectResolveFillExtent(scale_x, fill));
  thread.fill_bias_y =
      GetDirectResolveFillBias(thread.dest_y, GetDirectResolveFillExtent(scale_y, fill));
  u32 sample_select = DirectResolveExtract(dest_coordinate_info,
                                           kDirectResolveDestCoordinateInfoSampleSelectShift, 3);
  u32 tile_sample_x = (pixel_in_tile_x << msaa_x_log2) + ((sample_select >> 1) & 1);
  u32 tile_sample_y = (pixel_in_tile_y << msaa_y_log2) + (sample_select & 1);
  thread.edram_tile_index =
      DirectResolveExtract(edram_info, kDirectResolveEDRAMInfoBaseTilesShift,
                           xenos::kEDRAMBaseTilesBits) +
      DirectResolveExtract(edram_info, 0, xenos::kEDRAMPitchTilesBits) * tile_y + tile_x;
  u32 source_tile_index = thread.edram_tile_index - source_base_tiles;
  u32 tile_width = tile_pixels_x << msaa_x_log2;
  u32 tile_height = tile_pixels_y << msaa_y_log2;
  thread.source_sample_x = tile_width * (source_tile_index % source_pitch_tiles) + tile_sample_x;
  thread.source_sample_y = tile_height * (source_tile_index / source_pitch_tiles) + tile_sample_y;
  return thread;
}

/** XeResolveSwapRedBlue of the fast copy for one 32bpp pixel, keyed on the resolve's format. */
constexpr u32 SwapDirectResolveRedBlue32bpp(u32 pixel, u32 edram_format, bool dest_swap) {
  if (!dest_swap) {
    return pixel;
  }
  switch (static_cast<xenos::ColorRenderTargetFormat>(edram_format)) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return (pixel & ~u32(0xFF00FF)) | ((pixel & 0xFF) << 16) | ((pixel >> 16) & 0xFF);
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return (pixel & ~u32(0x3FF003FF)) | ((pixel & 0x3FF) << 20) | ((pixel >> 20) & 0x3FF);
    default:
      return pixel;
  }
}

/** XeResolveSwap4PixelsRedBlue64bpp for one 64bpp pixel. */
constexpr std::pair<u32, u32> SwapDirectResolveRedBlue64bpp(u32 low, u32 high, u32 edram_format,
                                                            bool dest_swap) {
  auto format = static_cast<xenos::ColorRenderTargetFormat>(edram_format);
  if (!dest_swap || (format != xenos::ColorRenderTargetFormat::k_16_16_16_16 &&
                     format != xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT)) {
    return {low, high};
  }
  return {(low & ~u32(0xFFFF)) | (high & 0xFFFF), (high & ~u32(0xFFFF)) | (low & 0xFFFF)};
}

/** XeEndianSwap32. 8in64 and 8in128 leave 32bpp data alone, as in the fast copy. */
constexpr u32 SwapDirectResolveEndian32(u32 value, xenos::Endian128 endian) {
  if (endian == xenos::Endian128::k8in16 || endian == xenos::Endian128::k8in32) {
    value = ((value & 0x00FF00FF) << 8) | ((value & 0xFF00FF00) >> 8);
  }
  if (endian == xenos::Endian128::k8in32 || endian == xenos::Endian128::k16in32) {
    value = (value << 16) | (value >> 16);
  }
  return value;
}

/** XeEndianSwap64, which exchanges the dwords for 8in64 and then swaps them as 8in32. */
constexpr std::pair<u32, u32> SwapDirectResolveEndian64(u32 low, u32 high,
                                                        xenos::Endian128 endian) {
  if (endian == xenos::Endian128::k8in64) {
    return {SwapDirectResolveEndian32(high, xenos::Endian128::k8in32),
            SwapDirectResolveEndian32(low, xenos::Endian128::k8in32)};
  }
  return {SwapDirectResolveEndian32(low, endian), SwapDirectResolveEndian32(high, endian)};
}

}  // namespace rex::gpu
