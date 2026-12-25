/**
 * @file        tests/unit/gpu/filter_records.h
 * @brief       Reader of the textures that the T-FILTER console fixtures fetch from.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <charconv>
#include <cstddef>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

#include <rex/types.h>

#include "console_records.h"

namespace rex::test {

/** One texture of T-FILTER.texels.txt, the stored 32 bit words of each texel row by row. */
struct FilterTexture {
  u32 width = 0;
  u32 height = 0;
  /** The stored 32 bit words of a texel, 1 or 2. */
  u32 texel_words = 1;
  std::vector<u32> texels;
};

/** The fetches of the T-FILTER record files by the word of their `kind` column. */
enum class FilterFetchType : u8 {
  kTwoTexels,
  kRow,
  kTwoByTwo,
  kRandom,
  kRandomNormalized,
  kCount,
};

/** True when the fetches of a `kind` word take unnormalized coordinates. */
inline bool IsFilterFetchUnnormalized(u32 kind) {
  return kind != static_cast<u32>(FilterFetchType::kRow) &&
         kind != static_cast<u32>(FilterFetchType::kRandomNormalized);
}

/**
 * Reads the textures of the T-FILTER fixtures. The `sizes` header field holds the width and the
 * height of each texture, and `x2` after them for a texture of 64 bit texels. The records hold the
 * words of the texels of one texture after the other, a 64 bit texel as its first word then its
 * second. The `texture` column of a record file is an index into the result.
 */
inline std::vector<FilterTexture> ReadFilterTextures() {
  const ConsoleRecords file = ReadConsoleRecords("T-FILTER.texels.txt");
  REQUIRE(file.columns == "texel");
  std::vector<FilterTexture> textures;
  std::string_view sizes = GetHeaderField(file, "sizes");
  REQUIRE(!sizes.empty());
  size_t next = 0;
  while (!sizes.empty()) {
    const size_t comma = sizes.find(',');
    const std::string_view size = sizes.substr(0, comma);
    sizes.remove_prefix(comma == std::string_view::npos ? sizes.size() : comma + 1);
    const size_t separator = size.find('x');
    REQUIRE(separator != std::string_view::npos);
    const std::string_view width = size.substr(0, separator);
    std::string_view height = size.substr(separator + 1);
    FilterTexture& texture = textures.emplace_back();
    if (height.ends_with("x2")) {
      height.remove_suffix(2);
      texture.texel_words = 2;
    }
    const auto width_result =
        std::from_chars(width.data(), width.data() + width.size(), texture.width);
    const auto height_result =
        std::from_chars(height.data(), height.data() + height.size(), texture.height);
    REQUIRE(width_result.ec == std::errc{});
    REQUIRE(width_result.ptr == width.data() + width.size());
    REQUIRE(height_result.ec == std::errc{});
    REQUIRE(height_result.ptr == height.data() + height.size());
    const size_t count = size_t{texture.width} * texture.height * texture.texel_words;
    REQUIRE(count != 0);
    REQUIRE(next + count <= file.count);
    const std::span<const u32> texels = std::span(file.words).subspan(next, count);
    texture.texels.assign(texels.begin(), texels.end());
    next += count;
  }
  REQUIRE(next == file.count);
  return textures;
}

/**
 * Reads the 8 by 8 texture of a T-FILTERSWZ or T-BORDERW fixture, the `texture` header field of
 * 64 hex words.
 *
 * @return The stored 32 bit word of each texel, row by row.
 */
inline std::vector<u32> ReadFilterTexture8x8(const ConsoleRecords& records) {
  std::string_view text = GetHeaderField(records, "texture");
  std::vector<u32> texels;
  while (!text.empty()) {
    const size_t space = text.find(' ');
    const std::string_view word = text.substr(0, space);
    u32 value = 0;
    const auto result = std::from_chars(word.data(), word.data() + word.size(), value, 16);
    REQUIRE(result.ec == std::errc{});
    REQUIRE(result.ptr == word.data() + word.size());
    texels.push_back(value);
    text.remove_prefix(space == std::string_view::npos ? text.size() : space + 1);
  }
  REQUIRE(texels.size() == 64);
  return texels;
}

}  // namespace rex::test
