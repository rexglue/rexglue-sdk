/**
 * @file        tests/unit/filesystem/overwrite_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <filesystem>
#include <string_view>

#include "rex_test.h"

#include <rex/filesystem/file_system_error.h>

#include "filesystem/fixture.h"

namespace {

using rex::u8;
using rex::filesystem::Access;
using rex::filesystem::Disposition;
using rex::filesystem::MountFlags;
using rex::filesystem::OpenAction;
using rex::filesystem::ProviderType;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::WriteHost;

constexpr std::string_view kMountPath = "\\TestRoot";
constexpr std::string_view kPath = "test:\\savegame.dat";
constexpr std::string_view kOriginal = "AAAA";

class ScopedRoot : public Fixture {
 public:
  ScopedRoot() {
    WriteHost(GetHostPath(), kOriginal);
    REQUIRE(GetFileSystem().Mount({std::string(kMountPath),
                                   ProviderType::kHostDirectory,
                                   GetTemp(),
                                   MountFlags::kWritable,
                                   {},
                                   {},
                                   {},
                                   {}}));
    REQUIRE(GetFileSystem().AddSymbolicLink("test:", kMountPath));
  }

  std::filesystem::path GetHostPath() const { return GetTemp() / "savegame.dat"; }
};

}  // namespace

REX_TEST_CASE_METHOD(ScopedRoot, "Overwrite truncates in place instead of deleting",
                     "[filesystem][overwrite]") {
  auto reader = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});
  CHECK(reader.action == OpenAction::kOpened);

  auto writer =
      Open(kPath, {.disposition = Disposition::kOverwriteIf, .access = Access::kWriteAccess});
  CHECK(writer.action == OpenAction::kOverwritten);
  CHECK(std::filesystem::file_size(GetHostPath()) == 0);

  const std::array<u8, 1> payload{'B'};
  auto written = writer.file->Write(payload, 0);
  REQUIRE(written);
  CHECK(*written == payload.size());

  std::array<u8, 8> buffer{};
  auto read = reader.file->Read(buffer, 0);
  REQUIRE(read);
  CHECK(*read == payload.size());
  CHECK(buffer[0] == 'B');

  writer.file.reset();
  reader.file.reset();

  CHECK(std::filesystem::exists(GetHostPath()));
  CHECK(std::filesystem::file_size(GetHostPath()) == payload.size());
}

REX_TEST_CASE_METHOD(ScopedRoot, "Supersede of a file held open by a reader keeps the file",
                     "[filesystem][overwrite]") {
  auto reader = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});

  auto writer =
      Open(kPath, {.disposition = Disposition::kSupersede, .access = Access::kWriteAccess});
  CHECK(writer.action == OpenAction::kSuperseded);

  writer.file.reset();
  reader.file.reset();

  CHECK(std::filesystem::exists(GetHostPath()));
}

REX_TEST_CASE_METHOD(ScopedRoot, "A replacing open of a directory keeps the directory",
                     "[filesystem][overwrite]") {
  const std::filesystem::path kept = GetTemp() / "folder" / "kept.dat";
  WriteHost(kept, kOriginal);

  for (const Disposition disposition :
       {Disposition::kSupersede, Disposition::kOverwrite, Disposition::kOverwriteIf}) {
    const auto opened = GetFileSystem().Open(
        "test:\\folder", {.disposition = disposition, .access = Access::kWriteAccess});
    REQUIRE_FALSE(opened);
    CHECK(rex::filesystem::CodeOf(opened.error()) ==
          rex::filesystem::FileSystemError::kIsDirectory);
    CHECK(std::filesystem::file_size(kept) == kOriginal.size());
  }
}
