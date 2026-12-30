/**
 * @file        tests/unit/base/host_file_io_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <rex/platform/file.h>
#include <rex/string/text.h>

namespace {

const std::vector<u8>& GetBytes() {
  static const std::vector<u8> kBytes = {10, 11, 12, 13, 14, 15, 16, 17};
  return kBytes;
}

struct HostFileFixture {
  rex::test::TempFolder folder;
  std::filesystem::path path = folder.path / "data.bin";

  HostFileFixture() {
    REQUIRE(rex::platform::WriteHostFile(path, std::span<const u8>(GetBytes())));
  }
};

size_t CountEntries(const std::filesystem::path& folder) {
  size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(folder)) {
    (void)entry;
    ++count;
  }
  return count;
}

}  // namespace

REX_TEST_CASE_METHOD(HostFileFixture, "GetHostFileInfo returns the name and size of a file",
                     "[base][file]") {
  auto info = rex::platform::GetHostFileInfo(path);
  REQUIRE(info);
  CHECK(info->name == "data.bin");
  CHECK(info->size == GetBytes().size());
  CHECK_FALSE(info->is_directory);
}

REX_TEST_CASE_METHOD(HostFileFixture, "GetHostFileInfo reports a folder with a size of 0",
                     "[base][file]") {
  auto info = rex::platform::GetHostFileInfo(folder.path);
  REQUIRE(info);
  CHECK(info->is_directory);
  CHECK(info->size == 0);
}

REX_TEST_CASE_METHOD(HostFileFixture, "GetHostFileInfo of a missing path is an error",
                     "[base][file]") {
  CHECK_FALSE(rex::platform::GetHostFileInfo(folder.path / "missing"));
}

REX_TEST_CASE_METHOD(HostFileFixture, "ReadHostFile reads the whole file by default",
                     "[base][file]") {
  auto read = rex::platform::ReadHostFile(path);
  REQUIRE(read);
  CHECK(*read == GetBytes());
}

REX_TEST_CASE_METHOD(HostFileFixture, "ReadHostFile reads a range from an offset and a length",
                     "[base][file]") {
  auto read = rex::platform::ReadHostFile(path, 2, 3);
  REQUIRE(read);
  CHECK(*read == std::vector<u8>({12, 13, 14}));
}

REX_TEST_CASE_METHOD(HostFileFixture, "ReadHostFile with a length of 0 reads to the end",
                     "[base][file]") {
  auto read = rex::platform::ReadHostFile(path, 5);
  REQUIRE(read);
  CHECK(*read == std::vector<u8>({15, 16, 17}));
}

REX_TEST_CASE_METHOD(HostFileFixture, "ReadHostFile at the end gives an empty vector",
                     "[base][file]") {
  auto read = rex::platform::ReadHostFile(path, GetBytes().size());
  REQUIRE(read);
  CHECK(read->empty());
}

REX_TEST_CASE_METHOD(HostFileFixture, "ReadHostFile past the end is an error", "[base][file]") {
  CHECK_FALSE(rex::platform::ReadHostFile(path, GetBytes().size() + 1));
  CHECK_FALSE(rex::platform::ReadHostFile(folder.path / "missing"));
}

REX_TEST_CASE_METHOD(HostFileFixture, "ReadHostFile with a length past the end is a short read",
                     "[base][file]") {
  auto read = rex::platform::ReadHostFile(path, 6, 100);
  REQUIRE(read);
  CHECK(*read == std::vector<u8>({16, 17}));
}

REX_TEST_CASE_METHOD(HostFileFixture, "WriteHostFile writes text and leaves no temp file",
                     "[base][file]") {
  const auto target = folder.path / "a" / "b" / "text.txt";
  REQUIRE(rex::platform::WriteHostFile(target, std::string_view("hello")));
  auto read = rex::platform::ReadHostFile(target);
  REQUIRE(read);
  CHECK(*read == std::vector<u8>({'h', 'e', 'l', 'l', 'o'}));
  CHECK(CountEntries(target.parent_path()) == 1);
  REQUIRE(rex::platform::WriteHostFile(target, std::span<const u8>()));
  read = rex::platform::ReadHostFile(target);
  REQUIRE(read);
  CHECK(read->empty());
}

REX_TEST_CASE_METHOD(HostFileFixture,
                     "WriteHostFile ignores an existing entry named like a fixed temp file",
                     "[base][file]") {
  const auto target = folder.path / "text.txt";
  std::filesystem::create_directories(target.string() + ".tmp");
  REQUIRE(rex::platform::WriteHostFile(target, std::string_view("hello")));
  auto read = rex::platform::ReadHostFile(target);
  REQUIRE(read);
  CHECK(*read == std::vector<u8>({'h', 'e', 'l', 'l', 'o'}));
}

REX_TEST_CASE_METHOD(HostFileFixture, "WriteHostFile from two threads replaces the file each time",
                     "[base][file]") {
  const auto target = folder.path / "shared.txt";
  std::atomic<u32> failures{0};
  std::mutex error_mutex;
  std::string first_error;
  const auto write = [&](std::string_view text) {
    for (u32 i = 0; i < 50; ++i) {
      if (const auto written = rex::platform::WriteHostFile(target, text); !written) {
        ++failures;
        const std::lock_guard lock(error_mutex);
        if (first_error.empty()) {
          first_error = written.error().GetDescription();
        }
      }
    }
  };
  {
    std::jthread first(write, std::string_view("first"));
    std::jthread second(write, std::string_view("second"));
  }
  INFO("first error " << first_error);
  CHECK(failures == 0);
  auto read = rex::platform::ReadHostFile(target);
  REQUIRE(read);
  const std::string text(read->begin(), read->end());
  CHECK((text == "first" || text == "second"));
  CHECK(CountEntries(folder.path) == 2);
}

REX_TEST_CASE_METHOD(HostFileFixture,
                     "WriteHostFile removes its temporary file when the rename fails",
                     "[base][file]") {
  const auto target = folder.path / "occupied";
  std::filesystem::create_directories(target / "inner");
  CHECK_FALSE(rex::platform::WriteHostFile(target, std::string_view("hello")));
  CHECK(CountEntries(folder.path) == 2);
}

REX_TEST_CASE_METHOD(HostFileFixture, "ResolveEntryCase names the entry the folder holds",
                     "[base][host_file][case]") {
  std::filesystem::create_directories(folder.path / "Save1");
  for (const char* name : {"SAVE1", "Save1", "save1"}) {
    const auto resolved = rex::platform::ResolveEntryCase(folder.path, name);
    CHECK(std::filesystem::exists(resolved));
    CHECK(
        rex::string::utf8_equal_ignore_case(rex::string::PathToUTF8(resolved.filename()), "Save1"));
  }
  CHECK(rex::platform::ResolveEntryCase(folder.path, "save2").filename() == "save2");
  CHECK(rex::platform::ResolveEntryCase(folder.path / "absent", "Anything").filename() ==
        "Anything");
}

REX_TEST_CASE_METHOD(HostFileFixture, "ResolveEntryCase prefers the exact name over a case variant",
                     "[base][host_file][case]") {
  std::filesystem::create_directories(folder.path / "Both");
  std::filesystem::create_directories(folder.path / "both");
  size_t entries = 0;
  for (const auto& entry : std::filesystem::directory_iterator(folder.path)) {
    entries += entry.is_directory() ? 1 : 0;
  }
  if (entries < 2) {
    SKIP("the folder does not distinguish case");
  }
  CHECK(rex::platform::ResolveEntryCase(folder.path, "both").filename() == "both");
  CHECK(rex::platform::ResolveEntryCase(folder.path, "Both").filename() == "Both");
}
