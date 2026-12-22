/**
 * @file        tests/unit/gpu/console_view.h
 * @brief       Integer texture views built from the bytes of console memory
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "hlsl_warp_run.h"
#include "shadergen/shader_binding_layout.h"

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
                                             width, height, 1, is_tiled, format, has_packed_levels,
                                             true, highest_level);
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
  result.format = static_cast<DXGI_FORMAT>(view.dxgi_format);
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

  // The endian mode swaps the bytes of a dword for every size of a unit.
  std::vector<u8> swapped_base(base.size());
  std::vector<u8> swapped_mips(mips.size());
  rex::xenos::CopySwapBlock(texture.endian, swapped_base.data(), base.data(), base.size());
  rex::xenos::CopySwapBlock(texture.endian, swapped_mips.data(), mips.data(), mips.size());

  const rex::xenos::GuestTextureLayout layout = texture.GetLayout();
  const rex::xenos::FormatInfo* const info = rex::xenos::FormatInfo::Get(texture.format);
  const u32 stored_bytes = view.stored_bytes;
  for (u32 level = 0; level <= texture.highest_level; ++level) {
    const ConsoleLevel place = FindConsoleLevel(texture, layout, level);
    const std::vector<u8>& memory = place.is_in_base ? swapped_base : swapped_mips;
    REQUIRE(place.offset < memory.size());
    const u8* const rows = memory.data() + place.offset;
    const u32 width = get_units(std::max(texture.width >> level, u32{1}), view.unit_width);
    const u32 height = get_units(std::max(texture.height >> level, u32{1}), view.unit_height);
    std::vector<u8> units(size_t{width} * height * stored_bytes);
    if (texture.is_tiled) {
      rex::xenos::UntileRegion region;
      region.offset_x = place.x;
      region.offset_y = place.y;
      region.width = width;
      region.height = height;
      region.input_pitch = place.row_pitch_bytes / stored_bytes;
      region.output_pitch = width;
      region.input_format_info = info;
      region.output_format_info = info;
      region.copy_callback = [](void* output, const void* input, size_t size) {
        std::memcpy(output, input, size);
      };
      rex::xenos::Untile(units.data(), rows, &region);
    } else {
      for (u32 y = 0; y < height; ++y) {
        const size_t row = size_t{place.y + y} * place.row_pitch_bytes;
        std::memcpy(units.data() + size_t{y} * width * stored_bytes,
                    rows + row + size_t{place.x} * stored_bytes, size_t{width} * stored_bytes);
      }
    }
    const u32 view_width = std::max(result.width >> level, u32{1});
    const u32 view_height = std::max(result.height >> level, u32{1});
    REQUIRE(width <= view_width);
    REQUIRE(height <= view_height);
    std::vector<u8>& bytes =
        result.subresources.emplace_back(size_t{view_width} * view_height * view.view_bytes);
    for (u32 y = 0; y < height; ++y) {
      for (u32 x = 0; x < width; ++x) {
        std::memcpy(bytes.data() + (size_t{y} * view_width + x) * view.view_bytes,
                    units.data() + (size_t{y} * width + x) * stored_bytes, stored_bytes);
      }
    }
  }
  return result;
}

}  // namespace rex::test
