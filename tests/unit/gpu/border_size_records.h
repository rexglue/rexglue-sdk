/**
 * @file        tests/unit/gpu/border_size_records.h
 * @brief       Reads the T-BORDERSIZE console fixture, fetches of textures that can hold a border.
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
#include <vector>

#include <rex/types.h>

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

}  // namespace rex::test
