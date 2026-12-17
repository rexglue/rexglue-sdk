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
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>

#include <xxhash.h>

#include <rex/assert.h>
#include <rex/chrono.h>
#include <rex/platform/perf.h>
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/texture/cache.h"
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
    {4, 4, 4, 3},
    {4, 4, 4, 3},
    {4, 4, 4, 3},
    {4, 4, 4, 3},
    {4, 4, 1, 0, GetLoadBitConversion(false), true},
    {4, 4, 1, 0, GetLoadBitConversion(true), true},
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
    scaled_resolve_page_pixel_sizes_log2_ = std::make_unique<u8[]>(SharedMemory::kBufferSize >> 12);
    scaled_resolve_page_sequences_ = std::make_unique<u32[]>(SharedMemory::kBufferSize >> 12);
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
}

void TextureCache::MarkRangeAsResolved(u32 start_unscaled, u32 length_unscaled, u32 pixel_size_log2,
                                       bool resolution_scaled) {
  if (length_unscaled == 0) {
    return;
  }
  start_unscaled &= 0x1FFFFFFF;
  length_unscaled = std::min(length_unscaled, 0x20000000 - start_unscaled);

  if (IsDrawResolutionScaled() && !resolution_scaled) {
    // The data is in shared memory, as after a CPU write.
    u32 page_first = start_unscaled >> 12;
    u32 page_last = (start_unscaled + length_unscaled - 1) >> 12;
    auto watch_lock = GetSharedMemory().AcquireLock();
    UnmarkScaledResolvePages(page_first, page_last);
    // As in ScaledResolveGlobalWatchCallback, shared memory holds all of a mirrored resolve it
    // lands in.
    for (auto it = scaled_resolve_extents_.begin();
         it != scaled_resolve_extents_.end() && it->first <= page_last;) {
      if (it->second < page_first) {
        ++it;
        continue;
      }
      UnmarkScaledResolvePages(it->first, it->second);
      it = scaled_resolve_extents_.erase(it);
    }
    scaled_resolve_dropped_page_first_ = UINT32_MAX;
    scaled_resolve_dropped_page_last_ = 0;
  } else if (IsDrawResolutionScaled()) {
    u32 page_first = start_unscaled >> 12;
    u32 page_last = (start_unscaled + length_unscaled - 1) >> 12;
    u32 block_first = page_first >> 5;
    u32 block_last = page_last >> 5;
    auto watch_lock = GetSharedMemory().AcquireLock();
    std::fill_n(scaled_resolve_page_pixel_sizes_log2_.get() + page_first,
                page_last - page_first + 1, static_cast<u8>(pixel_size_log2));
    std::fill_n(scaled_resolve_page_sequences_.get() + page_first, page_last - page_first + 1,
                ++scaled_resolve_sequence_);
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
    // Shared memory no longer holds an earlier resolve here. A mirrored one is recorded after,
    // and then shared memory holds both, so the dropped extent is kept for it.
    scaled_resolve_dropped_page_first_ = UINT32_MAX;
    scaled_resolve_dropped_page_last_ = 0;
    for (auto it = scaled_resolve_extents_.begin();
         it != scaled_resolve_extents_.end() && it->first <= page_last;) {
      if (it->second >= page_first) {
        scaled_resolve_dropped_page_first_ =
            std::min(scaled_resolve_dropped_page_first_, it->first);
        scaled_resolve_dropped_page_last_ = std::max(scaled_resolve_dropped_page_last_, it->second);
        it = scaled_resolve_extents_.erase(it);
      } else {
        ++it;
      }
    }
  }

  // Toggling a texture between scaled and unscaled relies on this invalidation.
  GetSharedMemory().RangeWrittenByGPU(start_unscaled, length_unscaled);
}

