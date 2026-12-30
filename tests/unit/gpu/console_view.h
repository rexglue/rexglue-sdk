/**
 * @file        tests/unit/gpu/console_view.h
 * @brief       Integer and float texture views and samplers built from the bytes of console memory
 *              and from fetch constants
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "cpu_code_emitter.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "gpu/xenos/texture_lacking_components.h"
#include "hlsl_device_run.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/texture_block_code.h"

namespace rex::test {

/** The fields of a fetch constant that place a 2D texture in memory. */
struct ConsoleTexture {
  rex::xenos::TextureFormat format = rex::xenos::TextureFormat::k_8_8_8_8;
  rex::xenos::Endian endian = rex::xenos::Endian::kNone;
  u32 width = 1;
  u32 height = 1;
  /** The texels of a row in memory, a multiple of 32. */
  u32 pitch = 32;
  u32 highest_level = 0;
  bool is_tiled = false;
  bool has_packed_levels = false;

  rex::xenos::GuestTextureLayout GetLayout() const {
    return rex::xenos::GetGuestTextureLayout(rex::xenos::DataDimension::k2DOrStacked, pitch / 32,
                                             width, height, 1, false, is_tiled, format,
                                             has_packed_levels, true, highest_level);
  }
};

/** Where a mip level lies in the memory of level 0 or in the memory of the mip levels. */
struct ConsoleLevel {
  bool is_in_base = true;
  /** The offset of the rows in bytes. */
  size_t offset = 0;
  u32 row_pitch_bytes = 0;
  /** The position of the level in its rows, in units. */
  u32 x = 0;
  u32 y = 0;
};

/** Finds a mip level of a texture. */
inline ConsoleLevel FindConsoleLevel(const ConsoleTexture& texture,
                                     const rex::xenos::GuestTextureLayout& layout, u32 level) {
  ConsoleLevel place;
  const u32 stored_level = std::min(level, layout.packed_level);
  place.is_in_base = stored_level == 0;
  const auto& stored = place.is_in_base ? layout.base : layout.mips[stored_level];
  place.offset = place.is_in_base ? 0 : layout.mip_offsets_bytes[stored_level];
  place.row_pitch_bytes = stored.row_pitch_bytes;
  if (level >= layout.packed_level) {
    u32 z = 0;
    rex::xenos::GetPackedMipOffset(texture.width, texture.height, 1, texture.format, level, place.x,
                                   place.y, z);
  }
  return place;
}

/** The units of one mip level, row after row without padding. */
struct ConsoleUnits {
  /** The units of a row and the rows. */
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> bytes;
};

/** The memory of a texture after the endian swap, which swaps the bytes of a dword for every size.
 */
struct ConsoleMemory {
  std::vector<u8> base;
  std::vector<u8> mips;

  ConsoleMemory(rex::xenos::Endian endian, std::span<const u8> base_memory,
                std::span<const u8> mip_memory)
      : base(base_memory.size()), mips(mip_memory.size()) {
    rex::xenos::CopySwapBlock(endian, base.data(), base_memory.data(), base_memory.size());
    rex::xenos::CopySwapBlock(endian, mips.data(), mip_memory.data(), mip_memory.size());
  }
};

/**
 * Reads the units of a mip level.
 *
 * @param texture The texture.
 * @param memory Its memory.
 * @param level The mip level.
 * @return The units of the level, untiled.
 */
