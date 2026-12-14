/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the EDRAM dump shader key, constants and SPIR-V emitter
 *              out of the Vulkan render target cache, added the direct resolve variant and its
 *              resolution-scaled layout
 */

#pragma once

#include <vector>

#include <rex/assert.h>
#include <rex/hash.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

namespace rex::gpu {

/**
 * Selects the shader that copies a host render target's samples into the EDRAM buffer in the
 * guest tile layout, the first half of a resolve on the host render target path.
 */
union EDRAMDumpShaderKey {
  u32 key;
  struct {
    xenos::MSAASamples msaa_samples : 2;
    u32 resource_format : 4;
    /**
     * Above the format because this affects the pipeline layout, so after sorting it changes at
     * most once. Depth buffers have an additional stencil source.
     */
    u32 is_depth : 1;
    /**
     * Store into the resolve destination in the guest texture layout instead of the EDRAM buffer.
     * Only for resolves the copy would do bitwise. With resolution scaling, the destination is
     * the scaled layout, bound from the destination base, and the destination base constant is
     * unused.
     */
    u32 direct_resolve : 1;
    /**
     * The source render target is at 1x, kept there by draw_resolution_scale_threshold, so with
     * resolution scaling each of its pixels fills every host pixel of the guest pixel. Dumps only.
     */
    u32 source_scale_native : 1;
    /** Dumps the source_scale_native source in the 1x layout. Dumps only. */
    u32 native_layout : 1;
  };

  EDRAMDumpShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

  using Hasher = rex::KeyHasher<EDRAMDumpShaderKey>;
  bool operator==(const EDRAMDumpShaderKey& other_key) const { return key == other_key.key; }
  bool operator!=(const EDRAMDumpShaderKey& other_key) const { return !(*this == other_key); }
  bool operator<(const EDRAMDumpShaderKey& other_key) const { return key < other_key.key; }

  xenos::ColorRenderTargetFormat GetColorFormat() const {
    REX_ASSERT(!is_depth);
    return static_cast<xenos::ColorRenderTargetFormat>(resource_format);
  }
  xenos::DepthRenderTargetFormat GetDepthFormat() const {
    REX_ASSERT(is_depth);
    return static_cast<xenos::DepthRenderTargetFormat>(resource_format);
  }

  /** Whether the format is one the dump shader can pack. */
  bool IsFormatDumpable() const {
    if (is_depth) {
      return resource_format <= static_cast<u32>(xenos::DepthRenderTargetFormat::kD24FS8);
    }
    return xenos::IsColorRenderTargetFormatValid(GetColorFormat());
  }
};

/** Pitches of the dump destination and source, in the layout the dump shaders extract. */
union EDRAMDumpPitches {
  u32 pitches;
  struct {
    /** Both in tiles. */
    u32 dest_pitch : xenos::kEDRAMPitchTilesBits;
    u32 source_pitch : xenos::kEDRAMPitchTilesBits;
  };
  EDRAMDumpPitches() : pitches(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(pitches)); }
  bool operator==(const EDRAMDumpPitches& other_pitches) const {
    return pitches == other_pitches.pitches;
  }
  bool operator!=(const EDRAMDumpPitches& other_pitches) const { return !(*this == other_pitches); }
};

/** Tile offsets of one dump dispatch, in the layout the dump shaders extract. */
union EDRAMDumpOffsets {
  u32 offsets;
  struct {
    /** May be beyond the EDRAM tile count when EDRAM addressing wraps, hence 1 extra bit. */
    u32 dispatch_first_tile : xenos::kEDRAMBaseTilesBits + 1;
    u32 source_base_tiles : xenos::kEDRAMBaseTilesBits;
    /**
     * The source's rows are a period past its base, so its tiles are a period further. Read only
     * by the SPIR-V dump shader, not by the direct resolve or DXBC shaders.
     */
    u32 source_next_period : 1;
  };
  EDRAMDumpOffsets() : offsets(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(offsets)); }
  bool operator==(const EDRAMDumpOffsets& other_offsets) const {
    return offsets == other_offsets.offsets;
  }
  bool operator!=(const EDRAMDumpOffsets& other_offsets) const { return !(*this == other_offsets); }
};

/**
 * Group size of the SPIR-V dump shader. Any group size works as long as an integer multiple of
 * it is 80x16 samples for 32bpp or 40x16 samples for 64bpp. 8x16 is 128, the minimum required
 * group size and the maximum subgroup size on Vulkan.
 */
inline constexpr u32 kEDRAMDumpShaderSamplesPerGroupX = 8;
inline constexpr u32 kEDRAMDumpShaderSamplesPerGroupY = 16;

