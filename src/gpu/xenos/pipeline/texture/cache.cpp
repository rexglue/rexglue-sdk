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

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>

#include <rex/assert.h>
#include <rex/chrono.h>
#include <rex/platform/perf.h>
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/texture_border_color.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_lacking_components.h"
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/bit.h>

namespace rex::gpu {

namespace {

/** Returns the dimension of the fetch instructions that match a fetch constant. */
xenos::FetchOpDimension GetFetchOpDimension(const xenos::TextureFetch& fetch) {
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
      return xenos::FetchOpDimension::k1D;
    case xenos::DataDimension::k2DOrStacked:
      return fetch.stacked ? xenos::FetchOpDimension::k3DOrStacked : xenos::FetchOpDimension::k2D;
    case xenos::DataDimension::k3D:
      return xenos::FetchOpDimension::k3DOrStacked;
    case xenos::DataDimension::kCube:
      return xenos::FetchOpDimension::kCube;
  }
  REX_UNHANDLED_CASE(fetch.dimension);
  return xenos::FetchOpDimension::k2D;
}

/**
 * The conversion of texture_load_packed.
 *
 * @param x, y, z, w Bits of the fields from the lowest one, 0 for none.
 * @param bytes_per_texel 2 or 4.
 * @param swap_yz Writes the fields 1 and 2 to the host components 2 and 1.
 */
constexpr u32 GetLoadPackedConversion(u32 x, u32 y, u32 z, u32 w, u32 bytes_per_texel,
                                      bool is_signed, bool swap_yz = false) {
  return x | (y << 4) | (z << 8) | (w << 12) | (static_cast<u32>(bytes_per_texel == 4) << 16) |
         (static_cast<u32>(is_signed) << 17) | (static_cast<u32>(swap_yz) << 19);
}

/** Keeps 16 bits of the linear components in texture_load_packed. */
constexpr u32 kLoadPackedLinear16 = UINT32_C(1) << 24;

/** What texture_load_convert does, in the order it has them. */
enum class LoadConvertKind : u8 {
  k8,
  k_2_10_10_10,
  k16,
  k_16_16_16_16,
  k16Mpeg,
  k16Float,
  k16Expand,
  k_1_5_5_5To8,
  k_5_6_5To8,
  k_6_5_5To8,
  k_4_4_4_4To8,
  k_1_5_5_5ToZYXW,
  k_5_6_5ToZYX,
  k_6_5_5ToYZX,
  k_4_4_4_4ToZYXW,
  k_4_4_4_4ToWXYZ,
};

constexpr u32 kLoadConvertSigned = UINT32_C(1) << 17;
constexpr u32 kLoadConvertToFloat16 = UINT32_C(1) << 18;

/** The conversion of texture_load_convert. */
constexpr u32 GetLoadConvertConversion(LoadConvertKind kind, u32 bytes_per_texel_log2,
                                       u32 flags = 0) {
  return static_cast<u32>(kind) | (bytes_per_texel_log2 << 5) | flags;
}

/** What texture_load_blocks decompresses, in the order it has them. */
enum class LoadBlockKind : u8 {
  kDXT1,
  k_DXT2_3,
  k_DXT4_5,
  kDXT3A,
  k_DXT3A_AS_1_1_1_1,
  kDXT5A,
  kDXN,
  kCTX1,
};

constexpr u32 kLoadBlockTo16 = UINT32_C(1) << 3;
constexpr u32 kLoadBlockSigned = UINT32_C(1) << 17;

/** The conversion of texture_load_32_float. */
constexpr u32 GetLoadInteger32Conversion(u32 components_log2, bool is_signed) {
  return components_log2 | (static_cast<u32>(is_signed) << 2);
}
constexpr u32 kLoad32FloatComponents = UINT32_C(1) << 4;
constexpr u32 kLoad32Depth = UINT32_C(1) << 5;
constexpr u32 kLoadFloat3Conversion = 2 | (UINT32_C(1) << 3) | kLoad32FloatComponents;

/** The conversion of texture_load_1bpp. */
constexpr u32 GetLoadBitConversion(bool is_reversed) {
  return static_cast<u32>(is_reversed);
}

/** Whether the texture of the format holds the code of each channel, in the unsigned view. */
constexpr bool IsTwosComplementFormat(xenos::TextureFormat base_format) {
  switch (base_format) {
    case xenos::TextureFormat::k_8:
    case xenos::TextureFormat::k_1_5_5_5:
    case xenos::TextureFormat::k_5_6_5:
    case xenos::TextureFormat::k_6_5_5:
    case xenos::TextureFormat::k_8_8_8_8:
    case xenos::TextureFormat::k_2_10_10_10:
    case xenos::TextureFormat::k_8_8:
    case xenos::TextureFormat::k_4_4_4_4:
    case xenos::TextureFormat::k_10_11_11:
    case xenos::TextureFormat::k_11_11_10:
    case xenos::TextureFormat::k_16:
    case xenos::TextureFormat::k_16_16:
    case xenos::TextureFormat::k_16_16_16_16:
    case xenos::TextureFormat::k_32_AS_8:
    case xenos::TextureFormat::k_32_AS_8_8:
    case xenos::TextureFormat::k_8_INTERLACED:
    case xenos::TextureFormat::k_32_AS_8_INTERLACED:
    case xenos::TextureFormat::k_32_AS_8_8_INTERLACED:
    case xenos::TextureFormat::k_16_INTERLACED:
      return true;
    default:
      return false;
  }
}

/**
 * The result components of an integer fetch that read the two's complement code of a signed
 * component of 1 to 16 bits through the unsigned texture, 1 bit each, 0 where the fetch constant
 * may filter. The caller excludes the fetch constants that an instruction filters.
 *
 * @param base_format The format of the key of the fetch constant, which has no linear components.
 */
u32 GetTwosComplementComponents(const xenos::TextureFetch& fetch,
                                xenos::TextureFormat base_format) {
  if (fetch.num_format != 1 || !IsTextureFetchPointSampled(fetch) ||
      !IsTwosComplementFormat(base_format)) {
    return 0;
  }
  if ((fetch.dimension == xenos::DataDimension::k3D ||
       (fetch.dimension == xenos::DataDimension::k2DOrStacked && fetch.stacked)) &&
      (fetch.vol_mag_filter || fetch.vol_min_filter)) {
    return 0;
  }
  const xenos::FormatInfo& format_info = *xenos::FormatInfo::Get(fetch.format);
  const u8 signs = xenos::SwizzleSigns(fetch);
  u32 components = 0;
  for (u32 i = 0; i < 4; ++i) {
    const u32 source_component = (fetch.swizzle >> (i * 3)) & 0b111;
    if (source_component >= 4 ||
        static_cast<xenos::TextureSign>((signs >> (i * 2)) & 0b11) != xenos::TextureSign::kSigned) {
      continue;
    }
    const u32 width =
        format_info.component_bits[GetStoredTextureComponent(fetch.format, source_component)];
    if (width >= 1 && width <= 16) {
      components |= UINT32_C(1) << i;
    }
  }
  return components;
}

}  // namespace

