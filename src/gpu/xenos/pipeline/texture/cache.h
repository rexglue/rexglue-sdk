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
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/utility.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/pipeline/texture/host_extent.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/hash.h>
#include <rex/platform/lock_order.h>
#include <rex/types.h>
#include "gpu/xenos/xenos_export.h"

namespace rex::gpu {

class Shader;

/**
 * Manages host copies of guest textures, untiling and converting format and endianness from the
 * shared memory, and handling invalidation.
 *
 * A texture with a base address and no mip address has only the largest level. With different
 * nonzero base and mip addresses the host texture has mip_max_level+1 levels and mip_min_level is
 * sampler state only. With a mip address and a base address of 0 or equal to the mip address it is
 * mipmapped with min/max LOD clamped to at least 1.
 */
class REX_GPU_XENOS_API TextureCache : public rex::NonCopyable {
 public:
  /**
   * The half pixel offset fill in the resolve shaders covers up to three pixels. The bit counts
   * for passing the scale to shaders limit it. The 490 MB EDRAM buffer must fit the Direct3D 12
   * minimum of 128 * 2^20 texels per buffer binding.
   */
  static constexpr u32 kMaxDrawResolutionScaleAlongAxis = 7;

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

  /**
   * Marks a range as written by a resolve and invalidates the textures over it.
   *
   * @param pixel_size_log2 Log2 of the bytes per resolved pixel, which scaled pages keep for
   *        loading textures over them at 1x.
   * @param resolution_scaled Whether the resolve wrote the resolution-scaled resolve memory rather
   *        than shared memory, as a resolve at 1x with resolution scaling does. Those unmark the
   *        range as scaled.
   */
  void MarkRangeAsResolved(u32 start_unscaled, u32 length_unscaled, u32 pixel_size_log2 = 2,
                           bool resolution_scaled = true);
  /**
   * Records that the shared memory buffer also holds the output of a scaled resolve, scaled down,
   * so a CPU write into any of it unmarks all of it and textures over it load from shared memory.
   * A later resolve over it drops the record, unless that resolve is mirrored too: the record then
   * covers both. Called after MarkRangeAsResolved of the same resolve.
   */
  void MarkScaledResolveMirrored(u32 start_unscaled, u32 length_unscaled);
  /** Allocates the memory backing the range in the scaled resolve address space. */
  virtual bool CommitScaledResolveMemory(u32 /*start_unscaled*/, u32 /*length_unscaled*/,
                                         u32 /*length_scaled_alignment_log2*/ = 0) {
    return false;
  }

  static u32 GuestToHostSwizzle(u32 guest_swizzle, u32 host_format_swizzle);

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
    texture_fetch_variants_in_sync_ &= ~mask;
  }

  virtual void RequestTextures(u32 used_texture_mask);

  /**
   * GetTextureFetchVariant for all textures that tfetch instructions of the shader use, from the
   * fetch constants in the registers, before requesting the textures.
   */
  u32 GetCurrentTextureFetchVariant(const Shader& shader);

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
  bool IsActiveTextureResolutionScaled(u32 fetch_constant_index) const {
    const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
    if (!binding) {
      return false;
    }
    return (binding->texture && binding->texture->GetKey().scaled_resolve) ||
           (binding->texture_signed && binding->texture_signed->GetKey().scaled_resolve);
  }
  /** Returns the textures in the mask that are 2D scaled resolves of width by height. */
  u32 GetActiveScaledTexturesSized(u32 fetch_constant_mask, u32 width, u32 height) const;
  /**
   * Reports whether a texture in the mask is loaded scaled from color resolve data and at least 1.5
   * times as wide and as tall as width by height, so a draw of that size fetching it downsamples
   * it.
   */
  bool IsActiveScaledColorTextureLargerThan(u32 fetch_constant_mask, u32 width, u32 height) const;

