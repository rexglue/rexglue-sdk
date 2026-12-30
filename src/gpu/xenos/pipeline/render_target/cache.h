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

#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <format>

#include <rex/hash.h>
#include <rex/assert.h>
#include "xenos/shader/shader.h"
#include <rex/utility.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/pipeline/render_target/direct_resolve.h"
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/types.h>
#include "gpu/xenos/xenos_export.h"

namespace rex::gpu {

class SharedMemory;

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
   */
  static void GetPSIColorClampsAndKeepMasks(xenos::ColorRenderTargetFormat format, u32 write_mask,
                                            f32& clamp_rgb_low, f32& clamp_alpha_low,
                                            f32& clamp_rgb_high, f32& clamp_alpha_high,
                                            u32& keep_mask_low, u32& keep_mask_high);

  virtual ~RenderTargetCache();

  virtual Path GetPath() const = 0;

  /** Returns the horizontal resolution scale. Only integer scales work. */
  u32 GetDrawResolutionScaleX() const { return draw_resolution_scale_x_; }
  u32 GetDrawResolutionScaleY() const { return draw_resolution_scale_y_; }
  bool IsDrawResolutionScaled() const {
    return GetDrawResolutionScaleX() > 1 || GetDrawResolutionScaleY() > 1;
  }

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
   * @param pixel_shader Pixel shader of the draw, or null.
   * @return False when a required render target could not be created or the surface is unsupported.
   */
  virtual bool Update(bool is_rasterization_done,
                      xenos::reg::RB_DEPTHCONTROL normalized_depth_control,
                      u32 normalized_color_mask, const Shader& vertex_shader,
                      const Shader* pixel_shader);

  /**
   * True when the last Update left part of a transfer out as the draw overwrites that area. Such a
   * draw has to run.
   */
  bool IsLastUpdateTransferSkipped() const { return last_update_transfer_skipped_; }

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

 protected:
  RenderTargetCache(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                    IPhysicalMemory& memory, const SharedMemory& shared_memory,
                    u32 draw_resolution_scale_x, u32 draw_resolution_scale_y)
      : register_file_(register_file),
        settings_(settings),
        shared_memory_(shared_memory),
        draw_resolution_scale_x_(draw_resolution_scale_x),
        draw_resolution_scale_y_(draw_resolution_scale_y),
        draw_extent_estimator_(register_file, settings, memory) {
    REX_ASSERT(draw_resolution_scale_x != 0);
    REX_ASSERT(draw_resolution_scale_y != 0);
  }

  const xenos::RegisterFile& GetRegisterFile() const { return register_file_; }
  const XenosSettings& GetXenosSettings() const { return settings_; }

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
    static constexpr u32 GetWidth(u32 pitch_tiles_at_32bpp, xenos::MSAASamples msaa_samples) {
      return pitch_tiles_at_32bpp * (xenos::kEDRAMTileWidthSamples >>
                                     static_cast<u32>(msaa_samples >= xenos::MSAASamples::k4X));
    }
    u32 GetWidth() const { return GetWidth(pitch_tiles_at_32bpp, msaa_samples); }