// Order matches LoadShaderIndex.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization): constant expressions
const TextureCache::LoadShaderInfo TextureCache::kLoadShaderInfo[kLoadShaderCount] = {
    {4, 4, 4, 3},
    {4, 4, 8, 2},
    {4, 4, 16, 1},
    {4, 4, 1, 3},
    {4, 4, 2, 3},
    {4, 4, 4, 3},
    {4, 4, 8, 3},
    {4, 4, 4, 3},
    {4, 4, 8, 3},
    {4, 4, 4, 3},
    {4, 4, 1, 0, GetLoadBitConversion(false), true},
    {4, 4, 1, 0, GetLoadBitConversion(true), true},
    {3, 3, 1, 4},
    {4, 4, 2, 4},
    // texture_load_convert.
    {4, 4, 1, 3, GetLoadConvertConversion(LoadConvertKind::k8, 0), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k8, 1), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k_1_5_5_5ToZYXW, 1), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k_5_6_5ToZYX, 1), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k_6_5_5ToYZX, 1), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k_4_4_4_4ToZYXW, 1), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k_4_4_4_4ToWXYZ, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k_1_5_5_5To8, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k_5_6_5To8, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k_6_5_5To8, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k_4_4_4_4To8, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k8, 2), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k_2_10_10_10, 2), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k16, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k16, 2), true},
    {4, 4, 8, 1, GetLoadConvertConversion(LoadConvertKind::k_16_16_16_16, 3), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k16Mpeg, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k16Mpeg, 2), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k16Float, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k16Float, 2), true},
    {4, 4, 8, 1, GetLoadConvertConversion(LoadConvertKind::k16Float, 3), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k16Expand, 1), true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k16Expand, 2), true},
    {4, 4, 8, 1, GetLoadConvertConversion(LoadConvertKind::k16Expand, 3), true},
    {4, 4, 2, 3, GetLoadConvertConversion(LoadConvertKind::k16, 1, kLoadConvertToFloat16), true},
    {4, 4, 2, 3,
     GetLoadConvertConversion(LoadConvertKind::k16, 1, kLoadConvertToFloat16 | kLoadConvertSigned),
     true},
    {4, 4, 4, 2, GetLoadConvertConversion(LoadConvertKind::k16, 2, kLoadConvertToFloat16), true},
    {4, 4, 4, 2,
     GetLoadConvertConversion(LoadConvertKind::k16, 2, kLoadConvertToFloat16 | kLoadConvertSigned),
     true},
    {4, 4, 8, 1, GetLoadConvertConversion(LoadConvertKind::k_16_16_16_16, 3, kLoadConvertToFloat16),
     true},
    {4, 4, 8, 1,
     GetLoadConvertConversion(LoadConvertKind::k_16_16_16_16, 3,
                              kLoadConvertToFloat16 | kLoadConvertSigned),
     true},
    // texture_load_packed, 11_11_10 and 10_11_11 being named from the highest bit.
    {4, 4, 8, 2, GetLoadPackedConversion(10, 11, 11, 0, 4, false), true},
    {4, 4, 8, 2, GetLoadPackedConversion(11, 11, 10, 0, 4, false), true},
    {4, 4, 8, 2, GetLoadPackedConversion(8, 8, 8, 8, 4, false) | kLoadPackedLinear16, true},
    {4, 4, 8, 2, GetLoadPackedConversion(10, 10, 10, 2, 4, false) | kLoadPackedLinear16, true},
    {4, 4, 8, 2, GetLoadPackedConversion(10, 11, 11, 0, 4, false) | kLoadPackedLinear16, true},
    {4, 4, 8, 2, GetLoadPackedConversion(11, 11, 10, 0, 4, false) | kLoadPackedLinear16, true},
    {4, 4, 8, 2, GetLoadPackedConversion(10, 11, 11, 0, 4, true), true},
    {4, 4, 8, 2, GetLoadPackedConversion(11, 11, 10, 0, 4, true), true},
    {4, 4, 8, 2, GetLoadPackedConversion(5, 5, 5, 1, 2, true), true},
    {4, 4, 8, 2, GetLoadPackedConversion(5, 6, 5, 0, 2, true), true},
    {4, 4, 8, 2, GetLoadPackedConversion(5, 5, 6, 0, 2, true, true), true},
    {4, 4, 8, 2, GetLoadPackedConversion(4, 4, 4, 4, 2, true), true},
    {4, 4, 8, 2, GetLoadPackedConversion(10, 10, 10, 2, 4, true), true},
    // texture_load_32_float.
    {4, 4, 4, 2, GetLoadInteger32Conversion(0, true) | kLoad32Depth, true},
    {4, 4, 4, 2, GetLoadInteger32Conversion(0, false) | kLoad32Depth, true},
    {4, 4, 4, 2, GetLoadInteger32Conversion(0, false), true},
    {4, 4, 4, 2, GetLoadInteger32Conversion(0, true), true},
    {4, 4, 8, 1, GetLoadInteger32Conversion(1, false), true},
    {4, 4, 8, 1, GetLoadInteger32Conversion(1, true), true},
    {4, 4, 16, 0, GetLoadInteger32Conversion(2, false), true},
    {4, 4, 16, 0, GetLoadInteger32Conversion(2, true), true},
    {4, 4, 16, 0, kLoadFloat3Conversion, true},
    {4, 4, 4, 2, GetLoadInteger32Conversion(0, false) | kLoad32FloatComponents, true},
    {4, 4, 8, 1, GetLoadInteger32Conversion(1, false) | kLoad32FloatComponents, true},
    {4, 4, 16, 0, GetLoadInteger32Conversion(2, false) | kLoad32FloatComponents, true},
    // texture_load_blocks.
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::kDXT1), true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::k_DXT2_3), true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::k_DXT4_5), true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::k_DXT3A_AS_1_1_1_1), true},
    {4, 4, 1, 0, static_cast<u32>(LoadBlockKind::kDXT3A), true},
    {4, 4, 1, 0, static_cast<u32>(LoadBlockKind::kDXT5A), true},
    {4, 4, 2, 0, static_cast<u32>(LoadBlockKind::kDXN), true},
    {4, 4, 2, 0, static_cast<u32>(LoadBlockKind::kCTX1), true},
    {4, 4, 8, 0, static_cast<u32>(LoadBlockKind::kDXT1) | kLoadBlockTo16, true},
    {4, 4, 8, 0, static_cast<u32>(LoadBlockKind::k_DXT2_3) | kLoadBlockTo16, true},
    {4, 4, 8, 0, static_cast<u32>(LoadBlockKind::k_DXT4_5) | kLoadBlockTo16, true},
    {4, 4, 2, 0, static_cast<u32>(LoadBlockKind::kDXT3A) | kLoadBlockTo16, true},
    {4, 4, 2, 0, static_cast<u32>(LoadBlockKind::kDXT5A) | kLoadBlockTo16, true},
    {4, 4, 2, 0, static_cast<u32>(LoadBlockKind::kDXT5A) | kLoadBlockTo16 | kLoadBlockSigned, true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::kDXN) | kLoadBlockTo16, true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::kDXN) | kLoadBlockTo16 | kLoadBlockSigned, true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::kCTX1) | kLoadBlockTo16, true},
    {4, 4, 4, 0, static_cast<u32>(LoadBlockKind::kCTX1) | kLoadBlockTo16 | kLoadBlockSigned, true},
};

TextureCache::TextureCache(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                           SharedMemory& shared_memory, u32 draw_resolution_scale_x,
                           u32 draw_resolution_scale_y)
    : register_file_(register_file),
      settings_(settings),
      texture_fetch_(ParseMathAccuracy(settings.texture_fetch.Get())),
      shared_memory_(shared_memory),
      draw_resolution_scale_x_(draw_resolution_scale_x),
      draw_resolution_scale_y_(draw_resolution_scale_y) {
  REX_ASSERT(draw_resolution_scale_x >= 1);
  REX_ASSERT(draw_resolution_scale_x <= kMaxDrawResolutionScaleAlongAxis);
  REX_ASSERT(draw_resolution_scale_y >= 1);
  REX_ASSERT(draw_resolution_scale_y <= kMaxDrawResolutionScaleAlongAxis);

  if (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) {
    constexpr u32 kScaledResolvePageDwordCount = SharedMemory::kBufferSize / 4096 / 32;
    scaled_resolve_pages_ = std::make_unique<u32[]>(kScaledResolvePageDwordCount);
    std::memset(scaled_resolve_pages_l2_, 0, sizeof(scaled_resolve_pages_l2_));
    scaled_resolve_global_watch_handle_ =
        shared_memory.RegisterGlobalWatch(ScaledResolveGlobalWatchCallbackThunk, this);
  }
}

TextureCache::~TextureCache() {
  DestroyAllTextures(true);

  if (scaled_resolve_global_watch_handle_) {
    GetSharedMemory().UnregisterGlobalWatch(scaled_resolve_global_watch_handle_);
  }
}

bool TextureCache::GetConfigDrawResolutionScale(u32 requested_x, u32 requested_y, u32& x_out,
                                                u32& y_out) {
  u32 config_x = std::max(UINT32_C(1), requested_x);
  u32 config_y = std::max(UINT32_C(1), requested_y);
  u32 clamped_x = std::min(kMaxDrawResolutionScaleAlongAxis, config_x);
  u32 clamped_y = std::min(kMaxDrawResolutionScaleAlongAxis, config_y);
  x_out = clamped_x;
  y_out = clamped_y;
  return clamped_x == config_x && clamped_y == config_y;
}

void TextureCache::ClearCache() {
  DestroyAllTextures();
}

void TextureCache::CompletedSubmissionUpdated(u64 completed_submission_index) {
  u64 current_time = rex::Clock::QueryHostUptimeMillis();
  // The render to texture limit is included in the soft and hard limits at 1x.
  u32 limit_scaled_resolve_add_mb = settings_.texture_cache_memory_limit_render_to_texture.Get() *
                                    (GetDrawResolutionScaleX() * GetDrawResolutionScaleY() - 1);
  u32 limit_soft_mb = settings_.texture_cache_memory_limit_soft.Get() + limit_scaled_resolve_add_mb;
  u32 limit_hard_mb = settings_.texture_cache_memory_limit_hard.Get() + limit_scaled_resolve_add_mb;
  u32 limit_soft_lifetime = settings_.texture_cache_memory_limit_soft_lifetime.Get() * 1000;
  bool destroyed_any = false;
  while (texture_used_first_ != nullptr) {
    u64 total_host_memory_usage_mb =
        (textures_total_host_memory_usage_ + ((UINT32_C(1) << 20) - 1)) >> 20;
    bool limit_hard_exceeded = total_host_memory_usage_mb > limit_hard_mb;
    if (total_host_memory_usage_mb <= limit_soft_mb && !limit_hard_exceeded) {
      break;
    }
    Texture* texture = texture_used_first_;
    if (texture->GetLastUsageSubmissionIndex() > completed_submission_index) {
      break;
    }
    if (!limit_hard_exceeded &&
        (texture->GetLastUsageTime() + limit_soft_lifetime) > current_time) {
      break;
    }
    if (!destroyed_any) {
      destroyed_any = true;
      // Bindings may reference the destroyed texture, so reset them.
      ResetTextureBindings();
    }
    auto found_texture_it = textures_.find(texture->GetKey());
    REX_ASSERT(found_texture_it != textures_.end());
    if (found_texture_it != textures_.end()) {
      REX_ASSERT(found_texture_it->second.get() == texture);
      textures_.erase(found_texture_it);
    }
  }
  if (destroyed_any) {
    REX_PROFILE_PLOT("gpu/texture_cache/textures", textures_.size());
  }
}