void TextureCache::MarkScaledResolveMirrored(u32 start_unscaled, u32 length_unscaled) {
  if (!IsDrawResolutionScaled() || !length_unscaled) {
    return;
  }
  start_unscaled &= 0x1FFFFFFF;
  length_unscaled = std::min(length_unscaled, 0x20000000 - start_unscaled);
  u32 page_first = start_unscaled >> 12;
  u32 page_last = (start_unscaled + length_unscaled - 1) >> 12;
  auto watch_lock = GetSharedMemory().AcquireLock();
  // A resolve over part of an earlier mirrored one, like the next level of a downsampling chain,
  // leaves shared memory holding both, so a CPU write into either unmarks both.
  if (scaled_resolve_dropped_page_first_ <= page_last &&
      scaled_resolve_dropped_page_last_ >= page_first) {
    page_first = std::min(page_first, scaled_resolve_dropped_page_first_);
    page_last = std::max(page_last, scaled_resolve_dropped_page_last_);
  }
  scaled_resolve_dropped_page_first_ = UINT32_MAX;
  scaled_resolve_dropped_page_last_ = 0;
  // Records left over the extent are merged into it.
  for (auto it = scaled_resolve_extents_.begin();
       it != scaled_resolve_extents_.end() && it->first <= page_last;) {
    if (it->second >= page_first) {
      page_first = std::min(page_first, it->first);
      page_last = std::max(page_last, it->second);
      it = scaled_resolve_extents_.erase(it);
    } else {
      ++it;
    }
  }
  // Past the limit, a CPU write unmarks only the pages it writes, as without records.
  if (scaled_resolve_extents_.size() >= kMaxScaledResolveExtents) {
    scaled_resolve_extents_.clear();
  }
  scaled_resolve_extents_.emplace(page_first, page_last);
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
  bool base_comparable = false;
  bool mips_comparable = false;
  bool compare_texels = IsTexelComparisonEnabled();
  {
    auto watch_lock = GetSharedMemory().AcquireLock();
    if (outdated_mask & Texture::kOutdatedBitBase) {
      base_outdated = texture.IsBaseOutdated(watch_lock);
      base_comparable =
          compare_texels && base_outdated && texture.IsContentComparable(watch_lock, false);
    }
    if (outdated_mask & Texture::kOutdatedBitMips) {
      mips_outdated = texture.IsMipsOutdated(watch_lock);
      mips_comparable =
          compare_texels && mips_outdated && texture.IsContentComparable(watch_lock, true);
    }
  }
  if (!base_outdated && !mips_outdated) {
    return false;
  }

  pending_load_out.texture = &texture;
  pending_load_out.load_base = base_outdated;
  pending_load_out.load_mips = mips_outdated;
  pending_load_out.base_comparable = base_comparable;
  pending_load_out.mips_comparable = mips_comparable;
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
  REX_PROFILE_SCOPE("gpu");
  if (!pending_load.texture || (!pending_load.load_base && !pending_load.load_mips)) {
    return true;
  }

  Texture& texture = *pending_load.texture;
  // Parts whose texels are unchanged are kept.
  bool load_base =
      pending_load.load_base && texture.PrepareContentLoad(false, pending_load.base_comparable);
  bool load_mips =
      pending_load.load_mips && texture.PrepareContentLoad(true, pending_load.mips_comparable);
  if (load_base || load_mips) {
    TextureKey texture_key = texture.GetKey();
    if (texture_key.scaled_resolve) {
      // Padding not yet touched by a resolve counts in the texture size, so it must be resident.
      if (load_base &&
          !CommitScaledResolveMemory(texture_key.base_page << 12, texture.GetGuestBaseSize(), 4)) {
        return false;
      }
      if (load_mips &&
          !CommitScaledResolveMemory(texture_key.mip_page << 12, texture.GetGuestMipsSize(), 4)) {
        return false;
      }
    }

    if (!LoadHostTextureDataFromResidentMemory(texture, load_base, load_mips)) {
      return false;
    }
    REX_PERF_INC("textures_loaded");
    REX_PERF_ADD("texture_load_bytes", i64{load_base ? texture.GetGuestBaseSize() : 0u} +
                                           i64{load_mips ? texture.GetGuestMipsSize() : 0u});
  }

  // Scaled resolves are watched too, to detect CPU reuse of the memory.
  texture.UpdateAndWatch(GetSharedMemory().AcquireLock());
  texture.LogAction(load_base || load_mips ? "Loaded" : "Kept unchanged");

  return true;
}

u32 TextureCache::GetCurrentTextureFetchVariant(const Shader& shader) {
  std::optional<u32> shader_variant;
  for (const Shader::TextureBinding& binding : shader.GetTextureBindings()) {
    if (binding.fetch_instr.opcode != xenos::ucode::FetchOpcode::kTextureFetch) {
      continue;
    }
    const u32 index = static_cast<u32>(binding.fetch_constant);
    u32& variant = texture_fetch_variants_[index];
    if (!(texture_fetch_variants_in_sync_ & (UINT32_C(1) << index))) {
      texture_fetch_variants_in_sync_ |= UINT32_C(1) << index;
      const xenos::TextureFetch fetch = GetRegisterFile().GetTextureFetch(index);
      u8 swizzled_signs = xenos::SwizzleSigns(fetch);
      const u32 conversion_bits = GetTextureConversionBits(fetch, swizzled_signs);
      variant = GetTextureFetchVariant(fetch, swizzled_signs, conversion_bits);
      if (variant & kTextureFetchPlainGammaBit) {
        // Gamma components converted when loading are unsigned in the shader.
        TextureKey key;
        GetTextureKeyFromFetchConstant(fetch, key, &swizzled_signs);
        if (key.is_valid) {
          variant = GetTextureFetchVariant(fetch, swizzled_signs, conversion_bits);
        }
      }
    }
    shader_variant =
        shader_variant ? CombineTextureFetchVariants(*shader_variant, variant) : variant;
  }
  return shader_variant.value_or(0);
}

