/**
 * @file        tests/unit/filesystem/open_node_test.cpp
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

#include <rex/kernel/types/status.h>

#include "rex_test.h"

#include "filesystem/fixture.h"

namespace {

using rex::u8;
using rex::filesystem::Access;
using rex::filesystem::CodeOf;
using rex::filesystem::Disposition;
using rex::filesystem::FileSystemError;
using rex::filesystem::MountFlags;
using rex::filesystem::ProviderType;
using rex::filesystem::ShareAccess;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::ReadText;
using rex::filesystem::test::WriteHost;

constexpr std::string_view kMountPath = "\\OpenRoot";
constexpr std::string_view kPath = "\\OpenRoot\\held.dat";

class OpenRoot : public Fixture {
 public:
  OpenRoot() {
    WriteHost(GetHostPath(), "held");
    REQUIRE(GetFileSystem().Mount({std::string(kMountPath),
                                   ProviderType::kHostDirectory,
                                   GetTemp(),
                                   MountFlags::kWritable,
                                   {},
                                   {},
                                   {},
                                   {}}));
  }

  std::filesystem::path GetHostPath() const { return GetTemp() / "held.dat"; }
};

}  // namespace

REX_TEST_CASE_METHOD(OpenRoot, "A file with an open handle cannot be deleted",
                     "[filesystem][open_node]") {
  auto reader = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});

  auto removed = GetFileSystem().Remove(kPath);
  REQUIRE_FALSE(removed);
  CHECK(CodeOf(removed.error()) == FileSystemError::kAccessDenied);
  CHECK(std::filesystem::exists(GetHostPath()));
  CHECK(ReadText(*reader.file) == "held");

  reader.file.reset();
  CHECK(GetFileSystem().Remove(kPath));
  CHECK_FALSE(std::filesystem::exists(GetHostPath()));
}

REX_TEST_CASE_METHOD(OpenRoot, "Delete on close removes the file at its last close",
                     "[filesystem][open_node]") {
  auto first = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});
  auto second = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});
  REQUIRE(first.file->SetDeleteOnClose(true));

  first.file.reset();
  CHECK(std::filesystem::exists(GetHostPath()));
  second.file.reset();
  CHECK_FALSE(std::filesystem::exists(GetHostPath()));
  CHECK_FALSE(GetFileSystem().GetFileInfo(kPath));
}

REX_TEST_CASE_METHOD(OpenRoot, "A folder marked for deletion takes no new entries",
                     "[filesystem][open_node]") {
  constexpr rex::u32 kStatusDeletePending = 0xC0000056;
  REQUIRE(GetFileSystem().CreateDirectories("\\OpenRoot\\marked"));

  {
    auto marked = Open("\\OpenRoot\\marked");
    REQUIRE(marked.file->SetDeleteOnClose(true));

    const auto opened = GetFileSystem().Open("\\OpenRoot\\marked", {});
    REQUIRE_FALSE(opened);
    CHECK(rex::kernel::ToXStatus(opened.error()) == kStatusDeletePending);
    const auto file =
        GetFileSystem().Open("\\OpenRoot\\marked\\new.dat", {.disposition = Disposition::kCreate});
    REQUIRE_FALSE(file);
    CHECK(rex::kernel::ToXStatus(file.error()) == kStatusDeletePending);
    const auto folder = GetFileSystem().CreateDirectories("\\OpenRoot\\marked\\sub");
    REQUIRE_FALSE(folder);
    CHECK(rex::kernel::ToXStatus(folder.error()) == kStatusDeletePending);
    const auto moved = GetFileSystem().Rename(kPath, "\\OpenRoot\\marked\\held.dat", false);
    REQUIRE_FALSE(moved);
    CHECK(rex::kernel::ToXStatus(moved.error()) == kStatusDeletePending);
  }
  CHECK_FALSE(std::filesystem::exists(GetTemp() / "marked"));
  CHECK(std::filesystem::exists(GetHostPath()));
}

REX_TEST_CASE_METHOD(OpenRoot,
                     "A listing skips no entry when listed entries are removed or renamed",
                     "[filesystem][open_node]") {
  REQUIRE(GetFileSystem().CreateDirectories("\\OpenRoot\\listed"));
  for (const char* name : {"a", "b", "c", "d"}) {
    Open("\\OpenRoot\\listed\\" + std::string(name), {.disposition = Disposition::kCreate});
  }
  auto listing = GetFileSystem().List("\\OpenRoot\\listed", "*");
  REQUIRE(listing);

  std::string renamed;
  while (auto entry = (*listing)->Next()) {
    const std::string path = "\\OpenRoot\\listed\\" + entry->name;
    REQUIRE(GetFileSystem().Rename(path, path + "x", false));
    renamed += entry->name;
  }
  std::ranges::sort(renamed);
  CHECK(renamed == "abcd");

  (*listing)->Restart();
  size_t removed = 0;
  while (auto entry = (*listing)->Next()) {
    REQUIRE(GetFileSystem().Remove("\\OpenRoot\\listed\\" + entry->name));
    ++removed;
  }
  CHECK(removed == 4);
  CHECK(std::filesystem::is_empty(GetTemp() / "listed"));
}

REX_TEST_CASE_METHOD(OpenRoot, "A file removed on the host stays readable through its open handle",
                     "[filesystem][open_node]") {
  auto reader = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});
  std::filesystem::remove(GetHostPath());

  auto created = Open(kPath, {.disposition = Disposition::kOpenIf, .access = Access::kWriteAccess});
  const std::array<u8, 3> payload{'n', 'e', 'w'};
  REQUIRE(created.file->Write(payload, 0));

  CHECK(reader.file->GetInfo().name == "held.dat");
  reader.file.reset();
  created.file.reset();
  auto reopened = Open(kPath);
  reopened.file->Refresh();
  CHECK(ReadText(*reopened.file) == "new");
}

REX_TEST_CASE_METHOD(OpenRoot, "An open file outlives the unmount of its mount",
                     "[filesystem][open_node]") {
  auto reader = Open(kPath, {.disposition = Disposition::kOpen, .access = Access::kReadAccess});
  auto list = GetFileSystem().List(kMountPath, "*");
  REQUIRE(list);

  REQUIRE(GetFileSystem().Unmount(kMountPath));
  CHECK_FALSE(GetFileSystem().GetFileInfo(kPath));

  CHECK(reader.file->GetInfo().name == "held.dat");
  CHECK(ReadText(*reader.file) == "held");
  auto entry = (*list)->Next();
  CHECK((entry && entry->name == "held.dat"));

  GetFileSystem().Clear();
  CHECK(reader.file->GetInfo().absolute_path == "\\OpenRoot\\held.dat");
}

REX_TEST_CASE_METHOD(OpenRoot, "A write keeps the node size current across reopens",
                     "[filesystem][open_node]") {
  constexpr std::string_view kGrowPath = "\\OpenRoot\\grow.dat";
  const std::filesystem::path host_path = GetTemp() / "grow.dat";
  const std::array<u8, 6> first{'a', 'a', 'a', 'a', 'a', 'a'};
  const std::array<u8, 6> second{'b', 'b', 'b', 'b', 'b', 'b'};

  {
    auto created =
        Open(kGrowPath, {.disposition = Disposition::kCreate, .access = Access::kWriteAccess});
    REQUIRE(created.file->Write(first, 0));
    CHECK(created.file->GetInfo().size == first.size());
  }
  {
    auto appender =
        Open(kGrowPath, {.disposition = Disposition::kOpenIf, .access = Access::kWriteAccess});
    const rex::u64 end = appender.file->GetInfo().size;
    CHECK(end == first.size());
    REQUIRE(appender.file->Write(second, end));
    CHECK(appender.file->GetInfo().size == first.size() + second.size());
  }
  CHECK(std::filesystem::file_size(host_path) == first.size() + second.size());
  CHECK(ReadText(*Open(kGrowPath).file) == "aaaaaabbbbbb");

  auto sized = Open(kGrowPath, {.disposition = Disposition::kOpen, .access = Access::kWriteAccess});
  REQUIRE(sized.file->SetLength(4));
  CHECK(sized.file->GetInfo().size == 4);
  REQUIRE(sized.file->SetLength(20));
  CHECK(sized.file->GetInfo().size == 20);
}

REX_TEST_CASE_METHOD(OpenRoot, "Delete on close is refused for what cannot be removed",
                     "[filesystem][open_node]") {
  REQUIRE(GetFileSystem().CreateDirectories("\\OpenRoot\\full\\child"));
  REQUIRE(GetFileSystem().CreateDirectories("\\OpenRoot\\later"));

  {
    auto full = Open("\\OpenRoot\\full");
    auto refused = full.file->SetDeleteOnClose(true);
    REQUIRE_FALSE(refused);
    CHECK(CodeOf(refused.error()) == FileSystemError::kDirectoryNotEmpty);
    CHECK(full.file->SetDeleteOnClose(false));

    auto root = Open(kMountPath);
    auto root_refused = root.file->SetDeleteOnClose(true);
    REQUIRE_FALSE(root_refused);
    CHECK(CodeOf(root_refused.error()) == FileSystemError::kAccessDenied);
    CHECK(root.file->SetDeleteOnClose(false));

    auto later = Open("\\OpenRoot\\later");
    REQUIRE(later.file->SetDeleteOnClose(true));
    std::filesystem::create_directory(GetTemp() / "later" / "child");
  }
  CHECK(std::filesystem::is_directory(GetTemp() / "full" / "child"));
  CHECK(std::filesystem::is_directory(GetTemp() / "later" / "child"));
  std::filesystem::remove(GetTemp() / "later" / "child");
  { auto reopened = Open("\\OpenRoot\\later"); }
  CHECK(std::filesystem::is_directory(GetTemp() / "later"));

  MountTemp("\\ReadRoot", MountFlags::kNone);
  auto read_only = Open("\\ReadRoot\\held.dat");
  auto read_refused = read_only.file->SetDeleteOnClose(true);
  REQUIRE_FALSE(read_refused);
  CHECK(CodeOf(read_refused.error()) == FileSystemError::kAccessDenied);
  CHECK(read_only.file->SetDeleteOnClose(false));
}

REX_TEST_CASE_METHOD(OpenRoot,
                     "A writer and a reader that does not share writes exclude each other",
                     "[filesystem][open_node]") {
  const auto refused = [&](Access access, ShareAccess share) {
    const auto opened = GetFileSystem().Open(kPath, {.access = access, .share = share});
    return !opened && CodeOf(opened.error()) == FileSystemError::kSharingViolation;
  };
  {
    auto first = Open(kPath, {.access = Access::kReadAccess, .share = ShareAccess::kRead});
    auto second = Open(kPath, {.access = Access::kReadAccess, .share = ShareAccess::kRead});
    CHECK(refused(Access::kWriteAccess, ShareAccess::kAll));
    CHECK(refused(Access::kAppendData, ShareAccess::kAll));
    first.file.reset();
    CHECK(refused(Access::kWriteData, ShareAccess::kAll));
  }
  {
    auto writer = Open(kPath, {.access = Access::kWriteAccess});
    CHECK(refused(Access::kReadAccess, ShareAccess::kRead));
    CHECK_FALSE(refused(Access::kReadAccess, ShareAccess::kAll));
  }
  CHECK_FALSE(refused(Access::kWriteAccess, ShareAccess::kNone));
}

REX_TEST_CASE_METHOD(OpenRoot, "An open with no data access is not checked for sharing",
                     "[filesystem][open_node]") {
  auto holder = Open(kPath, {.access = Access::kReadAccess, .share = ShareAccess::kNone});
  auto attributes = Open(kPath, {.access = Access::kNone, .share = ShareAccess::kNone});
  holder.file.reset();
  CHECK(GetFileSystem().Open(kPath, {.access = Access::kReadAccess, .share = ShareAccess::kNone}));
}

REX_TEST_CASE_METHOD(OpenRoot, "A refused overwrite keeps the content", "[filesystem][open_node]") {
  auto reader = Open(kPath, {.access = Access::kReadAccess, .share = ShareAccess::kRead});
  for (const Disposition disposition :
       {Disposition::kSupersede, Disposition::kOverwrite, Disposition::kOverwriteIf}) {
    const auto refused =
        GetFileSystem().Open(kPath, {.disposition = disposition, .access = Access::kWriteAccess});
    REQUIRE_FALSE(refused);
    CHECK(CodeOf(refused.error()) == FileSystemError::kSharingViolation);
  }
  CHECK(ReadText(*reader.file) == "held");
}

REX_TEST_CASE_METHOD(OpenRoot, "A read only mount does not check sharing",
                     "[filesystem][open_node]") {
  MountTemp("\\ReadRoot", MountFlags::kNone);
  auto holder =
      Open("\\ReadRoot\\held.dat", {.access = Access::kReadAccess, .share = ShareAccess::kNone});
  auto reader =
      Open("\\ReadRoot\\held.dat", {.access = Access::kReadAccess, .share = ShareAccess::kNone});
  auto writer =
      Open("\\ReadRoot\\held.dat", {.access = Access::kWriteAccess, .share = ShareAccess::kNone});
  CHECK(ReadText(*writer.file) == "held");
}

REX_TEST_CASE_METHOD(OpenRoot,
                     "A path is not removed or renamed past a handle without delete share",
                     "[filesystem][open_node]") {
  constexpr Access kDelete{0x00010000};
  {
    auto holder = Open(
        kPath, {.access = Access::kReadAccess, .share = ShareAccess::kRead | ShareAccess::kWrite});
    const auto removed = GetFileSystem().Remove(kPath);
    REQUIRE_FALSE(removed);
    CHECK(CodeOf(removed.error()) == FileSystemError::kSharingViolation);
    const auto moved = GetFileSystem().Rename(kPath, "\\OpenRoot\\moved.dat", false);
    REQUIRE_FALSE(moved);
    CHECK(CodeOf(moved.error()) == FileSystemError::kSharingViolation);
    const auto deleting = GetFileSystem().Open(kPath, {.access = kDelete});
    REQUIRE_FALSE(deleting);
    CHECK(CodeOf(deleting.error()) == FileSystemError::kSharingViolation);
  }
  auto sharing = Open(kPath, {.access = Access::kReadAccess});
  CHECK(GetFileSystem().Rename(kPath, "\\OpenRoot\\moved.dat", false));
  CHECK(std::filesystem::exists(GetTemp() / "moved.dat"));
}