void TextureCache::BeginSubmission(u64 new_submission_index) {
  REX_ASSERT(new_submission_index > current_submission_index_);
  current_submission_index_ = new_submission_index;
  current_submission_time_ = rex::Clock::QueryHostUptimeMillis();
}

void TextureCache::BeginFrame() {
  ResetTextureBindings();
  std::memset(unsupported_format_features_used_, 0, sizeof(unsupported_format_features_used_));
}

void TextureCache::EndFrame() {
  bool unsupported_header_written = false;
  for (u32 i = 0; i < 64; ++i) {
    u32 unsupported_features = unsupported_format_features_used_[i];
    if (!unsupported_features) {
      continue;
    }
    if (!unsupported_header_written) {
      REXGPU_ERROR("Unsupported texture formats used in the frame");
      unsupported_header_written = true;
    }
    REXGPU_ERROR("* {}{}{}{}", xenos::FormatInfo::Get(static_cast<xenos::TextureFormat>(i))->name,
                 unsupported_features & kUnsupportedResourceBit ? " resource" : "",
                 unsupported_features & kUnsupportedUnormBit ? " unsigned" : "",
                 unsupported_features & kUnsupportedSnormBit ? " signed" : "");
    unsupported_format_features_used_[i] = 0;
  }
}

void TextureCache::MarkRangeAsResolved(u32 start_unscaled, u32 length_unscaled) {
  if (length_unscaled == 0) {
    return;
  }
  start_unscaled &= 0x1FFFFFFF;
  length_unscaled = std::min(length_unscaled, 0x20000000 - start_unscaled);

  if (IsDrawResolutionScaled()) {
    u32 page_first = start_unscaled >> 12;
    u32 page_last = (start_unscaled + length_unscaled - 1) >> 12;
    u32 block_first = page_first >> 5;
    u32 block_last = page_last >> 5;
    auto watch_lock = GetSharedMemory().AcquireLock();
    for (u32 i = block_first; i <= block_last; ++i) {
      u32 add_bits = UINT32_MAX;
      if (i == block_first) {
        add_bits &= ~((UINT32_C(1) << (page_first & 31)) - 1);
      }
      if (i == block_last && (page_last & 31) != 31) {
        add_bits &= (UINT32_C(1) << ((page_last & 31) + 1)) - 1;
      }
      scaled_resolve_pages_[i] |= add_bits;
      scaled_resolve_pages_l2_[i >> 6] |= UINT64_C(1) << (i & 63);
    }
  }

  // Toggling a texture between scaled and unscaled relies on this invalidation.
  GetSharedMemory().RangeWrittenByGPU(start_unscaled, length_unscaled);
}

u32 TextureCache::GuestToHostSwizzle(u32 guest_swizzle, u32 host_format_swizzle) {
  u32 host_swizzle = 0;
  for (u32 i = 0; i < 4; ++i) {
    u32 guest_swizzle_component = (guest_swizzle >> (3 * i)) & 0b111;
    u32 host_swizzle_component;
    if (guest_swizzle_component >= xenos::REXGPU_SWIZZLE_0) {
      // Swizzle values 6 and 7 are invalid on the host, so map them to 4 (0) and 5 (1).
      host_swizzle_component = guest_swizzle_component & 0b101;
    } else {
      host_swizzle_component = (host_format_swizzle >> (3 * guest_swizzle_component)) & 0b111;
    }
    host_swizzle |= host_swizzle_component << (3 * i);
  }
  return host_swizzle;
}

bool TextureCache::PrepareTextureLoad(Texture& texture, PendingTextureLoad& pending_load_out,
                                      PendingSharedMemoryRange* pending_ranges_out,
                                      size_t& pending_range_count_out) {
  u32 outdated_mask = texture.GetOutdatedMask();
  if (!outdated_mask) {
    return false;
  }

  bool base_outdated = false;
  bool mips_outdated = false;
  {
    auto watch_lock = GetSharedMemory().AcquireLock();
    if (outdated_mask & Texture::kOutdatedBitBase) {
      base_outdated = texture.IsBaseOutdated(watch_lock);
    }
    if (outdated_mask & Texture::kOutdatedBitMips) {
      mips_outdated = texture.IsMipsOutdated(watch_lock);
    }
  }
  if (!base_outdated && !mips_outdated) {
    return false;
  }

  pending_load_out.texture = &texture;
  pending_load_out.load_base = base_outdated;
  pending_load_out.load_mips = mips_outdated;
  pending_range_count_out = 0;

  TextureKey texture_key = texture.GetKey();
  if (base_outdated) {
    PendingSharedMemoryRange pending_range;
    pending_range.start = texture_key.base_page << 12;
    pending_range.length =
        static_cast<u32>(rex::RoundUpPow2(texture.GetGuestBaseSize(), UINT32_C(16)));
    pending_ranges_out[pending_range_count_out++] = pending_range;
  }
  if (mips_outdated) {
    PendingSharedMemoryRange pending_range;
    pending_range.start = texture_key.mip_page << 12;
    pending_range.length =
        static_cast<u32>(rex::RoundUpPow2(texture.GetGuestMipsSize(), UINT32_C(16)));
    pending_ranges_out[pending_range_count_out++] = pending_range;
  }

  return true;
}

bool TextureCache::CommitPreparedTextureLoad(const PendingTextureLoad& pending_load) {
  if (!pending_load.texture || (!pending_load.load_base && !pending_load.load_mips)) {
    return true;
  }

  Texture& texture = *pending_load.texture;
  TextureKey texture_key = texture.GetKey();
  if (texture_key.scaled_resolve) {
    // Padding not yet touched by a resolve counts in the texture size, so it must be resident.
    if (pending_load.load_base &&
        !CommitScaledResolveMemory(texture_key.base_page << 12, texture.GetGuestBaseSize(), 4)) {
      return false;
    }
    if (pending_load.load_mips &&
        !CommitScaledResolveMemory(texture_key.mip_page << 12, texture.GetGuestMipsSize(), 4)) {
      return false;
    }
  }

  if (!LoadHostTextureDataFromResidentMemory(texture, pending_load.load_base,
                                             pending_load.load_mips)) {
    return false;
  }
  REX_PERF_INC("textures_loaded");
  REX_PERF_ADD("texture_load_bytes",
               i64{pending_load.load_base ? texture.GetGuestBaseSize() : 0u} +
                   i64{pending_load.load_mips ? texture.GetGuestMipsSize() : 0u});

  // Scaled resolves are watched too, to detect CPU reuse of the memory.
  texture.UpdateAndWatch(GetSharedMemory().AcquireLock());
  texture.LogAction("Loaded");

  return true;
}

