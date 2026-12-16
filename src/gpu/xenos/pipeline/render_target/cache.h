/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <format>

#include <rex/hash.h>
#include <rex/assert.h>
#include "gpu/xenos/pipeline/shader/shader.h"
#include <rex/utility.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/draw_target_frames.h"
#include "gpu/xenos/pipeline/render_target/direct_resolve.h"
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/types.h>
#include "gpu/xenos/xenos_export.h"

namespace rex::gpu {

class TextureCache;

class REX_GPU_XENOS_API RenderTargetCache : public rex::NonCopyable {
 public:
  /** Output merger emulation path. */
  enum class Path : u8 {
    /**
     * Approximate path using conventional host render targets and tile ownership copies.
     */
    kHostRenderTargets,

    /**
     * Custom output merger with full per pixel and per sample control, available only on hosts with
     * raster ordered writes from pixel shaders.
     */
    kPixelShaderInterlock,
  };

  /** Flags appended to the format in the format constant via bitwise OR. */
  enum : u8 {
    kPSIColorFormatFlag64bppShift = xenos::kColorRenderTargetFormatBits,
    /** Requires clamping of blending sources and factors. */
    kPSIColorFormatFlagFixedPointColorShift,
    kPSIColorFormatFlagFixedPointAlphaShift,

    kPSIColorFormatFlag64bpp = static_cast<u32>(1) << kPSIColorFormatFlag64bppShift,
    kPSIColorFormatFlagFixedPointColor = static_cast<u32>(1)
                                         << kPSIColorFormatFlagFixedPointColorShift,
    kPSIColorFormatFlagFixedPointAlpha = static_cast<u32>(1)
                                         << kPSIColorFormatFlagFixedPointAlphaShift,
  };

