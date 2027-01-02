/**
 * @file        tests/unit/filesystem/write_overlay_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/logging/logger.h>

#include "rex_test.h"

#include "filesystem/fixture.h"
#include "fixture_dir.h"

namespace {

using rex::filesystem::Access;
using rex::filesystem::CodeOf;
using rex::filesystem::Disposition;
using rex::filesystem::FileAttributes;
using rex::filesystem::FileSystemError;
using rex::filesystem::MountFlags;
using rex::filesystem::OpenOptions;
using rex::filesystem::StandardMounts;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::ReadText;
using rex::filesystem::test::WriteHost;
using rex::test::GetFixtureFolder;

constexpr OpenOptions kReadWrite{.access = Access::kReadAccess | Access::kWriteAccess};

std::vector<std::string> Names(Fixture& fixture, std::string_view path) {
  auto list = fixture.GetFileSystem().List(path, "");
  REQUIRE(list);
  std::vector<std::string> names;
  while (auto entry = (*list)->Next()) {
    names.push_back(entry->name);
  }
  std::ranges::sort(names);
  return names;
}

std::string ReadHost(const std::filesystem::path& path) {
  auto bytes = rex::platform::ReadHostFile(path);
  REQUIRE(bytes);
  return {bytes->begin(), bytes->end()};
}

void WriteGuest(rex::filesystem::IFile& file, std::string_view text, rex::u64 offset) {
  REQUIRE(file.Write({reinterpret_cast<const rex::u8*>(text.data()), text.size()}, offset));
}

size_t CountFiles(const std::filesystem::path& folder) {
  size_t count = 0;
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end;
       it.increment(ec)) {
    ++count;
  }
  return count;
}

bool IsMissing(Fixture& fixture, std::string_view path) {
  auto opened = fixture.GetFileSystem().Open(path, {});
  return !opened && CodeOf(opened.error()) == FileSystemError::kNotFound;
}

std::filesystem::path Image() {
  return GetFixtureFolder() / "gdfx.iso";
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Opening a disc image file for write copies nothing",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  { auto opened = Open("game:\\a.txt", kReadWrite); }
  CHECK(CountFiles(folder) == 0);
}

REX_TEST_CASE_METHOD(Fixture, "The first write copies the file and leaves the image unchanged",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  const std::string before = ReadHost(Image());
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  auto early_reader = Open("game:\\a.txt");
  {
    auto writer = Open("game:\\a.txt", kReadWrite);
    WriteGuest(*writer.file, "X", 0);
  }
  CHECK(ReadText(*early_reader.file) == "Xlpha\n");
  CHECK(ReadText(*Open("game:\\a.txt").file) == "Xlpha\n");
  CHECK(ReadHost(folder / "a.txt") == "Xlpha\n");
  CHECK(ReadHost(Image()) == before);
}

REX_TEST_CASE_METHOD(Fixture, "A read handle follows the copy", "[filesystem][write_overlay]") {
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = GetTemp() / "writes",
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  auto reader = Open("game:\\a.txt");
  CHECK(ReadText(*reader.file) == "alpha\n");
  {
    auto writer = Open("game:\\a.txt", kReadWrite);
    WriteGuest(*writer.file, "beta", 0);
    WriteGuest(*writer.file, "!!", 6);
  }
  CHECK(ReadText(*reader.file) == "betaa\n!!");
}

REX_TEST_CASE_METHOD(
    Fixture, "Writes without a write overlay go to the scratch folder and are gone after Clear",
    "[filesystem][write_overlay]") {
  const auto scratch = GetTemp() / "scratch";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = scratch,
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  {
    auto writer = Open("game:\\a.txt", kReadWrite);
    WriteGuest(*writer.file, "X", 0);
  }
  CHECK(ReadHost(scratch / "a.txt") == "Xlpha\n");
  GetFileSystem().Clear();
  CHECK_FALSE(std::filesystem::exists(scratch));

  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = scratch,
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  CHECK(ReadText(*Open("game:\\a.txt").file) == "alpha\n");
}

REX_TEST_CASE_METHOD(Fixture, "A write overlay keeps its files across mounts",
                     "[filesystem][write_overlay]") {
  const StandardMounts mounts{.game_root = Image(),
                              .provider = {},
                              .vfs_overlays = {},
                              .vfs_write_overlay = GetTemp() / "writes",
                              .scratch_root = {},
                              .update_root = {},
                              .game_flags = MountFlags::kNone};
  REQUIRE(GetFileSystem().ConfigureStandardMounts(mounts));
  {
    auto writer = Open("game:\\a.txt", kReadWrite);
    WriteGuest(*writer.file, "X", 0);
  }
  GetFileSystem().Clear();
  REQUIRE(GetFileSystem().ConfigureStandardMounts(mounts));
  CHECK(ReadText(*Open("game:\\a.txt").file) == "Xlpha\n");
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"a.txt", "big.bin", "folder"});
}

REX_TEST_CASE_METHOD(Fixture, "A stale .rexpart file is removed at mount and never listed",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  WriteHost(folder / "a.txt.rexpart", "half");
  WriteHost(folder / "folder" / "c.txt.rexpart", "half");
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  CHECK_FALSE(std::filesystem::exists(folder / "a.txt.rexpart"));
  CHECK_FALSE(std::filesystem::exists(folder / "folder" / "c.txt.rexpart"));
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"a.txt", "big.bin", "folder"});
  CHECK(Names(*this, "game:\\folder") == std::vector<std::string>{"c.txt"});
}

REX_TEST_CASE_METHOD(Fixture, "A deleted image file is not found and is absent from the listing",
                     "[filesystem][write_overlay]") {
  const std::string before = ReadHost(Image());
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = GetTemp() / "writes",
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  REQUIRE(GetFileSystem().Remove("game:\\a.txt"));
  CHECK(IsMissing(*this, "game:\\a.txt"));
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"big.bin", "folder"});
  CHECK(ReadHost(Image()) == before);
}

REX_TEST_CASE_METHOD(Fixture, "A deleted image file can be created again",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  REQUIRE(GetFileSystem().Remove("game:\\a.txt"));
  {
    auto created =
        Open("game:\\a.txt", {.disposition = Disposition::kCreate, .access = Access::kWriteAccess});
    WriteGuest(*created.file, "new", 0);
  }
  CHECK(ReadText(*Open("game:\\a.txt").file) == "new");
  CHECK(ReadHost(folder / "a.txt") == "new");
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"a.txt", "big.bin", "folder"});
}

REX_TEST_CASE_METHOD(
    Fixture,
    "A renamed image file reads its bytes under the new name and is gone under the old name",
    "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  REQUIRE(GetFileSystem().Rename("game:\\a.txt", "game:\\z.txt", false));
  CHECK(ReadText(*Open("game:\\z.txt").file) == "alpha\n");
  CHECK(IsMissing(*this, "game:\\a.txt"));
  CHECK(ReadHost(folder / "z.txt") == "alpha\n");
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"big.bin", "folder", "z.txt"});
}

REX_TEST_CASE_METHOD(Fixture, "A renamed image folder moves its files",
                     "[filesystem][write_overlay]") {
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = GetTemp() / "writes",
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  REQUIRE(GetFileSystem().Rename("game:\\folder", "game:\\moved", false));
  CHECK(ReadText(*Open("game:\\moved\\c.txt").file) == "charlie in folder\n");
  auto old_child = GetFileSystem().Open("game:\\folder\\c.txt", {});
  REQUIRE_FALSE(old_child);
  CHECK(CodeOf(old_child.error()) == FileSystemError::kPathNotFound);
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"a.txt", "big.bin", "moved"});
}

REX_TEST_CASE_METHOD(Fixture, "A renamed image folder logs no filesystem warning",
                     "[filesystem][write_overlay]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 start = sink.GetLatestSequence();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = GetTemp() / "writes",
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  REQUIRE(GetFileSystem().Rename("game:\\folder", "game:\\moved", false));
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(start, entries);
  std::vector<std::string> warnings;
  for (const rex::log::CapturedMessage& entry : entries) {
    if (entry.category == "filesystem" && entry.level >= rex::log::Level::kWarn) {
      warnings.push_back(entry.text);
    }
  }
  CAPTURE(warnings);
  CHECK(warnings.empty());
}

REX_TEST_CASE_METHOD(Fixture, "Deletes persist in a write overlay folder",
                     "[filesystem][write_overlay]") {
  const StandardMounts mounts{.game_root = Image(),
                              .provider = {},
                              .vfs_overlays = {},
                              .vfs_write_overlay = GetTemp() / "writes",
                              .scratch_root = {},
                              .update_root = {},
                              .game_flags = MountFlags::kNone};
  REQUIRE(GetFileSystem().ConfigureStandardMounts(mounts));
  REQUIRE(GetFileSystem().Remove("game:\\a.txt"));
  GetFileSystem().Clear();
  REQUIRE(GetFileSystem().ConfigureStandardMounts(mounts));
  CHECK(IsMissing(*this, "game:\\a.txt"));
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"big.bin", "folder"});
  CHECK(std::filesystem::exists(GetTemp() / "writes" / ".rexwhiteouts"));
}

REX_TEST_CASE_METHOD(Fixture, "Setting attributes copies nothing", "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  {
    auto opened = Open("game:\\a.txt", kReadWrite);
    REQUIRE(opened.file->SetAttributes(FileAttributes::kNormal));
  }
  CHECK(CountFiles(folder) == 0);
}

REX_TEST_CASE_METHOD(Fixture, "Truncating an image file copies nothing",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  const std::string before = ReadHost(Image());
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  {
    auto opened = Open("game:\\big.bin",
                       {.disposition = Disposition::kOverwrite, .access = Access::kWriteAccess});
  }
  CHECK(std::filesystem::file_size(folder / "big.bin") == 0);
  CHECK(ReadText(*Open("game:\\big.bin").file).empty());
  CHECK(ReadHost(Image()) == before);
}

REX_TEST_CASE_METHOD(Fixture, "A disc image with no write folder opens a write request for read",
                     "[filesystem][write_overlay]") {
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  auto opened = Open("game:\\a.txt", {.access = Access::kAllAccess});
  CHECK_FALSE(rex::HasFlags(opened.file->GetAccess(), Access::kWriteData));
  const std::array<rex::u8, 1> patch{'x'};
  CHECK_FALSE(opened.file->Write(patch, 0));
  auto created = GetFileSystem().Open(
      "game:\\new.txt", {.disposition = Disposition::kCreate, .access = Access::kWriteAccess});
  REQUIRE_FALSE(created);
  CHECK(CodeOf(created.error()) == FileSystemError::kAccessDenied);
}

REX_TEST_CASE_METHOD(Fixture, "A package game takes writes the same way",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  const auto package = GetFixtureFolder() / "stfs_con.bin";
  const std::string before = ReadHost(package);
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = package,
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  {
    auto writer = Open("game:\\a.txt", kReadWrite);
    WriteGuest(*writer.file, "X", 0);
  }
  CHECK(ReadText(*Open("game:\\a.txt").file) == "Xlpha\n");
  CHECK(ReadHost(package) == before);
}

REX_TEST_CASE_METHOD(Fixture, "Free space is the volume of the write folder",
                     "[filesystem][write_overlay]") {
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = GetTemp() / "writes",
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  auto volume = GetFileSystem().GetVolume("game:\\");
  REQUIRE(volume);
  CHECK(volume->available_allocation_units > 0);
  CHECK(volume->total_allocation_units >= volume->available_allocation_units);
}

REX_TEST_CASE_METHOD(Fixture, "A game folder ignores the write overlay",
                     "[filesystem][write_overlay]") {
  WriteHost(GetTemp() / "game" / "a.txt", "game alpha");
  const auto folder = GetTemp() / "writes";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = GetTemp() / "game",
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kWritable}));
  {
    auto writer = Open("game:\\a.txt", kReadWrite);
    WriteGuest(*writer.file, "X", 0);
  }
  CHECK(ReadHost(GetTemp() / "game" / "a.txt") == "Xame alpha");
  CHECK_FALSE(std::filesystem::exists(folder));
}

REX_TEST_CASE_METHOD(Fixture, "A folder is removed only after its children in the overlay are",
                     "[filesystem][write_overlay]") {
  const auto folder = GetTemp() / "writes";
  std::filesystem::create_directories(folder / "folder");
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = Image(),
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  auto full = GetFileSystem().Remove("game:\\folder");
  REQUIRE_FALSE(full);
  CHECK(CodeOf(full.error()) == FileSystemError::kDirectoryNotEmpty);
  CHECK(ReadText(*Open("game:\\folder\\c.txt").file) == "charlie in folder\n");

  REQUIRE(GetFileSystem().Remove("game:\\folder\\c.txt"));
  WriteHost(folder / "folder" / "kept.dat", "kept");
  auto hidden = GetFileSystem().Remove("game:\\folder");
  REQUIRE_FALSE(hidden);
  CHECK(CodeOf(hidden.error()) == FileSystemError::kDirectoryNotEmpty);
  CHECK(ReadHost(folder / "folder" / "kept.dat") == "kept");

  std::filesystem::remove(folder / "folder" / "kept.dat");
  WriteHost(folder / "folder" / "c.txt.rexpart", "partial");
  REQUIRE(GetFileSystem().Remove("game:\\folder"));
  CHECK(IsMissing(*this, "game:\\folder"));
  CHECK_FALSE(std::filesystem::exists(folder / "folder"));
}