void TextureCache::RequestTextures(u32 used_texture_mask, u32 forced_filtering_texture_mask,
                                   u32 base_map_fetch_texture_mask) {
  const auto& regs = GetRegisterFile();

  if (texture_became_outdated_.exchange(false, std::memory_order_acquire)) {
    REX_PERF_INC("texture_binding_resets");
    texture_bindings_outdated_check_ = UINT32_MAX;
  }
  u32 outdated_check = used_texture_mask & texture_bindings_outdated_check_;
  texture_bindings_outdated_check_ &= ~used_texture_mask;
  // A binding reads the two's complement codes only without forced filtering.
  texture_bindings_in_sync_ &=
      ~((forced_filtering_texture_mask ^ texture_bindings_forced_filtering_) & used_texture_mask &
        texture_bindings_twos_complement_);
  texture_bindings_in_sync_ &=
      ~((base_map_fetch_texture_mask ^ texture_bindings_base_map_fetch_) & used_texture_mask);

  u32 bindings_changed = 0;
  // Up to two textures per binding and two ranges per texture.
  PendingTextureLoad pending_texture_loads[2 * xenos::kTextureFetchConstantCount];
  size_t pending_texture_load_count = 0;
  PendingSharedMemoryRange pending_shared_memory_ranges[4 * xenos::kTextureFetchConstantCount];
  size_t pending_shared_memory_range_count = 0;
  auto queue_pending_texture_load = [&](Texture* texture) {
    if (texture == nullptr) {
      return;
    }
    for (size_t i = 0; i < pending_texture_load_count; ++i) {
      if (pending_texture_loads[i].texture == texture) {
        return;
      }
    }
    REX_ASSERT(pending_texture_load_count < std::size(pending_texture_loads));
    REX_ASSERT(pending_shared_memory_range_count + 2 <= std::size(pending_shared_memory_ranges));
    size_t pending_range_count = 0;
    if (!PrepareTextureLoad(*texture, pending_texture_loads[pending_texture_load_count],
                            pending_shared_memory_ranges + pending_shared_memory_range_count,
                            pending_range_count)) {
      return;
    }
    ++pending_texture_load_count;
    pending_shared_memory_range_count += pending_range_count;
  };
  {
    u32 index = 0;
    u32 in_sync_check = outdated_check & texture_bindings_in_sync_;
    while (rex::bit_scan_forward(in_sync_check, &index)) {
      in_sync_check &= ~(UINT32_C(1) << index);
      if (IsTextureBindingOutdated(texture_bindings_[index])) {
        texture_bindings_in_sync_ &= ~(UINT32_C(1) << index);
      }
    }
    u32 textures_remaining = used_texture_mask & ~texture_bindings_in_sync_;
    while (rex::bit_scan_forward(textures_remaining, &index)) {
      u32 index_bit = UINT32_C(1) << index;
      textures_remaining &= ~index_bit;
      TextureBinding& binding = texture_bindings_[index];
      xenos::TextureFetch fetch = regs.GetTextureFetch(index);
      TextureKey old_key = binding.key;
      u32 old_conversion_bits = binding.conversion_bits;
      u8 old_swizzled_signs = binding.swizzled_signs;
      Texture* old_texture = binding.texture;
      Texture* old_texture_signed = binding.texture_signed;
      bool outdated = (outdated_check & index_bit) && IsTextureBindingOutdated(binding);
      GetTextureKeyFromFetchConstant(fetch, binding.key, &binding.swizzled_signs,
                                     (base_map_fetch_texture_mask & index_bit) != 0);
      texture_bindings_base_map_fetch_ = (texture_bindings_base_map_fetch_ & ~index_bit) |
                                         (base_map_fetch_texture_mask & index_bit);
      texture_bindings_in_sync_ |= index_bit;
      for (u32& mask : texture_bindings_by_dimension_) {
        mask &= ~index_bit;
      }
      if (!binding.key.is_valid) {
        if (old_key.is_valid) {
          bindings_changed |= index_bit;
        }
        binding.Reset();
        texture_bindings_twos_complement_ &= ~index_bit;
        continue;
      }
      texture_bindings_by_dimension_[std::to_underlying(GetFetchOpDimension(fetch))] |= index_bit;
      u32 old_host_swizzle = binding.host_swizzle;
      binding.host_swizzle = GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(binding.key));
      TextureKey signed_swizzle_key = binding.key;
      signed_swizzle_key.linear_components = 0;
      binding.host_swizzle_signed =
          GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(signed_swizzle_key));
      const u32 twos_complement_components =
          binding.key.linear_components ? 0
                                        : GetTwosComplementComponents(fetch, binding.key.format);
      texture_bindings_twos_complement_ = (texture_bindings_twos_complement_ & ~index_bit) |
                                          (twos_complement_components ? index_bit : 0);
      texture_bindings_forced_filtering_ = (texture_bindings_forced_filtering_ & ~index_bit) |
                                           (forced_filtering_texture_mask & index_bit);
      if (!(forced_filtering_texture_mask & index_bit)) {
        for (u32 i = 0; i < 4; ++i) {
          if ((twos_complement_components >> i) & 1) {
            binding.swizzled_signs &= static_cast<u8>(~(UINT32_C(0b11) << (i * 2)));
          }
        }
      }
      const u8 unsigned_signs = xenos::SwizzleSigns(fetch) ^ binding.swizzled_signs;
      u32 unsigned_mask = 0;
      for (u32 i = 0; i < 4; ++i) {
        unsigned_mask |= u32((unsigned_signs >> (i * 2)) & 0b11 ? 1 : 0) << i;
      }
      binding.conversion_bits =
          GetTextureConversionBits(fetch, xenos::SwizzleSigns(fetch), unsigned_mask);

      bool key_changed = binding.key != old_key;
      bool any_sign_was_not_signed = xenos::HasNonSignedComponent(old_swizzled_signs);
      bool any_sign_was_signed = xenos::HasSignedComponent(old_swizzled_signs);
      bool any_sign_is_not_signed = xenos::HasNonSignedComponent(binding.swizzled_signs);
      bool any_sign_is_signed = xenos::HasSignedComponent(binding.swizzled_signs);
      if (key_changed || binding.conversion_bits != old_conversion_bits ||
          binding.host_swizzle != old_host_swizzle ||
          any_sign_is_not_signed != any_sign_was_not_signed ||
          any_sign_is_signed != any_sign_was_signed) {
        bindings_changed |= index_bit;
      }
      bool find_textures = key_changed || outdated;
      bool load_unsigned_data = false, load_signed_data = false;
      if (IsSignedVersionSeparateForFormat(binding.key)) {
        // Previous signedness, not binding.texture, is checked so failed loads are not retried.
        if (any_sign_is_not_signed) {
          if (find_textures || !any_sign_was_not_signed) {
            binding.texture = FindOrCreateTexture(binding.key);
            load_unsigned_data = true;
          }
        } else {
          binding.texture = nullptr;
        }
        if (any_sign_is_signed) {
          if (find_textures || !any_sign_was_signed) {
            TextureKey signed_key = binding.key;
            signed_key.linear_components = 0;
            signed_key.format = xenos::GetBaseFormat(signed_key.format);
            signed_key.signed_separate = IsSignedVersionSeparateForFormat(signed_key);
            binding.texture_signed = FindOrCreateTexture(signed_key);
            load_signed_data = true;
          }
        } else {
          binding.texture_signed = nullptr;
        }
      } else {
        if (find_textures) {
          binding.texture = FindOrCreateTexture(binding.key);
          load_unsigned_data = true;
        }
        binding.texture_signed = nullptr;
      }
      if (binding.texture != old_texture || binding.texture_signed != old_texture_signed) {
        bindings_changed |= index_bit;
      }
      if (load_unsigned_data) {
        queue_pending_texture_load(binding.texture);
      }
      if (load_signed_data) {
        queue_pending_texture_load(binding.texture_signed);
      }
    }
  }

  {
    bool batched_shared_memory_request_succeeded = true;
    if (pending_shared_memory_range_count) {
      std::pair<u32, u32>
          pending_shared_memory_range_pairs[std::size(pending_shared_memory_ranges)];
      for (size_t i = 0; i < pending_shared_memory_range_count; ++i) {
        pending_shared_memory_range_pairs[i] = {pending_shared_memory_ranges[i].start,
                                                pending_shared_memory_ranges[i].length};
      }
      batched_shared_memory_request_succeeded = GetSharedMemory().RequestRanges(
          pending_shared_memory_range_pairs, pending_shared_memory_range_count);
    }

    if (batched_shared_memory_request_succeeded) {
      for (size_t i = 0; i < pending_texture_load_count; ++i) {
        CommitPreparedTextureLoad(pending_texture_loads[i]);
      }
    } else {
      for (size_t i = 0; i < pending_texture_load_count; ++i) {
        if (pending_texture_loads[i].texture != nullptr) {
          LoadTextureData(*pending_texture_loads[i].texture);
        }
      }
    }
  }
  if (bindings_changed) {
    UpdateHostTextureBindings(bindings_changed);
  }
}

void TextureCache::WriteDimensionMismatches(u32 mismatched_texture_mask,
                                            const std::array<u32, 4>& masks_by_dimension) {
  static constexpr const char* kDimensionNames[] = {"1D", "2D", "3D or stacked", "cube"};
  u32 index;
  while (rex::bit_scan_forward(mismatched_texture_mask, &index)) {
    const u32 index_bit = UINT32_C(1) << index;
    mismatched_texture_mask &= ~index_bit;
    const u32 constant_dimension =
        std::to_underlying(GetFetchOpDimension(GetRegisterFile().GetTextureFetch(index)));
    for (u32 i = 0; i < masks_by_dimension.size(); ++i) {
      if (i == constant_dimension || !(masks_by_dimension[i] & index_bit)) {
        continue;
      }
      REXGPU_WARN_ONCE(dimension_mismatch_once_, i * 4 + constant_dimension,
                       "TextureCache: a draw binds a {} texture (fetch constant {}) to a {} fetch "
                       "instruction, and the console takes the dimension of the fetch constant",
                       kDimensionNames[constant_dimension], index, kDimensionNames[i]);
    }
  }
}

const char* TextureCache::TextureKey::GetLogDimensionName(xenos::DataDimension dimension) {
  switch (dimension) {
    case xenos::DataDimension::k1D:
      return "1D";
    case xenos::DataDimension::k2DOrStacked:
      return "2D";
    case xenos::DataDimension::k3D:
      return "3D";
    case xenos::DataDimension::kCube:
      return "cube";
    default:
      REX_UNHANDLED_CASE(dimension);
      return "unknown";
  }
}

void TextureCache::TextureKey::LogAction(const char* action) const {
  REXGPU_TRACE(
      "{} {} {}{}x{}x{} {} {} texture with {} {}packed mip level{}, "
      "base at 0x{:08X} (pitch {}), mips at 0x{:08X}",
      action, tiled ? "tiled" : "linear", scaled_resolve ? "scaled " : "", GetWidth(), GetHeight(),
      GetDepthOrArraySize(), GetLogDimensionName(), xenos::FormatInfo::Get(format)->name,
      mip_max_level + 1, packed_mips ? "" : "un", mip_max_level != 0 ? "s" : "", base_page << 12,
      pitch << 5, mip_page << 12);
}

