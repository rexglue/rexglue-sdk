/**
 * @file        tests/unit/filesystem/file_system_test.cpp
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
#include <string>
#include <string_view>
#include <vector>

#include "rex_test.h"

#include "filesystem/fixture.h"
#include "fixture_dir.h"

namespace {

using rex::u8;
using rex::filesystem::Access;
using rex::filesystem::CodeOf;
using rex::filesystem::Disposition;
using rex::filesystem::FileAttributes;
using rex::filesystem::FileSystemError;
using rex::filesystem::MountFlags;
using rex::filesystem::OpenAction;
using rex::filesystem::OpenOptions;
using rex::filesystem::ProviderType;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::ReadText;
using rex::filesystem::test::WriteHost;
using rex::test::GetFixtureFolder;

constexpr std::string_view kRoot = "\\Device\\Test";

constexpr OpenOptions kReadWrite{.disposition = Disposition::kOpen,
                                 .access = Access::kReadAccess | Access::kWriteAccess,
                                 .require_directory = false,
                                 .require_file = false};

void ConfigureMounts(Fixture& fixture) {
  std::filesystem::create_directories(fixture.GetTemp() / "game");
  REQUIRE(fixture.GetFileSystem().ConfigureStandardMounts({.game_root = fixture.GetTemp() / "game",
                                                           .provider = {},
                                                           .vfs_overlays = {},
                                                           .vfs_write_overlay = {},
                                                           .scratch_root = {},
                                                           .update_root = {},
                                                           .game_flags = MountFlags::kNone}));
}

FileSystemError OpenError(Fixture& fixture, std::string_view path, const OpenOptions& options) {
  auto opened = fixture.GetFileSystem().Open(path, options);
  REQUIRE_FALSE(opened);
  return CodeOf(opened.error());
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Canonical paths name the same file", "[filesystem][paths]") {
  WriteHost(GetTemp() / "folder" / "c.txt", "charlie");
  MountTemp(kRoot);
  for (std::string_view path :
       {"\\Device\\Test\\folder\\c.txt", "\\Device\\Test\\.\\folder\\c.txt",
        "\\Device\\Test\\folder\\..\\folder\\c.txt", "\\Device\\Test\\\\folder\\\\c.txt",
        "\\Device\\Test/folder/c.txt", "\\DEVICE\\test\\FOLDER\\C.TXT"}) {
    INFO(path);
    auto opened = Open(path);
    CHECK(ReadText(*opened.file) == "charlie");
    CHECK(opened.file->GetInfo().absolute_path == "\\Device\\Test\\folder\\c.txt");
  }
}

REX_TEST_CASE_METHOD(Fixture, "Links substitute by prefix and repeat", "[filesystem][links]") {
  WriteHost(GetTemp() / "a.txt", "alpha");
  MountTemp(kRoot);
  REQUIRE(GetFileSystem().AddSymbolicLink("inner:", kRoot));
  REQUIRE(GetFileSystem().AddSymbolicLink("outer:", "inner:"));

  CHECK(ReadText(*Open("inner:\\a.txt").file) == "alpha");
  CHECK(ReadText(*Open("outer:\\a.txt").file) == "alpha");
  CHECK(ReadText(*Open("OUTER:\\A.TXT").file) == "alpha");

  CHECK(GetFileSystem().FindSymbolicLink("Inner:\\a.txt") == std::string(kRoot));
  CHECK(GetFileSystem().FindSymbolicLink("elsewhere:\\a.txt") == std::nullopt);

  auto again = GetFileSystem().AddSymbolicLink("inner:", "\\Device\\Other");
  REQUIRE_FALSE(again);
  CHECK(CodeOf(again.error()) == FileSystemError::kExists);
  CHECK(GetFileSystem().FindSymbolicLink("inner:") == std::string(kRoot));

  REQUIRE(GetFileSystem().RemoveSymbolicLink("INNER:"));
  CHECK(GetFileSystem().FindSymbolicLink("inner:") == std::nullopt);
  auto missing = GetFileSystem().RemoveSymbolicLink("inner:");
  REQUIRE_FALSE(missing);
  CHECK(CodeOf(missing.error()) == FileSystemError::kNotFound);
  CHECK(OpenError(*this, "outer:\\a.txt", {}) == FileSystemError::kNoMount);
}

REX_TEST_CASE_METHOD(Fixture, "Links and mounts match whole path components",
                     "[filesystem][links]") {
  WriteHost(GetTemp() / "a.txt", "alpha");
  MountTemp("\\Device\\Cdrom0");
  REQUIRE(GetFileSystem().AddSymbolicLink("cd:", "\\Device\\Cdrom0"));

  CHECK(ReadText(*Open("\\Device\\Cdrom0\\a.txt").file) == "alpha");
  CHECK(ReadText(*Open("cd:\\a.txt").file) == "alpha");
  CHECK(OpenError(*this, "\\Device\\Cdrom01\\a.txt", {}) == FileSystemError::kNoMount);
  CHECK(GetFileSystem().FindSymbolicLink("cdx:\\a.txt") == std::nullopt);

  auto again = GetFileSystem().AddSymbolicLink("CD:", "\\Device\\Other");
  REQUIRE_FALSE(again);
  CHECK(CodeOf(again.error()) == FileSystemError::kExists);
}

REX_TEST_CASE_METHOD(Fixture, "The link with the longest name wins", "[filesystem][links]") {
  WriteHost(GetTemp() / "outer" / "x.txt", "from outer");
  WriteHost(GetTemp() / "inner" / "x.txt", "from inner");
  REQUIRE(GetFileSystem().Mount({"\\Device\\One",
                                 ProviderType::kHostDirectory,
                                 GetTemp() / "outer",
                                 MountFlags::kNone,
                                 {},
                                 {},
                                 {},
                                 {}}));
  REQUIRE(GetFileSystem().Mount({"\\Device\\Two",
                                 ProviderType::kHostDirectory,
                                 GetTemp() / "inner",
                                 MountFlags::kNone,
                                 {},
                                 {},
                                 {},
                                 {}}));
  REQUIRE(GetFileSystem().AddSymbolicLink("a:", "\\Device\\One"));
  REQUIRE(GetFileSystem().AddSymbolicLink("a:\\b", "\\Device\\Two"));

  CHECK(ReadText(*Open("a:\\x.txt").file) == "from outer");
  CHECK(ReadText(*Open("a:\\b\\x.txt").file) == "from inner");
  CHECK(GetFileSystem().FindSymbolicLink("a:\\b\\x.txt") == "\\Device\\Two");
  CHECK(GetFileSystem().FindSymbolicLink("a:\\c\\x.txt") == "\\Device\\One");
}

REX_TEST_CASE_METHOD(Fixture, "A link that never ends is kInvalidPath", "[filesystem][links]") {
  MountTemp(kRoot);
  REQUIRE(GetFileSystem().AddSymbolicLink("loop:", "loop:\\again"));
  CHECK(OpenError(*this, "loop:\\a.txt", {}) == FileSystemError::kInvalidPath);
}

REX_TEST_CASE_METHOD(Fixture, "The mount with the longest path wins", "[filesystem][mounts]") {
  WriteHost(GetTemp() / "outer" / "B" / "x.txt", "from outer");
  WriteHost(GetTemp() / "inner" / "x.txt", "from inner");
  REQUIRE(GetFileSystem().Mount({"\\Device\\A",
                                 ProviderType::kHostDirectory,
                                 GetTemp() / "outer",
                                 MountFlags::kNone,
                                 {},
                                 {},
                                 {},
                                 {}}));
  REQUIRE(GetFileSystem().Mount({"\\Device\\A\\B",
                                 ProviderType::kHostDirectory,
                                 GetTemp() / "inner",
                                 MountFlags::kNone,
                                 {},
                                 {},
                                 {},
                                 {}}));
  CHECK(ReadText(*Open("\\Device\\A\\B\\x.txt").file) == "from inner");

  auto duplicate = GetFileSystem().Mount({"\\Device\\A",
                                          ProviderType::kHostDirectory,
                                          GetTemp() / "inner",
                                          MountFlags::kNone,
                                          {},
                                          {},
                                          {},
                                          {}});
  REQUIRE_FALSE(duplicate);
  CHECK(CodeOf(duplicate.error()) == FileSystemError::kMountExists);

  REQUIRE(GetFileSystem().GetMounts().size() == 2);
  CHECK(GetFileSystem().GetMounts()[0].path == "\\Device\\A");

  REQUIRE(GetFileSystem().Unmount("\\Device\\A"));
  CHECK(ReadText(*Open("\\Device\\A\\B\\x.txt").file) == "from inner");
  auto gone = GetFileSystem().Unmount("\\Device\\A");
  REQUIRE_FALSE(gone);
  CHECK(CodeOf(gone.error()) == FileSystemError::kNoMount);
}

REX_TEST_CASE_METHOD(Fixture, "Mount and Unmount compare the mount path without case",
                     "[filesystem][mounts][case]") {
  REQUIRE(GetFileSystem().Mount({"\\Device\\Harddisk0\\Partition1",
                                 ProviderType::kHostDirectory,
                                 GetTemp(),
                                 MountFlags::kNone,
                                 {},
                                 {},
                                 {},
                                 {}}));
  auto duplicate = GetFileSystem().Mount({"\\DEVICE\\HARDDISK0\\PARTITION1",
                                          ProviderType::kHostDirectory,
                                          GetTemp(),
                                          MountFlags::kNone,
                                          {},
                                          {},
                                          {},
                                          {}});
  REQUIRE_FALSE(duplicate);
  CHECK(CodeOf(duplicate.error()) == FileSystemError::kMountExists);
  CHECK(GetFileSystem().GetMounts().size() == 1);

  REQUIRE(GetFileSystem().Unmount("\\device\\harddisk0\\partition1"));
  CHECK(GetFileSystem().GetMounts().empty());
}

REX_TEST_CASE_METHOD(Fixture, "Dispositions against present and absent files",
                     "[filesystem][open]") {
  WriteHost(GetTemp() / "present.txt", "data");
  MountTemp(kRoot);
  const std::string present = "\\Device\\Test\\present.txt";
  const std::string absent = "\\Device\\Test\\absent.txt";
  auto reset = [&] {
    WriteHost(GetTemp() / "present.txt", "data");
    std::filesystem::remove(GetTemp() / "absent.txt");
  };
  auto open = [&](const std::string& path, Disposition disposition) {
    return GetFileSystem().Open(path, {.disposition = disposition, .access = Access::kAllAccess});
  };

  struct Row {
    Disposition disposition;
    bool present_ok;
    OpenAction present_action;
    bool absent_ok;
    FileSystemError absent_error;
  };
  const Row rows[] = {
      {Disposition::kSupersede, true, OpenAction::kSuperseded, true, FileSystemError::kNotFound},
      {Disposition::kOpen, true, OpenAction::kOpened, false, FileSystemError::kNotFound},
      {Disposition::kCreate, false, OpenAction::kOpened, true, FileSystemError::kNotFound},
      {Disposition::kOpenIf, true, OpenAction::kOpened, true, FileSystemError::kNotFound},
      {Disposition::kOverwrite, true, OpenAction::kOverwritten, false, FileSystemError::kNotFound},
      {Disposition::kOverwriteIf, true, OpenAction::kOverwritten, true, FileSystemError::kNotFound},
  };
  for (const Row& row : rows) {
    INFO(static_cast<int>(row.disposition));
    reset();
    auto on_present = open(present, row.disposition);
    if (row.present_ok) {
      REQUIRE(on_present);
      CHECK(on_present->action == row.present_action);
      const bool kept = row.present_action == OpenAction::kOpened;
      CHECK(std::filesystem::file_size(GetTemp() / "present.txt") == (kept ? 4u : 0u));
    } else {
      REQUIRE_FALSE(on_present);
      CHECK(CodeOf(on_present.error()) == FileSystemError::kExists);
    }
    on_present = {};

    auto on_absent = open(absent, row.disposition);
    if (row.absent_ok) {
      REQUIRE(on_absent);
      CHECK(on_absent->action == OpenAction::kCreated);
      CHECK(std::filesystem::exists(GetTemp() / "absent.txt"));
    } else {
      REQUIRE_FALSE(on_absent);
      CHECK(CodeOf(on_absent.error()) == row.absent_error);
      CHECK_FALSE(std::filesystem::exists(GetTemp() / "absent.txt"));
    }
  }
}

REX_TEST_CASE_METHOD(Fixture, "A missing folder is kPathNotFound and a missing file is kNotFound",
                     "[filesystem][open]") {
  WriteHost(GetTemp() / "dir" / "inside.txt", "alpha");
  WriteHost(GetTemp() / "plain.txt", "beta");
  MountTemp(kRoot);
  const std::string missing_folder = "\\Device\\Test\\gone\\file.txt";
  const std::string deep_folder = "\\Device\\Test\\gone\\deeper\\file.txt";
  const std::string through_file = "\\Device\\Test\\plain.txt\\file.txt";
  const std::string missing_file = "\\Device\\Test\\dir\\none.txt";

  for (const Disposition disposition :
       {Disposition::kOpen, Disposition::kOverwrite, Disposition::kCreate, Disposition::kOpenIf}) {
    INFO(static_cast<int>(disposition));
    const OpenOptions options{.disposition = disposition, .access = Access::kWriteAccess};
    CHECK(OpenError(*this, missing_folder, options) == FileSystemError::kPathNotFound);
    CHECK(OpenError(*this, deep_folder, options) == FileSystemError::kPathNotFound);
    CHECK(OpenError(*this, through_file, options) == FileSystemError::kPathNotFound);
  }
  CHECK(OpenError(*this, missing_file, {}) == FileSystemError::kNotFound);
  CHECK(OpenError(*this, missing_file, {.disposition = Disposition::kOverwrite}) ==
        FileSystemError::kNotFound);
  CHECK_FALSE(std::filesystem::exists(GetTemp() / "gone"));

  CHECK(CodeOf(GetFileSystem().GetFileInfo(missing_folder).error()) ==
        FileSystemError::kPathNotFound);
  CHECK(CodeOf(GetFileSystem().GetFileInfo(deep_folder).error()) == FileSystemError::kPathNotFound);
  CHECK(CodeOf(GetFileSystem().GetFileInfo(through_file).error()) ==
        FileSystemError::kPathNotFound);
  CHECK(CodeOf(GetFileSystem().GetFileInfo(missing_file).error()) == FileSystemError::kNotFound);
  CHECK(CodeOf(GetFileSystem().List("\\Device\\Test\\gone\\sub", "").error()) ==
        FileSystemError::kPathNotFound);
  CHECK(CodeOf(GetFileSystem().Remove(missing_folder).error()) == FileSystemError::kPathNotFound);
  CHECK(CodeOf(GetFileSystem().Remove(missing_file).error()) == FileSystemError::kNotFound);

  auto root = Open("\\Device\\Test\\dir", {});
  CHECK(CodeOf(GetFileSystem().OpenRelative(*root.file, "gone\\file.txt", {}).error()) ==
        FileSystemError::kPathNotFound);
  CHECK(CodeOf(GetFileSystem().OpenRelative(*root.file, "none.txt", {}).error()) ==
        FileSystemError::kNotFound);
}

REX_TEST_CASE_METHOD(Fixture, "Open creates files and directories in present parents",
                     "[filesystem][open]") {
  MountTemp(kRoot);
  const OpenOptions create{.disposition = Disposition::kCreate, .access = Access::kWriteAccess};
  CHECK(OpenError(*this, "\\Device\\Test\\one\\two\\file.txt", create) ==
        FileSystemError::kPathNotFound);
  REQUIRE(GetFileSystem().CreateDirectories("\\Device\\Test\\one\\two"));
  auto file = Open("\\Device\\Test\\one\\two\\file.txt", create);
  CHECK(file.action == OpenAction::kCreated);
  CHECK(std::filesystem::is_regular_file(GetTemp() / "one" / "two" / "file.txt"));

  auto folder = Open("\\Device\\Test\\made",
                     {.disposition = Disposition::kCreate, .require_directory = true});
  CHECK(std::filesystem::is_directory(GetTemp() / "made"));
  CHECK(rex::HasFlags(folder.file->GetInfo().attributes,
                      rex::filesystem::FileAttributes::kDirectory));
}

REX_TEST_CASE_METHOD(Fixture, "require_file refuses a directory", "[filesystem][open]") {
  std::filesystem::create_directories(GetTemp() / "folder");
  MountTemp(kRoot);
  CHECK(OpenError(*this, "\\Device\\Test\\folder", {.require_file = true}) ==
        FileSystemError::kIsDirectory);
  CHECK(Open("\\Device\\Test\\folder").file->GetInfo().name == "folder");
}

REX_TEST_CASE_METHOD(Fixture, "require_directory refuses a file", "[filesystem][open]") {
  WriteHost(GetTemp() / "a.txt", "alpha");
  MountTemp(kRoot);
  CHECK(OpenError(*this, "\\Device\\Test\\a.txt", {.require_directory = true}) ==
        FileSystemError::kNotDirectory);
}

REX_TEST_CASE_METHOD(Fixture, "A write on a read only mount opens for read", "[filesystem][open]") {
  WriteHost(GetTemp() / "a.txt", "alpha");
  REQUIRE(GetFileSystem().Mount({std::string(kRoot),
                                 ProviderType::kHostDirectory,
                                 GetTemp(),
                                 MountFlags::kNone,
                                 {},
                                 {},
                                 {},
                                 {}}));
  auto opened = Open("\\Device\\Test\\a.txt", {.access = Access::kAllAccess});
  CHECK_FALSE(rex::HasFlags(opened.file->GetAccess(), Access::kWriteData));
  CHECK(ReadText(*opened.file) == "alpha");
  const std::array<rex::u8, 1> patch{'x'};
  CHECK_FALSE(opened.file->Write(patch, 0));
  CHECK(OpenError(*this, "\\Device\\Test\\new.txt",
                  {.disposition = Disposition::kCreate, .access = Access::kWriteAccess}) ==
        FileSystemError::kAccessDenied);
}

REX_TEST_CASE_METHOD(Fixture, "OpenRelative opens and creates below an open directory",
                     "[filesystem][open]") {
  WriteHost(GetTemp() / "folder" / "c.txt", "charlie");
  MountTemp(kRoot);
  auto root = Open("\\Device\\Test\\folder");
  auto child = GetFileSystem().OpenRelative(*root.file, "c.txt", {});
  REQUIRE(child);
  CHECK(ReadText(*child->file) == "charlie");

  auto created = GetFileSystem().OpenRelative(
      *root.file, "d.txt", {.disposition = Disposition::kCreate, .access = Access::kWriteAccess});
  REQUIRE(created);
  CHECK(std::filesystem::exists(GetTemp() / "folder" / "d.txt"));
}

REX_TEST_CASE_METHOD(Fixture, "GetFileInfo, List, CreateDirectories, Rename and Remove",
                     "[filesystem][paths]") {
  WriteHost(GetTemp() / "a.txt", "alpha");
  WriteHost(GetTemp() / "b.bin", "bravo");
  MountTemp(kRoot);

  auto info = GetFileSystem().GetFileInfo("\\Device\\Test\\a.txt");
  REQUIRE(info);
  CHECK(info->size == 5);
  CHECK(info->name == "a.txt");
  auto missing = GetFileSystem().GetFileInfo("\\Device\\Test\\none.txt");
  REQUIRE_FALSE(missing);
  CHECK(CodeOf(missing.error()) == FileSystemError::kNotFound);

  auto list = GetFileSystem().List(kRoot, "*.txt");
  REQUIRE(list);
  std::vector<std::string> names;
  while (auto entry = (*list)->Next()) {
    names.push_back(entry->name);
  }
  CHECK(names == std::vector<std::string>{"a.txt"});
  auto not_directory = GetFileSystem().List("\\Device\\Test\\a.txt", "");
  REQUIRE_FALSE(not_directory);
  CHECK(CodeOf(not_directory.error()) == FileSystemError::kNotDirectory);

  REQUIRE(GetFileSystem().CreateDirectories("\\Device\\Test\\x\\y"));
  REQUIRE(GetFileSystem().CreateDirectories("\\Device\\Test\\x\\y"));
  CHECK(std::filesystem::is_directory(GetTemp() / "x" / "y"));

  REQUIRE(GetFileSystem().Rename("\\Device\\Test\\b.bin", "\\Device\\Test\\x\\moved.bin", false));
  CHECK(std::filesystem::exists(GetTemp() / "x" / "moved.bin"));
  CHECK_FALSE(std::filesystem::exists(GetTemp() / "b.bin"));

  auto full = GetFileSystem().Remove("\\Device\\Test\\x");
  REQUIRE_FALSE(full);
  CHECK(CodeOf(full.error()) == FileSystemError::kDirectoryNotEmpty);
  CHECK(std::filesystem::exists(GetTemp() / "x" / "moved.bin"));
  CHECK(std::filesystem::is_directory(GetTemp() / "x" / "y"));

  REQUIRE(GetFileSystem().Remove("\\Device\\Test\\x\\moved.bin"));
  REQUIRE(GetFileSystem().Remove("\\Device\\Test\\x\\y"));
  REQUIRE(GetFileSystem().Remove("\\Device\\Test\\x"));
  CHECK_FALSE(std::filesystem::exists(GetTemp() / "x"));
  auto root = GetFileSystem().Remove(kRoot);
  REQUIRE_FALSE(root);
  CHECK(CodeOf(root.error()) == FileSystemError::kAccessDenied);
}

REX_TEST_CASE("Standard mounts serve game, d, update and the Harddisk0 mounts",
              "[filesystem][mounts]") {
  Fixture fixture;
  WriteHost(fixture.GetTemp() / "game" / "default.xex", "xex");
  WriteHost(fixture.GetTemp() / "update" / "patch.bin", "patch");
  const std::filesystem::path game_root = fixture.GetTemp() / "game";
  const std::filesystem::path update_root = fixture.GetTemp() / "update";
  REQUIRE(fixture.GetFileSystem().ConfigureStandardMounts({.game_root = game_root,
                                                           .provider = {},
                                                           .vfs_overlays = {},
                                                           .vfs_write_overlay = {},
                                                           .scratch_root = {},
                                                           .update_root = update_root,
                                                           .game_flags = MountFlags::kNone}));

  CHECK(ReadText(*fixture.Open("game:\\default.xex").file) == "xex");
  CHECK(ReadText(*fixture.Open("d:\\default.xex").file) == "xex");
  CHECK(ReadText(*fixture.Open("update:\\patch.bin").file) == "patch");
  CHECK(fixture.GetFileSystem().GetMounts().size() == 5);
  CHECK(OpenError(fixture, "game:\\new.txt",
                  {.disposition = Disposition::kCreate, .access = Access::kWriteAccess}) ==
        FileSystemError::kAccessDenied);

  REQUIRE(fixture.GetFileSystem().ConfigureStandardMounts({.game_root = game_root,
                                                           .provider = {},
                                                           .vfs_overlays = {},
                                                           .vfs_write_overlay = {},
                                                           .scratch_root = {},
                                                           .update_root = {},
                                                           .game_flags = MountFlags::kNone}));
  CHECK(fixture.GetFileSystem().GetMounts().size() == 4);
  CHECK(fixture.GetFileSystem().FindSymbolicLink("update:\\patch.bin") == std::nullopt);

  auto missing =
      fixture.GetFileSystem().ConfigureStandardMounts({.game_root = fixture.GetTemp() / "missing",
                                                       .provider = {},
                                                       .vfs_overlays = {},
                                                       .vfs_write_overlay = {},
                                                       .scratch_root = {},
                                                       .update_root = {},
                                                       .game_flags = MountFlags::kNone});
  REQUIRE_FALSE(missing);
  CHECK(CodeOf(missing.error()) == FileSystemError::kNotFound);
}

REX_TEST_CASE("the game partition is read only", "[filesystem][mounts]") {
  Fixture fixture;
  std::filesystem::create_directories(fixture.GetTemp() / "game");
  REQUIRE(fixture.GetFileSystem().ConfigureStandardMounts({.game_root = fixture.GetTemp() / "game",
                                                           .provider = {},
                                                           .vfs_overlays = {},
                                                           .vfs_write_overlay = {},
                                                           .scratch_root = {},
                                                           .update_root = {},
                                                           .game_flags = MountFlags::kNone}));
  auto created = fixture.GetFileSystem().Open(
      "game:\\new.txt", {.disposition = Disposition::kCreate, .access = Access::kWriteAccess});
  CHECK_FALSE(created);
  CHECK_FALSE(std::filesystem::exists(fixture.GetTemp() / "game" / "new.txt"));
}

REX_TEST_CASE("Partition0 reads zero bytes and reads back a write at an offset",
              "[filesystem][mounts]") {
  Fixture fixture;
  ConfigureMounts(fixture);
  auto opened = fixture.Open("\\Device\\Harddisk0\\Partition0", kReadWrite);
  std::vector<u8> read(0x400, 0xFF);
  auto count = opened.file->Read(read, 0x800);
  REQUIRE(count);
  CHECK(*count == 0x400);
  CHECK(std::ranges::all_of(read, [](u8 value) { return value == 0; }));
  const std::vector<u8> written(0x400, 0xA5);
  auto wrote = opened.file->Write(written, 0x800);
  REQUIRE(wrote);
  CHECK(*wrote == 0x400);
  REQUIRE(opened.file->Read(read, 0x800));
  CHECK(read == written);
  CHECK(opened.file->GetInfo().size == 0x80000);
}

REX_TEST_CASE("A cache partition opens as raw bytes and lists as a folder",
              "[filesystem][mounts]") {
  Fixture fixture;
  ConfigureMounts(fixture);
  {
    auto opened = fixture.Open("\\Device\\Harddisk0\\Cache0", kReadWrite);
    std::vector<u8> written(0x1000);
    for (size_t i = 0; i < written.size(); ++i) {
      written[i] = static_cast<u8>(i * 7);
    }
    auto wrote = opened.file->Write(written, 0x1000);
    REQUIRE(wrote);
    CHECK(*wrote == written.size());
    std::vector<u8> read(written.size());
    auto count = opened.file->Read(read, 0x1000);
    REQUIRE(count);
    CHECK(*count == read.size());
    CHECK(read == written);
  }
  auto info = fixture.GetFileSystem().GetFileInfo("\\Device\\Harddisk0\\Cache0");
  REQUIRE(info);
  CHECK(rex::HasFlags(info->attributes, FileAttributes::kDirectory));
  {
    auto created = fixture.Open("\\Device\\Harddisk0\\Cache0\\f.bin",
                                {.disposition = Disposition::kCreate,
                                 .access = Access::kReadAccess | Access::kWriteAccess,
                                 .require_directory = false,
                                 .require_file = true});
    CHECK(created.action == OpenAction::kCreated);
  }
  auto list = fixture.GetFileSystem().List("\\Device\\Harddisk0\\Cache0", "");
  REQUIRE(list);
  std::vector<std::string> names;
  while (auto entry = (*list)->Next()) {
    names.push_back(entry->name);
  }
  CHECK(names == std::vector<std::string>{"f.bin"});
  CHECK_FALSE(fixture.GetFileSystem().GetFileInfo("\\Device\\Harddisk0\\Cache1\\f.bin"));
}

REX_TEST_CASE("A FATX header in the raw bytes of a cache partition sets its cluster size",
              "[filesystem][mounts]") {
  Fixture fixture;
  ConfigureMounts(fixture);
  auto before = fixture.GetFileSystem().GetVolume("\\Device\\Harddisk0\\Cache0");
  REQUIRE(before);
  CHECK(before->sectors_per_allocation_unit == 0x20);
  auto opened = fixture.Open("\\Device\\Harddisk0\\Cache0", kReadWrite);
  const std::array<u8, 12> header{'X', 'T', 'A', 'F', 0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0x80};
  REQUIRE(opened.file->Write(header, 0));
  auto after = fixture.GetFileSystem().GetVolume("\\Device\\Harddisk0\\Cache0");
  REQUIRE(after);
  CHECK(after->sectors_per_allocation_unit == 0x80);
  CHECK(after->bytes_per_sector == 0x200);
  CHECK(after->total_allocation_units == 0x8000);
}

REX_TEST_CASE("The standard mounts create no cache link", "[filesystem][mounts]") {
  Fixture fixture;
  ConfigureMounts(fixture);
  CHECK(fixture.GetFileSystem().FindSymbolicLink("cache:\\x") == std::nullopt);
  auto info = fixture.GetFileSystem().GetFileInfo("cache:\\x");
  REQUIRE_FALSE(info);
  CHECK(CodeOf(info.error()) == FileSystemError::kNoMount);
}

REX_TEST_CASE("A raw write past the size of a cache partition returns kDiskFull",
              "[filesystem][mounts]") {
  Fixture fixture;
  ConfigureMounts(fixture);
  auto opened = fixture.Open("\\Device\\Harddisk0\\Cache0", kReadWrite);
  const std::array<u8, 1> byte{1};
  auto wrote = opened.file->Write(byte, 0x80000000);
  REQUIRE_FALSE(wrote);
  CHECK(CodeOf(wrote.error()) == FileSystemError::kDiskFull);
}

REX_TEST_CASE_METHOD(Fixture, "The root of a mount that no other mount covers opens",
                     "[filesystem]") {
  REQUIRE(GetFileSystem().Mount(
      {"\\Device\\Top", ProviderType::kMemory, {}, MountFlags::kWritable, {}, {}, {}, {}}));
  CHECK(GetFileSystem().Open("\\Device\\Top", {}));
}

REX_TEST_CASE_METHOD(Fixture, "A memory mount keeps the STFS flag it is given", "[filesystem]") {
  REQUIRE(GetFileSystem().Mount({"\\Device\\Memory",
                                 ProviderType::kMemory,
                                 {},
                                 MountFlags::kWritable | MountFlags::kSTFS,
                                 {},
                                 {},
                                 {},
                                 {}}));
  const auto mounts = GetFileSystem().GetMounts();
  REQUIRE(mounts.size() == 1);
  CHECK(mounts.front().flags == (MountFlags::kWritable | MountFlags::kSTFS));
}

REX_TEST_CASE("Standard mounts serve a disc image as game and d", "[filesystem][mounts]") {
  Fixture fixture;
  REQUIRE(
      fixture.GetFileSystem().ConfigureStandardMounts({.game_root = GetFixtureFolder() / "gdfx.iso",
                                                       .provider = {},
                                                       .vfs_overlays = {},
                                                       .vfs_write_overlay = {},
                                                       .scratch_root = {},
                                                       .update_root = {},
                                                       .game_flags = MountFlags::kWritable}));

  CHECK(ReadText(*fixture.Open("game:\\a.txt").file) == "alpha\n");
  CHECK(ReadText(*fixture.Open("d:\\folder\\c.txt").file) == "charlie in folder\n");
  const auto mounts = fixture.GetFileSystem().GetMounts();
  REQUIRE(mounts.size() == 4);
  CHECK(mounts.front().type == ProviderType::kDiscImage);
  CHECK(mounts.front().flags == MountFlags::kNone);
  CHECK(OpenError(fixture, "game:\\new.txt",
                  {.disposition = Disposition::kCreate, .access = Access::kWriteAccess}) ==
        FileSystemError::kAccessDenied);
}

REX_TEST_CASE("Standard mounts serve a package as game and d", "[filesystem][mounts]") {
  Fixture fixture;
  REQUIRE(fixture.GetFileSystem().ConfigureStandardMounts(
      {.game_root = GetFixtureFolder() / "stfs_con.bin",
       .provider = {},
       .vfs_overlays = {},
       .vfs_write_overlay = {},
       .scratch_root = {},
       .update_root = {},
       .game_flags = MountFlags::kWritable}));

  CHECK(ReadText(*fixture.Open("game:\\a.txt").file) == "alpha\n");
  CHECK(ReadText(*fixture.Open("d:\\folder\\c.txt").file) == "charlie in folder\n");
  const auto mounts = fixture.GetFileSystem().GetMounts();
  REQUIRE(mounts.size() == 4);
  CHECK(mounts.front().type == ProviderType::kSTFS);
  CHECK(mounts.front().flags == MountFlags::kSTFS);
  CHECK(OpenError(fixture, "game:\\new.txt",
                  {.disposition = Disposition::kCreate, .access = Access::kWriteAccess}) ==
        FileSystemError::kAccessDenied);
}

REX_TEST_CASE("Standard mounts serve update from a package or a disc image",
              "[filesystem][mounts]") {
  Fixture fixture;
  WriteHost(fixture.GetTemp() / "game" / "default.xex", "xex");
  const std::filesystem::path game_root = fixture.GetTemp() / "game";
  for (const char* image : {"stfs_con.bin", "gdfx.iso"}) {
    INFO(image);
    REQUIRE(
        fixture.GetFileSystem().ConfigureStandardMounts({.game_root = game_root,
                                                         .provider = {},
                                                         .vfs_overlays = {},
                                                         .vfs_write_overlay = {},
                                                         .scratch_root = {},
                                                         .update_root = GetFixtureFolder() / image,
                                                         .game_flags = MountFlags::kNone}));
    CHECK(ReadText(*fixture.Open("update:\\a.txt").file) == "alpha\n");
    CHECK(ReadText(*fixture.Open("update:\\folder\\c.txt").file) == "charlie in folder\n");
    CHECK(OpenError(fixture, "update:\\new.txt",
                    {.disposition = Disposition::kCreate, .access = Access::kWriteAccess}) ==
          FileSystemError::kAccessDenied);
  }

  WriteHost(fixture.GetTemp() / "other.bin", "not an image, but long enough to be mapped");
  REQUIRE(fixture.GetFileSystem().ConfigureStandardMounts(
      {.game_root = game_root,
       .provider = {},
       .vfs_overlays = {},
       .vfs_write_overlay = {},
       .scratch_root = {},
       .update_root = fixture.GetTemp() / "other.bin",
       .game_flags = MountFlags::kNone}));
  CHECK(fixture.GetFileSystem().FindSymbolicLink("update:\\a.txt") == std::nullopt);
  CHECK(fixture.GetFileSystem().GetMounts().size() == 4);
}

REX_TEST_CASE("Standard mounts refuse a game file that is not a container",
              "[filesystem][mounts]") {
  Fixture fixture;
  WriteHost(fixture.GetTemp() / "default.xex", "not a disc image, but long enough to be mapped");
  auto mounted = fixture.GetFileSystem().ConfigureStandardMounts(
      {.game_root = fixture.GetTemp() / "default.xex",
       .provider = {},
       .vfs_overlays = {},
       .vfs_write_overlay = {},
       .scratch_root = {},
       .update_root = {},
       .game_flags = MountFlags::kNone});
  REQUIRE_FALSE(mounted);
  CHECK(CodeOf(mounted.error()) == FileSystemError::kCorrupt);
  CHECK(mounted.error().message.find("game_data_root") != std::string::npos);
  CHECK(mounted.error().message.find("STFS, SVOD or GDFX") != std::string::npos);
  CHECK(fixture.GetFileSystem().GetMounts().empty());
}