void TextureCache::RequestTextures(u32 used_texture_mask) {
  const auto& regs = GetRegisterFile();

  if (texture_became_outdated_.exchange(false, std::memory_order_acquire)) {
    REX_PERF_INC("texture_binding_resets");
    texture_bindings_outdated_check_ = UINT32_MAX;
  }
  u32 outdated_check = used_texture_mask & texture_bindings_outdated_check_;
  texture_bindings_outdated_check_ &= ~used_texture_mask;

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
    REX_PROFILE_SCOPE("gpu");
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
      GetTextureKeyFromFetchConstant(fetch, binding.key, &binding.swizzled_signs);
      texture_bindings_in_sync_ |= index_bit;
      if (!binding.key.is_valid) {
        if (old_key.is_valid) {
          bindings_changed |= index_bit;
        }
        binding.Reset();
        continue;
      }
      u32 old_host_swizzle = binding.host_swizzle;
      binding.host_swizzle = GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(binding.key));
      TextureKey signed_swizzle_key = binding.key;
      signed_swizzle_key.linear_components = 0;
      binding.host_swizzle_signed =
          GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(signed_swizzle_key));
      binding.conversion_bits = GetTextureConversionBits(fetch, xenos::SwizzleSigns(fetch));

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
          // Without a separate signed version it may have mips generated in the unsigned view.
          if (binding.texture_signed && !binding.texture_signed->GetKey().signed_separate &&
              binding.texture_signed->MarkSampledSigned()) {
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
        // Mips generated in the unsigned view are wrong for a signed fetch, so they load.
        if (any_sign_is_signed && binding.texture && binding.texture->MarkSampledSigned()) {
          load_unsigned_data = true;
        }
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

  REX_PROFILE_PLOT("gpu/texture_cache/request_textures_pending_load_count",
                   static_cast<u32>(pending_texture_load_count));
  REX_PROFILE_PLOT("gpu/texture_cache/request_textures_pending_range_count",
                   static_cast<u32>(pending_shared_memory_range_count));

  {
    REX_PROFILE_SCOPE("gpu");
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
      UpdateContent(watch_lock, false);
    } else {
      content_[0].is_hash_pending = false;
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
      UpdateContent(watch_lock, true);
    } else {
      content_[1].is_hash_pending = false;
      GetTextureCache().texture_became_outdated_.store(true, std::memory_order_release);
    }
  }
}

void TextureCache::Texture::UpdateContent(const ScopeGuard& watch_lock, bool is_mips) {
  ContentState& content = content_[is_mips];
  content.loaded = true;
  content.gpu_write_count = GetTextureCache().GetSharedMemory().GetGPUWriteCount(watch_lock);
  // A pending hash is of the texels the load read.
  if (content.is_hash_pending) {
    content.hash = content.hash_pending;
    content.is_hash_valid = true;
    content.is_hash_pending = false;
  }
}

bool TextureCache::Texture::IsContentComparable(const ScopeGuard& watch_lock, bool is_mips) const {
  const ContentState& content = content_[is_mips];
  if (key_.scaled_resolve || !content.loaded) {
    return false;
  }
  u32 address = (is_mips ? key_.mip_page : key_.base_page) << 12;
  u32 size = is_mips ? GetGuestMipsSize() : GetGuestBaseSize();
  // Guest memory lacks what the GPU wrote.
  const SharedMemory& shared_memory = GetTextureCache().GetSharedMemory();
  return !shared_memory.IsRangeGPUWritten(watch_lock, address, size) &&
         !shared_memory.WasRangeWrittenByGPUSince(watch_lock, content.gpu_write_count, address,
                                                  size);
}

