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

#include <rex/platform.h>
#include <rex/platform/file.h>

namespace rex::test {

/**
 * Returns the folder of the test binaries and modules. On Android it is the folder of the rexbase
 * library, which is the native library folder in an app.
 */
inline std::filesystem::path GetTestBinaryFolder() {
#if REX_PLATFORM_ANDROID
  return rex::platform::GetLibraryFolder();
#else
  return rex::platform::GetExecutableFolder();
#endif
}

/**
 * Resolves a path of a test binary or module the build compiled into the tests.
 *
 * @param path An absolute path, or a path relative to GetTestBinaryFolder.
 * @return The path itself when it is absolute, otherwise the path under GetTestBinaryFolder.
 */
inline std::filesystem::path ResolveTestPath(const std::filesystem::path& path) {
  return path.is_absolute() ? path : GetTestBinaryFolder() / path;
}

/**
 * Resolves a path of test data the build compiled into the tests. On Android a relative path is
 * under the app root of unit_tests, which is the external files folder in an app.
 *
 * @param path An absolute path, or a relative path.
 * @return The path itself when it is absolute, otherwise the path under the data folder.
 */
inline std::filesystem::path ResolveTestDataPath(const std::filesystem::path& path) {
#if REX_PLATFORM_ANDROID
  return path.is_absolute() ? path : rex::platform::GetAppRoot("unit_tests") / path;
#else
  return ResolveTestPath(path);
#endif
}

inline const std::filesystem::path& GetFixtureFolder() {
  static const std::filesystem::path kFolder = ResolveTestDataPath(REXGLUE_FIXTURE_DIR);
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
  static const std::filesystem::path kFolder = ResolveTestDataPath(REXGLUE_CONSOLE_FIXTURE_DIR);
  return kFolder;
}

/** Returns the folder of the XMA decoder captures of the console. */
inline const std::filesystem::path& GetXMAFixtureFolder() {
  static const std::filesystem::path kFolder = ResolveTestDataPath(REXGLUE_XMA_FIXTURE_DIR);
  return kFolder;
}

}  // namespace rex::test
