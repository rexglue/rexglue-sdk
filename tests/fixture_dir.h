/**
 * @file        tests/fixture_dir.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>

namespace rex::test {

inline const std::filesystem::path& GetFixtureFolder() {
  static const std::filesystem::path kFolder = REXGLUE_FIXTURE_DIR;
  return kFolder;
}

/**
 * Returns the folder of the console result fixtures. A file is text with LF line endings. It
 * starts with header lines of the form `# key=value` that hold the issue, the columns, the record
 * count, the record count of the full data, the subset rule, and the pack, group and CRC of each
 * capture the records come from. Each following line is one record, its columns as 8 digit
 * uppercase hex words separated by single spaces.
 *
 * @return The folder.
 */
inline const std::filesystem::path& GetConsoleFixtureFolder() {
  static const std::filesystem::path kFolder = REXGLUE_CONSOLE_FIXTURE_DIR;
  return kFolder;
}

}  // namespace rex::test