void TextureCache::Texture::LogAction(const char* action) const {
  REXGPU_TRACE(
      "{} {} {}{}x{}x{} {} {} texture with {} {}packed mip level{}, "
      "base at 0x{:08X} (pitch {}, size 0x{:08X}), mips at 0x{:08X} (size "
      "0x{:08X})",
      action, key_.tiled ? "tiled" : "linear", key_.scaled_resolve ? "scaled " : "",
      key_.GetWidth(), key_.GetHeight(), key_.GetDepthOrArraySize(), key_.GetLogDimensionName(),
      xenos::FormatInfo::Get(key_.format)->name, key_.mip_max_level + 1,
      key_.packed_mips ? "" : "un", key_.mip_max_level != 0 ? "s" : "", key_.base_page << 12,
      key_.pitch << 5, GetGuestBaseSize(), key_.mip_page << 12, GetGuestMipsSize());
}

TextureCache::Texture::Texture(TextureCache& texture_cache, const TextureKey& key, bool track_usage)
    : texture_cache_(texture_cache),
      key_(key),
      uid_(++texture_cache.texture_uid_last_),
      guest_layout_(key.GetGuestLayout()),
      last_usage_submission_index_(texture_cache.current_submission_index_),
      last_usage_time_(texture_cache.current_submission_time_),
      used_previous_(track_usage ? texture_cache.texture_used_last_ : nullptr),
      used_next_(nullptr),
      in_usage_list_(track_usage) {
  if (track_usage) {
    if (texture_cache.texture_used_last_) {
      texture_cache.texture_used_last_->used_next_ = this;
    } else {
      texture_cache.texture_used_first_ = this;
    }
    texture_cache.texture_used_last_ = this;
  }

  base_outdated_ = GetGuestLayout().base.level_data_extent_bytes != 0;
  mips_outdated_ = GetGuestLayout().mips_total_extent_bytes != 0;
  outdated_mask_.store(
      (base_outdated_ ? kOutdatedBitBase : 0) | (mips_outdated_ ? kOutdatedBitMips : 0),
      std::memory_order_relaxed);
}

TextureCache::Texture::~Texture() {
  {
    // The handles are read and unlinked under the watch lock.
    SharedMemory& shared_memory = GetTextureCache().GetSharedMemory();
    auto lock = shared_memory.AcquireLock();
    if (mips_watch_handle_) {
      shared_memory.UnwatchMemoryRange(lock, mips_watch_handle_);
    }
    if (base_watch_handle_) {
      shared_memory.UnwatchMemoryRange(lock, base_watch_handle_);
    }
  }

  if (in_usage_list_) {
    if (used_previous_) {
      used_previous_->used_next_ = used_next_;
    } else {
      texture_cache_.texture_used_first_ = used_next_;
    }
    if (used_next_) {
      used_next_->used_previous_ = used_previous_;
    } else {
      texture_cache_.texture_used_last_ = used_previous_;
    }
  }

  texture_cache_.UpdateTexturesTotalHostMemoryUsage(0, host_memory_usage_);
}

void TextureCache::Texture::UpdateAndWatch(const ScopeGuard& watch_lock) {
  SharedMemory& shared_memory = GetTextureCache().GetSharedMemory();
  if (base_outdated_) {
    REX_ASSERT(GetGuestBaseSize() != 0);
    if (shared_memory.IsRangeValid(watch_lock, GetKey().base_page << 12, GetGuestBaseSize())) {
      base_outdated_ = false;
      base_watch_handle_ =
          shared_memory.WatchMemoryRange(watch_lock, GetKey().base_page << 12, GetGuestBaseSize(),
                                         TextureCache::WatchCallback, this, nullptr, 0);
      outdated_mask_.fetch_and(~kOutdatedBitBase, std::memory_order_release);
    } else {
      GetTextureCache().texture_became_outdated_.store(true, std::memory_order_release);
    }
  }
  if (mips_outdated_) {
    REX_ASSERT(GetGuestMipsSize() != 0);
    if (shared_memory.IsRangeValid(watch_lock, GetKey().mip_page << 12, GetGuestMipsSize())) {
      mips_outdated_ = false;
      mips_watch_handle_ =
          shared_memory.WatchMemoryRange(watch_lock, GetKey().mip_page << 12, GetGuestMipsSize(),
                                         TextureCache::WatchCallback, this, nullptr, 1);
      outdated_mask_.fetch_and(~kOutdatedBitMips, std::memory_order_release);
    } else {
      GetTextureCache().texture_became_outdated_.store(true, std::memory_order_release);
    }
  }
}

void TextureCache::Texture::MarkAsUsed() {
  if (!in_usage_list_) {
    return;
  }
  REX_ASSERT(last_usage_submission_index_ <= texture_cache_.current_submission_index_);
  if (last_usage_submission_index_ >= texture_cache_.current_submission_index_) {
    return;
  }
  last_usage_submission_index_ = texture_cache_.current_submission_index_;
  last_usage_time_ = texture_cache_.current_submission_time_;
  if (used_next_ == nullptr) {
    return;
  }
  if (used_previous_ != nullptr) {
    used_previous_->used_next_ = used_next_;
  } else {
    texture_cache_.texture_used_first_ = used_next_;
  }
  used_next_->used_previous_ = used_previous_;
  used_previous_ = texture_cache_.texture_used_last_;
  used_next_ = nullptr;
  texture_cache_.texture_used_last_->used_next_ = this;
  texture_cache_.texture_used_last_ = this;
}

void TextureCache::Texture::WatchCallback(bool is_mip) {
  if (is_mip) {
    REX_ASSERT(GetGuestMipsSize() != 0);
    mips_outdated_ = true;
    mips_watch_handle_ = nullptr;
    outdated_mask_.fetch_or(kOutdatedBitMips, std::memory_order_release);
  } else {
    REX_ASSERT(GetGuestBaseSize() != 0);
    base_outdated_ = true;
    base_watch_handle_ = nullptr;
    outdated_mask_.fetch_or(kOutdatedBitBase, std::memory_order_release);
  }
}

void TextureCache::WatchCallback(void* context, [[maybe_unused]] void* data, u64 argument,
                                 [[maybe_unused]] bool invalidated_by_gpu) {
  Texture& texture = *static_cast<Texture*>(context);
  texture.WatchCallback(argument != 0);
  texture.GetTextureCache().texture_became_outdated_.store(true, std::memory_order_release);
}

void TextureCache::DestroyAllTextures(bool from_destructor) {
  ResetTextureBindings(from_destructor);
  textures_.clear();
  REX_PROFILE_PLOT("gpu/texture_cache/textures", 0);
}