    std::string GetDebugName() const {
      return std::format("RT @ {}t, <{}t>, {}xMSAA, {}", base_tiles, GetPitchTiles(),
                         static_cast<u32>(1) << static_cast<u32>(msaa_samples), GetFormatName());
    }
  };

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
    /** Order of the render target among the sources of one transfer or dump batch. */
    u32 GetTemporarySortIndex() const { return temporary_sort_index_; }
    void SetTemporarySortIndex(u32 index) { temporary_sort_index_ = index; }

   protected:
    RenderTarget(RenderTargetKey key) : key_(key) {}

   private:
    RenderTargetKey key_;
    u64 host_memory_usage_ = 0;
    u64 last_use_frame_ = 0;
    u32 temporary_sort_index_ = 0;
  };

  /**
   * Range of EDRAM 80x16 sample tiles whose contents move between host render targets. A transfer
   * writes the depth or color part, the stencil of a depth render target, or both.
   */
  struct REX_GPU_XENOS_API Transfer {
    u32 start_tiles;
    u32 end_tiles;
    RenderTarget* source;
    RenderTarget* host_depth_source;
    /** True when the transfer writes the depth or the color. */
    bool has_depth_or_color = true;
    /** True when the transfer writes the stencil of a depth render target. */
    bool has_stencil = false;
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
    /** Area the caller of the transfer overwrites in the depth or color, empty when none. */
    Rectangle cutout{};
    /** Area the caller of the transfer overwrites in the stencil, empty when none. */
    Rectangle stencil_cutout{};
    static constexpr u32 kMaxRectanglesWithoutCutout = 3;
    static constexpr u32 kMaxCutoutBorderRectangles = 4;
    static constexpr u32 kMaxRectanglesWithCutout =
        kMaxRectanglesWithoutCutout * kMaxCutoutBorderRectangles;
    /**
     * Returns the rectangles covering a tile range, skipping the optional cutout, the area a
     * draw or a resolve clear overwrites. The result is the number of rectangles written.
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
    /**
     * Returns the rectangles of one part of the transfer, outside the cutout of that part.
     *
     * @param is_stencil True for the stencil part, false for the depth or color part.
     */
    u32 GetRectangles(u32 base_tiles, u32 pitch_tiles, xenos::MSAASamples msaa_samples,
                      bool is_64bpp, Rectangle* rectangles_out, bool is_stencil = false) const {
      return GetRangeRectangles(start_tiles, end_tiles, base_tiles, pitch_tiles, msaa_samples,
                                is_64bpp, rectangles_out, is_stencil ? &stencil_cutout : &cutout);
    }
    bool HasPart(bool is_stencil) const { return is_stencil ? has_stencil : has_depth_or_color; }
    bool AreSourcesSame(const Transfer& other_transfer) const {
      return source == other_transfer.source &&
             host_depth_source == other_transfer.host_depth_source;
    }

   private:
    static u32 AddRectangle(const Rectangle& rectangle, Rectangle* rectangles_out,
                            const Rectangle* cutout = nullptr);
  };

  /**
   * Transfer modes. The modes with host depth use it if, converted to the guest format, it
   * matches the owner source, which keeps the host precision. Otherwise they use the title data,
   * which was significantly modified or possibly cleared. Stencil written through the stencil
   * reference output always comes from the guest source.
   */
  // NOLINTNEXTLINE(performance-enum-size): packed key bit field, MSVC packs per type
  enum class TransferMode : u32 {
    /** 1 SRV (color texture), source constant. */
    kColorToDepth,
    /** 1 SRV (color texture), source constant. */
    kColorToColor,

    /**
     * 1 or 2 SRVs (depth texture, stencil texture if the stencil reference output is supported),
     * source constant.
     */
    kDepthToDepth,
    /** 2 SRVs (depth texture, stencil texture), source constant. */
    kDepthToColor,

    /**
     * 1 SRV (color texture), mask constant (most frequently changed, 8 times per transfer),
     * source constant.
     */
    kColorToStencilBit,
    /** 1 SRV (stencil texture), mask constant, source constant. */
    kDepthToStencilBit,

    /** 2 SRVs (color texture, host depth texture or buffer), source and host depth constants. */
    kColorAndHostDepthToDepth,
    /**
     * For different source and destination depth formats. 2 or 3 SRVs (depth texture, stencil
     * texture if the stencil reference output is supported, host depth texture or buffer),
     * source constant, host depth source constant.
     */
    kDepthAndHostDepthToDepth,

    kCount,
  };
  enum class TransferOutput : u8 {
    kColor,
    kDepth,
    /** Uses the stencil mask constant. */
    kStencilBit,
  };

  union TransferShaderKey {
    u32 key;
    struct {
      xenos::MSAASamples dest_msaa_samples : xenos::kMSAASamplesBits;
      u32 dest_resource_format : xenos::kRenderTargetFormatBits;
      xenos::MSAASamples source_msaa_samples : xenos::kMSAASamplesBits;
      /** Always 1x when host_depth_source_is_copy is true, to avoid duplicate pipelines. */
      xenos::MSAASamples host_depth_source_msaa_samples : xenos::kMSAASamplesBits;
      u32 source_resource_format : xenos::kRenderTargetFormatBits;
      /**
       * True when host depth, if fetched, is pre copied to the EDRAM buffer. As a scratch
       * buffer, it starts at destination (0, 0), its tiles are laid out linearly with the pitch of
       * the original render target, and 40 sample columns are not swapped, which only the color
       * source does.
       */
      u32 host_depth_source_is_copy : 1;

      // Last because it affects the host binding layout.
      static_assert(static_cast<size_t>(TransferMode::kCount) <= (static_cast<size_t>(1) << 3));
      TransferMode mode : 3;
    };

    TransferShaderKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }

    using Hasher = rex::KeyHasher<TransferShaderKey>;
    bool operator==(const TransferShaderKey& other_key) const { return key == other_key.key; }
    bool operator!=(const TransferShaderKey& other_key) const { return !(*this == other_key); }
    bool operator<(const TransferShaderKey& other_key) const { return key < other_key.key; }
  };

  union TransferAddressConstant {
    u32 constant;
    struct {
      u32 dest_pitch : xenos::kEDRAMPitchTilesBits;
      u32 source_pitch : xenos::kEDRAMPitchTilesBits;
      /**
       * Destination base in tiles minus source base in tiles, as this transforms the coordinate
       * system, not the addresses. 1 extra bit for the signed difference between 2 EDRAM bases.
       * 0 for host_depth_source_is_copy, where destination equals source.
       */
      i32 source_to_dest : xenos::kEDRAMBaseTilesBits + 1;
    };
    TransferAddressConstant() : constant(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(constant)); }
    TransferAddressConstant(RenderTargetKey dest_key, RenderTargetKey source_key) : constant(0) {
      dest_pitch = dest_key.GetPitchTiles();
      source_pitch = source_key.GetPitchTiles();
      source_to_dest =
          static_cast<i32>(dest_key.base_tiles) - static_cast<i32>(source_key.base_tiles);
    }
    bool operator==(const TransferAddressConstant& other_constant) const {
      return constant == other_constant.constant;
    }
    bool operator!=(const TransferAddressConstant& other_constant) const {
      return !(*this == other_constant);
    }
  };

  struct TransferInvocation {
    Transfer transfer;
    TransferShaderKey shader_key;
    TransferInvocation(const Transfer& transfer, const TransferShaderKey& shader_key)
        : transfer(transfer), shader_key(shader_key) {}
    /**
     * Sorts by shader key first to reduce pipeline state switches, then by source and start
     * tiles. Host depth render targets are ignored, as their existence is part of the shader key.
     */
    bool operator<(const TransferInvocation& other_invocation) const {
      if (shader_key != other_invocation.shader_key) {
        return shader_key < other_invocation.shader_key;
      }
      REX_ASSERT(transfer.source != nullptr);
      REX_ASSERT(other_invocation.transfer.source != nullptr);
      u32 source_index = transfer.source->GetTemporarySortIndex();
      u32 other_source_index = other_invocation.transfer.source->GetTemporarySortIndex();
      if (source_index != other_source_index) {
        return source_index < other_source_index;
      }
      return transfer.start_tiles < other_invocation.transfer.start_tiles;
    }
    bool CanBeMergedIntoOneDraw(const TransferInvocation& other_invocation) const {
      return shader_key == other_invocation.shader_key &&
             transfer.AreSourcesSame(other_invocation.transfer);
    }
  };

  /**
   * Returns the index of the depth render target whose host depth has to be stored before its
   * transfers, as one of them reads its own host depth, or UINT32_MAX when none.
   *
   * @param render_targets Destinations, null where unused.
   * @param transfers Transfers into each destination.
   */
  static u32 GetHostDepthStoreRenderTargetIndex(std::span<RenderTarget* const> render_targets,
                                                std::span<const std::vector<Transfer>> transfers);

  /**
   * Calls use_source and use_destination for each render target that needs a transition before the
   * transfers. A render target used by an earlier destination keeps the state of that use.
   *
   * @param render_targets Destinations, null where unused.
   * @param transfers Transfers into each destination.
   * @param resolve_clear_required True when a destination without transfers is cleared.
   * @param use_source Called with each source and host depth source.
   * @param use_destination Called with each destination.
   */
  template <typename UseSource, typename UseDestination>
  static void ForEachTransferBarrierTarget(std::span<RenderTarget* const> render_targets,
                                           std::span<const std::vector<Transfer>> transfers,
                                           bool resolve_clear_required, UseSource&& use_source,
                                           UseDestination&& use_destination) {
    for (size_t i = 0; i < render_targets.size(); ++i) {
      RenderTarget* dest = render_targets[i];
      if (!dest || (!resolve_clear_required && transfers[i].empty())) {
        continue;
      }
      for (const Transfer& transfer : transfers[i]) {
        bool source_used_as_destination = false;
        bool host_depth_source_used_as_destination = false;
        for (size_t j = 0; j < i; ++j) {
          if (transfers[j].empty()) {
            continue;
          }
          source_used_as_destination |= transfer.source == render_targets[j];
          host_depth_source_used_as_destination |= transfer.host_depth_source == render_targets[j];
        }
        if (!source_used_as_destination) {
          use_source(*transfer.source);
        }
        // A destination that is its own host depth source reads the copy in the EDRAM buffer.
        if (transfer.host_depth_source && transfer.host_depth_source != dest &&
            !host_depth_source_used_as_destination) {
          use_source(*transfer.host_depth_source);
        }
      }
      bool destination_used_as_source = false;
      for (size_t j = 0; j < i; ++j) {
        for (const Transfer& previous : transfers[j]) {
          destination_used_as_source |=
              previous.source == dest || previous.host_depth_source == dest;
        }
      }
      if (!destination_used_as_source) {
        use_destination(*dest);
      }
    }
  }

  /**
   * Fills invocations_out with the draws of the transfers into one render target, sorted to reduce
   * state switches. Returns the number of stencil rectangles to clear before stencil bit draws.
   *
   * @param dest_key Key of the destination.
   * @param dest Destination, whose own host depth is read from a copy.
   * @param transfers Transfers into the destination.
   * @param stencil_bit_draws True when stencil is written by one draw per bit.
   */
  u32 BuildTransferInvocations(RenderTargetKey dest_key, const RenderTarget* dest,
                               std::span<const Transfer> transfers, bool stencil_bit_draws,
                               std::vector<TransferInvocation>& invocations_out) const;

  /**
   * Returns the index after the last invocation that shares one draw with the invocation at first.
   *
   * @param invocations Sorted invocations of one destination.
   * @param first First invocation of the run.
   * @param dest_key Key of the destination.
   * @param rectangle_count_out Receives the rectangle count of the run.
   */
  static size_t GetTransferRunEnd(std::span<const TransferInvocation> invocations, size_t first,
                                  RenderTargetKey dest_key, u32& rectangle_count_out);

  /**
   * Writes the two triangles of a rectangle as six x and y pairs in normalized device
   * coordinates, with x starting at -1. Returns the position after them.
   *
   * @param rectangle Rectangle in pixels.
   * @param ndc_y_at_top Y of pixel row 0.
   * @param ndc_per_pixel_x Width of a pixel.
   * @param ndc_per_pixel_y Height of a pixel, negative when y points up.
   * @param vertices_out Receives 12 values.
   */
  static f32* WriteTransferRectangleVertices(const Transfer::Rectangle& rectangle, f32 ndc_y_at_top,
                                             f32 ndc_per_pixel_x, f32 ndc_per_pixel_y,
                                             f32* vertices_out);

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

  /**
   * True when the host render target transfers write stencil one bit per draw, apart from depth,
   * and a depth draw leaves stencil unchanged. The stencil of a range then stays in the render
   * target holding it until a draw or a resolve reads it.
   */
  virtual bool IsStencilTransferredByBitDraws() const { return false; }

  /**
   * Collects the stencil transfers into the depth render targets owning the source of a resolve
   * copy, to be performed before the source is read. The tile span is the one of
   * ResolveRequest::GetCopyEDRAMTileSpan.
   */
  void PrepareResolveCopyStencilRestores(u32 base, u32 row_length, u32 rows, u32 pitch);
  /**
   * Render targets that need stencil before the transfers or the reads that follow the last
   * Update, PrepareResolveCopyStencilRestores or PrepareHostRenderTargetsResolveClear, one for
   * each element of GetStencilRestoreTransfers.
   */
  RenderTarget* const* GetStencilRestoreRenderTargets() const {
    return stencil_restore_render_targets_.data();
  }
  const std::vector<std::vector<Transfer>>& GetStencilRestoreTransfers() const {
    return stencil_restore_transfers_;
  }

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
   * Decides whether a resolve can go from the host render targets owning its source straight into
   * shared memory, skipping the EDRAM buffer round trip. See ClassifyDirectResolve.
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
   * draw_state::GetResolveInfo. The stencil restores it collects precede the returned transfers.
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
  const SharedMemory& shared_memory_;
  u32 draw_resolution_scale_x_;
  u32 draw_resolution_scale_y_;

  DrawExtentEstimator draw_extent_estimator_;

  struct OwnershipRange {
    u32 end_tiles;
    /** Last using render target, a key as pixel shader interlock has no host render targets. */
    RenderTargetKey render_target;
    /**
     * Last host depth render target of the range, tracked only when the host encodes depth
     * differently. Empty when the range is unused (render_target.IsEmpty() == true).
     */
    RenderTargetKey host_depth_render_target_unorm24;
    RenderTargetKey host_depth_render_target_float24;
    /**
     * Depth render target whose host texture holds the stencil of the range. Equal to
     * render_target for a depth owner unless the stencil transfer was deferred, empty otherwise.
     */
    RenderTargetKey stencil_render_target;
    OwnershipRange(u32 end_tiles, RenderTargetKey render_target,
                   RenderTargetKey host_depth_render_target_unorm24,
                   RenderTargetKey host_depth_render_target_float24)
        : end_tiles(end_tiles),
          render_target(render_target),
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
    bool IsOwnedBy(RenderTargetKey key, bool host_depth_encoding_different,
                   bool stencil_used) const {
      if (render_target != key) {
        return false;
      }
      if (stencil_used && key.is_depth && stencil_render_target != key) {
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
             host_depth_render_target_unorm24 == other_range.host_depth_render_target_unorm24 &&
             host_depth_render_target_float24 == other_range.host_depth_render_target_float24 &&
             stencil_render_target == other_range.stencil_render_target;
    }
  };
  using OwnershipRanges = std::map<u32, OwnershipRange>;

  xenos::ColorRenderTargetFormat GetColorResourceFormat(
      xenos::ColorRenderTargetFormat format) const {
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
        !IsGammaFormatHostStorageSeparate()) {
      return xenos::ColorRenderTargetFormat::k_8_8_8_8;
    }
    return xenos::GetStorageColorFormat(format);
  }

  RenderTarget* GetOrCreateRenderTarget(RenderTargetKey key);
  /**
   * Gives a missing key the render target of the same size and format that has been unused the
   * longest, if it is unused for kRenderTargetReuseUnusedFrames, unbound, owns no EDRAM and
   * holds no stencil of it.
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
   * @param stencil_used True when the stencil of a depth dest is read or written.
   */
  bool WouldOwnershipChangeRequireTransfers(RenderTargetKey dest, u32 start_tiles_base_relative,
                                            u32 length_tiles, bool stencil_used) const;
  /**
   * Updates ownership_ranges_ and adds the transfers needed for the change to transfers_append_out
   * when it is not null.
   *
   * @param dest Render target taking ownership.
   * @param start_tiles_base_relative First tile, relative to the base.
   * @param length_tiles Tile count of the range.
   * @param transfers_append_out Receives the transfers, may be null.
   * @param stencil_used True when the stencil of a depth dest is read or written. When false, the
   *                     stencil of a range may stay in the render target holding it.
   * @param overwritten_area Depth or color area the caller writes in full, may be null.
   * @param overwritten_stencil_area Stencil area the caller writes in full, may be null.
   * @return True when an overwritten area removed part of a transfer.
   */
  bool ChangeOwnership(RenderTargetKey dest, u32 start_tiles_base_relative, u32 length_tiles,
                       std::vector<Transfer>* transfers_append_out, bool stencil_used = false,
                       const Transfer::Rectangle* overwritten_area = nullptr,
                       const Transfer::Rectangle* overwritten_stencil_area = nullptr);
  bool IsStencilDeferred() const {
    return GetPath() == Path::kHostRenderTargets && IsStencilTransferredByBitDraws();
  }
  void ResetStencilRestores() {
    stencil_restore_render_targets_.clear();
    stencil_restore_transfers_.clear();
  }
  /**
   * Adds the stencil restores for the depth owners of a tile span whose stencil is held by another
   * render target, and makes each owner the holder.
   *
   * @param start_tiles First tile of the span, which may wrap past the end of EDRAM.
   * @param length_tiles Tile count of the span.
   * @param render_target Restricts the restores to ranges owned or held by it unless empty.
   */
  void CollectStencilRestores(u32 start_tiles, u32 length_tiles,
                              RenderTargetKey render_target = RenderTargetKey());
  /** Joins a range with the neighbors of the same owners, and returns the range after them. */
  OwnershipRanges::iterator MergeOwnershipRange(const OwnershipRanges::iterator& it);

  /**
   * Calls function(RenderTargetKey) for each render target of each ownership range, host depth
   * and stencil ones included. A key owning several ranges is passed once for each of them.
   */
  template <typename Function>
  void ForEachEDRAMOwner(Function function) const {
    for (const auto& ownership_range_pair : ownership_ranges_) {
      const OwnershipRange& ownership_range = ownership_range_pair.second;
      if (!ownership_range.render_target.IsEmpty()) {
        function(ownership_range.render_target);
      }
      if (!ownership_range.host_depth_render_target_unorm24.IsEmpty()) {
        function(ownership_range.host_depth_render_target_unorm24);
      }
      if (!ownership_range.host_depth_render_target_float24.IsEmpty()) {
        function(ownership_range.host_depth_render_target_float24);
      }
      if (!ownership_range.stencil_render_target.IsEmpty()) {
        function(ownership_range.stencil_render_target);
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
  OwnershipRanges ownership_ranges_;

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
  bool last_update_transfer_skipped_ = false;
  std::vector<RenderTarget*> stencil_restore_render_targets_;
  std::vector<std::vector<Transfer>> stencil_restore_transfers_;
};

}  // namespace rex::gpu
