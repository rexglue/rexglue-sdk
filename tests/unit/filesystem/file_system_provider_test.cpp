/**
 * @file        tests/unit/filesystem/file_system_provider_test.cpp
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
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "rex_test.h"

#include <rex/kernel/types/status.h>

#include "filesystem/fixture.h"
#include "filesystem/memory_provider.h"

namespace {

using rex::filesystem::Access;
using rex::filesystem::CodeOf;
using rex::filesystem::FileSystemError;
using rex::filesystem::MountFlags;
using rex::filesystem::MountSource;
using rex::filesystem::OpenOptions;
using rex::filesystem::ProviderType;
using rex::filesystem::ShareAccess;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::MemoryProvider;
using rex::filesystem::test::ReadText;
using rex::filesystem::test::WriteHost;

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

std::shared_ptr<MemoryProvider> MakeTree() {
  auto tree = std::make_shared<MemoryProvider>();
  tree->AddFile("a.txt", "alpha");
  tree->AddFile("folder\\c.txt", "charlie");
  return tree;
}

rex::Error PlainError() {
  return rex::Error{rex::ErrorCategory::kRuntime, "x", 0};
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A provider is mounted at a custom path",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().Mount(
      {"\\Device\\Custom", ProviderType::kProvider, {}, MountFlags::kNone, {}, tree, {}, {}}));
  CHECK(ReadText(*Open("\\Device\\Custom\\a.txt").file) == "alpha");
  CHECK(ReadText(*Open("\\DEVICE\\custom\\FOLDER\\C.TXT").file) == "charlie");
  CHECK(Names(*this, "\\Device\\Custom") == std::vector<std::string>{"a.txt", "folder"});
}

REX_TEST_CASE_METHOD(Fixture, "A provider is the game with an empty game root",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  CHECK(ReadText(*Open("game:\\a.txt").file) == "alpha");
  CHECK(ReadText(*Open("d:\\folder\\c.txt").file) == "charlie");
}

REX_TEST_CASE_METHOD(Fixture, "A provider is a VFS overlay over a game folder",
                     "[filesystem][file_system_provider]") {
  WriteHost(GetTemp() / "game" / "own.txt", "own");
  WriteHost(GetTemp() / "game" / "a.txt", "game alpha");
  auto tree = MakeTree();
  MountSource source;
  source.provider = tree;
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = GetTemp() / "game",
                                                   .provider = {},
                                                   .vfs_overlays = {source},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  CHECK(ReadText(*Open("game:\\a.txt").file) == "alpha");
  CHECK(ReadText(*Open("game:\\own.txt").file) == "own");
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"a.txt", "folder", "own.txt"});

  REQUIRE(GetFileSystem().RemoveVFSOverlay("game:", source));
  CHECK(ReadText(*Open("game:\\a.txt").file) == "game alpha");
}

REX_TEST_CASE_METHOD(Fixture, "A game mount with a scratch folder does not check sharing",
                     "[filesystem][file_system_provider]") {
  WriteHost(GetTemp() / "game" / "a.txt", "alpha");
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = GetTemp() / "game",
                                                   .provider = {},
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = GetTemp() / "scratch",
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  constexpr OpenOptions kExclusiveRead{.access = Access::kReadAccess, .share = ShareAccess::kNone};
  auto first = Open("game:\\a.txt", kExclusiveRead);
  auto second = Open("game:\\a.txt", kExclusiveRead);
  auto writer = Open("game:\\a.txt", {.access = Access::kWriteAccess, .share = ShareAccess::kNone});
  CHECK(ReadText(*second.file) == "alpha");
}

REX_TEST_CASE_METHOD(Fixture, "A file that grew after the mount reports its new size when opened",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  tree->SetBytes("a.txt", "alpha and more");
  auto opened = Open("game:\\a.txt");
  CHECK(opened.file->GetInfo().size == 14);
  CHECK(ReadText(*opened.file) == "alpha and more");
}

REX_TEST_CASE_METHOD(Fixture, "A provider error that BuildError did not make reads as kIO",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));

  tree->FailOpen(PlainError());
  auto opened = GetFileSystem().Open("game:\\a.txt", {});
  REQUIRE_FALSE(opened);
  CHECK(CodeOf(opened.error()) == FileSystemError::kIO);
  CHECK(rex::kernel::ToXStatus(opened.error()) == rex::kernel::X_STATUS_UNSUCCESSFUL);

  tree->FailOpen(std::nullopt);
  tree->FailReads(PlainError());
  auto reader = Open("game:\\a.txt");
  std::array<rex::u8, 4> buffer{};
  auto read = reader.file->Read(buffer, 0);
  REQUIRE_FALSE(read);
  CHECK(CodeOf(read.error()) == FileSystemError::kIO);
  CHECK(rex::kernel::ToXStatus(read.error()) == rex::kernel::X_STATUS_UNSUCCESSFUL);
}

REX_TEST_CASE_METHOD(Fixture, "A provider's kNotFound passes through",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  tree->FailOpen(rex::filesystem::BuildError(FileSystemError::kNotFound, "gone"));
  auto opened = GetFileSystem().Open("game:\\a.txt", {});
  REQUIRE_FALSE(opened);
  CHECK(CodeOf(opened.error()) == FileSystemError::kNotFound);
}

REX_TEST_CASE_METHOD(Fixture, "A late file takes the letter case of the provider",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  tree->AddFile("New.TXT", "late");
  auto opened = Open("game:\\new.txt");
  CHECK(opened.file->GetInfo().name == "New.TXT");
  CHECK(ReadText(*opened.file) == "late");
  const std::vector<std::string> paths = tree->GetOpenedPaths();
  REQUIRE_FALSE(paths.empty());
  CHECK(paths.back() == "New.TXT");
}

REX_TEST_CASE_METHOD(Fixture, "A listed name with a separator is skipped",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  tree->AddListedName("bad\\name");
  tree->AddListedName("..");
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  CHECK(Names(*this, "game:\\") == std::vector<std::string>{"a.txt", "folder"});
}

REX_TEST_CASE_METHOD(Fixture, "A short read fails the copy and leaves no file",
                     "[filesystem][file_system_provider]") {
  auto tree = std::make_shared<MemoryProvider>();
  const std::string bytes(100, 'q');
  tree->AddFile("big.bin", bytes);
  const auto folder = GetTemp() / "writes";
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = folder,
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));

  tree->StopReadsAfter(40);
  {
    auto writer = Open("game:\\big.bin", kReadWrite);
    const std::array<rex::u8, 1> patch{'x'};
    auto written = writer.file->Write(patch, 0);
    REQUIRE_FALSE(written);
    CHECK(CodeOf(written.error()) == FileSystemError::kIO);
  }
  CHECK_FALSE(std::filesystem::exists(folder / "big.bin"));
  CHECK_FALSE(std::filesystem::exists(folder / "big.bin.rexpart"));

  tree->StopReadsAfter(std::nullopt);
  CHECK(ReadText(*Open("game:\\big.bin").file) == bytes);
}

REX_TEST_CASE_METHOD(Fixture, "A read that returns more than the buffer is kIO",
                     "[filesystem][file_system_provider]") {
  auto tree = MakeTree();
  REQUIRE(GetFileSystem().ConfigureStandardMounts({.game_root = {},
                                                   .provider = tree,
                                                   .vfs_overlays = {},
                                                   .vfs_write_overlay = {},
                                                   .scratch_root = {},
                                                   .update_root = {},
                                                   .game_flags = MountFlags::kNone}));
  tree->OverreadBuffers(true);
  auto reader = Open("game:\\a.txt");
  std::array<rex::u8, 4> buffer{};
  auto read = reader.file->Read(buffer, 0);
  REQUIRE_FALSE(read);
  CHECK(CodeOf(read.error()) == FileSystemError::kIO);
}
