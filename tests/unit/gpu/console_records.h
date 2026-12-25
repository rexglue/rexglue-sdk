/**
 * @file        tests/unit/gpu/console_records.h
 * @brief       Reader of the console result fixtures, text files of hex word records.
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
#include <charconv>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <rex/types.h>

#include "fixture_dir.h"

namespace rex::test {

/** The console results of one issue, a row of 32-bit words for each record. */
struct ConsoleRecords {
  /** The `key=value` fields of the header lines in file order. A key may repeat. */
  std::vector<std::pair<std::string, std::string>> header;
  std::string issue;
  std::string columns;
  /** The operation names of the `ops` field. The word of an `op` column is an index into them. */
  std::vector<std::string> ops;
  size_t count = 0;
  size_t full_count = 0;
  size_t column_count = 0;
  std::vector<u32> words;

  std::span<const u32> GetRecord(size_t index) const {
    return std::span(words).subspan(index * column_count, column_count);
  }

  /**
   * Finds an operation of the `op` column.
   *
   * @param name The name of the operation.
   * @return The word that the column holds for it. A name the fixture lacks fails the test.
   */
  u32 GetOp(std::string_view name) const {
    const auto found = std::ranges::find(ops, name);
    REQUIRE(found != ops.end());
    return static_cast<u32>(found - ops.begin());
  }
};

/**
 * Checks the form of one word of a record.
 *
 * @param text The characters of the word.
 * @return True when the text is 8 uppercase hex digits.
 */
inline bool IsConsoleRecordWord(std::string_view text) {
  return text.size() == 8 && std::ranges::all_of(text, [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
         });
}

/** Returns the value of the first header field with the key, empty when it is missing. */
inline std::string_view GetHeaderField(const ConsoleRecords& records, std::string_view key) {
  for (const auto& [field_key, value] : records.header) {
    if (field_key == key) {
      return value;
    }
  }
  return {};
}

/**
 * Reads a console fixture. Header lines start with `# ` and hold one `key=value` field each, then
 * every line is a record of 8 digit hex words separated by single spaces. The record count comes
 * from the header, so a file with every record of the issue reads the same way. A file may hold
 * more than one capture, each a `group` line with its `crc` line straight after it, and an `ops`
 * field, a comma list of the operation names of an `op` column. A malformed file fails the test
 * with the line number.
 */
inline ConsoleRecords ReadConsoleRecords(std::string_view name) {
  std::ifstream file(GetConsoleFixtureFolder() / name, std::ios::binary);
  REQUIRE(file.is_open());
  const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  REQUIRE(!text.empty());
  REQUIRE(text.back() == '\n');
  REQUIRE(text.find('\r') == std::string::npos);

  ConsoleRecords records;
  size_t line_number = 0;
  size_t records_read = 0;
  std::string_view previous_key;
  std::string_view rest = text;
  while (!rest.empty()) {
    const size_t end = rest.find('\n');
    const std::string_view line = rest.substr(0, end);
    rest.remove_prefix(end + 1);
    ++line_number;
    CAPTURE(name, line_number);
    if (line.starts_with("# ")) {
      REQUIRE(records_read == 0);
      const std::string_view field = line.substr(2);
      const size_t equals = field.find('=');
      REQUIRE(equals != std::string_view::npos);
      REQUIRE(equals != 0);
      const std::string_view key = field.substr(0, equals);
      // Each capture is a group line and then its CRC line.
      REQUIRE((key == "crc") == (previous_key == "group"));
      if (key == "crc") {
        REQUIRE(IsConsoleRecordWord(field.substr(equals + 1)));
      }
      previous_key = key;
      records.header.emplace_back(std::string(field.substr(0, equals)),
                                  std::string(field.substr(equals + 1)));
      continue;
    }
    if (records_read == 0) {
      REQUIRE(previous_key != "group");
      for (const char* key :
           {"issue", "columns", "count", "full_count", "subset", "pack", "group", "crc"}) {
        INFO("missing header key " << key);
        REQUIRE(!GetHeaderField(records, key).empty());
      }
      records.issue = GetHeaderField(records, "issue");
      records.columns = GetHeaderField(records, "columns");
      const std::string_view count = GetHeaderField(records, "count");
      const std::string_view full_count = GetHeaderField(records, "full_count");
      const auto count_result =
          std::from_chars(count.data(), count.data() + count.size(), records.count);
      const auto full_result = std::from_chars(
          full_count.data(), full_count.data() + full_count.size(), records.full_count);
      REQUIRE(count_result.ec == std::errc{});
      REQUIRE(count_result.ptr == count.data() + count.size());
      REQUIRE(full_result.ec == std::errc{});
      REQUIRE(full_result.ptr == full_count.data() + full_count.size());
      REQUIRE(records.count != 0);
      REQUIRE(records.full_count >= records.count);
      std::string_view ops = GetHeaderField(records, "ops");
      while (!ops.empty()) {
        const size_t comma = ops.find(',');
        REQUIRE(comma != 0);
        records.ops.emplace_back(ops.substr(0, comma));
        if (comma == std::string_view::npos) {
          break;
        }
        ops.remove_prefix(comma + 1);
        REQUIRE(!ops.empty());
      }
      records.column_count = static_cast<size_t>(std::ranges::count(records.columns, ',')) + 1;
      records.words.reserve(records.count * records.column_count);
    }
    // A record is column_count words of 8 uppercase hex digits, one space between them.
    REQUIRE(line.size() == records.column_count * 9 - 1);
    for (size_t column = 0; column < records.column_count; ++column) {
      const std::string_view word = line.substr(column * 9, 8);
      CAPTURE(column);
      if (column != 0) {
        REQUIRE(line[column * 9 - 1] == ' ');
      }
      REQUIRE(IsConsoleRecordWord(word));
      u32 value = 0;
      std::from_chars(word.data(), word.data() + word.size(), value, 16);
      records.words.push_back(value);
    }
    ++records_read;
  }
  REQUIRE(records_read != 0);
  REQUIRE(records_read == records.count);
  return records;
}

}  // namespace rex::test
