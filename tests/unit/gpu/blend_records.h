/**
 * @file        tests/unit/gpu/blend_records.h
 * @brief       Reads the T-BLEND console fixtures, fetches of 8 by 8 textures of any format.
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
#include <charconv>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <rex/types.h>

#include "console_records.h"
#include "xenos/shader/texture_format_row.h"

namespace rex::test {

/** The width and the height of the textures of the T-BLEND fixtures in texels. */
inline constexpr u32 kBlendTextureSize = 8;

/** One fetch of a T-BLEND fixture, at unnormalized coordinates. */
struct BlendFetch {
  u32 format = 0;
  /** The sign modes of components x to w. */
  std::array<u32, 4> signs = {};
  u32 number_mode = 0;
  u32 border_color = 0;
  u32 force_alpha = 0;
  /** The clamp mode of both axes. */
  u32 clamp_mode = 0;
  /** False for a point fetch. */
  bool is_linear = false;
  /** The index of the texture in ReadBlendTextures. */
  u32 texture = 0;
  /** The float32 bits of the coordinates. */
  u32 x = 0;
  u32 y = 0;
  /** The float32 bits of components x to w that the console returned. */
  std::array<u32, 4> result = {};
};

/** Reads the columns of a record of a T-BLEND fixture. */
inline BlendFetch GetBlendFetch(std::span<const u32> record) {
  const u32 setup = record[0];
  BlendFetch fetch;
  fetch.format = setup & 63;
  for (u32 component = 0; component < 4; ++component) {
    fetch.signs[component] = (setup >> (8 + component * 2)) & 3;
  }
  fetch.number_mode = (setup >> 16) & 1;
  fetch.border_color = (setup >> 17) & 3;
  fetch.force_alpha = (setup >> 19) & 1;
  fetch.clamp_mode = (setup >> 20) & 7;
  fetch.is_linear = ((setup >> 23) & 1) != 0;
  fetch.texture = record[1];
  fetch.x = record[2];
  fetch.y = record[3];
  std::copy_n(record.begin() + 4, 4, fetch.result.begin());
  return fetch;
}

/**
 * Reads a T-BLEND fixture.
 *
 * @param issue The issue, which is the file name without its extension.
 */
inline ConsoleRecords ReadBlendRecords(std::string_view issue) {
  const ConsoleRecords records = ReadConsoleRecords(std::string(issue) + ".txt");
  REQUIRE(records.issue == issue);
  REQUIRE(records.columns == "setup,texture,x,y,result_x,result_y,result_z,result_w");
  return records;
}

/**
 * Reads the `texture` header fields of a T-BLEND fixture.
 *
 * @return The stored 32 bit words of each texture, unit after unit in row order. A unit is a texel
 *     or a block of 4 by 4 texels.
 */
inline std::vector<std::vector<u32>> ReadBlendTextures(const ConsoleRecords& records) {
  std::vector<std::vector<u32>> textures;
  for (const auto& [key, value] : records.header) {
    if (key != "texture") {
      continue;
    }
    std::vector<u32>& words = textures.emplace_back();
    std::string_view text = value;
    while (!text.empty()) {
      const size_t space = text.find(' ');
      const std::string_view digits = text.substr(0, space);
      u32 word = 0;
      const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), word, 16);
      REQUIRE(result.ec == std::errc{});
      REQUIRE(result.ptr == digits.data() + digits.size());
      words.push_back(word);
      text.remove_prefix(space == std::string_view::npos ? text.size() : space + 1);
    }
  }
  REQUIRE(!textures.empty());
  return textures;
}

/**
 * True for a mode where a bilinear fetch of four equal texels differs from the point fetch of the
 * texel, because the blend and the point decode have different rules.
 */
inline bool HasOwnPointRule(const gpu::fetch::TextureFormatRow& row, u32 sign, u32 number_mode) {
  using gpu::fetch::TextureDecodeClass;
  const bool is_gamma = sign == 3;
  switch (row.decode_class) {
    case TextureDecodeClass::kFixed:
      return is_gamma && number_mode &&
             (row.components[0].grid > 8 ||
              row.gamma_curve == gpu::fetch::TextureGammaCurve::kUnit16);
    case TextureDecodeClass::kDXN:
    case TextureDecodeClass::kDXT5A:
    case TextureDecodeClass::kCTX1:
      return !is_gamma && (number_mode || sign == 2);
    case TextureDecodeClass::kFixed24:
    case TextureDecodeClass::kFixed32:
      return is_gamma;
    case TextureDecodeClass::kExpand:
      return is_gamma || !number_mode;
    case TextureDecodeClass::kFixedQuotient:
      return is_gamma && !number_mode;
    case TextureDecodeClass::kDepthFloat:
      return is_gamma;
    default:
      return false;
  }
}

}  // namespace rex::test
