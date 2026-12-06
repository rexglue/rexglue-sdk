/**
 * @file        tests/unit/filesystem/memory_layer_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "rex_test.h"

#include "filesystem/fixture.h"
#include "filesystem/memory_layer.h"

namespace {

using rex::u8;
using rex::filesystem::Access;
using rex::filesystem::CodeOf;
using rex::filesystem::Disposition;
using rex::filesystem::FileAttributes;
using rex::filesystem::FileSystemError;
using rex::filesystem::MemoryLayer;
using rex::filesystem::MountFlags;
using rex::filesystem::Opened;
using rex::filesystem::ProviderType;
using rex::filesystem::test::Fixture;

constexpr std::string_view kRoot = "\\Device\\Mem";

void MountMemory(Fixture& fixture, MountFlags flags = MountFlags::kWritable) {
  REQUIRE(fixture.GetFileSystem().Mount(
      {std::string(kRoot), ProviderType::kMemory, {}, flags, {}, {}, {}, {}}));
}

Opened CreateMemoryFile(Fixture& fixture, std::string_view path) {
  return fixture.Open(path, {.disposition = Disposition::kCreate,
                             .access = Access::kReadAccess | Access::kWriteAccess,
                             .create_directory = false,
                             .require_file = true});
}

std::vector<u8> Pattern(size_t size) {
  std::vector<u8> bytes(size);
  for (size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<u8>(i % 251);
  }
  return bytes;
}

std::vector<u8> ReadAll(rex::filesystem::IFile& file, size_t size) {
  std::vector<u8> bytes(size);
  auto read = file.Read(bytes, 0);
  REQUIRE(read);
  CHECK(*read == size);
  return bytes;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A memory mount creates, writes, reads, renames and removes a file",
                     "[filesystem][memory]") {
  MountMemory(*this);
  REQUIRE(GetFileSystem().CreateDirectories("\\Device\\Mem\\a"));
  const std::vector<u8> bytes = Pattern(100000);
  {
    Opened created = CreateMemoryFile(*this, "\\Device\\Mem\\a\\b.bin");
    auto written = created.file->Write(bytes, 0);
    REQUIRE(written);
    CHECK(*written == bytes.size());
  }
  CHECK(ReadAll(*Open("\\Device\\Mem\\a\\b.bin").file, bytes.size()) == bytes);
  REQUIRE(GetFileSystem().Rename("\\Device\\Mem\\a\\b.bin", "\\Device\\Mem\\a\\c.bin", false));
  CHECK(ReadAll(*Open("\\Device\\Mem\\a\\c.bin").file, bytes.size()) == bytes);
  REQUIRE(GetFileSystem().Remove("\\Device\\Mem\\a\\c.bin"));
  auto stat = GetFileSystem().Stat("\\Device\\Mem\\a\\c.bin");
  REQUIRE_FALSE(stat);
  CHECK(CodeOf(stat.error()) == FileSystemError::kNotFound);
}

REX_TEST_CASE_METHOD(Fixture, "A memory file reads zero for bytes that were never written",
                     "[filesystem][memory]") {
  MountMemory(*this);
  Opened created = CreateMemoryFile(*this, "\\Device\\Mem\\sparse.bin");
  const std::array<u8, 4> bytes{1, 2, 3, 4};
  REQUIRE(created.file->Write(bytes, 0x30000));
  std::array<u8, 16> read{};
  read.fill(0xFF);
  auto count = created.file->Read(read, 0x10);
  REQUIRE(count);
  CHECK(*count == read.size());
  CHECK(std::ranges::all_of(read, [](u8 value) { return value == 0; }));
  CHECK(created.file->GetInfo().size == 0x30004);
}

REX_TEST_CASE_METHOD(Fixture,
                     "A name matches in any letter case and keeps the case it was created with",
                     "[filesystem][memory]") {
  MountMemory(*this);
  { Opened created = CreateMemoryFile(*this, "\\Device\\Mem\\Save.DAT"); }
  CHECK(GetFileSystem().Open("\\Device\\Mem\\save.dat", {}));
  auto list = GetFileSystem().List(kRoot, "");
  REQUIRE(list);
  auto entry = (*list)->Next();
  CHECK((entry && entry->name == "Save.DAT"));
}

REX_TEST_CASE_METHOD(Fixture, "A memory file with an open handle cannot be removed",
                     "[filesystem][memory]") {
  MountMemory(*this);
  {
    Opened held = CreateMemoryFile(*this, "\\Device\\Mem\\held.bin");
    auto removed = GetFileSystem().Remove("\\Device\\Mem\\held.bin");
    REQUIRE_FALSE(removed);
    CHECK(CodeOf(removed.error()) == FileSystemError::kAccessDenied);
  }
  CHECK(GetFileSystem().Remove("\\Device\\Mem\\held.bin"));
}

REX_TEST_CASE_METHOD(Fixture, "Ten thousand open handles on a memory file all open",
                     "[filesystem][memory]") {
  MountMemory(*this);
  { Opened created = CreateMemoryFile(*this, "\\Device\\Mem\\many.bin"); }
  std::vector<Opened> handles;
  handles.reserve(10000);
  for (int i = 0; i < 10000; ++i) {
    auto opened = GetFileSystem().Open("\\Device\\Mem\\many.bin", {});
    REQUIRE(opened);
    handles.push_back(std::move(*opened));
  }
  CHECK(handles.size() == 10000);
}

REX_TEST_CASE_METHOD(Fixture, "A memory mount without kWritable opens a write request for read",
                     "[filesystem][memory]") {
  MountMemory(*this, MountFlags::kNone);
  auto created =
      GetFileSystem().Open("\\Device\\Mem\\new.bin", {.disposition = Disposition::kCreate,
                                                      .access = Access::kWriteAccess,
                                                      .create_directory = false,
                                                      .require_file = true});
  CHECK_FALSE(created);
}

REX_TEST_CASE_METHOD(Fixture, "The files of a memory mount are gone after Clear",
                     "[filesystem][memory]") {
  MountMemory(*this);
  {
    Opened created = CreateMemoryFile(*this, "\\Device\\Mem\\gone.bin");
    const std::array<u8, 4> bytes{1, 2, 3, 4};
    REQUIRE(created.file->Write(bytes, 0));
  }
  GetFileSystem().Clear();
  MountMemory(*this);
  CHECK_FALSE(GetFileSystem().Stat("\\Device\\Mem\\gone.bin"));
}

REX_TEST_CASE("A write past the capacity of a memory layer returns kDiskFull",
              "[filesystem][memory]") {
  MemoryLayer layer({.capacity = 0x20000});
  REQUIRE(layer.Create("full.bin", FileAttributes::kNormal));
  {
    auto stream = layer.Open("full.bin", Access::kWriteAccess);
    REQUIRE(stream);
    const std::vector<u8> bytes(0x20000, 0x5A);
    auto written = (*stream)->Write(bytes, 0);
    REQUIRE(written);
    CHECK(*written == bytes.size());
    const std::array<u8, 1> extra{1};
    auto refused = (*stream)->Write(extra, 0x20000);
    REQUIRE_FALSE(refused);
    CHECK(CodeOf(refused.error()) == FileSystemError::kDiskFull);
  }
  REQUIRE(layer.Truncate("full.bin"));
  auto stream = layer.Open("full.bin", Access::kWriteAccess);
  REQUIRE(stream);
  const std::array<u8, 1> extra{1};
  CHECK((*stream)->Write(extra, 0x20000));
}

REX_TEST_CASE("A memory layer reports its volume in units of its cluster size",
              "[filesystem][memory]") {
  const MemoryLayer layer({.capacity = 0x100000, .cluster_size = 0x4000});
  const rex::filesystem::VolumeStat volume = layer.GetVolume();
  CHECK(volume.name == "FATX");
  CHECK(volume.total_allocation_units == 0x40);
  CHECK(volume.sectors_per_allocation_unit == 0x20);
  CHECK(volume.bytes_per_sector == 0x200);
}