inline ConsoleUnits ReadConsoleUnits(const ConsoleTexture& texture, const ConsoleMemory& memory,
                                     u32 level) {
  const rex::xenos::TextureViewFormat view = rex::xenos::GetTextureViewFormat(texture.format);
  REQUIRE(view.stored_bytes != 0);
  const rex::xenos::GuestTextureLayout layout = texture.GetLayout();
  const rex::xenos::FormatInfo* const info = rex::xenos::FormatInfo::Get(texture.format);
  const u32 stored_bytes = view.stored_bytes;
  const ConsoleLevel place = FindConsoleLevel(texture, layout, level);
  const std::vector<u8>& bytes = place.is_in_base ? memory.base : memory.mips;
  REQUIRE(place.offset < bytes.size());
  const u8* const rows = bytes.data() + place.offset;
  ConsoleUnits units;
  units.width = (std::max(texture.width >> level, u32{1}) + view.unit_width - 1) / view.unit_width;
  units.height =
      (std::max(texture.height >> level, u32{1}) + view.unit_height - 1) / view.unit_height;
  units.bytes.resize(size_t{units.width} * units.height * stored_bytes);
  if (texture.is_tiled) {
    rex::xenos::UntileRegion region;
    region.offset_x = place.x;
    region.offset_y = place.y;
    region.width = units.width;
    region.height = units.height;
    region.input_pitch = place.row_pitch_bytes / stored_bytes;
    region.output_pitch = units.width;
    region.input_format_info = info;
    region.output_format_info = info;
    region.copy_callback = [](void* output, const void* input, size_t size) {
      std::memcpy(output, input, size);
    };
    rex::xenos::Untile(units.bytes.data(), rows, &region);
  } else {
    for (u32 y = 0; y < units.height; ++y) {
      const size_t row = size_t{place.y + y} * place.row_pitch_bytes;
      std::memcpy(units.bytes.data() + size_t{y} * units.width * stored_bytes,
                  rows + row + size_t{place.x} * stored_bytes, size_t{units.width} * stored_bytes);
    }
  }
  return units;
}

/**
 * Builds the view of a texture that the reference header reads.
 *
 * @param descriptor The descriptor index of the view.
 * @param texture The texture.
 * @param base The memory of level 0.
 * @param mips The memory of the mip levels.
 * @return The texture, with one subresource for each level.
 */
inline HLSLTexture MakeConsoleView(u32 descriptor, const ConsoleTexture& texture,
                                   std::span<const u8> base, std::span<const u8> mips) {
  const rex::xenos::TextureViewFormat view = rex::xenos::GetTextureViewFormat(texture.format);
  REQUIRE(view.stored_bytes != 0);
  const auto get_units = [](u32 texels, u32 unit) { return (texels + unit - 1) / unit; };
  HLSLTexture result;
  result.descriptor_index = descriptor;
  result.format = {view.dxgi_format, view.vulkan_format};
  result.width = get_units(texture.width, view.unit_width);
  result.height = get_units(texture.height, view.unit_height);
  result.mip_count = texture.highest_level + 1;
  if (texture.highest_level != 0 && (view.unit_width > 1 || view.unit_height > 1)) {
    // A level of a power of two holds every unit of the console level. The longest axis has a unit
    // at the highest level.
    result.width = std::bit_ceil(result.width);
    result.height = std::bit_ceil(result.height);
    u32& longest = result.width >= result.height ? result.width : result.height;
    longest = std::max(longest, u32{1} << texture.highest_level);
  }

  const ConsoleMemory memory(texture.endian, base, mips);
  for (u32 level = 0; level <= texture.highest_level; ++level) {
    const ConsoleUnits units = ReadConsoleUnits(texture, memory, level);
    const u32 view_width = std::max(result.width >> level, u32{1});
    const u32 view_height = std::max(result.height >> level, u32{1});
    REQUIRE(units.width <= view_width);
    REQUIRE(units.height <= view_height);
    std::vector<u8>& bytes =
        result.subresources.emplace_back(size_t{view_width} * view_height * view.view_bytes);
    for (u32 y = 0; y < units.height; ++y) {
      for (u32 x = 0; x < units.width; ++x) {
        std::memcpy(bytes.data() + (size_t{y} * view_width + x) * view.view_bytes,
                    units.bytes.data() + (size_t{y} * units.width + x) * view.stored_bytes,
                    view.stored_bytes);
      }
    }
  }
  return result;
}

/**
 * The value that llvmpipe reads for a normalized field of 5 or 6 bits, which it expands to 8 bits
 * by bit replication.
 *
 * @param value A value within half a step of the field's s / (2^bits - 1).
 * @param bits 5 or 6.
 */
inline f32 ReplicateTo8Bits(f32 value, u32 bits) {
  const u32 stored = static_cast<u32>(std::lround(value * static_cast<f32>((1u << bits) - 1)));
  return static_cast<f32>(stored << (8 - bits) | stored >> (2 * bits - 8)) / 255.0f;
}