  /**
   * Reports whether a resolve of width by height guest pixels at start fills two or more slices of
   * a 3D or stacked texture loaded from scaled resolve data there, at most as wide as its slices
   * and at least twice as tall. Only with gpu.xenos.draw_resolution_scale_learn_volumes.
   */
  bool IsResolveFillingVolumeSlices(u32 start_unscaled, u32 width, u32 height) const {
    auto it = scaled_resolve_volumes_.find(start_unscaled);
    return it != scaled_resolve_volumes_.end() && width <= it->second.width &&
           height >= it->second.height * 2;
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
    u32 padding : 26;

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
                                          GetDepthOrArraySize(), tiled, format, packed_mips,
                                          base_page != 0, mip_max_level);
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

    /**
     * Returns whether the texels of the outdated base or mips can be compared with the loaded
     * ones: loaded from guest memory before, not a scaled resolve, and with no page of the range
     * written by the GPU now or since it was last made up to date.
     */
    bool IsContentComparable(const ScopeGuard& watch_lock, bool is_mips) const;
    /**
     * Returns whether the outdated base or mips need a load, false when their texels in guest
     * memory hash as the loaded ones. Called once the range is requested from shared memory, with
     * no other range requested before the load.
     *
     * @param comparable The result of IsContentComparable, false to always load.
     */
    bool PrepareContentLoad(bool is_mips, bool comparable);

    void WatchCallback(bool is_mip);

    /** Updates the last usage and moves the texture to the end of the LRU usage queue. */
    void MarkAsUsed();

    /** A signed fetch reads the resource in another format than the unsigned one. */
    bool HasSharedSignedView() const { return shared_signed_view_; }
    void SetHasSharedSignedView() { shared_signed_view_ = true; }
    bool IsSampledSigned() const { return sampled_signed_; }
    /**
     * Records a signed fetch. Returns true when mips generated in the unsigned view were dropped
     * and the mips need a load.
     */
    bool MarkSampledSigned();
    /** Set by each load to whether it generated scaled mips. */
    void SetScaledMipsGenerated(bool generated) { scaled_mips_generated_ = generated; }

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
    bool shared_signed_view_ = false;
    bool sampled_signed_ = false;
    bool scaled_mips_generated_ = false;

    // Accessed within the global critical region to synchronize with shared memory.
    bool base_outdated_ = false;
    bool mips_outdated_ = false;
    std::atomic<u32> outdated_mask_{0};
    SharedMemory::WatchHandle base_watch_handle_ = nullptr;
    SharedMemory::WatchHandle mips_watch_handle_ = nullptr;

