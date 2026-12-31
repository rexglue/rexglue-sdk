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

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <rex/assert.h>
#include <rex/utility.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/pipeline/texture/host_extent.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/hash.h>
#include <rex/logging/log_category.h>
#include <rex/platform/lock_order.h>
#include <rex/types.h>
#include "gpu/xenos/xenos_export.h"
#include "xenos/shader/translator.h"

namespace rex::gpu {

/**
 * Manages host copies of guest textures, untiling and converting format and endianness from the
 * shared memory, and handling invalidation.
 *
 * A texture with a base address and no mip address has only the largest level. With different
 * nonzero base and mip addresses the host texture has mip_max_level+1 levels and mip_min_level is
 * sampler state only. With a lowest level above 0 the base level is not loaded, unless the fetch
 * constant or a fetch of a used shader has the base map mip filter. With a mip address and a base
 * address of 0 or equal to the mip address it is mipmapped with min/max LOD clamped to at least 1.
 */
class REX_GPU_XENOS_API TextureCache : public rex::NonCopyable {
 public:
  /**
   * The half pixel offset fill in the resolve shaders covers up to three pixels. The bit counts
   * for passing the scale to shaders limit it. The 490 MB EDRAM buffer must fit the Direct3D 12
   * minimum of 128 * 2^20 texels per buffer binding.
   */
  static constexpr u32 kMaxDrawResolutionScaleAlongAxis = 7;

  union SamplerParameters {
    u64 value;
    struct {
      xenos::ClampMode clamp_x : 3;
      xenos::ClampMode clamp_y : 3;
      xenos::ClampMode clamp_z : 3;
      xenos::BorderColor border_color : 2;
      /** All three are true for anisotropic filtering. */
      u32 mag_linear : 1;
      u32 min_linear : 1;
      u32 mip_linear : 1;
      xenos::AnisoFilter aniso_filter : 3;
      /** The lowest level, 0 for a base map with a base address. */
      u32 mip_min_level : 4;
      /** True when fetching is limited to mip_min_level. */
      u32 mip_base_map : 1;
      /** Border W is 1, only set with a border clamp mode. */
      u32 force_bc_w_to_max : 1;
      /** GetTextureBorderValues, only set with a border clamp mode. */
      u32 border_values;
    };

    SamplerParameters() : value(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(value)); }
    struct Hasher {
      size_t operator()(const SamplerParameters& parameters) const {
        return std::hash<u64>{}(parameters.value);
      }
    };
    bool operator==(const SamplerParameters& parameters) const { return value == parameters.value; }
    bool operator!=(const SamplerParameters& parameters) const { return value != parameters.value; }
  };

  /** The sampler abilities of a host device. */
  struct SamplerHostLimits {
    xenos::AnisoFilter max_anisotropy = xenos::AnisoFilter::kMax161;
    bool mirror_clamp_to_edge = true;
  };

  virtual ~TextureCache();

  /**
   * Clamps the requested draw resolution scale to the supported range.
   *
   * @param x_out Receives the horizontal scale.
   * @param y_out Receives the vertical scale.
   * @return True when neither axis was clamped.
   */
  static bool GetConfigDrawResolutionScale(u32 requested_x, u32 requested_y, u32& x_out,
                                           u32& y_out);
  const XenosSettings& GetXenosSettings() const { return settings_; }
  u32 GetDrawResolutionScaleX() const { return draw_resolution_scale_x_; }
  u32 GetDrawResolutionScaleY() const { return draw_resolution_scale_y_; }
  bool IsDrawResolutionScaled() const {
    return draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1;
  }

  virtual void ClearCache();

  virtual void CompletedSubmissionUpdated(u64 completed_submission_index);
  virtual void BeginSubmission(u64 new_submission_index);
  virtual void BeginFrame();
  /** Logs the formats the frame used without host support. */
  void EndFrame();

  void MarkRangeAsResolved(u32 start_unscaled, u32 length_unscaled);
  /** Allocates the memory backing the range in the scaled resolve address space. */
  virtual bool CommitScaledResolveMemory(u32 /*start_unscaled*/, u32 /*length_unscaled*/,
                                         u32 /*length_scaled_alignment_log2*/ = 0) {
    return false;
  }

  static u32 GuestToHostSwizzle(u32 guest_swizzle, u32 host_format_swizzle);

  /**
   * Returns the highest mip level that a host sampler reads, FLT_MAX with no limit.
   *
   * @param mip_base_map True when fetching is limited to level 0.
   * @param anisotropic True when the sampler filters anisotropically.
   */
  static constexpr f32 GetSamplerMaxLOD(bool mip_base_map, bool anisotropic) {
    if (!mip_base_map) {
      return FLT_MAX;
    }
    return anisotropic ? 0.0f : 0.25f;
  }

