/**
 * @file        tests/unit/gpu/border_records.h
 * @brief       Reads the T-BORDERPOINT and T-BORDERSIGN console fixtures, fetches of border texels.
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