TextureCache::Texture* TextureCache::FindOrCreateTexture(TextureKey key) {
  if (IsDrawResolutionScaled() && key.tiled && IsScaledResolveSupportedForFormat(key)) {
    xenos::GuestTextureLayout scaled_resolve_guest_layout = key.GetGuestLayout();
    if ((scaled_resolve_guest_layout.base.level_data_extent_bytes &&
         IsRangeScaledResolved(key.base_page << 12,
                               scaled_resolve_guest_layout.base.level_data_extent_bytes)) ||
        (scaled_resolve_guest_layout.mips_total_extent_bytes &&
         IsRangeScaledResolved(key.mip_page << 12,
                               scaled_resolve_guest_layout.mips_total_extent_bytes))) {
      key.scaled_resolve = 1;
    }
  }

  auto get_host_extent = [this, &key](u32& host_width_out, u32& host_height_out,
                                      u32& host_depth_or_array_size_out) {
    TextureHostExtent host_extent = GetHostExtent(key);
    host_width_out = host_extent.width;
    host_height_out = host_extent.height;
    host_depth_or_array_size_out = host_extent.depth_or_array_size;
  };
  auto try_drop_top_level = [&key]() {
    if (!key.mip_page || !key.mip_max_level) {
      return false;
    }
    u32 old_width = key.GetWidth();
    u32 old_height = key.GetHeight();
    u32 old_depth_or_array_size = key.GetDepthOrArraySize();
    u32 new_width = std::max(old_width >> 1, UINT32_C(1));
    u32 new_height = std::max(old_height >> 1, UINT32_C(1));
    u32 new_depth_or_array_size = key.dimension == xenos::DataDimension::k3D
                                      ? std::max(old_depth_or_array_size >> 1, UINT32_C(1))
                                      : old_depth_or_array_size;
    if (new_width == old_width && new_height == old_height &&
        new_depth_or_array_size == old_depth_or_array_size) {
      return false;
    }
    const xenos::FormatInfo* format_info = xenos::FormatInfo::Get(key.format);
    u32 rebased_pitch_texels = std::max(rex::next_pow2(old_width) >> 1, UINT32_C(1));
    rebased_pitch_texels = rex::RoundUpPow2(rebased_pitch_texels, format_info->block_width);
    rebased_pitch_texels = rex::RoundUpPow2(rebased_pitch_texels, xenos::kTextureTileWidthHeight);
    if (!key.tiled) {
      u32 rebased_pitch_blocks = rebased_pitch_texels / format_info->block_width;
      u32 rebased_row_pitch_bytes = rebased_pitch_blocks * format_info->GetBytesPerBlock();
      rebased_row_pitch_bytes =
          rex::RoundUpPow2(rebased_row_pitch_bytes, xenos::kTextureLinearRowAlignmentBytes);
      rebased_pitch_blocks = rebased_row_pitch_bytes / format_info->GetBytesPerBlock();
      rebased_pitch_texels = rebased_pitch_blocks * format_info->block_width;
    }
    u32 rebased_pitch = std::max(rebased_pitch_texels >> 5, UINT32_C(1));
    if (rebased_pitch > ((UINT32_C(1) << 9) - 1)) {
      return false;
    }
    key.width_minus_1 = new_width - 1;
    key.height_minus_1 = new_height - 1;
    key.depth_or_array_size_minus_1 = new_depth_or_array_size - 1;
    key.base_page = key.mip_page;
    key.mip_page = 0;
    key.pitch = rebased_pitch;
    key.mip_max_level = 0;
    key.packed_mips = 0;
    return true;
  };
  u32 host_width, host_height, host_depth_or_array_size;
  get_host_extent(host_width, host_height, host_depth_or_array_size);
  u32 max_host_width_height = GetMaxHostTextureWidthHeight(key.dimension);
  u32 max_host_depth_or_array_size = GetMaxHostTextureDepthOrArraySize(key.dimension);
  while (true) {
    bool width_height_too_large =
        host_width > max_host_width_height || host_height > max_host_width_height;
    bool depth_or_array_too_large = host_depth_or_array_size > max_host_depth_or_array_size;
    if (!width_height_too_large && !depth_or_array_too_large) {
      break;
    }
    bool size_adjusted = false;
    if (key.scaled_resolve) {
      key.scaled_resolve = 0;
      size_adjusted = true;
    } else if ((width_height_too_large ||
                (depth_or_array_too_large && key.dimension == xenos::DataDimension::k3D)) &&
               try_drop_top_level()) {
      size_adjusted = true;
    }
    if (!size_adjusted) {
      return nullptr;
    }
    get_host_extent(host_width, host_height, host_depth_or_array_size);
  }

  auto found_texture_it = textures_.find(key);
  if (found_texture_it != textures_.end()) {
    return found_texture_it->second.get();
  }

  Texture* texture;
  {
    std::unique_ptr<Texture> new_texture = CreateTexture(key);
    if (!new_texture) {
      key.LogAction("Failed to create");
      return nullptr;
    }
    REX_ASSERT(new_texture->GetKey() == key);
    texture = textures_.emplace(key, std::move(new_texture)).first->second.get();
  }
  REX_PROFILE_PLOT("gpu/texture_cache/textures", textures_.size());
  texture->LogAction("Created");
  return texture;
}

bool TextureCache::LoadTextureData(Texture& texture) {
  PendingTextureLoad pending_load{};
  PendingSharedMemoryRange pending_ranges[2] = {};
  size_t pending_range_count = 0;
  if (!PrepareTextureLoad(texture, pending_load, pending_ranges, pending_range_count)) {
    return true;
  }

  std::pair<u32, u32> pending_range_pairs[2];
  for (size_t i = 0; i < pending_range_count; ++i) {
    pending_range_pairs[i] = std::make_pair(pending_ranges[i].start, pending_ranges[i].length);
  }
  if (!GetSharedMemory().RequestRanges(pending_range_pairs, pending_range_count)) {
    return false;
  }

  return CommitPreparedTextureLoad(pending_load);
}

TextureCache::LoadShaderIndex TextureCache::GetLinearLoadShader(xenos::TextureFormat format) {
  switch (format) {
    case xenos::TextureFormat::k_8:
    case xenos::TextureFormat::k_8_INTERLACED:
      return kLoadShaderIndexR8Gamma;
    case xenos::TextureFormat::k_8_8:
      return kLoadShaderIndexRG8Gamma;
    case xenos::TextureFormat::k_8_8_8_8:
      return kLoadShaderIndexRGBA8Gamma;
    case xenos::TextureFormat::k_8_8_8_8_AS_16_16_16_16:
      return kLoadShaderIndexRGBA8AsRGBA16;
    case xenos::TextureFormat::k_1_5_5_5:
      return kLoadShaderIndexR5G5B5A1ToRGBA8;
    case xenos::TextureFormat::k_5_6_5:
      return kLoadShaderIndexR5G6B5ToRGBA8;
    case xenos::TextureFormat::k_6_5_5:
      return kLoadShaderIndexR5G5B6ToRGBA8;
    case xenos::TextureFormat::k_4_4_4_4:
      return kLoadShaderIndexRGBA4ToRGBA8;
    case xenos::TextureFormat::k_2_10_10_10:
      return kLoadShaderIndexRGB10A2Gamma;
    case xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16:
      return kLoadShaderIndexRGB10A2AsRGBA16;
    case xenos::TextureFormat::k_10_11_11:
      return kLoadShaderIndexR11G11B10ToRGBA16;
    case xenos::TextureFormat::k_10_11_11_AS_16_16_16_16:
      return kLoadShaderIndexR11G11B10AsRGBA16;
    case xenos::TextureFormat::k_11_11_10:
      return kLoadShaderIndexR10G11B11ToRGBA16;
    case xenos::TextureFormat::k_11_11_10_AS_16_16_16_16:
      return kLoadShaderIndexR10G11B11AsRGBA16;
    case xenos::TextureFormat::k_16:
    case xenos::TextureFormat::k_16_INTERLACED:
      return kLoadShaderIndexR16Gamma;
    case xenos::TextureFormat::k_16_16:
      return kLoadShaderIndexRG16Gamma;
    case xenos::TextureFormat::k_16_16_16_16:
      return kLoadShaderIndexRGBA16Gamma;
    case xenos::TextureFormat::k_16_MPEG:
    case xenos::TextureFormat::k_16_MPEG_INTERLACED:
      return kLoadShaderIndexR16Mpeg;
    case xenos::TextureFormat::k_16_16_MPEG:
    case xenos::TextureFormat::k_16_16_MPEG_INTERLACED:
      return kLoadShaderIndexRG16Mpeg;
    case xenos::TextureFormat::k_16_FLOAT:
      return kLoadShaderIndexR16Float;
    case xenos::TextureFormat::k_16_16_FLOAT:
      return kLoadShaderIndexRG16Float;
    case xenos::TextureFormat::k_16_16_16_16_FLOAT:
      return kLoadShaderIndexRGBA16Float;
    case xenos::TextureFormat::k_24_8:
      return kLoadShaderIndexDepthUnorm;
    case xenos::TextureFormat::k_32:
      return kLoadShaderIndexR32UNormToFloat;
    case xenos::TextureFormat::k_32_32:
      return kLoadShaderIndexRG32UNormToFloat;
    case xenos::TextureFormat::k_32_32_32_32:
      return kLoadShaderIndexRGBA32UNormToFloat;
    case xenos::TextureFormat::k_32_FLOAT:
      return kLoadShaderIndexR32FloatGamma;
    case xenos::TextureFormat::k_32_32_FLOAT:
      return kLoadShaderIndexRG32FloatGamma;
    case xenos::TextureFormat::k_32_32_32_32_FLOAT:
      return kLoadShaderIndexRGBA32FloatGamma;
    case xenos::TextureFormat::k_32_32_32_FLOAT:
      return kLoadShaderIndexRGB32FloatToRGBA32Float;
    case xenos::TextureFormat::k_DXT1:
      return kLoadShaderIndexDXT1ToRGBA8;
    case xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return kLoadShaderIndexDXT1AsRGBA16;
    case xenos::TextureFormat::k_DXT2_3:
      return kLoadShaderIndexDXT3ToRGBA8;
    case xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return kLoadShaderIndexDXT3AsRGBA16;
    case xenos::TextureFormat::k_DXT4_5:
      return kLoadShaderIndexDXT5ToRGBA8;
    case xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return kLoadShaderIndexDXT5AsRGBA16;
    case xenos::TextureFormat::k_DXT3A:
      return kLoadShaderIndexDXT3AToR8;
    case xenos::TextureFormat::k_DXT5A:
      return kLoadShaderIndexDXT5AToR8;
    case xenos::TextureFormat::k_DXN:
      return kLoadShaderIndexDXNToRG8;
    case xenos::TextureFormat::k_CTX1:
      return kLoadShaderIndexCTX1ToRG8;
    default:
      return kLoadShaderIndexUnknown;
  }
}

TextureCache::LoadConvertGroup TextureCache::GetLoadConvertGroup(
    LoadShaderIndex load_shader_index) {
  REX_ASSERT(IsConvertLoadShader(load_shader_index));
  switch (static_cast<LoadConvertKind>(GetLoadShaderInfo(load_shader_index).conversion & 31)) {
    case LoadConvertKind::k8:
    case LoadConvertKind::k_2_10_10_10:
      return LoadConvertGroup::kBytes;
    case LoadConvertKind::k16:
    case LoadConvertKind::k_16_16_16_16:
      return LoadConvertGroup::kWords;
    case LoadConvertKind::k16Float:
      return LoadConvertGroup::kFloat;
    case LoadConvertKind::k16Mpeg:
    case LoadConvertKind::k16Expand:
      return LoadConvertGroup::kMPEGExpand;
    case LoadConvertKind::k_1_5_5_5To8:
    case LoadConvertKind::k_5_6_5To8:
    case LoadConvertKind::k_6_5_5To8:
    case LoadConvertKind::k_4_4_4_4To8:
      return LoadConvertGroup::kTo8;
    default:
      return LoadConvertGroup::kReorder;
  }
}