  /**
   * Returns the host sampler parameters of a sampler binding of a shader.
   *
   * @param binding Sampler binding with fetch_constant and the filters of the instruction.
   * @param forced_filtering True when a texture fetch of a used shader filters the constant.
   * @param anisotropy Anisotropic filtering level of mipmapped bilinear and trilinear samplers,
   *     which is 2, 4, 8 or 16, 1 for off, or 0 for the requested filter.
   * @param limits Sampler abilities of the host device.
   * @param is_linear_filterable Called with the fetch constant for a sampler with a linear or
   *     anisotropic filter. True when the host filters its format.
   * @return The parameters.
   */
  template <typename Binding, typename IsLinearFilterable>
  SamplerParameters MakeSamplerParameters(const Binding& binding, bool forced_filtering,
                                          i32 anisotropy, const SamplerHostLimits& limits,
                                          IsLinearFilterable&& is_linear_filterable) const {
    const xenos::TextureFetch fetch = GetRegisterFile().GetTextureFetch(binding.fetch_constant);

    SamplerParameters parameters;

    xenos::ClampMode fetch_clamp_x, fetch_clamp_y, fetch_clamp_z;
    xenos::GetClampModesForDimension(fetch, fetch_clamp_x, fetch_clamp_y, fetch_clamp_z);
    parameters.clamp_x = NormalizeClampMode(fetch_clamp_x, limits.mirror_clamp_to_edge);
    parameters.clamp_y = NormalizeClampMode(fetch_clamp_y, limits.mirror_clamp_to_edge);
    parameters.clamp_z = NormalizeClampMode(fetch_clamp_z, limits.mirror_clamp_to_edge);
    if (xenos::ClampModeUsesBorder(parameters.clamp_x) ||
        xenos::ClampModeUsesBorder(parameters.clamp_y) ||
        xenos::ClampModeUsesBorder(parameters.clamp_z)) {
      parameters.border_color = fetch.border_color;
      parameters.force_bc_w_to_max = fetch.force_bc_w_to_max;
      parameters.border_values = GetSamplerBorderValues(fetch, forced_filtering);
    } else {
      parameters.border_color = xenos::BorderColor::k_ABGR_Black;
    }

    const xenos::TextureFilter mip_filter =
        binding.mip_filter == xenos::TextureFilter::kUseFetchConst ? fetch.mip_filter
                                                                   : binding.mip_filter;
    const bool mip_base_map = mip_filter == xenos::TextureFilter::kBaseMap;
    u32 base_page, mip_min_level, mip_max_level;
    xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &base_page, nullptr,
                                            &mip_min_level, &mip_max_level, mip_base_map);
    parameters.mip_min_level = mip_base_map && base_page ? 0 : mip_min_level;
    parameters.mip_base_map = mip_base_map;
    const bool has_mips = mip_max_level > mip_min_level;

    const xenos::TextureFilter mag_filter =
        binding.mag_filter == xenos::TextureFilter::kUseFetchConst ? fetch.mag_filter
                                                                   : binding.mag_filter;
    const xenos::TextureFilter min_filter =
        binding.min_filter == xenos::TextureFilter::kUseFetchConst ? fetch.min_filter
                                                                   : binding.min_filter;
    parameters.mag_linear = mag_filter == xenos::TextureFilter::kLinear;
    parameters.min_linear = min_filter == xenos::TextureFilter::kLinear;
    parameters.mip_linear = mip_filter == xenos::TextureFilter::kLinear;
    xenos::AnisoFilter aniso_filter = binding.aniso_filter == xenos::AnisoFilter::kUseFetchConst
                                          ? fetch.aniso_filter
                                          : binding.aniso_filter;
    if ((parameters.mag_linear || parameters.min_linear || parameters.mip_linear ||
         aniso_filter != xenos::AnisoFilter::kDisabled) &&
        !is_linear_filterable(fetch)) {
      parameters.mag_linear = 0;
      parameters.min_linear = 0;
      parameters.mip_linear = 0;
      aniso_filter = xenos::AnisoFilter::kDisabled;
    }

    const bool mip_filter_bilinear_or_trilinear =
        mip_filter == xenos::TextureFilter::kPoint || mip_filter == xenos::TextureFilter::kLinear;
    if (anisotropy > 0 && has_mips && !mip_base_map && parameters.mag_linear &&
        parameters.min_linear && mip_filter_bilinear_or_trilinear) {
      // kMax21 to kMax161 are the bit widths of 2 to 16.
      aniso_filter =
          anisotropy > 1
              ? static_cast<xenos::AnisoFilter>(std::bit_width(static_cast<u32>(anisotropy)))
              : xenos::AnisoFilter::kDisabled;
    }
    aniso_filter = std::min(aniso_filter, limits.max_anisotropy);
    if (aniso_filter != xenos::AnisoFilter::kDisabled) {
      parameters.mag_linear = 1;
      parameters.min_linear = 1;
      parameters.mip_linear = 1;
    }
    parameters.aniso_filter = aniso_filter;