bool TextureCache::Texture::PrepareContentLoad(bool is_mips, bool comparable) {
  ContentState& content = content_[is_mips];
  content.is_hash_pending = false;
  u32 address = (is_mips ? key_.mip_page : key_.base_page) << 12;
  u32 size = is_mips ? GetGuestMipsSize() : GetGuestBaseSize();
  TextureCache& texture_cache = GetTextureCache();
  // Scaled resolve data is not in guest memory either.
  if (!comparable || texture_cache.IsRangeScaledResolved(address, size)) {
    content.is_hash_valid = false;
    return true;
  }
  if (!content.are_runs_built) {
    GetContentRuns(is_mips, content.runs);
    content.are_runs_built = true;
  }
  SharedMemory& shared_memory = texture_cache.GetSharedMemory();
  const u8* data =
      content.runs.empty() ? nullptr : GetPhysicalForRead(shared_memory.GetMemory(), address, size);
  if (!data) {
    content.is_hash_valid = false;
    return true;
  }
  u64 hash = 0;
  for (const std::pair<u32, u32>& run : content.runs) {
    hash = XXH3_64bits_withSeed(data + run.first, run.second, hash);
  }
  if (content.is_hash_valid && content.hash == hash) {
    return false;
  }
  content.is_hash_valid = false;
  // The load reads the copy made before the hashing, the hashed data while the range stays valid.
  auto watch_lock = shared_memory.AcquireLock();
  if (shared_memory.IsRangeValid(watch_lock, address, size)) {
    content.hash_pending = hash;
    content.is_hash_pending = true;
  }
  return true;
}