bool TextureCache::IsGammaConvertedOnLoad(xenos::TextureFormat format, bool point_sampled) const {
  if (GetLinearLoadShader(format) == kLoadShaderIndexUnknown) {
    return false;
  }
  if (IsBlockLoadShader(GetLinearLoadShader(format))) {
    return true;
  }
  // The shader converts a single texel of up to 8 bits per component like the console.
  switch (format) {
    case xenos::TextureFormat::k_8:
    case xenos::TextureFormat::k_8_INTERLACED:
    case xenos::TextureFormat::k_8_8:
    case xenos::TextureFormat::k_8_8_8_8:
      return !point_sampled;
    default:
      return !point_sampled || !IsLinearRGBA8Format(format);
  }
}

void TextureCache::GetTextureKeyFromFetchConstant(const xenos::TextureFetch& fetch,
                                                  TextureKey& key_out, u8* swizzled_signs_out,
                                                  bool base_map_fetched) const {
  key_out.Invalidate();
  if (swizzled_signs_out != nullptr) {
    *swizzled_signs_out =
        static_cast<u8>(xenos::TextureSign::kUnsigned) * static_cast<u8>(0b01010101);
  }

  if (fetch.dimension == xenos::DataDimension::k1D) {
    bool is_invalid_1d = false;
    if (fetch.size_1d.width >= xenos::kTexture2DCubeMaxWidthHeight) {
      REXGPU_WARN_FIRST(8,
                        "1D texture is too wide ({}) and is ignored. Report the title to ReXGlue "
                        "developers",
                        fetch.size_1d.width + 1);
      is_invalid_1d = true;
    }
    if (fetch.tiled) {
      REXGPU_WARN_FIRST(8,
                        "1D texture has tiling enabled in the fetch constant, but this "
                        "appears to be wrong and is ignored. Report the title to ReXGlue "
                        "developers");
      is_invalid_1d = true;
    }
    if (fetch.packed_mips) {
      REXGPU_WARN_FIRST(8,
                        "1D texture has packed mips enabled in the fetch constant, but this "
                        "appears to be wrong and is ignored. Report the title to ReXGlue "
                        "developers");
      is_invalid_1d = true;
    }
    if (fetch.stacked) {
      REXGPU_WARN_FIRST(
          8,
          "1D texture has stacked enabled in the fetch constant ({:08X} {:08X} {:08X} {:08X} "
          "{:08X} {:08X}) and is ignored.",
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5);
      is_invalid_1d = true;
    }
    if (is_invalid_1d) {
      return;
    }
  } else if (fetch.dimension == xenos::DataDimension::k3D) {
    if (fetch.stacked) {
      REXGPU_WARN_FIRST(
          8,
          "3D texture has stacked enabled in the fetch constant ({:08X} {:08X} {:08X} {:08X} "
          "{:08X} {:08X}) and is ignored.",
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5);
      return;
    }
  } else if (fetch.dimension == xenos::DataDimension::kCube) {
    if (fetch.stacked || fetch.size_2d.stack_depth != 5) {
      REXGPU_WARN_FIRST(
          8,
          "Cube texture has invalid stacked/depth ({}/{}) in the fetch constant ({:08X} {:08X} "
          "{:08X} {:08X} {:08X} {:08X}) and is ignored.",
          static_cast<u32>(fetch.stacked), static_cast<u32>(fetch.size_2d.stack_depth),
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5);
      return;
    }
  }

  u32 width_minus_1, height_minus_1, depth_or_array_size_minus_1;
  u32 base_page, mip_page, mip_max_level;
  xenos::GetSubresourcesFromFetchConstant(fetch, &width_minus_1, &height_minus_1,
                                          &depth_or_array_size_minus_1, &base_page, &mip_page,
                                          nullptr, &mip_max_level, base_map_fetched);
  if (base_page == 0 && mip_page == 0) {
    return;
  }

  xenos::TextureFormat format = GetBaseFormat(fetch.format);
  const xenos::FormatInfo& format_info = *xenos::FormatInfo::Get(format);
  const u32 bytes_per_block = format_info.GetBytesPerBlock();

  // In 64 bits, as the 32 bit strides of the layout overflow for corrupt sizes.
  const u64 min_x_blocks =
      (static_cast<u64>(width_minus_1) + format_info.block_width) / format_info.block_width;
  const u64 min_y_blocks = fetch.dimension == xenos::DataDimension::k1D
                               ? 1
                               : (static_cast<u64>(height_minus_1) + format_info.block_height) /
                                     format_info.block_height;
  const u64 layers = static_cast<u64>(depth_or_array_size_minus_1) + 1;
  if (base_page != 0) {
    const u64 min_base_bytes = min_x_blocks * min_y_blocks * layers * bytes_per_block;
    if (min_base_bytes > SharedMemory::kBufferSize) {
      REXGPU_WARN_FIRST(
          8,
          "Texture fetch constant ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}) base footprint "
          "({} bytes) exceeds physical memory and is ignored.",
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5,
          min_base_bytes);
      return;
    }
  }
  if (mip_page != 0 && mip_max_level != 0) {
    const u64 mip1_w = std::max<u64>((static_cast<u64>(width_minus_1) + 1) >> 1, 1);
    const u64 mip1_h = fetch.dimension == xenos::DataDimension::k1D
                           ? 1
                           : std::max<u64>((static_cast<u64>(height_minus_1) + 1) >> 1, 1);
    const u64 mip1_d =
        fetch.dimension == xenos::DataDimension::k3D ? std::max<u64>(layers >> 1, 1) : layers;
    const u64 min_mip1_bytes =
        ((mip1_w + format_info.block_width - 1) / format_info.block_width) *
        ((mip1_h + format_info.block_height - 1) / format_info.block_height) * mip1_d *
        bytes_per_block;
    if (min_mip1_bytes > SharedMemory::kBufferSize) {
      REXGPU_WARN_FIRST(
          8,
          "Texture fetch constant ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}) mip footprint "
          "({} bytes) exceeds physical memory and is ignored.",
          fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5,
          min_mip1_bytes);
      return;
    }
  }

  key_out.base_page = base_page;
  key_out.mip_page = mip_page;
  key_out.dimension = fetch.dimension;
  key_out.width_minus_1 = width_minus_1;
  key_out.height_minus_1 = height_minus_1;
  key_out.depth_or_array_size_minus_1 = depth_or_array_size_minus_1;
  key_out.stacked = fetch.dimension == xenos::DataDimension::k2DOrStacked && fetch.stacked;
  key_out.pitch = fetch.pitch;
  key_out.mip_max_level = mip_max_level;
  key_out.tiled = fetch.tiled;
  key_out.packed_mips = fetch.packed_mips;
  key_out.format = format;
  key_out.endianness = fetch.endianness;

  key_out.is_valid = 1;

  if (swizzled_signs_out != nullptr) {
    *swizzled_signs_out = xenos::SwizzleSigns(fetch);
    if (IsGammaConvertedOnLoad(fetch.format, IsTextureFetchPointSampled(fetch))) {
      const xenos::TextureSign signs[] = {
          xenos::GetComponentSign(fetch, 0), xenos::GetComponentSign(fetch, 1),
          xenos::GetComponentSign(fetch, 2), xenos::GetComponentSign(fetch, 3)};
      for (u32 i = 0; i < 4; ++i) {
        if (signs[i] == xenos::TextureSign::kGamma) {
          key_out.linear_components |= UINT32_C(1) << GetStoredTextureComponent(fetch.format, i);
        }
      }
      // What is also read as not gamma stays as it is. Signed components have their own texture.
      for (u32 i = 0; i < 4; ++i) {
        const u32 component = (fetch.swizzle >> (i * 3)) & 0b111;
        if (component < 4 && signs[component] != xenos::TextureSign::kGamma &&
            signs[component] != xenos::TextureSign::kSigned) {
          key_out.linear_components &=
              ~(UINT32_C(1) << GetStoredTextureComponent(fetch.format, component));
        }
      }
      for (u32 i = 0; i < 4; ++i) {
        // The shader takes the linear components as unsigned.
        const u32 component = (fetch.swizzle >> (i * 3)) & 0b111;
        if (component < 4 && signs[component] == xenos::TextureSign::kGamma &&
            (key_out.linear_components >> GetStoredTextureComponent(fetch.format, component)) & 1) {
          *swizzled_signs_out &= static_cast<u8>(~(UINT32_C(0b11) << (i * 2)));
        }
      }
      if (key_out.linear_components && xenos::IsExpandedTo16Format(fetch.format)) {
        // These formats are only to keep more bits of linear components.
        key_out.format = fetch.format;
      }
    }
  }
}

