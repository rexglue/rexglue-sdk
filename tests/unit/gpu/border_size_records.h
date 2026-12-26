/**
 * @file        tests/unit/gpu/border_size_records.h
 * @brief       Reads the T-BORDERSIZE, T-BORDERPOINT and T-BORDERSIGN console fixtures, fetches of
 *              borders.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/texture.h>

#include "blend_records.h"
#include "console_records.h"

namespace rex::test {

/** One fetch of T-BORDERSIZE from an 8_8_8_8 texture, at normalized coordinates. */
struct BorderSizeFetch {
  /** 1 for a 1D, 2 for a 2D or a stacked and 3 for a 3D texture. */
  u32 dimension = 0;
  /** The texel counts of mip level 0 without the border. */
  std::array<u32, 3> sizes = {};
  std::array<u32, 3> clamp_modes = {};
  /** 1 for a linear filter along x and y. */
  u32 is_linear = 0;
  /** 1 for a linear filter across the layers of a stacked or a 3D texture. */
  u32 is_layer_linear = 0;
  /** 1 for a texture that holds a border. */
  u32 border_size = 0;
  bool is_stacked = false;
  /** True for a texture whose layers are 32 rows of one image apart. */
  bool has_layer_rows = false;
  u32 level_count = 0;
  u32 level = 0;
  /** The float32 bits of the coordinates. A 1D texture has the center of its row in y. */
  std::array<u32, 3> coordinate = {};
  /** The float32 bits of components x to w that the console returned. */
  std::array<u32, 4> result = {};

  /** The word of the texel stored at a place of a mip level, with the border in the places. */
  u32 GetTexel(u32 x, u32 y, u32 z, u32 mip) const {
    const u32 red = std::min(12 * x + 3, u32{243});
    if (has_layer_rows) {
      const u32 row = 32 * z + y;
      return red | (4 * (row % 64) + 3) << 8 | (24 * (row / 64) + 40) << 16 | u32{128} << 24;
    }
    return red | std::min(12 * y + 3, u32{243}) << 8 | (30 * z + 20 * mip + 40) << 16 |
           u32{128} << 24;
  }
};

/** The border color field of every fetch of T-BORDERSIZE. */
inline constexpr u32 kBorderSizeColor = 1;

/** Reads the fetches of T-BORDERSIZE. */
inline std::vector<BorderSizeFetch> ReadBorderSizeFetches() {
  const ConsoleRecords records = ReadConsoleRecords("T-BORDERSIZE.txt");
  REQUIRE(records.columns ==
          "dimension,width,height,depth,setup,level,x,y,z,result_x,result_y,result_z,result_w");
  std::vector<BorderSizeFetch> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 setup = record[4];
    BorderSizeFetch& fetch = fetches.emplace_back();
    fetch.dimension = record[0];
    std::copy_n(record.begin() + 1, 3, fetch.sizes.begin());
    fetch.clamp_modes = {setup & 7, (setup >> 3) & 7, (setup >> 6) & 7};
    fetch.is_linear = (setup >> 9) & 1;
    fetch.border_size = (setup >> 10) & 1;
    fetch.is_stacked = ((setup >> 11) & 1) != 0;
    fetch.has_layer_rows = ((setup >> 12) & 1) != 0;
    fetch.level_count = (setup >> 13) & 7;
    fetch.is_layer_linear = fetch.is_stacked || fetch.dimension == 3 ? (setup >> 16) & 1 : 0;
    fetch.level = record[5];
    std::copy_n(record.begin() + 6, 3, fetch.coordinate.begin());
    if (fetch.dimension == 1) {
      fetch.coordinate[1] = std::bit_cast<u32>(0.5f);
    }
    std::copy_n(record.begin() + 9, 4, fetch.result.begin());
  }
  return fetches;
}

/** The texels of each side of the textures of the fixtures. */
inline constexpr u32 kBorderTextureSize = 8;
/** The layers of their stacked and 3D textures. */
inline constexpr u32 kBorderTextureLayers = 4;
/** The guest formats of the fixtures, in the order of their textures. */
inline constexpr std::array<u32, 6> kBorderFormats = {6, 7, 18, 20, 25, 32};
/** The data dimensions of the textures of one format, as `dimension` counts them. */
inline constexpr u32 kBorderDimensionCount = 3;