/**
 * The 8_8_8_8 texels of a level of DXT1 blocks, decoded with the block steps of the console, as the
 * texture load of the Direct3D 12 texture cache decodes them.
 */
inline std::vector<u8> DecodeDXT1Level(const ConsoleUnits& blocks, u32 width, u32 height) {
  namespace fetch = rex::gpu::fetch;
  CPUCodeEmitter emitter;
  fetch::BlockDecodeCodeEmitter<CPUCodeEmitter> decoder(emitter);
  std::vector<u8> texels(size_t{width} * height * 4);
  for (u32 y = 0; y < height; ++y) {
    for (u32 x = 0; x < width; ++x) {
      std::array<u32, 4> words = {};
      std::memcpy(words.data(), blocks.bytes.data() + (size_t{y / 4} * blocks.width + x / 4) * 8,
                  8);
      const u32 texel = decoder.Texel(x % 4, y % 4);
      for (u32 component = 0; component < 4; ++component) {
        texels[(size_t{y} * width + x) * 4 + component] = static_cast<u8>(
            decoder.Channel(fetch::TextureDecodeClass::kDXT1, words, texel, component, 8));
      }
    }
  }
  return texels;
}

/**
 * Builds the float view that the host of the run-time texture caches binds for a 2D texture. The
 * host format and its component mapping follow the signs and the swizzle of the fetch constant. The
 * view holds level 0 to the highest mip limit, and the sampler holds the lowest. k_DXT1 is decoded
 * to 8_8_8_8 for both APIs.
 *
 * The formats are k_8_8_8_8 with unsigned, gamma, biased or signed components, k_5_6_5 with
 * unsigned ones, k_16_16_16_16_FLOAT, k_32_FLOAT and k_DXT1 with unsigned ones. A fetch constant
 * with signed and unsigned components fails the test.
 *
 * @param descriptor The descriptor index of the view in the float heaps.
 * @param texture The texture in memory.
 * @param base The memory of level 0.
 * @param mips The memory of the mip levels.
 * @param fetch The fetch constant of the texture, with the format and the size of `texture`.
 * @return The texture, with one subresource for each level.
 */
inline HLSLTexture MakeConsoleHostView(u32 descriptor, const ConsoleTexture& texture,
                                       std::span<const u8> base, std::span<const u8> mips,
                                       const rex::xenos::TextureFetch& fetch) {
  using rex::xenos::TextureFormat;
  REQUIRE(fetch.format == texture.format);
  const u8 signs = rex::xenos::GetSwizzledSigns(fetch);
  const bool is_signed = rex::xenos::HasSignedComponent(signs);
  REQUIRE((!is_signed || !rex::xenos::HasNonSignedComponent(signs)));
  REQUIRE((!is_signed || texture.format == TextureFormat::k_8_8_8_8));
  HLSLTexture result;
  result.descriptor_index = descriptor;
  result.is_float = true;
  result.width = texture.width;
  result.height = texture.height;
  result.mip_count = texture.highest_level + 1;
  // The swizzle of the format in the host format tables of the caches.
  u32 format_swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  switch (texture.format) {
    case TextureFormat::k_8_8_8_8:
      result.format = is_signed ? kHLSLR8G8B8A8Snorm : kHLSLR8G8B8A8Unorm;
      break;
    case TextureFormat::k_5_6_5:
      result.format = kHLSLB5G6R5Unorm;
      format_swizzle = rex::xenos::REXGPU_SWIZZLE_RGBB;
      break;
    case TextureFormat::k_16_16_16_16_FLOAT:
      result.format = kHLSLR16G16B16A16Float;
      break;
    case TextureFormat::k_32_FLOAT:
      result.format = kHLSLR32Float;
      format_swizzle = rex::xenos::REXGPU_SWIZZLE_RRRR;
      break;
    case TextureFormat::k_DXT1:
      result.format = kHLSLR8G8B8A8Unorm;
      break;
    default:
      FAIL("no float view for format " << static_cast<u32>(texture.format));
  }
  result.swizzle = rex::gpu::TextureCache::GuestToHostSwizzle(
      fetch.swizzle, rex::gpu::FillLackingComponents(texture.format, format_swizzle));

  u32 mip_min_level = 0;
  u32 mip_max_level = 0;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr,
                                               &mip_min_level, &mip_max_level);
  result.view_mip_count = std::min(mip_max_level, texture.highest_level) + 1;

  const ConsoleMemory memory(texture.endian, base, mips);
  for (u32 level = 0; level <= texture.highest_level; ++level) {
    ConsoleUnits units = ReadConsoleUnits(texture, memory, level);
    if (texture.format == TextureFormat::k_DXT1) {
      units.bytes = DecodeDXT1Level(units, std::max(texture.width >> level, u32{1}),
                                    std::max(texture.height >> level, u32{1}));
    } else if (texture.format == TextureFormat::k_5_6_5 ||
               texture.format == TextureFormat::k_16_16_16_16_FLOAT) {
      for (size_t i = 0; i + 1 < units.bytes.size(); i += 2) {
        u16 value;
        std::memcpy(&value, units.bytes.data() + i, sizeof(value));
        if (texture.format == TextureFormat::k_5_6_5) {
          // Red and blue change places in the texture load.
          value = static_cast<u16>((value & 0x07E0) | (value & 0x001F) << 11 | value >> 11);
        } else if ((value & 0x7C00) == 0x7C00) {
          // The texture load gives the highest finite value of the sign to exponent 31.
          value = static_cast<u16>((value & 0x8000) | 0x7BFF);
        }
        std::memcpy(units.bytes.data() + i, &value, sizeof(value));
      }
    }
    result.subresources.push_back(std::move(units.bytes));
  }
  return result;
}

