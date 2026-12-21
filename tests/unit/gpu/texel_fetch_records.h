/**
 * @file        tests/unit/gpu/texel_fetch_records.h
 * @brief       Reader of the console fixtures that hold point fetches of one texel.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "console_records.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

namespace rex::test {

/** One point fetch of a console fixture. */
struct TexelFetchRecord {
  /** The dwords of the fetch constant. The size of dword 2 is left to the test. */
  std::array<u32, 6> fetch = {};
  /** The texel column, a signed number. A column below 0 reads the border color. */
  u32 texel_x = 0;
  /** The texel row in its unit. */
  u32 texel_y = 0;
  /** The stored words of the texel or of its unit after the endian swap. */
  std::array<u32, 4> words = {};
  /** Bit k is set when the record holds result component k. */
  u32 mask = 0xF;
  /** The float32 bits of result components x to w. */
  std::array<u32, 4> result = {};

  u32 GetFormat() const { return fetch[1] & 0x3F; }
  u32 GetNumberMode() const { return fetch[3] & 1; }
  u32 GetSign(u32 component) const { return (fetch[0] >> (2 + component * 2)) & 3; }
};

/** Dword 3 of a fetch constant with the swizzle that keeps components x to w. */
inline constexpr u32 kIdentitySwizzleWord = 0 << 1 | 1 << 4 | 2 << 7 | 3 << 10;

/** The clamp mode of x that clamps to the last texel, in dword 0 of a fetch constant. */
inline constexpr u32 kClampToEdgeWord = 2 << 10;

/**
 * Reads a fixture of point fetches. Its columns are a subset of these names.
 * - `fetch0`, `fetch1`, `fetch3` and `fetch5` are dwords of the fetch constant. A file with no
 *   `fetch3` column has the swizzle that keeps the components, and one with no `fetch0` column
 *   has sign mode 0. A file with no clamp mode has clamp mode 2 along x.
 * - `texel_x` is the texel column.
 * - `texel_y` is the texel row in its unit, 0 for a file with no `texel_y` column.
 * - `w0` to `w3` are the stored words.
 * - `mask` has bit k set when the record holds result component k.
 * - `x`, `y`, `z` and `w` are the result components, or `value` is the word of every component
 *   of the mask.
 *
 * A fixture with the columns `format`, `component`, `h` and `value`, and `sign` and `number` or
 * neither, holds one result component of a 16 bit channel. The channel goes into the field that
 * the component reads in the format row.
 *
 * @param name The file name.
 * @param issue The issue that the file must hold.
 * @return The records in file order.
 */
inline std::vector<TexelFetchRecord> ReadTexelFetchRecords(std::string_view name,
                                                           std::string_view issue) {
  const ConsoleRecords file = ReadConsoleRecords(name);
  REQUIRE(file.issue == issue);
  std::vector<std::string_view> columns;
  std::string_view rest = file.columns;
  while (true) {
    const size_t comma = rest.find(',');
    columns.push_back(rest.substr(0, comma));
    if (comma == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(comma + 1);
  }
  const auto find = [&columns](std::string_view column) -> std::optional<size_t> {
    for (size_t i = 0; i < columns.size(); ++i) {
      if (columns[i] == column) {
        return i;
      }
    }
    return std::nullopt;
  };
  const auto get = [&find](std::span<const u32> record, std::string_view column, u32 missing) {
    const std::optional<size_t> index = find(column);
    return index ? record[*index] : missing;
  };
  for (const std::string_view column : columns) {
    INFO("column " << column);
    REQUIRE((column == "fetch0" || column == "fetch1" || column == "fetch3" || column == "fetch5" ||
             column == "texel_x" || column == "texel_y" || column == "w0" || column == "w1" ||
             column == "w2" || column == "w3" || column == "mask" || column == "x" ||
             column == "y" || column == "z" || column == "w" || column == "value" ||
             column == "format" || column == "sign" || column == "number" ||
             column == "component" || column == "h"));
  }
  const bool is_channel_file = find("h").has_value();
  REQUIRE(is_channel_file == find("component").has_value());
  REQUIRE(is_channel_file != find("fetch1").has_value());
  REQUIRE(find("value").has_value() != find("x").has_value());

  std::vector<TexelFetchRecord> records(file.count);
  for (size_t i = 0; i < file.count; ++i) {
    const std::span<const u32> words = file.GetRecord(i);
    TexelFetchRecord& record = records[i];
    if (is_channel_file) {
      const u32 format = get(words, "format", 0);
      const u32 component = get(words, "component", 0);
      const u32 sign = get(words, "sign", 0);
      REQUIRE(format < 64);
      REQUIRE(component < 4);
      REQUIRE(sign < 4);
      const gpu::fetch::TextureFormatChannel& field =
          gpu::fetch::kTextureFormatRows[format].components[component];
      REQUIRE(field.width == 16);
      for (const gpu::fetch::TextureFetchField& sign_field : gpu::fetch::kTextureSignFields) {
        record.fetch[0] |= sign << sign_field.offset;
      }
      record.fetch[1] = format;
      record.fetch[3] = kIdentitySwizzleWord | get(words, "number", 0);
      record.words[field.word] = get(words, "h", 0) << field.offset;
      record.mask = u32{1} << component;
    } else {
      record.fetch[0] = get(words, "fetch0", 0);
      record.fetch[1] = get(words, "fetch1", 0);
      record.fetch[3] = get(words, "fetch3", kIdentitySwizzleWord);
      record.fetch[5] = get(words, "fetch5", 0);
      record.texel_x = get(words, "texel_x", 0);
      record.texel_y = get(words, "texel_y", 0);
      record.words = {get(words, "w0", 0), get(words, "w1", 0), get(words, "w2", 0),
                      get(words, "w3", 0)};
      record.mask = get(words, "mask", 0xF);
    }
    if (!(record.fetch[0] & (7 << 10))) {
      record.fetch[0] |= kClampToEdgeWord;
    }
    if (find("value")) {
      const u32 value = get(words, "value", 0);
      record.result = {value, value, value, value};
    } else {
      record.result = {get(words, "x", 0), get(words, "y", 0), get(words, "z", 0),
                       get(words, "w", 0)};
    }
    REQUIRE(record.mask != 0);
    REQUIRE(record.mask < 16);
  }
  return records;
}

}  // namespace rex::test
