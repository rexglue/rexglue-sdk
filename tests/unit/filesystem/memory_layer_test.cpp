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
#include <atomic>
#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "rex_test.h"

#include <rex/filesystem/file_system_provider.h>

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
using rex::filesystem::OpenResult;
using rex::filesystem::ProviderType;
using rex::filesystem::test::Fixture;

constexpr std::string_view kRoot = "\\Device\\Mem";

void MountMemory(Fixture& fixture, MountFlags flags = MountFlags::kWritable) {
  REQUIRE(fixture.GetFileSystem().Mount(
      {std::string(kRoot), ProviderType::kMemory, {}, flags, {}, {}, {}, {}}));
}

OpenResult CreateMemoryFile(Fixture& fixture, std::string_view path) {
  return fixture.Open(path, {.disposition = Disposition::kCreate,
                             .access = Access::kReadAccess | Access::kWriteAccess,
                             .require_directory = false,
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
    OpenResult created = CreateMemoryFile(*this, "\\Device\\Mem\\a\\b.bin");
    auto written = created.file->Write(bytes, 0);
    REQUIRE(written);
    CHECK(*written == bytes.size());
  }
  CHECK(ReadAll(*Open("\\Device\\Mem\\a\\b.bin").file, bytes.size()) == bytes);
  REQUIRE(GetFileSystem().Rename("\\Device\\Mem\\a\\b.bin", "\\Device\\Mem\\a\\c.bin", false));
  CHECK(ReadAll(*Open("\\Device\\Mem\\a\\c.bin").file, bytes.size()) == bytes);
  REQUIRE(GetFileSystem().Remove("\\Device\\Mem\\a\\c.bin"));
  auto file_info = GetFileSystem().GetFileInfo("\\Device\\Mem\\a\\c.bin");
  REQUIRE_FALSE(file_info);
  CHECK(CodeOf(file_info.error()) == FileSystemError::kNotFound);
}

REX_TEST_CASE_METHOD(Fixture, "A memory file reads zero for bytes that were never written",
                     "[filesystem][memory]") {
  MountMemory(*this);
  OpenResult created = CreateMemoryFile(*this, "\\Device\\Mem\\sparse.bin");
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
  { OpenResult created = CreateMemoryFile(*this, "\\Device\\Mem\\Save.DAT"); }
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
    OpenResult held = CreateMemoryFile(*this, "\\Device\\Mem\\held.bin");
    auto removed = GetFileSystem().Remove("\\Device\\Mem\\held.bin");
    REQUIRE_FALSE(removed);
    CHECK(CodeOf(removed.error()) == FileSystemError::kAccessDenied);
  }
  CHECK(GetFileSystem().Remove("\\Device\\Mem\\held.bin"));
}

REX_TEST_CASE_METHOD(Fixture, "Ten thousand open handles on a memory file all open",
                     "[filesystem][memory]") {
  MountMemory(*this);
  { OpenResult created = CreateMemoryFile(*this, "\\Device\\Mem\\many.bin"); }
  std::vector<OpenResult> handles;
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
                                                      .require_directory = false,
                                                      .require_file = true});
  CHECK_FALSE(created);
}

REX_TEST_CASE_METHOD(Fixture, "The files of a memory mount are gone after Clear",
                     "[filesystem][memory]") {
  MountMemory(*this);
  {
    OpenResult created = CreateMemoryFile(*this, "\\Device\\Mem\\gone.bin");
    const std::array<u8, 4> bytes{1, 2, 3, 4};
    REQUIRE(created.file->Write(bytes, 0));
  }
  GetFileSystem().Clear();
  MountMemory(*this);
  CHECK_FALSE(GetFileSystem().GetFileInfo("\\Device\\Mem\\gone.bin"));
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
  const rex::filesystem::VolumeInfo volume = layer.GetVolume();
  CHECK(volume.name == "FATX");
  CHECK(volume.total_allocation_units == 0x40);
  CHECK(volume.sectors_per_allocation_unit == 0x20);
  CHECK(volume.bytes_per_sector == 0x200);
}

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kLocked = "\\Device\\Mem\\locked.bin";

/** A tree of one file whose reads wait until the test releases them. */
class HeldReadProvider final : public rex::filesystem::IFileSystemProvider {
 public:
  std::atomic<bool> entered{false};
  std::atomic<bool> released{false};