/**
 * A direct resolve dispatches over destination pixels rather than EDRAM samples, so that the runs
 * the guest texture layout stores contiguously are whole 16-byte stores. Four 32bpp pixels (or two
 * 64bpp ones) are 16 adjacent bytes, the next four are elsewhere in the tile, so a thread does two.
 */
inline constexpr u32 kEDRAMDumpShaderResolvePixelsPerStore = 4;
inline constexpr u32 kEDRAMDumpShaderResolvePixelsPerThreadAt32bpp =
    kEDRAMDumpShaderResolvePixelsPerStore * 2;
/** Pixels per direct resolve thread, halved for 64bpp. */
constexpr u32 GetEDRAMDumpShaderResolvePixelsPerThread(bool is_64bpp) {
  return kEDRAMDumpShaderResolvePixelsPerThreadAt32bpp >> static_cast<u32>(is_64bpp);
}
/** 64 threads per direct resolve group, like the resolve copy shaders. */
inline constexpr u32 kEDRAMDumpShaderResolveThreadsPerGroupX = 8;
inline constexpr u32 kEDRAMDumpShaderResolveThreadsPerGroupY = 8;

/** Push constants of the SPIR-V dump shader, one u32 each, in declaration order. */
// NOLINTNEXTLINE(performance-enum-size): indexes 32-bit shader constants
enum EDRAMDumpShaderPushConstant : u32 {
  /** EDRAMDumpPitches. May be different for different sources. */
  kEDRAMDumpShaderPushConstantPitches,
  /** EDRAMDumpOffsets. May be changed multiple times for the same source. */
  kEDRAMDumpShaderPushConstantOffsets,

  /**
   * Direct resolve only, constant across a resolve: draw_state::ResolveCopyShaderConstants, plus
   * the resolve height, as the dispatch covers whole tiles rather than the resolve rectangle.
   */
  kEDRAMDumpShaderPushConstantResolveEDRAMInfo,
  kEDRAMDumpShaderPushConstantResolveCoordinateInfo,
  kEDRAMDumpShaderPushConstantResolveDestInfo,
  kEDRAMDumpShaderPushConstantResolveDestCoordinateInfo,
  kEDRAMDumpShaderPushConstantResolveDestBase,
  kEDRAMDumpShaderPushConstantResolveHeightDiv8,
  /** Direct resolve only: EDRAMDumpShaderResolveDispatchTile of the dispatch. */
  kEDRAMDumpShaderPushConstantResolveDispatchTile,

  kEDRAMDumpShaderPushConstantCount,
};

/**
 * Where a direct resolve dispatch's first tile is in the resolve's tile grid, and how many tiles
 * wide it is, so the threads rounding the dispatch up to whole groups store nothing.
 */
union EDRAMDumpShaderResolveDispatchTile {
  u32 packed;
  struct {
    u32 tile_x : xenos::kEDRAMPitchTilesBits;
    u32 tile_y : xenos::kEDRAMPitchTilesBits;
    u32 width_tiles : xenos::kEDRAMPitchTilesBits;
  };
  EDRAMDumpShaderResolveDispatchTile() : packed(0) {
    REX_STATIC_ASSERT_SIZE(*this, sizeof(packed));
  }
};

/** What the emitter cannot derive from the key: bindings and the backend's format policy. */
struct EDRAMDumpShaderOptions {
  /**
   * Descriptor sets of the destination (binding 0) and of the source (binding 0, plus the stencil
   * at binding 1 for depth). The destination is the EDRAM buffer, or with direct_resolve the
   * resolve destination as 16-byte elements.
   */
  u32 descriptor_set_dest = 0;
  u32 descriptor_set_source = 1;

  /** Guest to host resolution scale that the tile addressing is computed against. */
  u32 resolution_scale_x = 1;
  u32 resolution_scale_y = 1;

  /** Whether guest 2x MSAA uses real 2-sample host images, which decides the sample indices. */
  bool msaa_2x_attachments_supported = false;

  /** Color only: whether the source view is an integer. Only 16 and 32 bit formats use it. */
  bool source_is_uint = false;
  /** Color only: whether a 16-bit per component source holds floats rather than snorm. */
  bool source_16_is_float = false;
  /** Color only: whether 8_8_8_8_GAMMA is stored as linear R16G16B16A16_UNORM. */
  bool gamma_as_unorm16 = false;

  /** Depth only: whether float24 conversion rounds to nearest even rather than truncating. */
  bool depth_float24_round = false;
};

/**
 * Builds the SPIR-V 1.0 compute shader dumping one host render target format to the EDRAM
 * buffer, or with direct_resolve, resolving it straight into the destination.
 *
 * @return SPIR-V words, or empty if the key's format is not dumpable.
 */
std::vector<u32> BuildEDRAMDumpShaderSPIRV(EDRAMDumpShaderKey key,
                                           const EDRAMDumpShaderOptions& options);

}  // namespace rex::gpu