    return parameters;
  }

  void TextureFetchConstantWritten(u32 index) { TextureFetchConstantsWritten(index, index); }
  void TextureFetchConstantsWritten(u32 first_index, u32 last_index) {
    if (first_index > last_index) {
      u32 swap_index = first_index;
      first_index = last_index;
      last_index = swap_index;
    }
    if (first_index > 31) {
      return;
    }
    if (last_index > 31) {
      last_index = 31;
    }
    u32 bit_count = last_index - first_index + 1;
    u32 mask = bit_count == 32 ? UINT32_MAX : ((UINT32_C(1) << bit_count) - 1) << first_index;
    texture_bindings_in_sync_ &= ~mask;
  }

  /**
   * Updates the bindings of the fetch constants a draw uses.
   *
   * @param used_texture_mask Mask of the used texture fetch constants.
   * @param forced_filtering_texture_mask Mask of the fetch constants that a texture fetch of a used
   *     shader filters even where the constant has point filters. Integer fetches of signed
   *     components read the two's complement code through the unsigned texture only where they do
   *     not filter.
   * @param base_map_fetch_texture_mask Mask of the fetch constants that a texture fetch of a used
   *     shader reads with the base map mip filter.
   */
  virtual void RequestTextures(u32 used_texture_mask, u32 forced_filtering_texture_mask = 0,
                               u32 base_map_fetch_texture_mask = 0);

  /**
   * Logs textures that a shader of the draw fetches with instructions of another dimension than the
   * one of the fetch constant, once for each pair of dimensions. The host texture is the one of the
   * instruction, and the console takes the dimension of the fetch constant.
   *
   * @param used_texture_mask The used_texture_mask of the latest RequestTextures call.
   * @param masks_by_dimension Shader::GetTextureMasksByDimension of the shader.
   */
  void LogDimensionMismatches(u32 used_texture_mask, const std::array<u32, 4>& masks_by_dimension) {
    u32 mismatched = 0;
    u32 bound = 0;
    for (size_t i = 0; i < masks_by_dimension.size(); ++i) {
      mismatched |= masks_by_dimension[i] & ~texture_bindings_by_dimension_[i];
      bound |= texture_bindings_by_dimension_[i];
    }
    mismatched &= bound & used_texture_mask;
    if (mismatched) [[unlikely]] {
      WriteDimensionMismatches(mismatched, masks_by_dimension);
    }
  }

  // Active textures are those of the latest RequestTextures call.

  u32 GetActiveTextureHostSwizzle(u32 fetch_constant_index) const {
    const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
    return binding ? binding->host_swizzle : xenos::REXGPU_SWIZZLE_0000;
  }
  u8 GetActiveTextureSwizzledSigns(u32 fetch_constant_index) const {
    const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
    return binding ? binding->swizzled_signs : kSwizzledSignsUnsigned;
  }
  u32 GetActiveTextureConversionBits(u32 fetch_constant_index) const {
    const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
    return binding ? binding->conversion_bits : 0;
  }
  /** Returns GetTextureLayerBorderColor of a fetch constant, after RequestTextures. */
  std::array<f32, 4> GetActiveTextureLayerBorderColor(u32 fetch_constant_index) const;
  bool IsActiveTextureResolutionScaled(u32 fetch_constant_index) const {
    const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
    if (!binding) {
      return false;
    }
    return (binding->texture && binding->texture->GetKey().scaled_resolve) ||
           (binding->texture_signed && binding->texture_signed->GetKey().scaled_resolve);
  }

 protected:
  struct TextureKey {
    /** Physical 4 KB page of the base mip, without the A/C/E address range prefix. */
    u32 base_page : 17;
    xenos::DataDimension dimension : 2;
    u32 width_minus_1 : 13;

    u32 height_minus_1 : 13;
    u32 tiled : 1;
    u32 packed_mips : 1;
    u32 mip_page : 17; /**< Physical 4 KB page of mip 1 and smaller. */

    /** (Layers for stacked and 3D, 6 for cube, 1 for others) - 1. */
    u32 depth_or_array_size_minus_1 : 10;
    u32 pitch : 9;
    u32 mip_max_level : 4;
    xenos::TextureFormat format : 6;
    xenos::Endian endianness : 2;
    /** Signed with a host representation different from the unsigned view. */
    u32 signed_separate : 1;

    u32 scaled_resolve : 1;
    u32 is_valid : 1;
    /** Components converted from gamma to linear when loading. */
    u32 linear_components : 4;
    /** A stacked texture, which can have one layer. */
    u32 stacked : 1;
    u32 padding : 25;

    TextureKey() { Invalidate(); }
    void Invalidate() {
      // Zero everything, including the padding, for a stable hash.
      std::memset(this, 0, sizeof(*this));
    }

    using Hasher = rex::XXHasher<TextureKey>;
    bool operator==(const TextureKey& key) const { return !std::memcmp(this, &key, sizeof(*this)); }
    bool operator!=(const TextureKey& key) const { return !(*this == key); }

    u32 GetWidth() const { return width_minus_1 + 1; }
    u32 GetHeight() const { return height_minus_1 + 1; }
    u32 GetDepthOrArraySize() const { return depth_or_array_size_minus_1 + 1; }

    xenos::GuestTextureLayout GetGuestLayout() const {
      return xenos::GetGuestTextureLayout(dimension, pitch, GetWidth(), GetHeight(),
                                          GetDepthOrArraySize(), stacked, tiled, format,
                                          packed_mips, base_page != 0, mip_max_level);
    }

    static const char* GetLogDimensionName(xenos::DataDimension dimension);
    const char* GetLogDimensionName() const { return GetLogDimensionName(dimension); }
    void LogAction(const char* action) const;
  };
  static_assert(std::is_trivially_copyable_v<TextureKey> &&
                std::has_unique_object_representations_v<TextureKey>);

  class REX_GPU_XENOS_API Texture : public rex::NonCopyable {
   public:
    virtual ~Texture();

    TextureCache& GetTextureCache() const { return texture_cache_; }

    const TextureKey& GetKey() const { return key_; }
    /** Unique within the cache for its lifetime, never 0. */
    u64 GetUid() const { return uid_; }

    const xenos::GuestTextureLayout& GetGuestLayout() const { return guest_layout_; }
    u32 GetGuestBaseSize() const { return GetGuestLayout().base.level_data_extent_bytes; }
    u32 GetGuestMipsSize() const { return GetGuestLayout().mips_total_extent_bytes; }

    /** Reports whether guest memory is tiled as 3D although the host texture is 2D wrapping 3D. */
    bool IsForceLoad3DTiling() const { return force_load_3d_tiling_; }
    void SetForceLoad3DTiling(bool force) { force_load_3d_tiling_ = force; }

    u64 GetLastUsageSubmissionIndex() const { return last_usage_submission_index_; }
    u64 GetLastUsageTime() const { return last_usage_time_; }
    static constexpr u32 kOutdatedBitBase = UINT32_C(1) << 0;
    static constexpr u32 kOutdatedBitMips = UINT32_C(1) << 1;
    u32 GetOutdatedMask() const { return outdated_mask_.load(std::memory_order_acquire); }

    bool IsBaseOutdated([[maybe_unused]] const ScopeGuard& watch_lock) const {
      return base_outdated_;
    }
    bool IsMipsOutdated([[maybe_unused]] const ScopeGuard& watch_lock) const {
      return mips_outdated_;
    }
    void UpdateAndWatch(const ScopeGuard& watch_lock);

    void WatchCallback(bool is_mip);

    /** Updates the last usage and moves the texture to the end of the LRU usage queue. */
    void MarkAsUsed();

    void LogAction(const char* action) const;

   protected:
    /** Adds the texture to the LRU list when track_usage is true. */
    explicit Texture(TextureCache& texture_cache, const TextureKey& key, bool track_usage = true);

    void SetHostMemoryUsage(u64 new_host_memory_usage) {
      texture_cache_.UpdateTexturesTotalHostMemoryUsage(new_host_memory_usage, host_memory_usage_);
      host_memory_usage_ = new_host_memory_usage;
    }

   private:
    TextureCache& texture_cache_;

    TextureKey key_;
    u64 uid_;

    xenos::GuestTextureLayout guest_layout_;

    u64 host_memory_usage_ = 0;

    u64 last_usage_submission_index_;
    u64 last_usage_time_;
    Texture* used_previous_;
    Texture* used_next_;
    bool in_usage_list_;
    bool force_load_3d_tiling_ = false;

    // Accessed within the global critical region to synchronize with shared memory.
    bool base_outdated_ = false;
    bool mips_outdated_ = false;
    std::atomic<u32> outdated_mask_{0};
    SharedMemory::WatchHandle base_watch_handle_ = nullptr;
    SharedMemory::WatchHandle mips_watch_handle_ = nullptr;
  };

  /**
   * Load shader constants. Load shaders obey these access rules.
   *
   * Source reads from the shared memory or the scaled resolve buffer must not touch unmapped
   * regions of the sparse (Direct3D 12 tiled) buffer, since tiled resources tier 1 hardware faults
   * on it. Buffer tiles are 64 KB on Direct3D 12, and Vulkan has its own sparse binding alignment.
   *
   * Tiled textures keep 32x32x4 block tiles resident whole, so reading a 32x32 aligned portion is
   * safe if any location in it is within the texture bounds. Shaders should read power of two
   * block counts, at most 16 blocks of 16bpb or 32 blocks of 8bpb or smaller per thread under one
   * "if (x < width)".
   *
   * Destination writes to the linear buffer use host_x_blocks_per_thread, the count of pixels
   * writable without bounds checking, and the destination pitch is overaligned to it if needed.
   *
   * Resolution scaling applies to 8 byte portions of memory for 8bpp textures and 16 byte portions
   * for higher bit depths, so 64 bit and 128 bit loads and stores can untile regardless of scale.
   */
  struct LoadConstants {
    u32 is_tiled_3d_endian_scale;
    u32 guest_offset; /**< Base offset in bytes, resolution scaled. */
    /** Row pitch aligned to 32 and unscaled, in blocks for tiled textures and bytes for linear. */
    u32 guest_pitch_aligned;
    u32 guest_z_stride_block_rows_aligned; /**< 3D textures only, aligned to 32 and unscaled. */

    // std140 vector boundary

    u32 size_blocks[3]; /**< Aligned to tile dimensions for a packed mip tail. Resolution scaled. */
    u32 host_offset;    /**< Base offset in bytes. */

    // std140 vector boundary

    u32 host_pitch;
    u32 height_texels;
    u32 conversion; /**< LoadShaderInfo::conversion, for the shaders that have one. */
  };

  static constexpr u32 kLoadGuestXThreadsPerGroupLog2 = 2;
  static constexpr u32 kLoadGuestYBlocksPerGroupLog2 = 5;

 public:
  /** Public so the host format tables can live in headers. */
  enum LoadShaderIndex : u8 {
    kLoadShaderIndex32bpb,
    kLoadShaderIndex64bpb,
    kLoadShaderIndex128bpb,
    kLoadShaderIndex32As8,  /**< The 32bpb shader, for blocks of 4 host texels. */
    kLoadShaderIndex32As88, /**< The 32bpb shader, for blocks of 2 host texels. */
    kLoadShaderIndexGBGR8ToGRGB8,
    kLoadShaderIndexGBGR8ToRGB8,
    kLoadShaderIndexBGRG8ToRGBG8,
    kLoadShaderIndexBGRG8ToRGB8,
    kLoadShaderIndexDepthFloat,
    kLoadShaderIndex1bppToR8,
    kLoadShaderIndex1bppReversedToR8,
    kLoadShaderIndex8bpb,
    kLoadShaderIndex16bpb,
    // texture_load_convert, which can also convert the gamma components of
    // TextureKey::linear_components to linear.
    kLoadShaderIndexR8Gamma,
    kLoadShaderIndexRG8Gamma,
    kLoadShaderIndexR5G5B5A1ToB5G5R5A1,
    kLoadShaderIndexR5G6B5ToB5G6R5,
    kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle,
    kLoadShaderIndexRGBA4ToBGRA4,
    kLoadShaderIndexRGBA4ToARGB4,
    kLoadShaderIndexR5G5B5A1ToRGBA8,
    kLoadShaderIndexR5G6B5ToRGBA8,
    kLoadShaderIndexR5G5B6ToRGBA8,
    kLoadShaderIndexRGBA4ToRGBA8,
    kLoadShaderIndexRGBA8Gamma,
    kLoadShaderIndexRGB10A2Gamma,
    kLoadShaderIndexR16Gamma,
    kLoadShaderIndexRG16Gamma,
    kLoadShaderIndexRGBA16Gamma,
    kLoadShaderIndexR16Mpeg,
    kLoadShaderIndexRG16Mpeg,
    kLoadShaderIndexR16Float,
    kLoadShaderIndexRG16Float,
    kLoadShaderIndexRGBA16Float,
    kLoadShaderIndexR16Expand,
    kLoadShaderIndexRG16Expand,
    kLoadShaderIndexRGBA16Expand,
    kLoadShaderIndexR16UNormToFloat,
    kLoadShaderIndexR16SNormToFloat,
    kLoadShaderIndexRG16UNormToFloat,
    kLoadShaderIndexRG16SNormToFloat,
    kLoadShaderIndexRGBA16UNormToFloat,
    kLoadShaderIndexRGBA16SNormToFloat,
    // texture_load_packed, the first ones with gamma conversion too.
    kLoadShaderIndexR10G11B11ToRGBA16,
    kLoadShaderIndexR11G11B10ToRGBA16,
    kLoadShaderIndexRGBA8AsRGBA16,
    kLoadShaderIndexRGB10A2AsRGBA16,
    kLoadShaderIndexR10G11B11AsRGBA16,
    kLoadShaderIndexR11G11B10AsRGBA16,
    kLoadShaderIndexR10G11B11ToRGBA16SNorm,
    kLoadShaderIndexR11G11B10ToRGBA16SNorm,
    kLoadShaderIndexR5G5B5A1ToRGBA16SNorm,
    kLoadShaderIndexR5G6B5ToRGBA16SNorm,
    kLoadShaderIndexR5G5B6ToRGBA16SNormWithRBGASwizzle,
    kLoadShaderIndexRGBA4ToRGBA16SNorm,
    kLoadShaderIndexRGB10A2ToRGBA16SNorm,
    // texture_load_32_float, with gamma conversion for those that are not signed.
    kLoadShaderIndexDepthSNorm,
    kLoadShaderIndexDepthUnorm,
    kLoadShaderIndexR32UNormToFloat,
    kLoadShaderIndexR32SNormToFloat,
    kLoadShaderIndexRG32UNormToFloat,
    kLoadShaderIndexRG32SNormToFloat,
    kLoadShaderIndexRGBA32UNormToFloat,
    kLoadShaderIndexRGBA32SNormToFloat,
    kLoadShaderIndexRGB32FloatToRGBA32Float,
    kLoadShaderIndexR32FloatGamma,
    kLoadShaderIndexRG32FloatGamma,
    kLoadShaderIndexRGBA32FloatGamma,
    // texture_load_blocks, with gamma conversion for those that are not signed. 8 bits per
    // component are the same for signed components.
    kLoadShaderIndexDXT1ToRGBA8,
    kLoadShaderIndexDXT3ToRGBA8,
    kLoadShaderIndexDXT5ToRGBA8,
    kLoadShaderIndexDXT3AAs1111ToRGBA8,
    kLoadShaderIndexDXT3AToR8,
    kLoadShaderIndexDXT5AToR8,
    kLoadShaderIndexDXNToRG8,
    kLoadShaderIndexCTX1ToRG8,
    kLoadShaderIndexDXT1AsRGBA16,
    kLoadShaderIndexDXT3AsRGBA16,
    kLoadShaderIndexDXT5AsRGBA16,
    kLoadShaderIndexDXT3AToR16,
    kLoadShaderIndexDXT5AToR16,
    kLoadShaderIndexDXT5AToR16SNorm,
    kLoadShaderIndexDXNToRG16,
    kLoadShaderIndexDXNToRG16SNorm,
    kLoadShaderIndexCTX1ToRG16,
    kLoadShaderIndexCTX1ToRG16SNorm,

    kLoadShaderCount,
    kLoadShaderIndexUnknown = kLoadShaderCount,
  };

 protected:
  struct LoadShaderInfo {
    u32 source_bpe_log2; /**< Log2 of the element size in bytes of the source (guest) binding. */
    u32 dest_bpe_log2; /**< Log2 of the element size in bytes of the destination (host) binding. */
    /**
     * Bytes written per host resolution scaled block (a guest block, or a host texel when
     * decompressing).
     */
    u32 bytes_per_host_block;
    /** Log2 of the guest resolution scaled blocks along X loaded per thread. */
    u32 guest_x_blocks_per_thread_log2;
    /** For LoadConstants::conversion, see the shader sources. */
    u32 conversion = 0;
    /** The shader takes the buffers as byte address buffers, not as typed ones, in Direct3D. */
    bool raw_buffers = false;

    u32 GetGuestXBlocksPerGroupLog2() const {
      return kLoadGuestXThreadsPerGroupLog2 + guest_x_blocks_per_thread_log2;
    }
  };

  static constexpr u8 kSwizzledSignsUnsigned =
      static_cast<u8>(xenos::TextureSign::kUnsigned) * static_cast<u8>(0b01010101);

  struct TextureBinding {
    TextureKey key;
    /** GetTextureConversionBits. */
    u32 conversion_bits;
    u32 host_swizzle;
    /** Differs from host_swizzle for keys with linear_components. */
    u32 host_swizzle_signed;
    /** Packed TextureSign values, 2 bits per component, after the fetch constant swizzle. */
    u8 swizzled_signs;
    Texture* texture;        /**< Unsigned version, or signed if the data is identical. */
    Texture* texture_signed; /**< Signed version, when its host data differs. */

    TextureBinding() { Reset(); }

    void Reset() {
      std::memset(this, 0, sizeof(*this));
      host_swizzle = xenos::REXGPU_SWIZZLE_0000;
      host_swizzle_signed = xenos::REXGPU_SWIZZLE_0000;
      swizzled_signs = kSwizzledSignsUnsigned;
    }
  };

 public:
  /**
   * What a host view of an active binding depends on. The texture uids are included because a
   * scaled resolve, or destroying and recreating a texture, can switch the texture without changing
   * the guest key. Uids are never reused, unlike texture addresses. 0 means no texture.
   */
  struct ActiveTextureBindingKey {
    TextureKey key;
    u32 host_swizzle;
    u8 swizzled_signs;
    u64 texture_uid;
    u64 texture_signed_uid;
  };
  void GetActiveTextureBindingKey(u32 fetch_constant_index, ActiveTextureBindingKey& key_out) const;
  bool IsActiveTextureBindingKeyUpToDate(u32 fetch_constant_index,
                                         const ActiveTextureBindingKey& key) const;

 protected:
  explicit TextureCache(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                        SharedMemory& shared_memory, u32 draw_resolution_scale_x,
                        u32 draw_resolution_scale_y);

  const xenos::RegisterFile& GetRegisterFile() const { return register_file_; }
  SharedMemory& GetSharedMemory() const { return shared_memory_; }

  /** Reports whether a fetch of the dimension can sample a texture of the resource dimension. */
  static constexpr bool AreDimensionsCompatible(xenos::FetchOpDimension fetch_dimension,
                                                xenos::DataDimension resource_dimension) {
    switch (fetch_dimension) {
      case xenos::FetchOpDimension::k1D:
      case xenos::FetchOpDimension::k2D:
        return resource_dimension == xenos::DataDimension::k1D ||
               resource_dimension == xenos::DataDimension::k2DOrStacked ||
               resource_dimension == xenos::DataDimension::k3D;
      case xenos::FetchOpDimension::k3DOrStacked:
        return resource_dimension == xenos::DataDimension::k3D;
      case xenos::FetchOpDimension::kCube:
        return resource_dimension == xenos::DataDimension::kCube;
      default:
        return false;
    }
  }

  /** Bits of unsupported_format_features_used_. */
  enum : u8 {
    kUnsupportedResourceBit = 1,
    kUnsupportedUnormBit = kUnsupportedResourceBit << 1,
    kUnsupportedSnormBit = kUnsupportedUnormBit << 1,
  };
  /** Indexed by guest format. */
  u8 unsupported_format_features_used_[64] = {};

  /**
   * @param from_destructor True when called from a destructor.
   */
  void DestroyAllTextures(bool from_destructor = false);

  /**
   * Reports whether the signed version of the texture has a different host representation than the
   * unsigned one, such as a fixed point texture emulated with a larger host pixel format.
   */
  virtual bool IsSignedVersionSeparateForFormat(TextureKey /*key*/) const { return false; }
  /**
   * True when IsSampledBlockCompressed is true for a key with the texture_fetch setting of this
   * cache.
   *
   * @param key The key of the texture.
   * @return The result of IsSampledBlockCompressed for the key.
   */
  bool IsKeySampledBlockCompressed(TextureKey key) const {
    return IsSampledBlockCompressed(key.format, key.GetWidth(), key.GetHeight(),
                                    key.linear_components != 0, texture_fetch_);
  }
  /**
   * Reports whether the format supports scaled resolve. Tiling and dimensions are checked by the
   * caller, so implementations consider only format related fields.
   */
  virtual bool IsScaledResolveSupportedForFormat(TextureKey /*key*/) const { return false; }
  /**
   * Formats with fewer than 4 components replicate the last component into the missing ones (.xxxx,
   * .xyyy, .xyzz, .xyzw), and DXT3A and DXT5A use RRRR.
   *
   * @return Packed host swizzle.
   */
  virtual u32 GetHostFormatSwizzle(TextureKey key) const = 0;

  virtual u32 GetMaxHostTextureWidthHeight(xenos::DataDimension dimension) const = 0;
  virtual u32 GetMaxHostTextureDepthOrArraySize(xenos::DataDimension dimension) const = 0;

  /**
   * Creates a texture with exactly this key, which must not be modified.
   *
   * @return New texture, or null if the key is unsupported or creation fails.
   */
  virtual std::unique_ptr<Texture> CreateTexture(TextureKey key) = 0;

  /**
   * Finds or creates the texture for the key. Recreation after a failure should be attempted
   * occasionally.
   *
   * @param key Key of the texture, possibly adjusted to fit host limits.
   * @return Texture, or null if the key is unsupported or creation failed.
   */
  Texture* FindOrCreateTexture(TextureKey key);
  /** The host size of a texture, larger by the draw resolution scale for a scaled resolve. */
  TextureHostExtent GetHostExtent(const TextureKey& key) const {
    return GetTextureHostExtent(key.GetWidth(), key.GetHeight(), key.GetDepthOrArraySize(),
                                key.scaled_resolve != 0, draw_resolution_scale_x_,
                                draw_resolution_scale_y_);
  }

  /** Set in LoadConstants::conversion to write float16 instead of normalized components. */
  static constexpr u32 kLoadPackedToFloat16 = UINT32_C(1) << 18;
  /** Position of TextureKey::linear_components in LoadConstants::conversion. */
  static constexpr u32 kLoadLinearComponentsShift = 20;
  /**
   * Returns the load shader that converts the gamma components of a format to linear, or
   * kLoadShaderIndexUnknown for formats whose gamma components are only converted when fetching.
   */
  static LoadShaderIndex GetLinearLoadShader(xenos::TextureFormat format);
  /** Whether the gamma components of a format are requested as TextureKey::linear_components. */
  bool IsGammaConvertedOnLoad(xenos::TextureFormat format, bool point_sampled) const;
  /** Whether GetLinearLoadShader writes 8 bits per component for a format of 16 bits. */
  static constexpr bool IsLinearRGBA8Format(xenos::TextureFormat format) {
    switch (format) {
      case xenos::TextureFormat::k_1_5_5_5:
      case xenos::TextureFormat::k_5_6_5:
      case xenos::TextureFormat::k_6_5_5:
      case xenos::TextureFormat::k_4_4_4_4:
        return true;
      default:
        return false;
    }
  }
  /**
   * The texture_load_convert shaders, each with the conversions of one or more kinds compiled in.
   */
  enum class LoadConvertGroup : u8 {
    kBytes,
    kWords,
    kFloat,
    kMPEGExpand,
    kTo8,
    kReorder,
    kCount,
  };
  /**
   * Returns the shader that a load shader index of texture_load_convert runs.
   *
   * @param load_shader_index An index that IsConvertLoadShader is true for.
   * @return The group of the kind of the index.
   */
  static LoadConvertGroup GetLoadConvertGroup(LoadShaderIndex load_shader_index);
  /**
   * True when the unsigned data of a texture is sampled from a BC1 to BC5 host texture, not
   * decompressed. Signed data and hosts without the block compressed format are up to the caller.
   *
   * @param format The guest format of the texture.
   * @param width The width of the base level in texels.
   * @param height The height of the base level in texels.
   * @param has_linear_components True when gamma components are converted to linear on load.
   * @param texture_fetch The accuracy of the texture_fetch setting.
   * @return True when the host texture of the unsigned data is block compressed.
   */
  static constexpr bool IsSampledBlockCompressed(xenos::TextureFormat format, u32 width, u32 height,
                                                 bool has_linear_components,
                                                 MathAccuracy texture_fetch) {
    // Direct3D 12 creates block compressed textures with whole blocks only.
    if (texture_fetch != MathAccuracy::kFast || has_linear_components || ((width | height) & 3)) {
      return false;
    }
    switch (format) {
      case xenos::TextureFormat::k_DXT1:
      case xenos::TextureFormat::k_DXT2_3:
      case xenos::TextureFormat::k_DXT4_5:
      case xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      case xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      case xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      case xenos::TextureFormat::k_DXN:
      case xenos::TextureFormat::k_DXT5A:
        return true;
      default:
        return false;
    }
  }
  static constexpr bool IsConvertLoadShader(LoadShaderIndex load_shader_index) {
    return load_shader_index >= kLoadShaderIndexR8Gamma &&
           load_shader_index <= kLoadShaderIndexRGBA16SNormToFloat;
  }
  static constexpr bool IsPackedLoadShader(LoadShaderIndex load_shader_index) {
    return load_shader_index >= kLoadShaderIndexR10G11B11ToRGBA16 &&
           load_shader_index <= kLoadShaderIndexRGB10A2ToRGBA16SNorm;
  }
  static constexpr bool Is32FloatLoadShader(LoadShaderIndex load_shader_index) {
    return load_shader_index >= kLoadShaderIndexDepthSNorm &&
           load_shader_index <= kLoadShaderIndexRGBA32FloatGamma;
  }
  static constexpr bool IsBlockLoadShader(LoadShaderIndex load_shader_index) {
    return load_shader_index >= kLoadShaderIndexDXT1ToRGBA8 &&
           load_shader_index <= kLoadShaderIndexCTX1ToRG16SNorm;
  }
  /** Whether a load shader writes float16 with kLoadPackedToFloat16. */
  static constexpr bool CanLoadToFloat16(LoadShaderIndex load_shader_index) {
    return IsPackedLoadShader(load_shader_index) ||
           (load_shader_index >= kLoadShaderIndexDXT1AsRGBA16 &&
            load_shader_index <= kLoadShaderIndexCTX1ToRG16SNorm);
  }

  static const LoadShaderInfo& GetLoadShaderInfo(LoadShaderIndex load_shader_index) {
    REX_ASSERT(load_shader_index < kLoadShaderCount);
    return kLoadShaderInfo[load_shader_index];
  }
  bool LoadTextureData(Texture& texture);
  /**
   * Loads the base level, the mips or both from the shared memory or the scaled resolve memory.
   * The caller manages shared memory, so the implementation only loads the data into the texture.
   */
  virtual bool LoadHostTextureDataFromResidentMemory(Texture& texture, bool load_base,
                                                     bool load_mips) = 0;

  /**
   * Converts a texture fetch constant to a texture key, normalizing and validating the values or
   * producing an invalid key, and gets the signedness after the guest swizzle.
   *
   * @param key_out Receives the key.
   * @param swizzled_signs_out Receives the signedness, may be null.
   * @param base_map_fetched True when a texture fetch of a used shader reads the constant with the
   *     base map mip filter.
   */
  void GetTextureKeyFromFetchConstant(const xenos::TextureFetch& fetch, TextureKey& key_out,
                                      u8* swizzled_signs_out, bool base_map_fetched = false) const;

  /**
   * Returns GetTextureBorderValues for the sign modes that the shader applies to a fetch constant.
   *
   * @param forced_filtering True when a texture fetch of a used shader filters the constant.
   */
  u32 GetSamplerBorderValues(const xenos::TextureFetch& fetch, bool forced_filtering) const;

  /** True when the bindings were requested with forced filtering of the fetch constant. */
  bool IsTextureBindingForcedFiltering(u32 fetch_constant_index) const {
    return (texture_bindings_forced_filtering_ >> fetch_constant_index) & 1;
  }

  /**
   * Makes all texture bindings invalid, so textures requested afterwards are created or untiled
   * again, retrying after an error.
   *
   * @param from_destructor True when called from a destructor.
   */
  void ResetTextureBindings(bool from_destructor = false);

  const TextureBinding* GetValidTextureBinding(u32 fetch_constant_index) const {
    const TextureBinding& binding = texture_bindings_[fetch_constant_index];
    return binding.key.is_valid ? &binding : nullptr;
  }
  /** Called when a texture binding changes, for the implementation to update dependent state. */
  virtual void UpdateHostTextureBindings(u32 /*fetch_constant_mask*/) {}

 private:
  /** Returns the clamp mode of the host sampler. */
  static constexpr xenos::ClampMode NormalizeClampMode(xenos::ClampMode clamp_mode,
                                                       bool mirror_clamp_to_edge) {
    if (clamp_mode == xenos::ClampMode::kClampToHalfway ||
        clamp_mode == xenos::ClampMode::kMirrorClampToHalfway ||
        clamp_mode == xenos::ClampMode::kMirrorClampToBorder) {
      // Shaders clamp and mirror the coordinates.
      return xenos::ClampMode::kClampToBorder;
    }
    if (clamp_mode == xenos::ClampMode::kMirrorClampToEdge && !mirror_clamp_to_edge) {
      return xenos::ClampMode::kMirroredRepeat;
    }
    return clamp_mode;
  }

  /** Writes the lines of LogDimensionMismatches for the fetch constants of the mask. */
  void WriteDimensionMismatches(u32 mismatched_texture_mask,
                                const std::array<u32, 4>& masks_by_dimension);

  // Trivial, so the request arrays are not cleared on each call.
  struct PendingTextureLoad {
    Texture* texture;
    bool load_base;
    bool load_mips;
  };
  struct PendingSharedMemoryRange {
    u32 start;
    u32 length;
  };
  bool PrepareTextureLoad(Texture& texture, PendingTextureLoad& pending_load_out,
                          PendingSharedMemoryRange* pending_ranges_out,
                          size_t& pending_range_count_out);
  bool CommitPreparedTextureLoad(const PendingTextureLoad& pending_load);
  /** Reports whether the binding holds an outdated texture or lacks one it needs. */
  bool IsTextureBindingOutdated(const TextureBinding& binding) const;

  void UpdateTexturesTotalHostMemoryUsage(u64 add, u64 subtract);

  static void WatchCallback(void* context, void* data, u64 argument, bool invalidated_by_gpu);

  /**
   * Reports whether any page in the range contains scaled resolve data.
   *
   * @param start_unscaled Start address, unscaled.
   * @param length_unscaled Length in bytes, unscaled.
   */
  bool IsRangeScaledResolved(u32 start_unscaled, u32 length_unscaled);
  /**
   * Global shared memory invalidation callback that unmarks scaled resolved texture data.
   *
   * @param address_first First invalidated address.
   * @param address_last Last invalidated address.
   * @param invalidated_by_gpu True when the GPU caused the invalidation.
   */
  static void ScaledResolveGlobalWatchCallbackThunk(void* context, u32 address_first,
                                                    u32 address_last, bool invalidated_by_gpu);
  void ScaledResolveGlobalWatchCallback(u32 address_first, u32 address_last,
                                        bool invalidated_by_gpu);

  const xenos::RegisterFile& register_file_;
  const XenosSettings& settings_;
  const MathAccuracy texture_fetch_;
  SharedMemory& shared_memory_;
  u32 draw_resolution_scale_x_;
  u32 draw_resolution_scale_y_;

  static const LoadShaderInfo kLoadShaderInfo[kLoadShaderCount];

  /**
   * Bit per 4 KB physical page holding scaled resolve data, 32 bit words since parts are sent to
   * shaders.
   */
  std::unique_ptr<u32[]> scaled_resolve_pages_;
  /**
   * Second level for rejecting non scaled textures, shifted by 12 for 4 KB pages, 5 for level 1
   * words and 6 for level 2 words.
   */
  u64 scaled_resolve_pages_l2_[SharedMemory::kBufferSize >> (12 + 5 + 6)];

  SharedMemory::GlobalWatchHandle scaled_resolve_global_watch_handle_ = nullptr;

  u64 current_submission_index_ = 0;
  u64 current_submission_time_ = 0;

  u64 texture_uid_last_ = 0;

  std::unordered_map<TextureKey, std::unique_ptr<Texture>, TextureKey::Hasher> textures_;

  u64 textures_total_host_memory_usage_ = 0;

  Texture* texture_used_first_ = nullptr;
  Texture* texture_used_last_ = nullptr;

  /** Set by a memory watch, forcing a recheck of textures regardless of fetch constant changes. */
  std::atomic<bool> texture_became_outdated_{false};

  std::array<TextureBinding, xenos::kTextureFetchConstantCount> texture_bindings_;
  u32 texture_bindings_in_sync_ = 0;
  /** Bindings to check for outdated textures at their next use. */
  u32 texture_bindings_outdated_check_ = 0;
  /** The forced_filtering_texture_mask of RequestTextures that each binding was built with. */
  u32 texture_bindings_forced_filtering_ = 0;
  /** The base_map_fetch_texture_mask of RequestTextures that each binding was built with. */
  u32 texture_bindings_base_map_fetch_ = 0;
  /** Bindings that read signed components through the unsigned texture without forced filtering. */
  u32 texture_bindings_twos_complement_ = 0;
  /**
   * Valid bindings by the xenos::FetchOpDimension of the instructions that match the fetch
   * constant.
   */
  std::array<u32, 4> texture_bindings_by_dimension_ = {};
  /** By the dimension of the instruction times 4 plus the one that matches the fetch constant. */
  rex::log::OncePerKey<16> dimension_mismatch_once_;
};

}  // namespace rex::gpu