u32 TextureCache::GetSamplerBorderValues(const xenos::TextureFetch& fetch,
                                         bool forced_filtering) const {
  // All unsigned components of a fixed-point format have the unsigned fractions.
  if (!GetTextureBorderFloatBits(fetch.format) && fetch.sign_x == xenos::TextureSign::kUnsigned &&
      fetch.sign_y == xenos::TextureSign::kUnsigned &&
      fetch.sign_z == xenos::TextureSign::kUnsigned &&
      fetch.sign_w == xenos::TextureSign::kUnsigned) {
    return 0;
  }
  TextureKey key;
  u8 swizzled_signs;
  GetTextureKeyFromFetchConstant(fetch, key, &swizzled_signs);
  if (!key.is_valid) {
    return 0;
  }
  const u32 twos_complement_components = key.linear_components || forced_filtering
                                             ? 0
                                             : GetTwosComplementComponents(fetch, key.format);
  return GetTextureBorderValues(fetch, swizzled_signs, twos_complement_components);
}

std::array<f32, 4> TextureCache::GetActiveTextureLayerBorderColor(u32 fetch_constant_index) const {
  const xenos::TextureFetch fetch = GetRegisterFile().GetTextureFetch(fetch_constant_index);
  return GetTextureLayerBorderColor(
      fetch, GetSamplerBorderValues(fetch, IsTextureBindingForcedFiltering(fetch_constant_index)));
}

void TextureCache::ResetTextureBindings(bool from_destructor) {
  u32 bindings_reset = 0;
  for (size_t i = 0; i < texture_bindings_.size(); ++i) {
    TextureBinding& binding = texture_bindings_[i];
    if (!binding.key.is_valid) {
      continue;
    }
    binding.Reset();
    bindings_reset |= UINT32_C(1) << i;
  }
  texture_bindings_in_sync_ &= ~bindings_reset;
  if (!from_destructor && bindings_reset) {
    UpdateHostTextureBindings(bindings_reset);
  }
}

void TextureCache::GetActiveTextureBindingKey(u32 fetch_constant_index,
                                              ActiveTextureBindingKey& key_out) const {
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (!binding) {
    key_out.key.Invalidate();
    key_out.host_swizzle = xenos::REXGPU_SWIZZLE_0000;
    key_out.swizzled_signs = kSwizzledSignsUnsigned;
    key_out.texture_uid = 0;
    key_out.texture_signed_uid = 0;
    return;
  }
  key_out.key = binding->key;
  key_out.host_swizzle = binding->host_swizzle;
  key_out.swizzled_signs = binding->swizzled_signs;
  key_out.texture_uid = binding->texture ? binding->texture->GetUid() : 0;
  key_out.texture_signed_uid = binding->texture_signed ? binding->texture_signed->GetUid() : 0;
}

bool TextureCache::IsActiveTextureBindingKeyUpToDate(u32 fetch_constant_index,
                                                     const ActiveTextureBindingKey& key) const {
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (!binding) {
    return !key.key.is_valid;
  }
  return key.key == binding->key && key.host_swizzle == binding->host_swizzle &&
         key.swizzled_signs == binding->swizzled_signs &&
         key.texture_uid == (binding->texture ? binding->texture->GetUid() : 0) &&
         key.texture_signed_uid ==
             (binding->texture_signed ? binding->texture_signed->GetUid() : 0);
}

bool TextureCache::IsTextureBindingOutdated(const TextureBinding& binding) const {
  if (!binding.key.is_valid) {
    return false;
  }
  bool needs_texture = true;
  bool needs_texture_signed = false;
  if (IsSignedVersionSeparateForFormat(binding.key)) {
    needs_texture = xenos::HasNonSignedComponent(binding.swizzled_signs);
    needs_texture_signed = xenos::HasSignedComponent(binding.swizzled_signs);
  }
  auto is_outdated = [](const Texture* texture) {
    return texture == nullptr || texture->GetOutdatedMask() != 0;
  };
  return (needs_texture && is_outdated(binding.texture)) ||
         (needs_texture_signed && is_outdated(binding.texture_signed));
}

void TextureCache::UpdateTexturesTotalHostMemoryUsage(u64 add, u64 subtract) {
  textures_total_host_memory_usage_ = textures_total_host_memory_usage_ - subtract + add;
  REX_PROFILE_PLOT(
      "gpu/texture_cache/total_host_memory_usage_mb",
      static_cast<u32>((textures_total_host_memory_usage_ + ((UINT32_C(1) << 20) - 1)) >> 20));
}

bool TextureCache::IsRangeScaledResolved(u32 start_unscaled, u32 length_unscaled) {
  if (!IsDrawResolutionScaled()) {
    return false;
  }

  start_unscaled = std::min(start_unscaled, SharedMemory::kBufferSize);
  length_unscaled = std::min(length_unscaled, SharedMemory::kBufferSize - start_unscaled);
  if (!length_unscaled) {
    return false;
  }

  u32 page_first = start_unscaled >> 12;
  u32 page_last = (start_unscaled + length_unscaled - 1) >> 12;
  u32 block_first = page_first >> 5;
  u32 block_last = page_last >> 5;
  u32 l2_block_first = block_first >> 6;
  u32 l2_block_last = block_last >> 6;
  auto watch_lock = GetSharedMemory().AcquireLock();
  for (u32 i = l2_block_first; i <= l2_block_last; ++i) {
    u64 l2_block = scaled_resolve_pages_l2_[i];
    if (i == l2_block_first) {
      l2_block &= ~((UINT64_C(1) << (block_first & 63)) - 1);
    }
    if (i == l2_block_last && (block_last & 63) != 63) {
      l2_block &= (UINT64_C(1) << ((block_last & 63) + 1)) - 1;
    }
    u32 block_relative_index;
    while (rex::bit_scan_forward(l2_block, &block_relative_index)) {
      l2_block &= ~(UINT64_C(1) << block_relative_index);
      u32 block_index = (i << 6) + block_relative_index;
      u32 check_bits = UINT32_MAX;
      if (block_index == block_first) {
        check_bits &= ~((UINT32_C(1) << (page_first & 31)) - 1);
      }
      if (block_index == block_last && (page_last & 31) != 31) {
        check_bits &= (UINT32_C(1) << ((page_last & 31) + 1)) - 1;
      }
      if (scaled_resolve_pages_[block_index] & check_bits) {
        return true;
      }
    }
  }
  return false;
}

void TextureCache::ScaledResolveGlobalWatchCallbackThunk(void* context, u32 address_first,
                                                         u32 address_last,
                                                         bool invalidated_by_gpu) {
  TextureCache* texture_cache = reinterpret_cast<TextureCache*>(context);
  texture_cache->ScaledResolveGlobalWatchCallback(address_first, address_last, invalidated_by_gpu);
}

void TextureCache::ScaledResolveGlobalWatchCallback(u32 address_first, u32 address_last,
                                                    bool invalidated_by_gpu) {
  REX_ASSERT(IsDrawResolutionScaled());
  if (invalidated_by_gpu) {
    // Resolves set these bits themselves, so invalidations by the GPU are ignored.
    return;
  }
  u32 resolve_page_first = address_first >> 12;
  u32 resolve_page_last = address_last >> 12;
  u32 resolve_block_first = resolve_page_first >> 5;
  u32 resolve_block_last = resolve_page_last >> 5;
  u32 resolve_l2_block_first = resolve_block_first >> 6;
  u32 resolve_l2_block_last = resolve_block_last >> 6;
  for (u32 i = resolve_l2_block_first; i <= resolve_l2_block_last; ++i) {
    u64 resolve_l2_block = scaled_resolve_pages_l2_[i];
    if (settings_.pre_mask_resolve_l2_block.Get()) {
      if (i == resolve_l2_block_first) {
        resolve_l2_block &= ~((UINT64_C(1) << (resolve_block_first & 63)) - 1);
      }
      if (i == resolve_l2_block_last && (resolve_block_last & 63) != 63) {
        resolve_l2_block &= (UINT64_C(1) << ((resolve_block_last & 63) + 1)) - 1;
      }
    }
    u32 resolve_block_relative_index;
    while (rex::bit_scan_forward(resolve_l2_block, &resolve_block_relative_index)) {
      resolve_l2_block &= ~(UINT64_C(1) << resolve_block_relative_index);
      u32 resolve_block_index = (i << 6) + resolve_block_relative_index;
      u32 resolve_keep_bits = 0;
      if (resolve_block_index == resolve_block_first) {
        resolve_keep_bits |= (UINT32_C(1) << (resolve_page_first & 31)) - 1;
      }
      if (resolve_block_index == resolve_block_last && (resolve_page_last & 31) != 31) {
        resolve_keep_bits |= ~((UINT32_C(1) << ((resolve_page_last & 31) + 1)) - 1);
      }
      scaled_resolve_pages_[resolve_block_index] &= resolve_keep_bits;
      if (scaled_resolve_pages_[resolve_block_index] == 0) {
        scaled_resolve_pages_l2_[i] &= ~(UINT64_C(1) << resolve_block_relative_index);
      }
    }
  }
}

}  // namespace rex::gpu
