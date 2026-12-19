/**
 * @file        tests/unit/android_main.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <system_error>

#include <unistd.h>

#include <catch2/catch_session.hpp>

#include <android/log.h>

#include <rex/platform/file.h>
#include <rex/string/text.h>

namespace {

constexpr const char* kLogTag = "rexglue-tests";

void LogLine(const std::string& text) {
  __android_log_write(ANDROID_LOG_INFO, kLogTag, text.c_str());
}

}  // namespace

/**
 * Runs the Catch2 session with the given command line. SDL calls it on its main thread in an app,
 * and the unit_tests executable calls it from main. In an app the output of the run goes to
 * unit_tests.log in the app root, the exit code to unit_tests.exit, and both paths to logcat.
 */
extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) {
  const bool app = rex::platform::IsPackagedApp();
  std::filesystem::path root;
  if (app) {
    root = rex::platform::GetAppRoot("unit_tests");
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    const std::filesystem::path log = root / "unit_tests.log";
    if (std::freopen(log.c_str(), "w", stdout) != nullptr) {
      std::setvbuf(stdout, nullptr, _IOLBF, 0);
      dup2(fileno(stdout), STDERR_FILENO);
    }
    const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
    LogLine(std::format("executable {}, cwd {}, library folder {}, temp {}, log {}",
                        rex::string::PathToUTF8(rex::platform::GetExecutablePath()),
                        rex::string::PathToUTF8(std::filesystem::current_path(ec)),
                        rex::string::PathToUTF8(rex::platform::GetLibraryFolder()),
                        rex::string::PathToUTF8(temp), rex::string::PathToUTF8(log)));
  }
  const int result = Catch::Session().run(argc, argv);
  if (app) {
    std::fflush(stdout);
    std::ofstream(root / "unit_tests.exit") << result << '\n';
    LogLine(std::format("exit code {}", result));
  }
  return result;
}