  [[nodiscard]] rex::Result<rex::filesystem::FileInfo> GetFileInfo(std::string_view path) override {
    rex::filesystem::FileInfo info;
    if (path.empty()) {
      info.attributes = FileAttributes::kDirectory;
      return info;
    }
    info.name = "held.bin";
    info.attributes = FileAttributes::kNormal;
    info.size = 1;
    return info;
  }

  [[nodiscard]] rex::Result<std::vector<rex::filesystem::FileInfo>> List(
      std::string_view path) override {
    (void)path;
    REX_TRY(rex::filesystem::FileInfo info, GetFileInfo("held.bin"));
    return std::vector<rex::filesystem::FileInfo>{info};
  }

  [[nodiscard]] rex::Result<std::unique_ptr<rex::filesystem::IFileReader>> Open(
      std::string_view path) override {
    (void)path;
    return std::unique_ptr<rex::filesystem::IFileReader>(std::make_unique<Reader>(*this));
  }

 private:
  class Reader final : public rex::filesystem::IFileReader {
   public:
    explicit Reader(HeldReadProvider& owner) : owner_(owner) {}

    [[nodiscard]] rex::u64 GetSize() const override { return 1; }

    [[nodiscard]] rex::Result<size_t> Read(std::span<u8> buffer, rex::u64 offset) override {
      (void)offset;
      owner_.entered = true;
      owner_.entered.notify_all();
      owner_.released.wait(false);
      buffer[0] = 1;
      return size_t{1};
    }

   private:
    HeldReadProvider& owner_;
  };
};

void CreateLockedFile(Fixture& fixture) {
  MountMemory(fixture);
  OpenResult created = CreateMemoryFile(fixture, kLocked);
  const std::array<u8, 4> bytes{1, 2, 3, 4};
  REQUIRE(created.file->Write(bytes, 0));
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "A mount lock taken twice by one thread needs two releases before another "
                     "thread takes it",
                     "[filesystem][memory]") {
  MountMemory(*this);
  REQUIRE(GetFileSystem().LockMount(kRoot));
  REQUIRE(GetFileSystem().LockMount(kRoot));
  std::atomic<bool> taken{false};
  bool locked = false;
  bool unlocked = false;
  std::jthread other([&] {
    locked = GetFileSystem().LockMount(kRoot).has_value();
    taken = true;
    unlocked = GetFileSystem().UnlockMount(kRoot).has_value();
  });
  REQUIRE(GetFileSystem().UnlockMount(kRoot));
  std::this_thread::sleep_for(50ms);
  CHECK_FALSE(taken);
  REQUIRE(GetFileSystem().UnlockMount(kRoot));
  other.join();
  CHECK(taken);
  CHECK(locked);
  CHECK(unlocked);
}

REX_TEST_CASE_METHOD(Fixture, "Clear wakes a thread that waits for a mount lock",
                     "[filesystem][memory]") {
  MountMemory(*this);
  REQUIRE(GetFileSystem().LockMount(kRoot));
  std::atomic<bool> returned{false};
  FileSystemError code = FileSystemError::kNone;
  std::jthread other([&] {
    auto locked = GetFileSystem().LockMount(kRoot);
    code = locked ? FileSystemError::kNone : CodeOf(locked.error());
    returned = true;
  });
  std::this_thread::sleep_for(50ms);
  CHECK_FALSE(returned);
  GetFileSystem().Clear();
  other.join();
  CHECK(returned);
  CHECK(code == FileSystemError::kNoMount);
}

REX_TEST_CASE_METHOD(Fixture, "Another thread's open waits while a mount lock is held",
                     "[filesystem][memory]") {
  CreateLockedFile(*this);
  REQUIRE(GetFileSystem().LockMount(kRoot));
  std::atomic<bool> opened{false};
  bool succeeded = false;
  std::jthread other([&] {
    succeeded = GetFileSystem().Open(kLocked, {}).has_value();
    opened = true;
  });
  std::this_thread::sleep_for(50ms);
  CHECK_FALSE(opened);
  REQUIRE(GetFileSystem().UnlockMount(kRoot));
  other.join();
  CHECK(opened);
  CHECK(succeeded);
}