    /** Byte ranges of texels, as offset from the base or mip address and length. */
    using ContentRuns = std::vector<std::pair<u32, u32>>;
    /**
     * Gets the blocks the load reads, none for tiled 3D data, blocks of other than a power of 2
     * bytes, or too many runs.
     */
    void GetContentRuns(bool is_mips, ContentRuns& runs_out) const;
    struct ContentState {
      /** Built at the first comparison. */
      ContentRuns runs;
      bool are_runs_built = false;
      /** Hash of the loaded texels. */
      u64 hash = 0;
      /** Hash of the texels being loaded, the hash once they are watched. */
      u64 hash_pending = 0;
      /** SharedMemory::GetGPUWriteCount when last made up to date. */
      u64 gpu_write_count = 0;
      bool loaded = false;
      bool is_hash_valid = false;
      bool is_hash_pending = false;
    };
    /** Updates the state of a part made up to date under the watch lock. */
    void UpdateContent(const ScopeGuard& watch_lock, bool is_mips);
    /**
     * Of the base and the mips, on the thread loading textures. loaded and gpu_write_count are
     * written under the watch lock.
     */
    std::array<ContentState, 2> content_;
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
    // texture_load_convert, which can also convert the gamma components of
    // TextureKey::linear_components to linear.
    kLoadShaderIndex8bpb,
    kLoadShaderIndex16bpb,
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
   * Reports whether the format supports scaled resolve. Tiling and dimensions are checked by the
   * caller, so implementations consider only format related fields.
   */
  virtual bool IsScaledResolveSupportedForFormat(TextureKey /*key*/) const { return false; }
  /**
   * Reports whether the implementation can load a texture over scaled resolve data at 1x, from one
   * sample of each resolved pixel.
   */
  virtual bool CanLoadScaledResolvesAt1x() const { return false; }
  /**
   * gpu.xenos.resolution_scale_unfit_textures_at_1x on an implementation that can load at 1x. The
   * textures over scaled resolve data its layout does not fit load at 1x then.
   */
  bool IsLoadingUnfitScaledResolvesAt1x() const {
    return IsDrawResolutionScaled() && settings_.resolution_scale_unfit_textures_at_1x.Get() &&
           CanLoadScaledResolvesAt1x();
  }
  /**
   * Reports whether the shaders fetch a 1D texture wider than kTexture2DCubeMaxWidthHeight from a
   * 2D texture of rows of that many texels. Wider 1D textures are ignored otherwise.
   */
  virtual bool IsWide1DTextureSupported() const { return false; }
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
  /** Whether blocks can only be decompressed for keys of a format. */
  bool AreBlocksDecompressed(TextureKey key) const {
    return exact_blocks_ || key.linear_components;
  }
  static constexpr bool IsConvertLoadShader(LoadShaderIndex load_shader_index) {
    return load_shader_index >= kLoadShaderIndex8bpb &&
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
  /** Decompresses filtered block textures with gamma components to convert them when loading. */
  void SetBlockGammaBeforeFilter(bool enabled) { block_gamma_before_filter_ = enabled; }
  /** Decompresses all block textures when loading, with 16 bits where the console has over 8. */
  void SetExactBlocks(bool enabled) { exact_blocks_ = enabled; }
  bool AreBlocksExact() const { return exact_blocks_; }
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
   */
  void GetTextureKeyFromFetchConstant(const xenos::TextureFetch& fetch, TextureKey& key_out,
                                      u8* swizzled_signs_out) const;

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
  /** The key of the active texture loaded scaled from resolve data, or null. */
  const TextureKey* GetActiveScaledResolveTextureKey(u32 fetch_constant_index) const;
  /** Called when a texture binding changes, for the implementation to update dependent state. */
  virtual void UpdateHostTextureBindings(u32 /*fetch_constant_mask*/) {}

  /**
   * Reports whether any page in the range contains scaled resolve data.
   *
   * @param start_unscaled Start address, unscaled.
   * @param length_unscaled Length in bytes, unscaled.
   */
  bool IsRangeScaledResolved(u32 start_unscaled, u32 length_unscaled);
  /** Whole pages holding scaled resolve data, all of one resolved pixel size. */
  struct ScaledResolveRun {
    u32 start_unscaled;
    u32 length_unscaled;
    u32 pixel_size_log2;

    bool operator==(const ScaledResolveRun&) const = default;
  };
  /**
   * Replaces runs_out with the runs of pages within the range that hold scaled resolve data, in
   * ascending order, split where the resolved pixel size changes.
   */
  void GetScaledResolveRuns(u32 start_unscaled, u32 length_unscaled,
                            std::vector<ScaledResolveRun>& runs_out);
  /**
   * If the newest resolve with scaled data within the range is newer than the one numbered
   * sequence, or pixel_size_log2 is UINT32_MAX, replaces them with its number and pixel size log2.
   */
  void FindNewestScaledResolve(u32 start_unscaled, u32 length_unscaled, u32& sequence,
                               u32& pixel_size_log2);
  /** Whether the pages at both addresses hold scaled data of one resolve. */
  bool AreScaledResolvePagesFromOneResolve(u32 address_a, u32 address_b);
  /**
   * The mips of a scaled resolve texture to generate on the host from the level above each, as no
   * resolve wrote them, as a mask of levels. Always 0 with gpu.xenos.resolution_scale_mips off, and
   * for a texture with a shared signed view once fetched signed, as mips are filtered unsigned.
   */
  u32 GetScaledResolveMipGenerationMask(const Texture& texture);

  /** Why a texture over scaled resolve data loads at 1x. */
  enum class ScaledResolveSkip : u8 {
    kNone,
    kPackedBlock,
    k3D,
    kStackedTable,
    kPixelSize,
  };
  /**
   * Returns why a tiled texture over scaled resolve data, of a format that can load scaled, loads
   * at 1x, or kNone when it loads scaled.
   */
  ScaledResolveSkip GetScaledResolveSkip(const TextureKey& key,
                                         const xenos::GuestTextureLayout& layout);
  static const char* GetScaledResolveSkipReason(ScaledResolveSkip skip);

 private:
  /** The largest slice of the 3D and stacked textures over scaled resolve data at an address. */
  struct ScaledResolveVolume {
    u32 width = 0;
    u32 height = 0;
  };
  /** For IsResolveFillingVolumeSlices, by base address, cleared past kMaxScaledResolveVolumes. */
  std::map<u32, ScaledResolveVolume> scaled_resolve_volumes_;
  static constexpr size_t kMaxScaledResolveVolumes = 256;

  // Trivial, so the request arrays are not cleared on each call.
  struct PendingTextureLoad {
    Texture* texture;
    bool load_base;
    bool load_mips;
    bool base_comparable;
    bool mips_comparable;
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
  /** gpu.xenos.texture_compare_texels, off with zero copy shared memory. */
  bool IsTexelComparisonEnabled() const {
    return settings_.texture_compare_texels.Get() && !settings_.zero_copy_shared_memory.Get();
  }

  void UpdateTexturesTotalHostMemoryUsage(u64 add, u64 subtract);

  static void WatchCallback(void* context, void* data, u64 argument, bool invalidated_by_gpu);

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
  /** Clears the scaled marks of the pages under the watch lock, returning whether any was set. */
  bool UnmarkScaledResolvePages(u32 page_first, u32 page_last);
  /**
   * Calls page_function with each page within the range holding scaled resolve data, in ascending
   * order, under the watch lock, until it returns false. Returns whether it did.
   */
  template <typename PageFunction>
  bool ForEachScaledResolvePage(u32 start_unscaled, u32 length_unscaled,
                                PageFunction&& page_function);

  const xenos::RegisterFile& register_file_;
  const XenosSettings& settings_;
  SharedMemory& shared_memory_;
  u32 draw_resolution_scale_x_;
  u32 draw_resolution_scale_y_;
  /** Set by SetBlockGammaBeforeFilter. */
  bool block_gamma_before_filter_ = false;
  bool exact_blocks_ = false;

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
  /** Log2 of the pixel size and number of the resolve whose scaled data each 4 KB page holds. */
  std::unique_ptr<u8[]> scaled_resolve_page_pixel_sizes_log2_;
  std::unique_ptr<u32[]> scaled_resolve_page_sequences_;
  u32 scaled_resolve_sequence_ = 0;
  /**
   * First to last page of each scaled resolve the shared memory buffer also holds, by first page.
   * Under the watch lock.
   */
  std::map<u32, u32> scaled_resolve_extents_;
  static constexpr size_t kMaxScaledResolveExtents = 4096;
  /**
   * First and last page of the records the latest resolve dropped, first above last for none, for
   * MarkScaledResolveMirrored of that resolve to restore. Under the watch lock.
   */
  u32 scaled_resolve_dropped_page_first_ = UINT32_MAX;
  u32 scaled_resolve_dropped_page_last_ = 0;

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
  /** Fetch constants whose texture_fetch_variants_ are up to date. */
  u32 texture_fetch_variants_in_sync_ = 0;
  std::array<u32, xenos::kTextureFetchConstantCount> texture_fetch_variants_ = {};
  /** Bindings to check for outdated textures at their next use. */
  u32 texture_bindings_outdated_check_ = 0;
};

}  // namespace rex::gpu