void TextureCache::Texture::GetContentRuns(bool is_mips, ContentRuns& runs_out) const {
  runs_out.clear();
  if (key_.tiled && (key_.dimension == xenos::DataDimension::k3D || force_load_3d_tiling_)) {
    return;
  }
  const xenos::FormatInfo* format_info = xenos::FormatInfo::Get(key_.format);
  u32 bytes_per_block = format_info->GetBytesPerBlock();
  if (!rex::is_pow2(bytes_per_block)) {
    return;
  }
  u32 bytes_per_block_log2 = rex::log2_floor(bytes_per_block);
  const xenos::GuestTextureLayout& layout = GetGuestLayout();
  u32 level_first = 0;
  u32 level_last = 0;
  if (is_mips) {
    level_first = std::min(UINT32_C(1), layout.packed_level);
    level_last = std::min(layout.max_level, layout.packed_level);
  }
  u32 size = is_mips ? GetGuestMipsSize() : GetGuestBaseSize();
  auto add_run = [&](u32 offset, u32 length) {
    if (offset < size && length) {
      runs_out.emplace_back(offset, std::min(length, size - offset));
    }
  };
  // Gathering partial tiles block by block can make too many runs to compare.
  constexpr size_t kMaxRuns = size_t(1) << 16;
  for (u32 level = level_first; level <= level_last; ++level) {
    // The extent of a packed level covers the levels in its tail.
    const xenos::GuestTextureLayout::Level& level_layout =
        is_mips ? layout.mips[level] : layout.base;
    u32 width_blocks = level_layout.x_extent_blocks;
    u32 height_blocks = level_layout.y_extent_blocks;
    u32 pitch_blocks = level_layout.row_pitch_bytes >> bytes_per_block_log2;
    u32 layer_offset = is_mips ? layout.mip_offsets_bytes[level] : 0;
    for (u32 layer = 0; layer < layout.array_size; ++layer) {
      if (!key_.tiled) {
        for (u32 z = 0; z < level_layout.z_extent; ++z) {
          for (u32 y = 0; y < height_blocks; ++y) {
            add_run(
                layer_offset + (((y + level_layout.z_layer_stride_block_rows * z) * pitch_blocks)
                                << bytes_per_block_log2),
                width_blocks << bytes_per_block_log2);
          }
          if (runs_out.size() > kMaxRuns) {
            runs_out = ContentRuns();
            return;
          }
        }
      } else {
        u32 pitch_tiles = rex::RoundUpPow2(pitch_blocks, xenos::kTextureTileWidthHeight) >> 5;
        for (u32 tile_y = 0; tile_y < height_blocks; tile_y += 32) {
          for (u32 tile_x = 0; tile_x < width_blocks; tile_x += 32) {
            // A whole 32x32 tile of blocks of 4 bytes or more is contiguous.
            if (bytes_per_block_log2 >= 2 && tile_x + 32 <= width_blocks &&
                tile_y + 32 <= height_blocks) {
              add_run(layer_offset + (((tile_x >> 5) + (tile_y >> 5) * pitch_tiles)
                                      << (bytes_per_block_log2 + 10)),
                      UINT32_C(1024) << bytes_per_block_log2);
              continue;
            }
            u32 tile_right = std::min(tile_x + 32, width_blocks);
            u32 tile_bottom = std::min(tile_y + 32, height_blocks);
            for (u32 y = tile_y; y < tile_bottom; ++y) {
              for (u32 x = tile_x; x < tile_right; ++x) {
                add_run(layer_offset + static_cast<u32>(xenos::GetTiledOffset2D(
                                           static_cast<i32>(x), static_cast<i32>(y), pitch_blocks,
                                           bytes_per_block_log2)),
                        bytes_per_block);
              }
            }
            if (runs_out.size() > kMaxRuns) {
              runs_out = ContentRuns();
              return;
            }
          }
        }
      }
      layer_offset += level_layout.array_layer_stride_bytes;
    }
  }
  std::sort(runs_out.begin(), runs_out.end());
  size_t run_count = 0;
  for (const std::pair<u32, u32>& run : runs_out) {
    if (run_count) {
      std::pair<u32, u32>& run_last = runs_out[run_count - 1];
      if (run_last.first + run_last.second >= run.first) {
        run_last.second = std::max(run_last.second, run.first + run.second - run_last.first);
        continue;
      }
    }
    runs_out[run_count++] = run;
  }
  runs_out.resize(run_count);
  runs_out.shrink_to_fit();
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

bool TextureCache::Texture::MarkSampledSigned() {
  if (sampled_signed_) {
    return false;
  }
  sampled_signed_ = true;
  // Mips generated in the unsigned view are wrong for a signed fetch.
  if (!shared_signed_view_ || !scaled_mips_generated_ || !GetGuestMipsSize()) {
    return false;
  }
  scaled_mips_generated_ = false;
  SharedMemory& shared_memory = GetTextureCache().GetSharedMemory();
  auto watch_lock = shared_memory.AcquireLock();
  if (mips_watch_handle_) {
    shared_memory.UnwatchMemoryRange(watch_lock, mips_watch_handle_);
    mips_watch_handle_ = nullptr;
  }
  mips_outdated_ = true;
  outdated_mask_.fetch_or(kOutdatedBitMips, std::memory_order_release);
  content_[1].is_hash_valid = false;
  return true;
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

const char* TextureCache::GetScaledResolveSkipReason(ScaledResolveSkip skip) {
  switch (skip) {
    case ScaledResolveSkip::kPackedBlock:
      return "its format packs texels in blocks";
    case ScaledResolveSkip::k3D:
      return "it is 3D";
    case ScaledResolveSkip::kStackedTable:
      return "one resolve wrote its first two slices";
    case ScaledResolveSkip::kPixelSize:
      return "the newest resolve under it has pixels of another size";
    default:
      return "it fits";
  }
}

TextureCache::ScaledResolveSkip TextureCache::GetScaledResolveSkip(
    const TextureKey& key, const xenos::GuestTextureLayout& layout) {
  if (!IsLoadingUnfitScaledResolvesAt1x()) {
    return ScaledResolveSkip::kNone;
  }
  const xenos::FormatInfo* format_info = xenos::FormatInfo::Get(key.format);
  if (format_info->type == xenos::FormatType::kCompressed) {
    return ScaledResolveSkip::kPackedBlock;
  }
  if (key.dimension == xenos::DataDimension::k3D) {
    return ScaledResolveSkip::k3D;
  }
  // A table built in slices, like a color grading one.
  if (key.dimension == xenos::DataDimension::k2DOrStacked && key.GetDepthOrArraySize() > 1 &&
      AreScaledResolvePagesFromOneResolve(
          key.base_page << 12, (key.base_page << 12) + layout.base.array_layer_stride_bytes)) {
    return ScaledResolveSkip::kStackedTable;
  }
  // The pixel size of the newest resolve, not of older ones past its end.
  u32 newest_sequence = 0;
  u32 newest_pixel_size_log2 = UINT32_MAX;
  FindNewestScaledResolve(key.base_page << 12, layout.base.level_data_extent_bytes, newest_sequence,
                          newest_pixel_size_log2);
  FindNewestScaledResolve(key.mip_page << 12, layout.mips_total_extent_bytes, newest_sequence,
                          newest_pixel_size_log2);
  if (newest_pixel_size_log2 != UINT32_MAX &&
      (UINT32_C(1) << newest_pixel_size_log2) != format_info->GetBytesPerBlock()) {
    return ScaledResolveSkip::kPixelSize;
  }
  return ScaledResolveSkip::kNone;
}

TextureCache::Texture* TextureCache::FindOrCreateTexture(TextureKey key) {
  REX_PROFILE_SCOPE("gpu");
  ScaledResolveSkip scaled_resolve_skip = ScaledResolveSkip::kNone;
  if (IsDrawResolutionScaled() && key.tiled && IsScaledResolveSupportedForFormat(key)) {
    xenos::GuestTextureLayout scaled_resolve_guest_layout = key.GetGuestLayout();
    if ((scaled_resolve_guest_layout.base.level_data_extent_bytes &&
         IsRangeScaledResolved(key.base_page << 12,
                               scaled_resolve_guest_layout.base.level_data_extent_bytes)) ||
        (scaled_resolve_guest_layout.mips_total_extent_bytes &&
         IsRangeScaledResolved(key.mip_page << 12,
                               scaled_resolve_guest_layout.mips_total_extent_bytes))) {
      if (settings_.draw_resolution_scale_learn_volumes.Get() &&
          (key.dimension == xenos::DataDimension::k3D ||
           (key.dimension == xenos::DataDimension::k2DOrStacked &&
            key.GetDepthOrArraySize() > 1))) {
        ScaledResolveVolume& volume = scaled_resolve_volumes_[key.base_page << 12];
        volume.width = std::max(volume.width, key.GetWidth());
        volume.height = std::max(volume.height, key.GetHeight());
        if (scaled_resolve_volumes_.size() > kMaxScaledResolveVolumes) {
          scaled_resolve_volumes_.clear();
        }
      }
      scaled_resolve_skip = GetScaledResolveSkip(key, scaled_resolve_guest_layout);
      key.scaled_resolve = scaled_resolve_skip == ScaledResolveSkip::kNone;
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
      u32 rebased_pitch_blocks =
          rex::RoundUp(rebased_pitch_texels / format_info->block_width,
                       xenos::GetTextureLinearRowAlignmentBlocks(format_info->GetBytesPerBlock()));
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
  if (scaled_resolve_skip != ScaledResolveSkip::kNone) {
    REXGPU_TRACE("It loads at 1x over scaled resolve data, as {}",
                 GetScaledResolveSkipReason(scaled_resolve_skip));
  }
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
      return kLoadShaderIndex8bpb;
    case xenos::TextureFormat::k_8_8:
      return kLoadShaderIndex16bpb;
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

bool TextureCache::IsGammaConvertedOnLoad(xenos::TextureFormat format, bool point_sampled) const {
  if (GetLinearLoadShader(format) == kLoadShaderIndexUnknown) {
    return false;
  }
  if (IsBlockLoadShader(GetLinearLoadShader(format))) {
    return exact_blocks_ || (block_gamma_before_filter_ && !point_sampled);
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
                                                  TextureKey& key_out,
                                                  u8* swizzled_signs_out) const {
  key_out.Invalidate();
  if (swizzled_signs_out != nullptr) {
    *swizzled_signs_out =
        static_cast<u8>(xenos::TextureSign::kUnsigned) * static_cast<u8>(0b01010101);
  }

  switch (fetch.type) {
    case xenos::FetchConstantType::kTexture:
      break;
    case xenos::FetchConstantType::kInvalidTexture: {
      if (settings_.allow_invalid_fetch_constants.Get()) {
        break;
      }
      REXGPU_WARN_FIRST(8,
                        "Texture fetch constant ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}) "
                        "has \"invalid\" type! This is incorrect behavior, but you can try "
                        "bypassing this by setting "
                        "xenos.allow_invalid_fetch_constants=true.",
                        fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4,
                        fetch.dword_5);
      return;
    }
    default:
      REXGPU_WARN_FIRST(8,
                        "Texture fetch constant ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}) "
                        "is invalid!",
                        fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4,
                        fetch.dword_5);
      return;
  }

  u32 width_minus_1, height_minus_1, depth_or_array_size_minus_1;
  u32 base_page, mip_page, mip_max_level;
  xenos::GetSubresourcesFromFetchConstant(fetch, &width_minus_1, &height_minus_1,
                                          &depth_or_array_size_minus_1, &base_page, &mip_page,
                                          nullptr, &mip_max_level);
  if (base_page == 0 && mip_page == 0) {
    return;
  }
  u32 pitch = fetch.pitch;
  if (fetch.dimension == xenos::DataDimension::k1D) {
    bool is_invalid_1d = false;
    if (width_minus_1 >= xenos::kTexture2DCubeMaxWidthHeight) {
      // Rows of kTexture2DCubeMaxWidthHeight texels hold the base level, without mips.
      if (IsWide1DTextureSupported() && base_page != 0 &&
          xenos::FormatInfo::Get(fetch.format)->block_height == 1) {
        u32 row_count = std::min((width_minus_1 >> xenos::kTexture2DCubeMaxWidthHeightLog2) + 1,
                                 xenos::kTexture1DWideMaxRows);
        width_minus_1 = xenos::kTexture2DCubeMaxWidthHeight - 1;
        height_minus_1 = row_count - 1;
        pitch = xenos::kTexture2DCubeMaxWidthHeight >> 5;
        mip_page = 0;
        mip_max_level = 0;
      } else {
        REXGPU_ERROR(
            "1D texture is too wide ({}) and is ignored. Report the title to ReXGlue "
            "developers",
            width_minus_1 + 1);
        is_invalid_1d = true;
      }
    }
    REX_ASSERT(!fetch.tiled);
    if (fetch.tiled) {
      REXGPU_ERROR(
          "1D texture has tiling enabled in the fetch constant, but this "
          "appears to be wrong and is ignored. Report the title to ReXGlue "
          "developers");
      is_invalid_1d = true;
    }
    REX_ASSERT(!fetch.packed_mips);
    if (fetch.packed_mips) {
      REXGPU_ERROR(
          "1D texture has packed mips enabled in the fetch constant, but this "
          "appears to be wrong and is ignored. Report the title to ReXGlue "
          "developers");
      is_invalid_1d = true;
    }
    if (is_invalid_1d) {
      return;
    }
  }

  xenos::TextureFormat format = GetBaseFormat(fetch.format);

  key_out.base_page = base_page;
  key_out.mip_page = mip_page;
  key_out.dimension = fetch.dimension;
  key_out.width_minus_1 = width_minus_1;
  key_out.height_minus_1 = height_minus_1;
  key_out.depth_or_array_size_minus_1 = depth_or_array_size_minus_1;
  key_out.pitch = pitch;
  key_out.mip_max_level = mip_max_level;
  key_out.tiled = fetch.tiled;
  key_out.packed_mips = fetch.packed_mips;
  key_out.format = format;
  key_out.endianness = fetch.endianness;

  key_out.is_valid = 1;

  if (swizzled_signs_out != nullptr) {
    *swizzled_signs_out = xenos::SwizzleSigns(fetch);
    if (IsGammaConvertedOnLoad(fetch.format, IsTextureFetchPointSampled(fetch))) {
      const xenos::TextureSign signs[] = {fetch.sign_x, fetch.sign_y, fetch.sign_z, fetch.sign_w};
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

const TextureCache::TextureKey* TextureCache::GetActiveScaledResolveTextureKey(
    u32 fetch_constant_index) const {
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (!binding) {
    return nullptr;
  }
  const Texture* texture = binding->texture ? binding->texture : binding->texture_signed;
  if (!texture || !texture->GetKey().scaled_resolve) {
    return nullptr;
  }
  return &texture->GetKey();
}

u32 TextureCache::GetActiveScaledTexturesSized(u32 fetch_constant_mask, u32 width,
                                               u32 height) const {
  u32 textures_sized = 0;
  u32 fetch_constant_index;
  while (rex::bit_scan_forward(fetch_constant_mask, &fetch_constant_index)) {
    fetch_constant_mask &= ~(UINT32_C(1) << fetch_constant_index);
    const TextureKey* key = GetActiveScaledResolveTextureKey(fetch_constant_index);
    if (key && key->dimension == xenos::DataDimension::k2DOrStacked &&
        key->GetDepthOrArraySize() == 1 && key->GetWidth() == width && key->GetHeight() == height) {
      textures_sized |= UINT32_C(1) << fetch_constant_index;
    }
  }
  return textures_sized;
}

bool TextureCache::IsActiveScaledColorTextureLargerThan(u32 fetch_constant_mask, u32 width,
                                                        u32 height) const {
  u32 fetch_constant_index;
  while (rex::bit_scan_forward(fetch_constant_mask, &fetch_constant_index)) {
    fetch_constant_mask &= ~(UINT32_C(1) << fetch_constant_index);
    const TextureKey* key = GetActiveScaledResolveTextureKey(fetch_constant_index);
    // Depth textures do not count.
    if (!key || key->format == xenos::TextureFormat::k_24_8 ||
        key->format == xenos::TextureFormat::k_24_8_FLOAT) {
      continue;
    }
    if (key->GetWidth() * 2 >= width * 3 && key->GetHeight() * 2 >= height * 3) {
      return true;
    }
  }
  return false;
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

template <typename PageFunction>
bool TextureCache::ForEachScaledResolvePage(u32 start_unscaled, u32 length_unscaled,
                                            PageFunction&& page_function) {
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
      u32 block = scaled_resolve_pages_[block_index];
      if (block_index == block_first) {
        block &= ~((UINT32_C(1) << (page_first & 31)) - 1);
      }
      if (block_index == block_last && (page_last & 31) != 31) {
        block &= (UINT32_C(1) << ((page_last & 31) + 1)) - 1;
      }
      u32 page_relative_index;
      while (rex::bit_scan_forward(block, &page_relative_index)) {
        block &= ~(UINT32_C(1) << page_relative_index);
        if (!page_function((block_index << 5) + page_relative_index)) {
          return true;
        }
      }
    }
  }
  return false;
}

bool TextureCache::IsRangeScaledResolved(u32 start_unscaled, u32 length_unscaled) {
  return ForEachScaledResolvePage(start_unscaled, length_unscaled, [](u32) { return false; });
}

void TextureCache::GetScaledResolveRuns(u32 start_unscaled, u32 length_unscaled,
                                        std::vector<ScaledResolveRun>& runs_out) {
  runs_out.clear();
  ForEachScaledResolvePage(start_unscaled, length_unscaled, [&](u32 page) {
    u32 pixel_size_log2 = scaled_resolve_page_pixel_sizes_log2_[page];
    if (!runs_out.empty()) {
      ScaledResolveRun& run = runs_out.back();
      if (run.start_unscaled + run.length_unscaled == page << 12 &&
          run.pixel_size_log2 == pixel_size_log2) {
        run.length_unscaled += 4096;
        return true;
      }
    }
    runs_out.push_back({page << 12, 4096, pixel_size_log2});
    return true;
  });
}

void TextureCache::FindNewestScaledResolve(u32 start_unscaled, u32 length_unscaled, u32& sequence,
                                           u32& pixel_size_log2) {
  ForEachScaledResolvePage(start_unscaled, length_unscaled, [&](u32 page) {
    // Compared as a difference, as the numbers wrap.
    u32 page_sequence = scaled_resolve_page_sequences_[page];
    if (pixel_size_log2 == UINT32_MAX || static_cast<i32>(page_sequence - sequence) > 0) {
      sequence = page_sequence;
      pixel_size_log2 = scaled_resolve_page_pixel_sizes_log2_[page];
    }
    return true;
  });
}

bool TextureCache::AreScaledResolvePagesFromOneResolve(u32 address_a, u32 address_b) {
  if (!IsDrawResolutionScaled() || address_a >= SharedMemory::kBufferSize ||
      address_b >= SharedMemory::kBufferSize) {
    return false;
  }
  u32 page_a = address_a >> 12;
  u32 page_b = address_b >> 12;
  auto watch_lock = GetSharedMemory().AcquireLock();
  return ((scaled_resolve_pages_[page_a >> 5] >> (page_a & 31)) & 1) &&
         ((scaled_resolve_pages_[page_b >> 5] >> (page_b & 31)) & 1) &&
         scaled_resolve_page_sequences_[page_a] == scaled_resolve_page_sequences_[page_b];
}

u32 TextureCache::GetScaledResolveMipGenerationMask(const Texture& texture) {
  const TextureKey& key = texture.GetKey();
  u32 mask = 0;
  // Without a base there is nothing to generate from.
  if (key.scaled_resolve && key.mip_max_level && key.base_page &&
      settings_.resolution_scale_mips.Get() &&
      !(texture.HasSharedSignedView() && texture.IsSampledSigned())) {
    mask = GetScaledMipGenerationMask(
        texture.GetGuestLayout(), key.mip_max_level, key.mip_page << 12,
        [this](u32 start, u32 length) { return IsRangeScaledResolved(start, length); });
  }
  return mask;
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
  u32 page_first = address_first >> 12;
  u32 page_last = address_last >> 12;
  if (!UnmarkScaledResolvePages(page_first, page_last)) {
    return;
  }
  // A texture over the rest of a mirrored resolve the write lands in would still load the scaled
  // data, as a range is scaled if any page is, and miss the write. Shared memory holds it all.
  for (auto it = scaled_resolve_extents_.begin();
       it != scaled_resolve_extents_.end() && it->first <= page_last;) {
    if (it->second < page_first) {
      ++it;
      continue;
    }
    UnmarkScaledResolvePages(it->first, it->second);
    it = scaled_resolve_extents_.erase(it);
  }
}

bool TextureCache::UnmarkScaledResolvePages(u32 resolve_page_first, u32 resolve_page_last) {
  bool unmarked = false;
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
      if (scaled_resolve_pages_[resolve_block_index] & ~resolve_keep_bits) {
        unmarked = true;
      }
      scaled_resolve_pages_[resolve_block_index] &= resolve_keep_bits;
      if (scaled_resolve_pages_[resolve_block_index] == 0) {
        scaled_resolve_pages_l2_[i] &= ~(UINT64_C(1) << resolve_block_relative_index);
      }
    }
  }
  return unmarked;
}

}  // namespace rex::gpu