REX_TEST_CASE_METHOD(Fixture,
                     "Another thread's read of an open file waits while a mount lock is held",
                     "[filesystem][memory]") {
  CreateLockedFile(*this);
  OpenResult reader = Open(kLocked);
  REQUIRE(GetFileSystem().LockMount(kRoot));
  std::atomic<bool> read{false};
  size_t count = 0;
  std::jthread other([&] {
    std::array<u8, 4> bytes{};
    auto result = reader.file->Read(bytes, 0);
    count = result ? *result : 0;
    read = true;
  });
  std::this_thread::sleep_for(50ms);
  CHECK_FALSE(read);
  REQUIRE(GetFileSystem().UnlockMount(kRoot));
  other.join();
  CHECK(read);
  CHECK(count == 4);
}

REX_TEST_CASE_METHOD(Fixture,
                     "The thread that holds a mount lock opens, writes and lists the mount",
                     "[filesystem][memory]") {
  CreateLockedFile(*this);
  REQUIRE(GetFileSystem().LockMount(kRoot));
  REQUIRE(GetFileSystem().LockMount("\\Device\\Mem"));
  {
    OpenResult opened = Open(kLocked, {.disposition = Disposition::kOpen,
                                       .access = Access::kReadAccess | Access::kWriteAccess,
                                       .require_directory = false,
                                       .require_file = true});
    const std::array<u8, 2> bytes{5, 6};
    CHECK(opened.file->Write(bytes, 4));
    CHECK(opened.file->GetInfo().size == 6);
  }
  CHECK(GetFileSystem().GetFileInfo(kLocked));
  CHECK(GetFileSystem().List(kRoot, ""));
  CHECK(GetFileSystem().UnlockMount(kRoot));
  CHECK(GetFileSystem().UnlockMount(kRoot));
}

REX_TEST_CASE_METHOD(Fixture,
                     "An operation that waits for a mount lock returns kNoMount after an unmount",
                     "[filesystem][memory]") {
  CreateLockedFile(*this);
  REQUIRE(GetFileSystem().LockMount(kRoot));
  std::atomic<bool> returned{false};
  FileSystemError code = FileSystemError::kNone;
  std::jthread other([&] {
    auto info = GetFileSystem().GetFileInfo(kLocked);
    code = info ? FileSystemError::kNone : CodeOf(info.error());
    returned = true;
  });
  std::this_thread::sleep_for(50ms);
  CHECK_FALSE(returned);
  REQUIRE(GetFileSystem().Unmount(kRoot));
  other.join();
  CHECK(returned);
  CHECK(code == FileSystemError::kNoMount);
}

REX_TEST_CASE_METHOD(Fixture, "A mount lock waits for a read in flight on another thread",
                     "[filesystem][memory]") {
  auto tree = std::make_shared<HeldReadProvider>();
  REQUIRE(GetFileSystem().Mount(
      {"\\Device\\Held", ProviderType::kProvider, {}, MountFlags::kNone, {}, tree, {}, {}}));
  OpenResult reader = Open("\\Device\\Held\\held.bin");
  size_t count = 0;
  std::jthread read_thread([&] {
    std::array<u8, 1> bytes{};
    auto result = reader.file->Read(bytes, 0);
    count = result ? *result : 0;
  });
  tree->entered.wait(false);
  std::atomic<bool> locked{false};
  bool lock_result = false;
  bool unlock_result = false;
  std::jthread lock_thread([&] {
    lock_result = GetFileSystem().LockMount("\\Device\\Held").has_value();
    locked = true;
    locked.notify_all();
    unlock_result = GetFileSystem().UnlockMount("\\Device\\Held").has_value();
  });
  std::this_thread::sleep_for(50ms);
  CHECK_FALSE(locked);
  tree->released = true;
  tree->released.notify_all();
  read_thread.join();
  lock_thread.join();
  CHECK(count == 1);
  CHECK(locked);
  CHECK(lock_result);
  CHECK(unlock_result);
}

REX_TEST_CASE_METHOD(Fixture, "A memory directory with a child cannot be removed",
                     "[filesystem][memory]") {
  MountMemory(*this);
  REQUIRE(GetFileSystem().CreateDirectories("\\Device\\Mem\\a\\b"));

  auto removed = GetFileSystem().Remove("\\Device\\Mem\\a");
  REQUIRE_FALSE(removed);
  CHECK(CodeOf(removed.error()) == FileSystemError::kDirectoryNotEmpty);
  CHECK(GetFileSystem().GetFileInfo("\\Device\\Mem\\a\\b"));

  REQUIRE(GetFileSystem().Remove("\\Device\\Mem\\a\\b"));
  CHECK(GetFileSystem().Remove("\\Device\\Mem\\a"));
}
