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

#include <rex/platform/file.h>

namespace rex::test {

/**
 * Resolves a path the build compiled into the tests.
 *
 * @param path An absolute path, or a path relative to the folder of the test executable.
 * @return The path itself when it is absolute, otherwise the path under the executable folder.
 */
inline std::filesystem::path ResolveTestPath(const std::filesystem::path& path) {
  return path.is_absolute() ? path : rex::platform::GetExecutableFolder() / path;
}

inline const std::filesystem::path& GetFixtureFolder() {
  static const std::filesystem::path kFolder = ResolveTestPath(REXGLUE_FIXTURE_DIR);
  return kFolder;
}

}  // namespace rex::test
