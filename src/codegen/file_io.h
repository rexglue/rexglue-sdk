/**
 * @file        codegen/file_io.h
 * @brief       Output writing that skips unchanged files, and the text form of a path
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>

#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/types.h>

namespace rex::codegen {

enum class WriteOutcome : u8 { kFailed, kUnchanged, kWritten };

/**
 * Writes a file only when its bytes differ, so an unchanged output keeps its mtime and does not
 * retrigger a build.
 *
 * @return Unchanged, Written or Failed.
 */
inline WriteOutcome WriteIfChanged(const std::filesystem::path& path, std::string_view content) {
  if (auto existing = rex::platform::ReadHostFile(path);
      existing && std::string_view(reinterpret_cast<const char*>(existing->data()),
                                   existing->size()) == content) {
    return WriteOutcome::kUnchanged;
  }
  return rex::platform::WriteHostFile(path, content) ? WriteOutcome::kWritten
                                                     : WriteOutcome::kFailed;
}

/**
 * Converts a host path to UTF-8 with forward slashes.
 *
 * @return The path as UTF-8 text.
 */
inline std::string PathToGenericUTF8(const std::filesystem::path& path) {
  std::string text = rex::string::PathToUTF8(path);
  std::ranges::replace(text, static_cast<char>(std::filesystem::path::preferred_separator), '/');
  return text;
}

}  // namespace rex::codegen