  static constexpr u32 AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat format) {
    u32 format_flags = static_cast<u32>(format);
    if (format == xenos::ColorRenderTargetFormat::k_16_16_16_16 ||
        format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT ||
        format == xenos::ColorRenderTargetFormat::k_32_32_FLOAT) {
      format_flags |= kPSIColorFormatFlag64bpp;
    }
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8 ||
        format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA ||
        format == xenos::ColorRenderTargetFormat::k_2_10_10_10 ||
        format == xenos::ColorRenderTargetFormat::k_16_16 ||
        format == xenos::ColorRenderTargetFormat::k_16_16_16_16 ||
        format == xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) {
      format_flags |= kPSIColorFormatFlagFixedPointColor | kPSIColorFormatFlagFixedPointAlpha;
    } else if (format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
               format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16) {
      format_flags |= kPSIColorFormatFlagFixedPointAlpha;
    }
    return format_flags;
  }

  /**
   * Returns the blending clamp ranges and the keep masks of the bits left unwritten by write_mask.
   * All keep bits are set for an empty write mask or an invalid format, which makes the shaders
   * skip the render target.
   *
   * @param format Color render target format.
   * @param write_mask Color component write mask.
   * @param clamp_rgb_low Receives the lower clamp for RGB.
   * @param clamp_alpha_low Receives the lower clamp for alpha.
   * @param clamp_rgb_high Receives the upper clamp for RGB.
   * @param clamp_alpha_high Receives the upper clamp for alpha.
   * @param keep_mask_low Receives the keep mask of the low 32 bits.
   * @param keep_mask_high Receives the keep mask of the high 32 bits.
   * @param fixed16_s5_10 Whether 16-bit fixed components have 10 fraction bits, as in
   *                      gpu/xenos/pipeline/render_target/fixed16_edram.h.
   */
  static void GetPSIColorClampsAndKeepMasks(xenos::ColorRenderTargetFormat format, u32 write_mask,
                                            f32& clamp_rgb_low, f32& clamp_alpha_low,
                                            f32& clamp_rgb_high, f32& clamp_alpha_high,
                                            u32& keep_mask_low, u32& keep_mask_high,
                                            bool fixed16_s5_10 = false);
  /**
   * Whether the interlock shaders turn the depth and stencil off for a draw with a color render
   * target at their EDRAM base, which keeps the bits of the masks. With SetAliasedDepthReadOnly,
   * depth tested without writes stays under color writing none of its bits.
   */
  bool IsPSIDepthStencilDisabledByColor(xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                                        xenos::ColorRenderTargetFormat format, u32 keep_mask_low,
                                        u32 keep_mask_high) const;

  virtual ~RenderTargetCache();

  virtual Path GetPath() const = 0;

  /** Returns the horizontal resolution scale. Only integer scales work. */
  u32 GetDrawResolutionScaleX() const { return draw_resolution_scale_x_; }
  u32 GetDrawResolutionScaleY() const { return draw_resolution_scale_y_; }
  bool IsDrawResolutionScaled() const {
    return GetDrawResolutionScaleX() > 1 || GetDrawResolutionScaleY() > 1;
  }

  /** Why render targets of a pitch and sample count are learned to stay at 1x. */
  enum class NativePitchClassReason : u8 {
    /** A scaled resolve from them filled two or more slices of a 3D or stacked texture. */
    kVolumeSlices,
    /** A draw into them downsampled a scaled color texture. */
    kDownsample,
  };

  /**
   * Reports whether render targets of this pitch and sample count stay at 1x with
   * draw_resolution_scale_threshold or as a class LearnNativePitchClass learned. Depends only on
   * render target key fields and the learned classes.
   *
   * @param pitch_tiles_at_32bpp Pitch in 32bpp tiles, as in RenderTargetKey.
   */
  bool IsScaleNativeForPitch(u32 pitch_tiles_at_32bpp, xenos::MSAASamples msaa_samples) const;
  /** IsScaleNativeForPitch for the surface in RB_SURFACE_INFO. */
  bool IsDrawScaleNative() const;
  /** Whether draws may be kept at 1x by draw_resolution_scale_threshold or a learned class. */
  bool IsDrawScaleNativePossible() const {
    return (draw_resolution_scale_threshold_ || native_pitch_class_learning_) &&
           IsDrawResolutionScaled() && GetPath() == Path::kHostRenderTargets;
  }
  /** Whether classes are learned for the reason, as set with SetNativePitchClassLearning. */
  bool IsLearningNativePitchClasses(NativePitchClassReason reason) const {
    return ((native_pitch_class_learning_ >> static_cast<u32>(reason)) & 1) &&
           IsDrawResolutionScaled() && GetPath() == Path::kHostRenderTargets;
  }
  /**
   * Keeps render targets of this pitch and sample count at 1x from now on when classes are learned
   * for the reason.
   *
   * @param pitch_tiles_at_32bpp Pitch in 32bpp tiles, as in RenderTargetKey.
   */
  void LearnNativePitchClass(u32 pitch_tiles_at_32bpp, xenos::MSAASamples msaa_samples,
                             NativePitchClassReason reason);
  /**
   * After the update of a draw, learns its pitch class at the next update if it downsamples a
   * scaled color texture, from TextureCache::IsActiveScaledColorTextureLargerThan with its scissor.
   * Only for surfaces narrower than half of the widest drawn with color.
   *
   * @param pixel_texture_mask Textures the pixel shader fetches, requested before the update.
   */
  void LearnDownsamplingDraw(const TextureCache& texture_cache, u32 pixel_texture_mask);
  /** Resolution scale of the current draw, 1 when IsDrawScaleNative. */
  u32 GetDrawScaleX() const { return IsDrawScaleNative() ? 1 : GetDrawResolutionScaleX(); }
  u32 GetDrawScaleY() const { return IsDrawScaleNative() ? 1 : GetDrawResolutionScaleY(); }

  /** Destroys the render targets that no EDRAM ownership range references. */
  virtual void ClearCache();

  virtual void BeginFrame();

  /**
   * Updates the bound render targets and EDRAM ownership for a draw.
   *
   * Render targets whose EDRAM base conflicts with another are eliminated. Lower indexed render
   * targets are more important than higher ones, and depth is least important.
   *
   * @param normalized_depth_control Depth control with the register normalization applied.
   * @param normalized_color_mask Color write mask, 4 bits per render target.
   * @param vertex_shader Vertex shader of the draw, used to estimate the extent.
   * @return False when a required render target could not be created or the surface is unsupported.
   */
  virtual bool Update(bool is_rasterization_done,
                      xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                      u32 normalized_color_mask, const Shader& vertex_shader);

  /**
   * Returns a mask where bit 0 is set when a depth render target is bound on the host and bits 1
   * and up are set for bound color render targets. The mask has one bit per bound render target.
   *
   * @param depth_and_color_formats_out Receives each target's resource format, may be null.
   */
  u32 GetLastUpdateBoundRenderTargets(u32* depth_and_color_formats_out = nullptr) const;

  /**
   * Makes the next Update bind only the render targets its draw uses when RT1 to RT3 are bound
   * from earlier draws, for dual-source blending, which allows RT0 alone.
   */
  void UnbindRenderTargetsAfterRT0();

  /**
   * Reports whether the last updated draw must convert its depth to float24 in the pixel shader, as
   * the float24 depth it tests holds only the guest's precision and its depth test depends on the
   * conversion.
   */
  bool IsDrawDepthFloat24Converted() const { return last_update_depth_float24_converted_; }

  /**
   * Records the render target the last update draws into (the first color one, else depth) as
   * drawn in a frame, and returns why a draw into it waits for a pipeline still being created
   * instead of being skipped. Call once per draw, after Update.
   *
   * @param frame The current frame, from 1.
   */
  PendingPipelineWait TrackLastUpdateDrawTarget(u64 frame);

  /** Whether updates may put window offsets in the EDRAM bases. */
  bool IsWindowOffsetInEDRAMBase() const { return window_offset_in_edram_base_; }
  /**
   * Returns the window offset in tiles the last update put in the EDRAM bases, from
   * draw_state::GetWindowOffsetTiles, or 0 when the draw keeps it in the viewport and the scissor.
   */
  i32 GetLastUpdateWindowOffsetTiles() const { return last_update_window_offset_tiles_; }

 protected:
  RenderTargetCache(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                    IPhysicalMemory& memory, u32 draw_resolution_scale_x,
                    u32 draw_resolution_scale_y)
      : register_file_(register_file),
        settings_(settings),
        draw_resolution_scale_x_(draw_resolution_scale_x),
        draw_resolution_scale_y_(draw_resolution_scale_y),
        draw_extent_estimator_(register_file, settings, memory) {
    REX_ASSERT(draw_resolution_scale_x != 0);
    REX_ASSERT(draw_resolution_scale_y != 0);
  }

  const xenos::RegisterFile& GetRegisterFile() const { return register_file_; }
  const XenosSettings& GetXenosSettings() const { return settings_; }

  /**
   * Lets updates put whole tile window offsets in the EDRAM bases, for a backend that draws with
   * GetLastUpdateWindowOffsetTiles.
   */
  void SetWindowOffsetInEDRAMBase(bool enabled) { window_offset_in_edram_base_ = enabled; }
  /**
   * Lets updates on the host render target path keep the depth render target bound read-only
   * under color render targets at its EDRAM base writing none of its depth bits, and draws on the
   * interlock path test it. Set before the first update.
   */
  void SetAliasedDepthReadOnly(bool enabled) { aliased_depth_read_only_ = enabled; }

  /**
   * Keeps host render targets at most this many pixels wide, with the pitch aligned to EDRAM tiles,
   * at 1x, for a backend that creates, draws, transfers and resolves them at their own scale. 0
   * scales every render target.
   */
  void SetDrawResolutionScaleThreshold(u32 threshold_pixels) {
    draw_resolution_scale_threshold_ = threshold_pixels;
  }
  u32 GetDrawResolutionScaleThreshold() const { return draw_resolution_scale_threshold_; }
  /**
   * Learns pitch classes to keep at 1x for each reason, for a backend that creates, draws,
   * transfers and resolves render targets at their own scale. Set before the first update.
   */
  void SetNativePitchClassLearning(bool volume_slices, bool downsamples) {
    native_pitch_class_learning_ =
        (static_cast<u32>(volume_slices)
         << static_cast<u32>(NativePitchClassReason::kVolumeSlices)) |
        (static_cast<u32>(downsamples) << static_cast<u32>(NativePitchClassReason::kDownsample));
  }

  virtual bool IsGammaFormatHostStorageSeparate() const = 0;

  /** Initializes the EDRAM ownership ranges as a single empty range. */
  void InitializeCommon();
  void DestroyAllRenderTargets() noexcept;
  /** Destroys all render targets and EDRAM ownership ranges. */
  void ShutdownCommon() noexcept;

  union RenderTargetKey {
    u32 key;
    struct {
      u32 base_tiles : xenos::kEDRAMBaseTilesBits;
      /**
       * At most align(8192 * 2, 80) / 80 = 205 at 4x MSAA (2 horizontal samples). Doubled at 64bpp,
       * or use GetPitchTiles.
       */
      u32 pitch_tiles_at_32bpp : 8;
      xenos::MSAASamples msaa_samples : xenos::kMSAASamplesBits;
      u32 is_depth : 1;
      u32 resource_format
          : xenos::kRenderTargetFormatBits; /**< Ignores blending precision and sRGB. */
      /**
       * The rows are one EDRAM addressing period past the base, for 64bpp color. The rows in the
       * first period at the same base are another render target.
       */
      u32 next_period : 1;
      /**
       * Kept at 1x by draw_resolution_scale_threshold or a learned class. A native and a scaled
       * render target at the same base are separate render targets.
       */
      u32 scale_native : 1;
    };

    RenderTargetKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<RenderTargetKey>;
    bool operator==(const RenderTargetKey& other_key) const { return key == other_key.key; }
    bool operator!=(const RenderTargetKey& other_key) const { return !(*this == other_key); }

    bool IsEmpty() const {
      // Meaningless when pitch_tiles_at_32bpp is 0, so only an all zero key counts as empty.
      return key == 0;
    }

    xenos::ColorRenderTargetFormat GetColorFormat() const {
      REX_ASSERT(!is_depth);
      return static_cast<xenos::ColorRenderTargetFormat>(resource_format);
    }
    xenos::DepthRenderTargetFormat GetDepthFormat() const {
      REX_ASSERT(is_depth);
      return static_cast<xenos::DepthRenderTargetFormat>(resource_format);
    }
    bool Is64bpp() const {
      if (is_depth) {
        return false;
      }
      return xenos::IsColorRenderTargetFormat64bpp(GetColorFormat());
    }
    const char* GetFormatName() const {
      return is_depth ? xenos::GetDepthRenderTargetFormatName(GetDepthFormat())
                      : xenos::GetColorRenderTargetFormatName(GetColorFormat());
    }

    u32 GetPitchTiles() const { return pitch_tiles_at_32bpp << static_cast<u32>(Is64bpp()); }
    /** Returns the tile index, past the tile count for a tail wrapped around the end of EDRAM. */
    u32 GetUnwrappedTileIndex(u32 tile_index) const {
      return tile_index + (tile_index < base_tiles ? xenos::kEDRAMTileCount : 0);
    }
    /** Returns the index of an EDRAM tile in the render target's rows, from its base. */
    u32 GetRowsTileIndex(u32 tile_index) const {
      return GetUnwrappedTileIndex(tile_index) - base_tiles +
             (static_cast<u32>(next_period) << xenos::kEDRAMBaseTilesBits);
    }
    static constexpr u32 GetWidth(u32 pitch_tiles_at_32bpp, xenos::MSAASamples msaa_samples) {
      return pitch_tiles_at_32bpp * (xenos::kEDRAMTileWidthSamples >>
                                     static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X));
    }
    u32 GetWidth() const { return GetWidth(pitch_tiles_at_32bpp, msaa_samples); }

    std::string GetDebugName() const {
      return std::format("RT @ {}t, <{}t>, {}xMSAA, {}{}{}", base_tiles, GetPitchTiles(),
                         static_cast<u32>(1) << static_cast<u32>(msaa_samples), GetFormatName(),
                         next_period ? ", next period" : "", scale_native ? ", native" : "");
    }
  };

  /** Resolution scale the render target is created and drawn at. */
  u32 GetKeyScaleX(RenderTargetKey key) const {
    return key.scale_native ? 1 : GetDrawResolutionScaleX();
  }
  u32 GetKeyScaleY(RenderTargetKey key) const {
    return key.scale_native ? 1 : GetDrawResolutionScaleY();
  }

  class RenderTarget : public rex::NonCopyable {
   public:
    virtual ~RenderTarget() = default;
    RenderTargetKey GetKey() const { return key_; }
    /** Changes the key when the cache reuses the render target for another one. */
    void SetKey(RenderTargetKey key) { key_ = key; }
    /** Bytes of host memory the render target takes, 0 when unknown. */
    u64 GetHostMemoryUsage() const { return host_memory_usage_; }
    void SetHostMemoryUsage(u64 host_memory_usage) { host_memory_usage_ = host_memory_usage; }
    /** Frame of the last lookup for a draw or a resolve clear, from GetRenderTargetUseFrame. */
    u64 GetLastUseFrame() const { return last_use_frame_; }
    void SetLastUseFrame(u64 frame) { last_use_frame_ = frame; }

   protected:
    RenderTarget(RenderTargetKey key) : key_(key) {}

   private:
    RenderTargetKey key_;
    u64 host_memory_usage_ = 0;
    u64 last_use_frame_ = 0;
  };

  /**
   * Range of EDRAM 80x16 sample tiles whose ownership moves between host render targets.
   */
  struct REX_GPU_XENOS_API Transfer {
    u32 start_tiles;
    u32 end_tiles;
    RenderTarget* source;
    RenderTarget* host_depth_source;
    Transfer(u32 start_tiles, u32 end_tiles, RenderTarget* source, RenderTarget* host_depth_source)
        : start_tiles(start_tiles),
          end_tiles(end_tiles),
          source(source),
          host_depth_source(host_depth_source) {
      REX_ASSERT(start_tiles < end_tiles);
    }
    struct Rectangle {
      u32 x_pixels;
      u32 y_pixels;
      u32 width_pixels;
      u32 height_pixels;
    };
    static constexpr u32 kMaxRectanglesWithoutCutout = 3;
    static constexpr u32 kMaxCutoutBorderRectangles = 4;
    static constexpr u32 kMaxRectanglesWithCutout =
        kMaxRectanglesWithoutCutout * kMaxCutoutBorderRectangles;
    /**
     * Returns the rectangles covering a tile range, skipping the optional cutout, the area a
     * resolve clear sets to a single value. The result is the number of rectangles written.
     *
     * @param start_tiles First tile of the range.
     * @param end_tiles Tile after the last one of the range.
     * @param base_tiles Base tile of the render target.
     * @param pitch_tiles Row pitch in tiles.
     * @param msaa_samples Multisample count of the render target.
     * @param is_64bpp True when the render target uses 64 bits per pixel.
     * @param rectangles_out Receives the rectangles.
     * @param cutout Area to exclude, may be null.
     */
    static u32 GetRangeRectangles(u32 start_tiles, u32 end_tiles, u32 base_tiles, u32 pitch_tiles,
                                  xenos::MSAASamples msaa_samples, bool is_64bpp,
                                  Rectangle* rectangles_out, const Rectangle* cutout = nullptr);
    /** GetRangeRectangles in a render target, whose rows may be in the next period. */
    static u32 GetRangeRectangles(u32 start_tiles, u32 end_tiles, RenderTargetKey key,
                                  Rectangle* rectangles_out, const Rectangle* cutout = nullptr);
    u32 GetRectangles(u32 base_tiles, u32 pitch_tiles, xenos::MSAASamples msaa_samples,
                      bool is_64bpp, Rectangle* rectangles_out,
                      const Rectangle* cutout = nullptr) const {
      return GetRangeRectangles(start_tiles, end_tiles, base_tiles, pitch_tiles, msaa_samples,
                                is_64bpp, rectangles_out, cutout);
    }
    u32 GetRectangles(RenderTargetKey key, Rectangle* rectangles_out,
                      const Rectangle* cutout = nullptr) const {
      return GetRangeRectangles(start_tiles, end_tiles, key, rectangles_out, cutout);
    }
    bool AreSourcesSame(const Transfer& other_transfer) const {
      return source == other_transfer.source &&
             host_depth_source == other_transfer.host_depth_source;
    }

   private:
    /** Rectangles of tiles [local_start, local_end) counted from the render target's origin. */
    static u32 GetLocalRangeRectangles(u32 local_start, u32 local_end, u32 pitch_tiles,
                                       xenos::MSAASamples msaa_samples, bool is_64bpp,
                                       Rectangle* rectangles_out, const Rectangle* cutout);
    static u32 AddRectangle(const Rectangle& rectangle, Rectangle* rectangles_out,
                            const Rectangle* cutout = nullptr);
  };

  union HostDepthStoreRectangleConstant {
    u32 constant;
    struct {
      // Minus 1 because the maximum is 0x1FFF / 8, not 0x2000 / 8.
      u32 x_pixels_div_8 : xenos::kResolveSizeBits - 1 - xenos::kResolveAlignmentPixelsLog2;
      u32 y_pixels_div_8 : xenos::kResolveSizeBits - 1 - xenos::kResolveAlignmentPixelsLog2;
      u32 width_pixels_div_8_minus_1 : xenos::kResolveSizeBits - 1 -
                                       xenos::kResolveAlignmentPixelsLog2;
    };
    HostDepthStoreRectangleConstant() : constant(0) {
      REX_STATIC_ASSERT_SIZE(*this, sizeof(constant));
    }
  };

  union HostDepthStoreRenderTargetConstant {
    u32 constant;
    struct {
      u32 pitch_tiles : xenos::kEDRAMPitchTilesBits;
      u32 resolution_scale_x : 3;
      u32 resolution_scale_y : 3;
      /** Set when 2x MSAA is supported natively rather than through 4x. */
      u32 msaa_2x_supported : 1;
    };
    HostDepthStoreRenderTargetConstant() : constant(0) {
      REX_STATIC_ASSERT_SIZE(*this, sizeof(constant));
    }
  };

  struct HostDepthStoreConstants {
    HostDepthStoreRectangleConstant rectangle;
    HostDepthStoreRenderTargetConstant render_target;
  };

  /**
   * Row spans of a render target dump, in tiles. With rows == 1, row row_first spans
   * [row_first_start, row_last_end). With rows > 1, row row_first spans
   * [row_first_start, row_length_used), rows [row_first + 1, row_first + rows - 1) span
   * [row * pitch, row * pitch + row_length_used), and row row_first + rows - 1 spans
   * [row * pitch, row * pitch + row_last_end).
   */
  struct ResolveCopyDumpRectangle {
    RenderTarget* render_target;
    u32 row_first;
    u32 rows;
    u32 row_first_start;
    u32 row_last_end;
    ResolveCopyDumpRectangle(RenderTarget* render_target, u32 row_first, u32 rows,
                             u32 row_first_start, u32 row_last_end)
        : render_target(render_target),
          row_first(row_first),
          rows(rows),
          row_first_start(row_first_start),
          row_last_end(row_last_end) {}
    struct Dispatch {
      /** Base plus offset may exceed the EDRAM tile count when EDRAM addressing wraps. */
      u32 offset;
      u32 width_tiles;
      u32 height_tiles;
    };
    static constexpr u32 kMaxDispatches = 3;
    u32 GetDispatches(u32 pitch_tiles, u32 row_length_used, Dispatch* dispatches_out) const {
      if (!rows) {
        return 0;
      }
      u32 dispatch_count = 0;
      if (rows == 1 || row_first_start) {
        Dispatch& dispatch_first = dispatches_out[dispatch_count++];
        dispatch_first.offset = row_first * pitch_tiles + row_first_start;
        dispatch_first.width_tiles = (rows == 1 ? row_last_end : row_length_used) - row_first_start;
        dispatch_first.height_tiles = 1;
        if (rows == 1) {
          return dispatch_count;
        }
      }
      u32 mid_row_first = row_first + 1;
      u32 mid_rows = rows - 2;
      if (!row_first_start) {
        --mid_row_first;
        ++mid_rows;
      }
      if (row_last_end == row_length_used) {
        ++mid_rows;
      }
      if (mid_rows) {
        Dispatch& dispatch_mid = dispatches_out[dispatch_count++];
        dispatch_mid.offset = mid_row_first * pitch_tiles;
        dispatch_mid.width_tiles = row_length_used;
        dispatch_mid.height_tiles = mid_rows;
      }
      if (row_last_end != row_length_used) {
        Dispatch& dispatch_last = dispatches_out[dispatch_count++];
        dispatch_last.offset = (row_first + rows - 1) * pitch_tiles;
        dispatch_last.width_tiles = row_last_end;
        dispatch_last.height_tiles = 1;
      }
      return dispatch_count;
    }
    /** Tiles of the span the rectangle covers. */
    u32 GetTileCount(u32 row_length_used) const {
      if (!rows) {
        return 0;
      }
      if (rows == 1) {
        return row_last_end - row_first_start;
      }
      return (row_length_used - row_first_start) + (rows - 2) * row_length_used + row_last_end;
    }
  };

  virtual u32 GetMaxRenderTargetWidth() const = 0;
  virtual u32 GetMaxRenderTargetHeight() const = 0;

  /**
   * Returns the render target height, limited by the guest and host maximums. EDRAM base and
   * 32bpp/64bpp are not considered, so one height serves all render targets.
   *
   * @param msaa_samples MSAA sample count, which sets the vertical sample factor of the height.
   */
  u32 GetRenderTargetHeight(u32 pitch_tiles_at_32bpp, xenos::MSAASamples msaa_samples) const;

  virtual std::unique_ptr<RenderTarget> CreateRenderTarget(RenderTargetKey key) = 0;

  /** The current frame; 0 means not tracked, which turns reuse off. */
  virtual u64 GetRenderTargetUseFrame() const { return 0; }
  /**
   * Called after an idle render target took a new key, the EDRAM base of a missing one. Its
   * contents are undefined from then on, as for a new render target.
   *
   * @param render_target The render target, which has the new key.
   * @param old_key The key it had before.
   */
  virtual void RenderTargetReused([[maybe_unused]] RenderTarget& render_target,
                                  [[maybe_unused]] RenderTargetKey old_key) {}

  /** Returns the host memory of all render targets, the sum of GetHostMemoryUsage. */
  u64 GetRenderTargetsHostMemoryUsage() const { return render_targets_host_memory_usage_; }

  /**
   * Reports whether the depth buffer is encoded differently on the host, so naive aliasing may lose
   * precision. Host depth must be overwritten only if the new guest value differs from the current
   * host depth converted to the guest format.
   */
  virtual bool IsHostDepthEncodingDifferent(xenos::DepthRenderTargetFormat format) const = 0;
  /** Reports whether draws can convert their depth to float24 for IsDrawDepthFloat24Converted. */
  virtual bool IsDepthFloat24ConversionSupported() const { return false; }
  /** Reports whether depth converted to float24 is rounded to the nearest even, not truncated. */
  virtual bool IsDepthFloat24ConversionRounded() const { return false; }

  void ResetAccumulatedRenderTargets() { are_accumulated_render_targets_valid_ = false; }
  RenderTarget* const* GetLastUpdateAccumulatedRenderTargets() const {
    REX_ASSERT(GetPath() == Path::kHostRenderTargets);
    return last_update_accumulated_render_targets_;
  }
  const std::vector<Transfer>* GetLastUpdateTransfers() const {
    REX_ASSERT(GetPath() == Path::kHostRenderTargets);
    return last_update_transfers_;
  }

  HostDepthStoreRenderTargetConstant GetHostDepthStoreRenderTargetConstant(
      u32 pitch_tiles, bool msaa_2x_supported) const {
    HostDepthStoreRenderTargetConstant constant;
    constant.pitch_tiles = pitch_tiles;
    // 3 bits for each.
    REX_ASSERT(GetDrawResolutionScaleX() <= 7);
    REX_ASSERT(GetDrawResolutionScaleY() <= 7);
    constant.resolution_scale_x = GetDrawResolutionScaleX();
    constant.resolution_scale_y = GetDrawResolutionScaleY();
    constant.msaa_2x_supported = static_cast<u32>(msaa_2x_supported);
    return constant;
  }
  void GetHostDepthStoreRectangleDispatch(const Transfer::Rectangle& transfer_rectangle,
                                          xenos::MSAASamples msaa_samples,
                                          HostDepthStoreRectangleConstant& rectangle_constant_out,
                                          u32& group_count_x_out, u32& group_count_y_out) const;

  /**
   * Returns mappings between ranges within the tile rectangle (not the render target texture
   * rectangle) from ResolveRequest::GetCopyEDRAMTileSpan and the render targets owning them.
   *
   * @param base First tile.
   * @param row_length Row length in tiles.
   * @param rows Row count of the tile rectangle.
   * @param pitch Row pitch in tiles.
   * @param rectangles_out Receives the mappings.
   */
  void GetResolveCopyRectanglesToDump(u32 base, u32 row_length, u32 rows, u32 pitch,
                                      std::vector<ResolveCopyDumpRectangle>& rectangles_out) const;

  /**
   * Reports whether every render target owning the tiles of a resolve span is kept at 1x, so the
   * resolve can copy at 1x into shared memory. False when nothing owns the span. Arguments as in
   * GetResolveCopyRectanglesToDump.
   */
  bool IsResolveSourceNativeOnly(u32 base, u32 row_length, u32 rows, u32 pitch) const;

  /**
   * After a resolve copied into the scaled resolve memory, learns the pitch class of its source if
   * the resolve filled two or more slices of a 3D or stacked texture, from
   * TextureCache::IsResolveFillingVolumeSlices.
   */
  void LearnResolveFillingVolumeSlices(const draw_state::ResolveRequest& resolve_info,
                                       const TextureCache& texture_cache);

  /**
   * Decides whether a resolve can go from the host render targets owning its source straight into
   * shared memory, or with resolution scaling and direct_host_resolve_scaled into the scaled
   * resolve memory, skipping the EDRAM buffer round trip. See ClassifyDirectResolve.
   *
   * @param copy_shader The shader ResolveRequest::GetCopyShader picked.
   * @param rectangles_out Receives the GetResolveCopyRectanglesToDump rectangles of the source
   *        span, or nothing if the path, shader or scale already rule the resolve out.
   */
  DirectResolveEligibility GetDirectResolveEligibility(
      const draw_state::ResolveRequest& resolve_info,
      draw_state::ResolveCopyShaderIndex copy_shader,
      std::vector<ResolveCopyDumpRectangle>& rectangles_out) const;

  /**
   * Prepares the render targets and transfers for clearing in a resolve. resolve_info comes from
   * draw_state::GetResolveInfo.
   *
   * @param resolve_info Resolve whose clear flags, EDRAM formats, bases and extent are read.
   * @param clear_rectangle_out Receives the area to clear.
   * @param depth_render_target_out Receives the depth render target to clear.
   * @param depth_transfers_out Receives the transfers needed for the depth render target.
   * @param color_render_target_out Receives the color render target to clear.
   * @param color_transfers_out Receives the transfers needed for the color render target.
   * @return True when any clears need to be done (false when there are none and on error).
   */
  bool PrepareHostRenderTargetsResolveClear(const draw_state::ResolveRequest& resolve_info,
                                            Transfer::Rectangle& clear_rectangle_out,
                                            RenderTarget*& depth_render_target_out,
                                            std::vector<Transfer>& depth_transfers_out,
                                            RenderTarget*& color_render_target_out,
                                            std::vector<Transfer>& color_transfers_out);

  virtual void RequestPixelShaderInterlockBarrier() {}

  /** Clears the ownership ranges after a barrier committed interlocked writes to all EDRAM. */
  void PixelShaderInterlockFullEDRAMBarrierPlaced();

 private:
  const xenos::RegisterFile& register_file_;
  const XenosSettings& settings_;
  u32 draw_resolution_scale_x_;
  u32 draw_resolution_scale_y_;

  DrawExtentEstimator draw_extent_estimator_;

  struct OwnershipRange {
    u32 end_tiles;
    /** Last using render target, a key as pixel shader interlock has no host render targets. */
    RenderTargetKey render_target;
    /**
     * Render target holding the latest depth bits (8:31) of the range, tracked only with
     * SetAliasedDepthReadOnly on the host render target path. Color render targets writing none
     * of them leave it unchanged.
     */
    RenderTargetKey depth_bits_target;
    /**
     * Last host depth render target of the range, tracked only when the host encodes depth
     * differently. Empty when the range is unused (render_target.IsEmpty() == true).
     */
    RenderTargetKey host_depth_render_target_unorm24;
    RenderTargetKey host_depth_render_target_float24;
    /**
     * Whether host_depth_render_target_float24 holds only the guest's precision here, loaded
     * without host depth or written by draws converting their depth to float24.
     */
    bool float24_guest_precision = false;
    OwnershipRange(u32 end_tiles, RenderTargetKey render_target,
                   RenderTargetKey host_depth_render_target_unorm24,
                   RenderTargetKey host_depth_render_target_float24)
        : end_tiles(end_tiles),
          render_target(render_target),
          depth_bits_target(render_target),
          host_depth_render_target_unorm24(host_depth_render_target_unorm24),
          host_depth_render_target_float24(host_depth_render_target_float24) {}
    const RenderTargetKey& GetHostDepthRenderTarget(
        xenos::DepthRenderTargetFormat resource_format) const {
      REX_ASSERT(resource_format == xenos::DepthRenderTargetFormat::kD24S8 ||
                     resource_format == xenos::DepthRenderTargetFormat::kD24FS8,
                 "Illegal resource format");
      return resource_format == xenos::DepthRenderTargetFormat::kD24S8
                 ? host_depth_render_target_unorm24
                 : host_depth_render_target_float24;
    }
    RenderTargetKey& GetHostDepthRenderTarget(xenos::DepthRenderTargetFormat resource_format) {
      return const_cast<RenderTargetKey&>(
          const_cast<const OwnershipRange*>(this)->GetHostDepthRenderTarget(resource_format));
    }
    bool IsOwnedBy(RenderTargetKey key, bool host_depth_encoding_different) const {
      if (render_target != key) {
        return false;
      }
      if (host_depth_encoding_different && key.is_depth &&
          GetHostDepthRenderTarget(key.GetDepthFormat()) != key) {
        return false;
      }
      return true;
    }
    bool AreOwnersSame(const OwnershipRange& other_range) const {
      return render_target == other_range.render_target &&
             depth_bits_target == other_range.depth_bits_target &&
             host_depth_render_target_unorm24 == other_range.host_depth_render_target_unorm24 &&
             host_depth_render_target_float24 == other_range.host_depth_render_target_float24 &&
             float24_guest_precision == other_range.float24_guest_precision;
    }
  };

  xenos::ColorRenderTargetFormat GetColorResourceFormat(
      xenos::ColorRenderTargetFormat format) const {
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
        !IsGammaFormatHostStorageSeparate()) {
      return xenos::ColorRenderTargetFormat::k_8_8_8_8;
    }
    return xenos::GetStorageColorFormat(format);
  }

  /**
   * Returns draw_state::GetWindowOffsetTiles for the draw. After a draw keeps its offset in the
   * viewport, later draws with the same offset, surface pitch and MSAA do too, until a frame passes
   * without one.
   */
  i32 GetWindowOffsetTiles(xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                           u32 normalized_color_mask);

  RenderTarget* GetOrCreateRenderTarget(RenderTargetKey key);
  /**
   * Gives a missing key the render target of the same size and format that has been unused the
   * longest, if it is unused for kRenderTargetReuseUnusedFrames, unbound and owns no EDRAM.
   *
   * @return The render target, or null when none can be reused.
   */
  RenderTarget* ReuseRenderTarget(RenderTargetKey key);
  static constexpr u64 kRenderTargetReuseUnusedFrames = 4;

  /**
   * Reports whether changing ownership of the range would require transferring data.
   *
   * @param dest Render target taking ownership.
   * @param start_tiles_base_relative First tile, relative to the base.
   * @param length_tiles Tile count of the range.
   */
  bool WouldOwnershipChangeRequireTransfers(RenderTargetKey dest, u32 start_tiles_base_relative,
                                            u32 length_tiles) const;
  /**
   * Updates ownership_ranges_ and adds the transfers needed for the change to transfers_append_out
   * when it is not null.
   *
   * @param dest Render target taking ownership.
   * @param start_tiles_base_relative First tile, relative to the base.
   * @param length_tiles Tile count of the range.
   * @param transfers_append_out Receives the transfers, may be null.
   * @param resolve_clear_cutout Area excluded from transfers, may be null.
   * @param keep_depth_bits True for a color render target writing none of the depth bits, which
   *        leaves the depth_bits_target of the ranges unchanged.
   */
  void ChangeOwnership(RenderTargetKey dest, u32 start_tiles_base_relative, u32 length_tiles,
                       std::vector<Transfer>* transfers_append_out,
                       const Transfer::Rectangle* resolve_clear_cutout = nullptr,
                       bool keep_depth_bits = false);
  /**
   * Reports whether a depth render target holds the latest depth bits of every range in the
   * extent, with the host precision where float24 guest precision is tracked.
   *
   * @param depth_target Depth render target the extent is relative to.
   * @param start_tiles_base_relative First tile, relative to the base.
   * @param length_tiles Tile count of the extent.
   */
  bool AreDepthBitsCurrent(RenderTargetKey depth_target, u32 start_tiles_base_relative,
                           u32 length_tiles) const;

  /**
   * Reports whether ranges of a depth render target track float24_guest_precision, with
   * depth_float24_guest_precision on, for float24 depth the host encodes differently.
   */
  bool IsFloat24GuestPrecisionTracked(RenderTargetKey depth_target) const;
  /**
   * Reports whether every range in the extent has float24_guest_precision.
   *
   * @param depth_target Depth render target the extent is relative to.
   * @param start_tiles_base_relative First tile, relative to the base.
   * @param length_tiles Tile count of the extent.
   */
  bool IsFloat24GuestPrecision(RenderTargetKey depth_target, u32 start_tiles_base_relative,
                               u32 length_tiles) const;
  /**
   * Sets float24_guest_precision in the extent.
   *
   * @param depth_target Depth render target the extent is relative to.
   * @param start_tiles_base_relative First tile, relative to the base.
   * @param length_tiles Tile count of the extent.
   * @param value The value to set.
   * @param cutout When not null, only the parts of ranges it covers entirely are set.
   */
  void SetFloat24GuestPrecision(RenderTargetKey depth_target, u32 start_tiles_base_relative,
                                u32 length_tiles, bool value,
                                const Transfer::Rectangle* cutout = nullptr);

  /**
   * Calls function(RenderTargetKey) for each render target of each ownership range, depth bits
   * and host depth ones included. A key owning several ranges is passed once for each of them.
   */
  template <typename Function>
  void ForEachEDRAMOwner(Function function) const {
    for (const auto& ownership_range_pair : ownership_ranges_) {
      const OwnershipRange& ownership_range = ownership_range_pair.second;
      if (!ownership_range.render_target.IsEmpty()) {
        function(ownership_range.render_target);
      }
      if (!ownership_range.depth_bits_target.IsEmpty()) {
        function(ownership_range.depth_bits_target);
      }
      if (!ownership_range.host_depth_render_target_unorm24.IsEmpty()) {
        function(ownership_range.host_depth_render_target_unorm24);
      }
      if (!ownership_range.host_depth_render_target_float24.IsEmpty()) {
        function(ownership_range.host_depth_render_target_float24);
      }
    }
  }

  /** May hold null after a failed creation, to prevent attempting to create it twice. */
  std::unordered_map<RenderTargetKey, std::unique_ptr<RenderTarget>, RenderTargetKey::Hasher>
      render_targets_;
  /** Sum of the host memory usage of render_targets_. */
  u64 render_targets_host_memory_usage_ = 0;
  /** EDRAM owner keys gathered by ReuseRenderTarget, kept to reuse the allocation. */
  std::vector<RenderTargetKey> reuse_owners_;

  /**
   * Host render targets holding the most up to date tile data. Has no gaps, unused parts are
   * represented by empty render target keys.
   */
  std::map<u32, OwnershipRange> ownership_ranges_;

  /**
   * Render targets of the last successful update draw. Index 0 is depth, colors start from 1.
   * Valid only off the pixel shader interlock path.
   */
  RenderTarget* last_update_used_render_targets_[1 + xenos::kMaxColorRenderTargets] = {};
  /**
   * Render targets of the last successful update or earlier ones, unless a different or new one
   * was bound or surface info changed, to avoid needless switching (undesirable on tile based
   * GPUs) when depth and stencil test or color writes are toggled. Valid only off the pixel
   * shader interlock path.
   */
  RenderTarget* last_update_accumulated_render_targets_[1 + xenos::kMaxColorRenderTargets] = {};
  /** When false, the next update resets the accumulated render targets to the used ones. */
  bool are_accumulated_render_targets_valid_ = false;
  /** Transfer sources for each render target after an update, grouped by source. */
  std::vector<Transfer> last_update_transfers_[1 + xenos::kMaxColorRenderTargets];
  /** See IsDrawDepthFloat24Converted. */
  bool last_update_depth_float24_converted_ = false;
  /** See TrackLastUpdateDrawTarget. */
  RenderTargetKey last_update_draw_target_;
  DrawTargetFrames<RenderTargetKey, RenderTargetKey::Hasher> draw_target_frames_;

  bool window_offset_in_edram_base_ = false;
  bool aliased_depth_read_only_ = false;
  i32 last_update_window_offset_tiles_ = 0;
  /** See SetDrawResolutionScaleThreshold. */
  u32 draw_resolution_scale_threshold_ = 0;
  /** A bit for each NativePitchClassReason classes are learned for. */
  u32 native_pitch_class_learning_ = 0;
  /** Bit pitch_tiles_at_32bpp * 3 + MSAA samples log2 for each learned class. */
  std::array<u64, (256 * 3 + 63) / 64> native_pitch_classes_learned_{};
  /** Class index from LearnDownsamplingDraw to learn at the next update, or UINT32_MAX. */
  u32 native_pitch_class_to_learn_ = UINT32_MAX;
  /** The widest surface pitch in pixels drawn with color, when learning from downsamples. */
  u32 widest_color_surface_pitch_ = 0;
  /**
   * PA_SC_WINDOW_OFFSET of the last interlock draw with the offset in the EDRAM bases, 0 for one
   * with it in the viewport, UINT32_MAX after a full barrier. Bits 15 and 31 are unused.
   */
  u32 interlock_last_window_offset_ = UINT32_MAX;
  /** A tile with its window offset kept in the viewport, and the last frame drawing it. */
  struct WindowOffsetKeptInViewport {
    u32 window_offset;
    u32 surface_pitch;
    xenos::MSAASamples msaa_samples;
    u64 frame;
  };
  std::vector<WindowOffsetKeptInViewport> window_offsets_kept_in_viewport_;
};

}  // namespace rex::gpu