/**
 * Builds the sampler of a fetch constant with the clamp, border color and filter rules of the
 * run-time texture caches, for a fetch instruction that sets no filter.
 *
 * @param descriptor The descriptor index of the sampler.
 * @param fetch The fetch constant.
 * @return The sampler.
 */
inline HLSLSampler MakeConsoleSampler(u32 descriptor, const rex::xenos::TextureFetch& fetch) {
  using rex::xenos::AnisoFilter;
  using rex::xenos::ClampMode;
  using rex::xenos::TextureFilter;
  HLSLSampler sampler;
  sampler.descriptor_index = descriptor;
  rex::xenos::GetClampModesForDimension(fetch, sampler.clamp_x, sampler.clamp_y, sampler.clamp_z);
  for (ClampMode* mode : {&sampler.clamp_x, &sampler.clamp_y, &sampler.clamp_z}) {
    if (*mode == ClampMode::kClampToHalfway || *mode == ClampMode::kMirrorClampToHalfway ||
        *mode == ClampMode::kMirrorClampToBorder) {
      *mode = ClampMode::kClampToBorder;
    }
  }
  if (rex::xenos::ClampModeUsesBorder(sampler.clamp_x) ||
      rex::xenos::ClampModeUsesBorder(sampler.clamp_y) ||
      rex::xenos::ClampModeUsesBorder(sampler.clamp_z)) {
    sampler.border_color = fetch.border_color;
    sampler.force_w_to_max = fetch.force_bc_w_to_max != 0;
  }
  sampler.aniso_filter = std::min(fetch.aniso_filter, AnisoFilter::kMax161);
  const bool is_aniso = sampler.aniso_filter != AnisoFilter::kDisabled;
  sampler.mag_linear = is_aniso || fetch.mag_filter == TextureFilter::kLinear;
  sampler.min_linear = is_aniso || fetch.min_filter == TextureFilter::kLinear;
  sampler.mip_linear = is_aniso || fetch.mip_filter == TextureFilter::kLinear;
  sampler.is_base_map = fetch.mip_filter == TextureFilter::kBaseMap;
  u32 base_page = 0;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &base_page,
                                               nullptr, &sampler.mip_min_level, nullptr);
  if (sampler.is_base_map && base_page) {
    sampler.mip_min_level = 0;
  }
  return sampler;
}

}  // namespace rex::test