/** One fetch of T-BORDERPOINT or T-BORDERSIGN, with clamp to border on every axis. */
struct BorderFetch {
  u32 format = 0;
  /** The index of the format in kBorderFormats. */
  u32 format_index = 0;
  /** 0 for a 2D texture, 1 for a stack of layers, 2 for a volume. */
  u32 dimension = 0;
  /** The sign modes of components x to w. */
  std::array<u32, 4> signs = {};
  u32 number_mode = 0;
  u32 border_color = 0;
  /** True for a linear filter along x, y and the layers. */
  bool is_linear = false;
  /** The float32 bits of the unnormalized coordinates x, y and z. */
  std::array<u32, 3> coordinate = {};
  /** The float32 bits of components x to w that the console returned. */
  std::array<u32, 4> result = {};

  /** The index of the texture of the fetch in BorderRecords::textures. */
  u32 GetTexture() const { return format_index * kBorderDimensionCount + dimension; }
};

/** The fetches and the textures of a fixture. */
struct BorderRecords {
  std::vector<BorderFetch> fetches;
  /**
   * The words of each texture after the endian swap of its format, layer by layer and unit by unit
   * in row order. Empty for T-BORDERPOINT, whose fetches read no texel.
   */
  std::vector<std::vector<u32>> textures;
};

/**
 * Reads a fixture of border fetches.
 *
 * @param issue T-BORDERPOINT or T-BORDERSIGN.
 */
inline BorderRecords ReadBorderRecords(std::string_view issue) {
  using rex::xenos::Endian;
  const ConsoleRecords file = ReadConsoleRecords(std::string(issue) + ".txt");
  REQUIRE(file.issue == issue);
  REQUIRE(file.columns == "setup,position,result_x,result_y,result_z,result_w");
  BorderRecords records;
  if (issue == "T-BORDERSIGN") {
    records.textures = ReadBlendTextures(file);
    REQUIRE(records.textures.size() == kBorderFormats.size() * kBorderDimensionCount);
    for (size_t i = 0; i < records.textures.size(); ++i) {
      const size_t format_index = i / kBorderDimensionCount;
      // The textures of the formats 18 and 20 follow those of 6 and 7.
      const Endian endian =
          format_index == 2 || format_index == 3 ? Endian::k8in16 : Endian::k8in32;
      for (u32& word : records.textures[i]) {
        // The first byte of a word of the file is its highest byte.
        const u32 stored = std::byteswap(word);
        rex::xenos::CopySwapBlock(endian, &word, &stored, sizeof(stored));
      }
    }
  }
  records.fetches.reserve(file.count);
  for (size_t i = 0; i < file.count; ++i) {
    const std::span<const u32> words = file.GetRecord(i);
    const u32 setup = words[0];
    BorderFetch& fetch = records.fetches.emplace_back();
    fetch.format = setup & 63;
    const auto format = std::ranges::find(kBorderFormats, fetch.format);
    REQUIRE(format != kBorderFormats.end());
    fetch.format_index = static_cast<u32>(format - kBorderFormats.begin());
    fetch.dimension = (setup >> 6) & 3;
    REQUIRE(fetch.dimension < kBorderDimensionCount);
    for (u32 component = 0; component < 4; ++component) {
      fetch.signs[component] = (setup >> (8 + component * 2)) & 3;
    }
    fetch.number_mode = (setup >> 16) & 1;
    fetch.border_color = (setup >> 17) & 3;
    fetch.is_linear = ((setup >> 19) & 1) != 0;
    for (u32 axis = 0; axis < 3; ++axis) {
      const u32 quantized = (words[1] >> (axis * 10)) & 1023;
      fetch.coordinate[axis] = std::bit_cast<u32>(static_cast<f32>(quantized) / 32.0f - 2.0f);
    }
    std::copy_n(words.begin() + 2, 4, fetch.result.begin());
  }
  return records;
}

}  // namespace rex::test
