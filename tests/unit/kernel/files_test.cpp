/**
 * @file        tests/unit/kernel/files_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <rex/filesystem/mount.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/filesystem/file_system.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/types/content.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/io.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/module.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/object/kernel_thread.h>

#include "filesystem/memory_provider.h"
#include "fixture_dir.h"
#include "kernel_fixture.h"
#include "kernel/title_state.h"
#include "xam/xam_state.h"
#include "elapsed.h"

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kInvalidHandle = rex::kernel::X_STATUS_INVALID_HANDLE;
constexpr u32 kReadWriteAccess = 0xC0100000;
constexpr u16 kOrdinalIoCompletionType = 0x0036;
constexpr u16 kOrdinalIoFileType = 0x003E;

u32 ExportedType(Caller& c, u16 ordinal) {
  auto& runtime = c.GetRuntime();
  const auto kernel_module = runtime.GetModuleRegistry().FindKernelModule("xboxkrnl.exe");
  if (!kernel_module) {
    FAIL("the kernel module is not registered");
    return 0;
  }
  auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(*kernel_module);
  REQUIRE(module);
  return module->GetVariable(ordinal);
}

u32 HeaderType(Caller& c, u32 body) {
  auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
  return *memory->TranslateVirtual<const be_u32*>(body - 8);
}

bool ObjectAlive(Caller& c, u32 address) {
  return static_cast<bool>(c.GetRuntime().GetObjectTable().GetByAddress(address));
}

void MountScratch(KernelFixture& fixture) {
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system);
  REQUIRE(file_system->Mount({"\\Device\\Scratch",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "scratch",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("scratch:", "\\Device\\Scratch"));
}

void WriteScratch(const std::filesystem::path& root, const char* name, std::streamsize size) {
  std::filesystem::create_directories(root / "scratch");
  std::ofstream out(root / "scratch" / name, std::ios::binary);
  const std::string bytes(static_cast<size_t>(size), 'x');
  out.write(bytes.data(), size);
}

std::atomic<u32> g_apc_calls;
std::atomic<u32> g_apc_context;
std::atomic<u32> g_apc_status_block;

u32 RecordingAPC(Caller& c) {
  g_apc_calls = 0;
  g_apc_context = 0xFFFFFFFF;
  g_apc_status_block = 0;
  return StateOf(c.GetRuntime())
      .GetFunctionDispatcher()
      ->AllocateThunk(
          +[](PPCContext& ctx, u8*) {
            ++g_apc_calls;
            g_apc_context = ctx.r3.u32;
            g_apc_status_block = ctx.r4.u32;
            ctx.r3.u64 = 0;
          },
          0);
}

u32 NewEvent(Caller& c) {
  const u32 event_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0);
  return c.Load32(event_ptr);
}

u32 DeliverAPCs(Caller& c) {
  const u32 event = NewEvent(c);
  const u32 result = c.Kernel("NtWaitForSingleObjectEx", {event, 1, 1, c.AllocQuad(-10000)});
  c.Kernel("NtClose", {event});
  return result;
}
}  // namespace

REX_TEST_CASE("files: an allocation size only truncates below the end of file", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "a.bin", 16); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\a.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(8);
    c.Store64(info, 4096);
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 8, rex::kernel::XFileAllocationInformation}) == 0);
    c.Store64(info, 8);
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 8, rex::kernel::XFileAllocationInformation}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "a.bin") == 8);
}

REX_TEST_CASE("files: a flush reaches the file and fails on a bad handle", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "f.bin", 16); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\f.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtFlushBuffersFile", {handle, status_block}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtFlushBuffersFile", {handle, status_block}) == kInvalidHandle);
  });
}

REX_TEST_CASE("files: a rename onto a file needs replace existing", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "r1.bin", 16);
    WriteScratch(root, "r2.bin", 4);
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\r1.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    constexpr std::string_view kTarget = "scratch:\\r2.bin";
    const u32 info = c.Alloc(16);
    c.Store32(info, 0);
    c.Store32(info + 4, 0);
    c.Store32(info + 8, static_cast<u32>(kTarget.size() << 16 | kTarget.size()));
    c.Store32(info + 12, c.AllocString(kTarget));
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 16, rex::kernel::XFileRenameInformation}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_COLLISION);
    c.Store32(info, 1);
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 16, rex::kernel::XFileRenameInformation}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK_FALSE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "r1.bin"));
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "r2.bin") == 16);
}

REX_TEST_CASE("files: create accepts ; and = and rename rejects them", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "n.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    for (const char* name : {"scratch:\\a;b.bin", "scratch:\\a=b.bin"}) {
      CHECK(c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, c.AllocAttributes(name),
                                      status_block, 0, 0, 3, 2, 0x20}) == 0);
      CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
    }
    CHECK(c.Kernel("NtCreateFile",
                   {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\a+b.bin"),
                    status_block, 0, 0, 3, 2, 0x20}) == rex::kernel::X_STATUS_OBJECT_NAME_INVALID);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\n.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(16);
    for (const std::string_view target :
         {"scratch:\\a;b.bin", "scratch:\\a=b.bin", "scratch:\\a+b.bin"}) {
      c.Store32(info, 1);
      c.Store32(info + 4, 0);
      c.Store32(info + 8, static_cast<u32>(target.size() << 16 | target.size()));
      c.Store32(info + 12, c.AllocString(target));
      CHECK(c.Kernel("NtSetInformationFile",
                     {handle, status_block, info, 16, rex::kernel::XFileRenameInformation}) ==
            rex::kernel::X_STATUS_OBJECT_NAME_INVALID);
    }
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an allocation size above the end of file keeps the size", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "b.bin", 16); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\b.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(8);
    c.Store64(info, 4096);
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 8, rex::kernel::XFileAllocationInformation}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "b.bin") == 16);
}

REX_TEST_CASE("files: create, positioned read, end of file and closed handle", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "data.bin", std::ios::binary);
    const char bytes[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    out.write(bytes, sizeof(bytes));
  });
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(
        c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("game:\\data.bin"),
                                  status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 buffer = c.Alloc(16);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, 8, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(status_block + 4) == 8);
    CHECK(c.Load32(buffer) == 0x00010203);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, 8, c.AllocQuad(8)}) == 0);
    CHECK(c.Load32(buffer) == 0x08090A0B);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, 8, c.AllocQuad(16)}) ==
          rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, 8, c.AllocQuad(0)}) ==
          kInvalidHandle);
  });
}

REX_TEST_CASE("files: missing file", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECK(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("game:\\missing.bin"),
                                    status_block, 0, 0, 3, 1, 0x20}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
  });
}

REX_TEST_CASE("files: NtOpenFile takes the share access and then the open options",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directory(root / "folder");
    std::ofstream out(root / "data.bin", std::ios::binary);
    out.put(0);
  });
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kShareRead = 1;
    constexpr u32 kSynchronousIoNonAlert = 0x20;
    constexpr u32 kNonDirectoryFile = 0x40;
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECK(c.Kernel("NtOpenFile", {handle_ptr, 0x80100000, c.AllocAttributes("game:\\folder"),
                                  status_block, kShareRead, kNonDirectoryFile}) ==
          rex::kernel::X_STATUS_FILE_IS_A_DIRECTORY);
    CHECKED_ELSE(c.Kernel("NtOpenFile",
                          {handle_ptr, 0x80100000, c.AllocAttributes("game:\\data.bin"),
                           status_block, kShareRead, kSynchronousIoNonAlert | kNonDirectoryFile}) ==
                 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  });
}

REX_TEST_CASE("files: a missing folder or device is path not found", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    const u32 info = c.Alloc(56);
    for (const char* path : {"game:\\gone\\missing.bin", "game:\\gone\\deeper\\missing.bin",
                             "nodevice:\\missing.bin"}) {
      INFO(path);
      CHECK(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes(path), status_block,
                                      0, 0, 3, 1, 0x20}) ==
            rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND);
      CHECK(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes(path), status_block,
                                      0, 0, 3, 2, 0x20}) ==
            rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND);
      CHECK(c.Kernel("NtQueryFullAttributesFile", {c.AllocAttributes(path), info}) ==
            rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND);
    }
    CHECK(c.Kernel("NtQueryFullAttributesFile", {c.AllocAttributes("game:\\missing.bin"), info}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
  });
}

REX_TEST_CASE("files: symbolic link and directory calls report the console statuses",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 link = c.AllocAttributes("nolink:");
    c.Store32(link + 8, 0x40);
    CHECK(c.Kernel("NtOpenSymbolicLinkObject", {handle_ptr, link}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);

    const u32 target = c.Alloc(12);
    CHECK(c.Kernel("NtQuerySymbolicLinkObject", {0x1234, target, 0}) == kInvalidHandle);

    const u32 scratch = c.AllocAttributes("scratch:");
    c.Store32(scratch + 8, 0x40);
    REQUIRE(c.Kernel("NtOpenSymbolicLinkObject", {handle_ptr, scratch}) == 0);
    const u32 symlink = c.Load32(handle_ptr);
    const u32 text = c.Alloc(32);
    const u32 return_length = c.Alloc(4);
    c.Store32(text + 8, 0xCDCDCDCD);
    c.Store32(target, 8);
    c.Store32(target + 4, text);
    CHECK(c.Kernel("NtQuerySymbolicLinkObject", {symlink, target, return_length}) ==
          rex::kernel::X_STATUS_BUFFER_TOO_SMALL);
    CHECK(c.Load32(target) == 0x00080008);
    CHECK(c.Load32(return_length) == 15);
    CHECK(c.Load32(text + 8) == 0xCDCDCDCD);
    c.Store32(target, 32);
    CHECK(c.Kernel("NtQuerySymbolicLinkObject", {symlink, target, 0}) == 0);
    CHECK(c.Load32(target) == 0x000F0020);
    CHECK(c.Kernel("NtClose", {symlink}) == 0);

    const u32 status_block = c.Alloc(8);
    const u32 info = c.Alloc(0x100);
    CHECK(c.Kernel("NtQueryDirectoryFile", {0x1234, 0, 0, 0, status_block, info, 0x100, 0, 0}) ==
          kInvalidHandle);

    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\s.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 file = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtQuerySymbolicLinkObject", {file, target, 0}) ==
          rex::kernel::X_STATUS_OBJECT_TYPE_MISMATCH);
    CHECK(c.Kernel("NtClose", {file}) == 0);
  });
}

REX_TEST_CASE("files: a directory query with no match is no such file only when it starts",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "q.bin", 4);
    std::filesystem::create_directories(root / "scratch" / "empty");
    std::filesystem::create_directories(root / "scratch" / "long");
    std::ofstream(root / "scratch" / "long" / "abcdefghij.bin");
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    const u32 info = c.Alloc(0x100);
    const auto open_directory = [&](const char* path) {
      CHECKED_ELSE(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes(path),
                                             status_block, 0, 0, 3, 1, 0x1}) == 0) {
        FAIL_CHECK("the check above failed");
        return u32{0};
      }
      return c.Load32(handle_ptr);
    };
    const auto query = [&](u32 directory, u32 restart) {
      return c.Kernel("NtQueryDirectoryFile",
                      {directory, 0, 0, 0, status_block, info, 0x100, 0, restart});
    };

    const u32 empty = open_directory("scratch:\\empty");
    if (empty == 0) {
      return;
    }
    CHECK(query(empty, 0) == rex::kernel::X_STATUS_NO_SUCH_FILE);
    CHECK(query(empty, 0) == rex::kernel::X_STATUS_NO_MORE_FILES);
    CHECK(c.Kernel("NtClose", {empty}) == 0);

    const u32 full = open_directory("scratch:\\");
    if (full == 0) {
      return;
    }
    CHECK(query(full, 0) == 0);
    u32 guard = 0;
    while (query(full, 0) == 0 && ++guard < 16) {}
    CHECK(query(full, 0) == rex::kernel::X_STATUS_NO_MORE_FILES);
    CHECK(query(full, 1) == 0);
    CHECK(c.Kernel("NtClose", {full}) == 0);

    const auto query_mask = [&](u32 directory, const char* mask, u32 restart) {
      const u32 name = c.Load32(c.AllocAttributes(mask) + 4);
      return c.Kernel("NtQueryDirectoryFile",
                      {directory, 0, 0, 0, status_block, info, 0x100, name, restart});
    };
    const u32 masked = open_directory("scratch:\\");
    if (masked == 0) {
      return;
    }
    CHECK(query_mask(masked, "q.bin", 0) == 0);
    CHECK(query_mask(masked, "long", 0) == rex::kernel::X_STATUS_NO_MORE_FILES);
    CHECK(query_mask(masked, "long", 1) == 0);
    CHECK(c.Load32(info + 0x40) == 0x712E6269);
    CHECK(c.Kernel("NtClose", {masked}) == 0);

    const u32 long_named = open_directory("scratch:\\long");
    if (long_named == 0) {
      return;
    }
    const u32 event = NewEvent(c);
    c.Store32(info + 0x48, 0xCDCDCDCD);
    CHECK(c.Kernel("NtQueryDirectoryFile", {long_named, event, 0, 0, status_block, info, 0x4A, 0,
                                            0}) == rex::kernel::X_STATUS_BUFFER_OVERFLOW);
    CHECK(c.Load32(status_block) == rex::kernel::X_STATUS_BUFFER_OVERFLOW);
    CHECK(c.Load32(status_block + 4) == 0x48);
    CHECK(c.Load32(info + 0x3C) == 14);
    CHECK(c.Load32(info + 0x40) == 0x61626364);
    CHECK(c.Load32(info + 0x44) == 0x65666768);
    CHECK(c.Load32(info + 0x48) == 0xCDCDCDCD);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(query(long_named, 0) == rex::kernel::X_STATUS_NO_MORE_FILES);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {long_named}) == 0);
  });
}

REX_TEST_CASE("files: XexLoadImage reports the open status of a missing module",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 hmodule_ptr = c.Alloc(4);
    CHECK(c.Kernel("XexLoadImage", {c.AllocString("game:\\absent.xex"), 8, 0, hmodule_ptr}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
    CHECK(c.Kernel("XexLoadImage", {c.AllocString("game:\\gone\\absent.xex"), 8, 0, hmodule_ptr}) ==
          rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND);
    CHECK(c.Kernel("XexLoadImage", {c.AllocString("nodevice:\\absent.xex"), 8, 0, hmodule_ptr}) ==
          rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND);
    CHECK(c.Load32(hmodule_ptr) == 0);
  });
}

REX_TEST_CASE("io completion: set remove and timeout", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 port_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateIoCompletion", {port_ptr, 0x1F0003, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 port = c.Load32(port_ptr);
    const u32 key = c.Alloc(4);
    const u32 context = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECK(c.Kernel("NtRemoveIoCompletion", {port, key, context, status_block, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtSetIoCompletion", {port, 11, 22, 0, 33}) == 0);
    CHECK(c.Kernel("NtRemoveIoCompletion", {port, key, context, status_block, c.AllocQuad(0)}) ==
          0);
    CHECK(c.Load32(key) == 11);
    CHECK(c.Load32(context) == 22);
    CHECK(c.Load32(status_block + 4) == 33);
    // A relative timeout is negative and waits its whole length on an empty port.
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("NtRemoveIoCompletion",
                   {port, key, context, status_block, c.AllocQuad(-500000)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(rex::test::MillisSince(start) >= 40);
    CHECK(c.Kernel("NtClose", {port}) == 0);
  });
}

REX_TEST_CASE("files: a completion port packet carries the context or the overlapped block",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "c.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = RecordingAPC(c);
    const u32 port_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateIoCompletion", {port_ptr, 0x1F0003, 0, 1}) == 0);
    const u32 port = c.Load32(port_ptr);
    const u32 handle_ptr = c.Alloc(4);
    const u32 block = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateFile",
                     {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\c.bin"), block, 0,
                      0, 3, 1, 0x20}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(8);
    c.Store32(info, port);
    c.Store32(info + 4, 7);
    REQUIRE(c.Kernel("NtSetInformationFile",
                     {handle, block, info, 8, rex::kernel::XFileCompletionInformation}) == 0);

    const u32 key = c.Alloc(4);
    const u32 context = c.Alloc(4);
    const u32 removed_block = c.Alloc(8);
    const auto remove = [&] {
      return c.Kernel("NtRemoveIoCompletion", {port, key, context, removed_block, c.AllocQuad(0)});
    };
    const auto read = [&](u32 apc, u32 apc_context, i64 offset) {
      return c.Kernel("NtReadFile",
                      {handle, 0, apc, apc_context, block, c.Alloc(4), 4, c.AllocQuad(offset)});
    };

    CHECK(read(0, 0x1234, 0) == 0);
    CHECK(remove() == 0);
    CHECK(c.Load32(context) == 0x1234);
    CHECK(read(0, 0, 0) == 0);
    CHECK(remove() == rex::kernel::X_STATUS_TIMEOUT);
    CHECK(read(routine, 0x1234, 0) == 0);
    CHECK(remove() == rex::kernel::X_STATUS_TIMEOUT);
    CHECK(read(0, 0x1234, 8) == rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(remove() == rex::kernel::X_STATUS_TIMEOUT);
    DeliverAPCs(c);

    const u32 event = NewEvent(c);
    const u32 overlapped = c.Alloc(20);
    const u32 buffer = c.Alloc(4);
    const u32 count = c.Alloc(4);
    c.Store32(overlapped + 8, 0);
    c.Store32(overlapped + 12, 0);
    c.Store32(overlapped + 16, event);
    CHECK(c.XAM("ReadFile", {handle, buffer, 4, count, overlapped}) == 1);
    CHECK(remove() == 0);
    CHECK(c.Load32(context) == overlapped);
    c.Store32(overlapped + 16, event | 1);
    CHECK(c.XAM("WriteFile", {handle, buffer, 4, count, overlapped}) == 1);
    CHECK(remove() == rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.XAM("ReadFile", {handle, buffer, 4, count, 0}) == 1);
    CHECK(remove() == rex::kernel::X_STATUS_TIMEOUT);

    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtClose", {port}) == 0);
  });
}

REX_TEST_CASE("files: a file object has a guest body that ObDereferenceObject destroys",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "o.bin", 16); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    const u32 object_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\o.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 file_type = ExportedType(c, kOrdinalIoFileType);
    REQUIRE(file_type != 0);
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, file_type, object_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 body = c.Load32(object_ptr);
    CHECK(body != 0);
    CHECK(HeaderType(c, body) == file_type);
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    CHECK(static_cast<u16>(*memory->TranslateVirtual<const be_u16*>(body)) ==
          rex::kernel::kFileObjectTypeId);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(ObjectAlive(c, body));
    CHECK(c.Kernel("ObDereferenceObject", {body}) == 0);
    CHECK_FALSE(ObjectAlive(c, body));
  });
}

REX_TEST_CASE(
    "io completion: an IO completion object has a guest body that ObDereferenceObject "
    "destroys",
    "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 port_ptr = c.Alloc(4);
    const u32 object_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateIoCompletion", {port_ptr, 0x1F0003, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 port = c.Load32(port_ptr);
    const u32 port_type = ExportedType(c, kOrdinalIoCompletionType);
    REQUIRE(port_type != 0);
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {port, port_type, object_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 body = c.Load32(object_ptr);
    CHECK(body != 0);
    CHECK(HeaderType(c, body) == port_type);
    CHECK(c.Kernel("NtClose", {port}) == 0);
    CHECK(ObjectAlive(c, body));
    CHECK(c.Kernel("ObDereferenceObject", {body}) == 0);
    CHECK_FALSE(ObjectAlive(c, body));
  });
}

REX_TEST_CASE("files: NtCreateIoCompletion initializes the queue header of its body",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    for (const u32 concurrent : {0u, 3u}) {
      const u32 port_ptr = c.Alloc(4);
      const u32 object_ptr = c.Alloc(4);
      CHECKED_ELSE(c.Kernel("NtCreateIoCompletion", {port_ptr, 0x1F0003, 0, concurrent}) == 0) {
        FAIL_CHECK("the check above failed");
        return;
      }
      CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {c.Load32(port_ptr), 0, object_ptr}) ==
                   0) {
        FAIL_CHECK("the check above failed");
        return;
      }
      const u32 body = c.Load32(object_ptr);
      REQUIRE(body != 0);
      CHECK(c.Load8(body) == 4);
      CHECK(c.Load32(body + 4) == 0);
      CHECK(c.Load32(body + 0x8) == body + 0x8);
      CHECK(c.Load32(body + 0xC) == body + 0x8);
      CHECK(c.Load32(body + 0x10) == body + 0x10);
      CHECK(c.Load32(body + 0x14) == body + 0x10);
      CHECK(c.Load32(body + 0x18) == 0);
      CHECK(c.Load32(body + 0x1C) == (concurrent ? concurrent : 1));
      CHECK(c.Load32(body + 0x20) == body + 0x20);
      CHECK(c.Load32(body + 0x24) == body + 0x20);
    }
  });
}

REX_TEST_CASE("files: NtCreateFile initializes the file object body", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "b.bin", 16); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    for (const u32 options : {0x20u, 0x82Cu}) {
      const u32 handle_ptr = c.Alloc(4);
      const u32 object_ptr = c.Alloc(4);
      CHECKED_ELSE(c.Kernel("NtCreateFile",
                            {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\b.bin"),
                             c.Alloc(8), 0, 0, 3, 1, options}) == 0) {
        FAIL_CHECK("the check above failed");
        return;
      }
      CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {c.Load32(handle_ptr), 0, object_ptr}) ==
                   0) {
        FAIL_CHECK("the check above failed");
        return;
      }
      const u32 body = c.Load32(object_ptr);
      REQUIRE(body != 0);
      CHECK(c.Load8(body + 2) == (options == 0x20u ? 0x01 : 0x4D));
      CHECK(c.Load32(body + 4) == 0);
      CHECK(c.Load32(body + 0x1C) == 0);
      CHECK(c.Load32(body + 0x24) == 0xFFFFFFFF);
      CHECK(c.Load8(body + 0x28) == 1);
      CHECK(c.Load32(body + 0x30) == body + 0x30);
      CHECK(c.Load32(body + 0x34) == body + 0x30);
      CHECK(c.Load8(body + 0x38) == 0);
      CHECK(c.Load32(body + 0x3C) == 1);
      CHECK(c.Load32(body + 0x40) == body + 0x40);
      CHECK(c.Load32(body + 0x44) == body + 0x40);
      CHECK(c.Load8(body + 0x58) == 2);
    }
  });
}

REX_TEST_CASE("files: a file opened relative to a directory points at its body",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 12); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 object_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("scratch:\\"),
                                           c.Alloc(8), 0, 0, 3, 1, 0x1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 directory = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {directory, 0, object_ptr}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 directory_body = c.Load32(object_ptr);
    const u32 attributes = c.AllocAttributes("s.bin");
    c.Store32(attributes, directory);
    CHECKED_ELSE(c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, attributes, c.Alloc(8), 0,
                                           0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {c.Load32(handle_ptr), 0, object_ptr}) ==
                 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Load32(c.Load32(object_ptr) + 0x1C) == directory_body);
  });
}

REX_TEST_CASE("files: sequential reads advance the position", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "seq.bin", std::ios::binary);
    const char bytes[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    out.write(bytes, sizeof(bytes));
  });
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(
        c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("game:\\seq.bin"),
                                  status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 buffer = c.Alloc(4);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, 4, 0}) == 0);
    CHECK(c.Load32(buffer) == 0x00010203);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, 4, 0}) == 0);
    CHECK(c.Load32(buffer) == 0x04050607);
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("files: full attributes report the size", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "size.bin", std::ios::binary);
    const char bytes[16] = {};
    out.write(bytes, sizeof(bytes));
  });
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 info = c.Alloc(0x38);
    CHECK(c.Kernel("NtQueryFullAttributesFile", {c.AllocAttributes("game:\\size.bin"), info}) == 0);
    CHECK(c.Load32(info + 0x2C) == 16);
  });
}

REX_TEST_CASE("files: a creation disposition above overwrite if is an invalid parameter",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "d.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    for (const u32 disposition : {6u, 0x101u}) {
      CHECK(c.Kernel("NtCreateFile",
                     {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\d.bin"),
                      status_block, 0, 0, 3, disposition, 0x20}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
    }
  });
}

REX_TEST_CASE("files: XamContentCreate fails when the content header cannot be written",
              "[kernel][files][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    constexpr u32 kTitleId = 0x52455831;
    const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    const auto header_path = fixture.GetRoot() / std::format("{:016X}", xuid) /
                             std::format("{:08X}", kTitleId) / "Headers" /
                             std::format("{:08X}", 1u) / "rexsave.header";
    std::filesystem::create_directories(header_path);

    using rex::kernel::XCONTENT_AGGREGATE_DATA;
    const u32 data = c.Alloc(sizeof(XCONTENT_AGGREGATE_DATA));
    auto* host =
        StateOf(c.GetRuntime()).GetAddressSpace()->TranslateVirtual<XCONTENT_AGGREGATE_DATA*>(data);
    std::memset(static_cast<void*>(host), 0, sizeof(XCONTENT_AGGREGATE_DATA));
    host->device_id = 1;
    host->content_type = rex::kernel::XContentType::kSavedGame;
    std::memcpy(host->file_name_raw, "rexsave", 7);
    host->xuid = xuid;
    host->title_id = kTitleId;
    const u32 root = c.AllocString("save");

    const auto package_path = fixture.GetRoot() / std::format("{:016X}", xuid) /
                              std::format("{:08X}", kTitleId) / std::format("{:08X}", 1u) /
                              "rexsave";
    REQUIRE_FALSE(std::filesystem::exists(package_path));

    const u32 disposition = c.Alloc(4);
    const u32 license = c.Alloc(4);
    c.Store32(disposition, 0xCDCDCDCD);
    c.Store32(license, 0xCDCDCDCD);
    CHECK(c.XAM("XamContentCreateInternal", {root, data, 1, disposition, license, 0, 0, 0}) != 0);
    CHECK(c.Load32(disposition) == 0);
    CHECK(c.Load32(license) == 0);
    CHECK_FALSE(c.GetRuntime().GetContentManager().IsContentOpen(*host));
    CHECK_FALSE(std::filesystem::exists(package_path));
  });
}

REX_TEST_CASE("files: an overlapped XamContentCreate mounts the root name passed to the call",
              "[kernel][files][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    constexpr u32 kTitleId = 0x52455831;
    const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();

    using rex::kernel::XCONTENT_AGGREGATE_DATA;
    const u32 data = c.Alloc(sizeof(XCONTENT_AGGREGATE_DATA));
    auto* host = memory->TranslateVirtual<XCONTENT_AGGREGATE_DATA*>(data);
    std::memset(static_cast<void*>(host), 0, sizeof(XCONTENT_AGGREGATE_DATA));
    host->device_id = 1;
    host->content_type = rex::kernel::XContentType::kSavedGame;
    std::memcpy(host->file_name_raw, "rexsave", 7);
    host->xuid = xuid;
    host->title_id = kTitleId;
    const u32 root = c.AllocString("save");

    using rex::kernel::XOVERLAPPED;
    const u32 blocker = c.Alloc(sizeof(XOVERLAPPED));
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    std::promise<void> overwritten;
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .CompleteDeferred(blocker, [released = overwritten.get_future()] {
          released.wait();
          return rex::kernel::OverlappedResult{.result = rex::kernel::X_ERROR_SUCCESS};
        });

    const u32 disposition = c.Alloc(4);
    c.Store32(disposition, 0xCDCDCDCD);
    const u32 license = c.Alloc(4);
    c.Store32(license, 0xCDCDCDCD);
    CHECK(c.XAM("XamContentCreateInternal", {root, data, 1, disposition, license, 0, 0,
                                             overlapped}) == rex::kernel::X_ERROR_IO_PENDING);
    CHECK(c.Load32(disposition) == 0);
    CHECK(c.Load32(license) == 0);
    std::memcpy(memory->TranslateVirtual<char*>(root), "gone", 4);
    overwritten.set_value();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
               rex::kernel::X_ERROR_IO_PENDING &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_SUCCESS);
    CHECK(c.Load32(disposition) == 1);
    CHECK(c.Load32(license) == 0);

    const u32 png = c.Alloc(15617);
    CHECK(c.XAM("XamContentSetThumbnail", {0, data, png, 15617, 0}) ==
          rex::kernel::X_ERROR_INVALID_PARAMETER);

    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    REQUIRE(
        c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, c.AllocAttributes("save:\\a.bin"),
                                  status_block, 0, 0, 3, 2, 0x20}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
    CHECK(std::filesystem::exists(fixture.GetRoot() / std::format("{:016X}", xuid) /
                                  std::format("{:08X}", kTitleId) / std::format("{:08X}", 1u) /
                                  "rexsave" / "a.bin"));
  });
}

REX_TEST_CASE("files: content is found under folders whose names differ in case",
              "[kernel][files][content][case]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    constexpr u32 kTitleId = 0xABCDEF01;
    constexpr u64 kXUID = 0xABCDEF0123456789;
    const auto title_dir = fixture.GetRoot() / "abcdef0123456789" / "abcdef01";
    std::filesystem::create_directories(title_dir / "00000001" / "ReXSave");
    std::filesystem::create_directories(title_dir / "headers" / "00000001");

    rex::kernel::XCONTENT_AGGREGATE_DATA data{};
    data.device_id = 1;
    data.content_type = rex::kernel::XContentType::kSavedGame;
    std::memcpy(data.file_name_raw, "rexsave", 7);
    data.xuid = kXUID;
    data.title_id = kTitleId;
    CHECK(c.GetRuntime().GetContentManager().HasContent(kXUID, data));
  });
}

REX_TEST_CASE("files: deleting a symbolic link names it as creating it does",
              "[kernel][files][case]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const auto ansi = [&c](std::string_view text) {
      const u32 address = c.Alloc(8);
      c.Store32(address, (static_cast<u32>(text.size()) << 16) | static_cast<u32>(text.size() + 1));
      c.Store32(address + 4, c.AllocString(text));
      return address;
    };
    const u32 target = ansi("\\Device\\Harddisk0\\Partition1");
    CHECK(c.Kernel("ObCreateSymbolicLink", {ansi("\\??\\Linked:"), target}) == 0);
    CHECK(c.Kernel("ObDeleteSymbolicLink", {ansi("\\??\\LINKED:")}) == 0);
    CHECK(c.Kernel("ObDeleteSymbolicLink", {ansi("\\??\\Linked:")}) != 0);
  });
}

REX_TEST_CASE("files: closing content with no link leaves other files open",
              "[kernel][files][content]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "k.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\k.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    c.GetRuntime().GetContentManager().CloseOpenedFilesFromContent("nolink");
    CHECK(c.GetRuntime().GetObjectTable().Get(handle));
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: closing content leaves a sibling root that shares its prefix open",
              "[kernel][files][content]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "conta");
    std::filesystem::create_directories(root / "contab");
    std::ofstream(root / "contab" / "k.bin", std::ios::binary) << "xxxx";
  });
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system);
  REQUIRE(file_system->Mount({"\\Device\\ContA",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "conta",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->Mount({"\\Device\\ContAB",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "contab",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("conta:", "\\Device\\ContA"));
  REQUIRE(file_system->AddSymbolicLink("contab:", "\\Device\\ContAB"));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(
        c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, c.AllocAttributes("contab:\\k.bin"),
                                  status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    c.GetRuntime().GetContentManager().CloseOpenedFilesFromContent("conta");
    CHECK(c.GetRuntime().GetObjectTable().Get(handle));
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE(
    "files: closing content closes a file when the link target is cased differently than the mount",
    "[kernel][files][content][case]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "conta");
    std::ofstream(root / "conta" / "k.bin", std::ios::binary) << "xxxx";
  });
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system);
  REQUIRE(file_system->Mount({"\\Device\\ContA",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "conta",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("conta:", "\\DEVICE\\CONTA"));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(
        c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, c.AllocAttributes("conta:\\k.bin"),
                                  status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    c.GetRuntime().GetContentManager().CloseOpenedFilesFromContent("conta");
    CHECK_FALSE(c.GetRuntime().GetObjectTable().Get(handle));
  });
}

REX_TEST_CASE("files: an open with a root handle that does not resolve is an invalid handle",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "h.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    const u32 attributes = c.AllocAttributes("h.bin");
    c.Store32(attributes, 0x1234);
    CHECK(c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, attributes, status_block, 0, 0, 3,
                                    1, 0x20}) == kInvalidHandle);
    const u32 info = c.Alloc(56);
    CHECK(c.Kernel("NtQueryFullAttributesFile", {attributes, info}) == kInvalidHandle);
  });
}

REX_TEST_CASE("files: full attributes resolve a name under a root directory", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 12); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("scratch:\\"),
                                           status_block, 0, 0, 3, 1, 0x1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 directory = c.Load32(handle_ptr);
    const u32 attributes = c.AllocAttributes("s.bin");
    c.Store32(attributes, directory);
    const u32 info = c.Alloc(56);
    CHECK(c.Kernel("NtQueryFullAttributesFile", {attributes, info}) == 0);
    CHECK(c.Load32(info + 44) == 12);
    CHECK(c.Kernel("NtClose", {directory}) == 0);
  });
}

REX_TEST_CASE("files: a symbolic link open ignores its root directory", "[kernel][files]") {
  KernelFixture fixture;
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 attributes = c.AllocAttributes("scratch:");
    c.Store32(attributes, 0x1234);
    c.Store32(attributes + 8, 0x40);
    CHECK(c.Kernel("NtOpenSymbolicLinkObject", {handle_ptr, attributes}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  });
}

REX_TEST_CASE("files: a symbolic link open takes any attributes", "[kernel][files]") {
  KernelFixture fixture;
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    for (const u32 flags : {0u, 0x240u}) {
      const u32 attributes = c.AllocAttributes("scratch:");
      c.Store32(attributes + 8, flags);
      CHECK(c.Kernel("NtOpenSymbolicLinkObject", {handle_ptr, attributes}) == 0);
      CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
    }
  });
}

REX_TEST_CASE("files: a file path with the device prefix resolves like the bare path",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 12); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("\\??\\scratch:\\s.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
    const u32 info = c.Alloc(56);
    CHECK(c.Kernel("NtQueryFullAttributesFile",
                   {c.AllocAttributes("\\??\\scratch:\\s.bin"), info}) == 0);
    CHECK(c.Load32(info + 44) == 12);
    const u32 link = c.AllocAttributes("\\??\\scratch:");
    c.Store32(link + 8, 0x40);
    CHECK(c.Kernel("NtOpenSymbolicLinkObject", {handle_ptr, link}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  });
}

REX_TEST_CASE("files: an invalid information class is refused and the mode class checks its length",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "m.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\m.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(8);
    CHECK(c.Kernel("NtQueryInformationFile", {handle, status_block, info, 8, 0x7F}) ==
          rex::kernel::X_STATUS_INVALID_INFO_CLASS);
    c.Store32(info, 0);
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 3, rex::kernel::XFileModeInformation}) ==
          rex::kernel::X_STATUS_INFO_LENGTH_MISMATCH);
    CHECK(c.Kernel("NtSetInformationFile",
                   {handle, status_block, info, 4, rex::kernel::XFileModeInformation}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE(
    "files: NtSetInformationFile takes IO priorities 0 to 5 and no link or partition list",
    "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "i.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\i.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(152);
    const auto set = [&](u32 length, u32 info_class) {
      return c.Kernel("NtSetInformationFile", {handle, status_block, info, length, info_class});
    };
    for (const u32 priority : {0u, 5u}) {
      c.Store32(info, priority);
      CHECK(set(4, rex::kernel::XFileIoPriorityInformation) == 0);
    }
    for (const u32 priority : {6u, 0xFFFFFFFFu}) {
      c.Store32(info, priority);
      CHECK(set(4, rex::kernel::XFileIoPriorityInformation) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
      CHECK(c.Load32(status_block) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    }
    CHECK(set(16, rex::kernel::XFileLinkInformation) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(set(152, rex::kernel::XFileMountPartitionsInformation) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: setting the disposition requires delete access on the handle",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "d.bin", 4);
    WriteScratch(root, "kept.bin", 4);
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kDelete = 0x00010000;
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    const u32 info = c.Alloc(4);
    const auto open = [&](u32 access) {
      CHECK(c.Kernel("NtCreateFile", {handle_ptr, access, c.AllocAttributes("scratch:\\d.bin"),
                                      status_block, 0, 0, 7, 1, 0x20}) == 0);
      return c.Load32(handle_ptr);
    };
    const auto mark = [&](u32 handle, bool delete_file) {
      c.Store32(info, delete_file ? 0x01000000u : 0u);
      return c.Kernel("NtSetInformationFile",
                      {handle, status_block, info, 1, rex::kernel::XFileDispositionInformation});
    };

    const u32 plain = open(kReadWriteAccess);
    CHECK(mark(plain, true) == rex::kernel::X_STATUS_ACCESS_DENIED);
    CHECK(c.Kernel("NtClose", {plain}) == 0);
    const u32 deleting = open(kReadWriteAccess | kDelete);
    CHECK(mark(deleting, true) == 0);
    CHECK(c.Kernel("NtClose", {deleting}) == 0);

    const u32 kept = c.XAM(
        "CreateFileA", {c.AllocString("scratch:\\kept.bin"), 0x80000000, 7, 0, 3, 0x04000000, 0});
    REQUIRE(kept != 0xFFFFFFFF);
    CHECK(mark(kept, false) == 0);
    CHECK(c.XAM("CloseHandle", {kept}) == 1);
  });
  CHECK_FALSE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "d.bin"));
  CHECK(std::filesystem::exists(fixture.GetRoot() / "scratch" / "kept.bin"));
}

REX_TEST_CASE("files: a seek moves from each origin and sets the length there", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "p.bin", 10); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    using rex::kernel::SeekOrigin;
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\p.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    {
      auto file = c.GetRuntime().GetObjectTable().Get<rex::kernel::FileObject>(handle);
      REQUIRE(file);
      CHECK(file->Seek(4, SeekOrigin::kBegin) == 4);
      CHECK(file->Seek(3, SeekOrigin::kCurrent) == 7);
      CHECK(file->Seek(-2, SeekOrigin::kCurrent) == 5);
      CHECK(file->Seek(-1, SeekOrigin::kEnd) == 9);
      CHECK(file->GetPosition() == 9);
      CHECK(file->SetLengthToPosition() == rex::kernel::X_STATUS_SUCCESS);
    }
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "p.bin") == 9);
}

REX_TEST_CASE("files: a read queues its APC without a context", "[kernel][files][apc]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "r.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = RecordingAPC(c);
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\r.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 buffer = c.Alloc(4);
    CHECK(c.Kernel("NtReadFile", {handle, 0, routine, 0, status_block, buffer, 4, 0}) == 0);
    CHECK(DeliverAPCs(c) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 1);
    CHECK(g_apc_context == 0);
    CHECK(g_apc_status_block == status_block);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: a failed write queues no APC", "[kernel][files][apc]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "w.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = RecordingAPC(c);
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(
        c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("scratch:\\w.bin"),
                                  status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 buffer = c.Alloc(4);
    CHECK(c.Kernel("NtWriteFile", {handle, 0, routine, 0x1234, status_block, buffer, 4, 0}) != 0);
    CHECK(DeliverAPCs(c) == rex::kernel::X_STATUS_TIMEOUT);
    CHECK(g_apc_calls == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: a directory query signals its event and queues its APC",
              "[kernel][files][apc]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "d.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = RecordingAPC(c);
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("scratch:\\"),
                                           status_block, 0, 0, 3, 1, 0x1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 directory = c.Load32(handle_ptr);
    const u32 event = NewEvent(c);
    const u32 info = c.Alloc(0x100);
    CHECK(c.Kernel("NtQueryDirectoryFile",
                   {directory, event, routine, 0, status_block, info, 0x100, 0, 0}) == 0);
    CHECK(c.Load32(status_block + 4) == 0x45);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(DeliverAPCs(c) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 1);
    CHECK(g_apc_status_block == status_block);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {directory}) == 0);
  });
}

REX_TEST_CASE(
    "files: a device control writes its status block, signals its event and queues its "
    "APC",
    "[kernel][files][apc]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "data.bin", std::ios::binary);
    out.write("0123456789ABCDEF", 16);
  });
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = RecordingAPC(c);
    const u32 status_block = c.Alloc(8);
    c.Store32(status_block, 0xFFFFFFFF);
    c.Store32(status_block + 4, 0xFFFFFFFF);
    const u32 event = NewEvent(c);
    const u32 geometry = c.Alloc(8);
    CHECK(c.Kernel("NtDeviceIoControlFile", {0, event, routine, 0, status_block, 0x70000, 0, 0,
                                             geometry, 8}) == kInvalidHandle);
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(
        c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("game:\\data.bin"),
                                  status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 device = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtDeviceIoControlFile",
                   {device, event, routine, 0, status_block, 0x70000, 0, 0, geometry, 8}) == 0);
    CHECK(c.Load32(status_block) == 0);
    CHECK(c.Load32(status_block + 4) == 8);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(DeliverAPCs(c) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 1);
    CHECK(g_apc_status_block == status_block);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {device}) == 0);
  });
}

REX_TEST_CASE("files: the disk ioctls of a cache partition handle hold its size",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, 0xC0000000, c.AllocAttributes("\\Device\\Harddisk0\\Cache0"),
                           status_block, 0, 0, 0, 1, 0x28}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 partition = c.Load32(handle_ptr);
    const u32 geometry = c.Alloc(8);
    CHECK(c.Kernel("NtDeviceIoControlFile",
                   {partition, 0, 0, 0, status_block, 0x70000, 0, 0, geometry, 8}) == 0);
    CHECK(c.Load32(geometry) == 0x400000);
    CHECK(c.Load32(geometry + 4) == 0x200);
    const u32 info = c.Alloc(16);
    CHECK(c.Kernel("NtDeviceIoControlFile",
                   {partition, 0, 0, 0, status_block, 0x74004, 0, 0, info, 16}) == 0);
    CHECK(c.Load32(info + 8) == 0);
    CHECK(c.Load32(info + 12) == 0x80000000);
    CHECK(c.Load32(status_block + 4) == 16);
    CHECK(c.Kernel("NtClose", {partition}) == 0);
  });
}

namespace {

constexpr u32 kSTFSParametersSize = 0x58;
constexpr u32 kSTFSDescriptorSize = 0x24;
constexpr u32 kReadAccess = 0x80100000;
constexpr u32 kShareAll = 3;
constexpr u32 kCreateNew = 2;
constexpr u32 kDirectoryFile = 0x1;
constexpr u32 kSynchronousIO = 0x20;

u8* Host(Caller& c, u32 address) {
  return StateOf(c.GetRuntime()).GetAddressSpace()->TranslateVirtual<u8*>(address);
}

u32 AllocAnsi(Caller& c, std::string_view text) {
  const u32 address = c.Alloc(8);
  c.Store32(address, (static_cast<u32>(text.size()) << 16) | static_cast<u32>(text.size() + 1));
  c.Store32(address + 4, c.AllocString(text));
  return address;
}

u32 CreateFileHandle(Caller& c, std::string_view path, u32 access, u32 share, u32 disposition,
                     u32 options) {
  const u32 handle_ptr = c.Alloc(4);
  const u32 status_block = c.Alloc(8);
  const u32 status = c.Kernel("NtCreateFile", {handle_ptr, access, c.AllocAttributes(path),
                                               status_block, 0, 0, share, disposition, options});
  CHECK(status == 0);
  return status == 0 ? c.Load32(handle_ptr) : 0;
}

u32 OpenFileHandle(Caller& c, std::string_view path, u32 access, u32 share, u32 options) {
  const u32 handle_ptr = c.Alloc(4);
  const u32 status_block = c.Alloc(8);
  const u32 status = c.Kernel(
      "NtOpenFile", {handle_ptr, access, c.AllocAttributes(path), status_block, share, options});
  CHECK(status == 0);
  return status == 0 ? c.Load32(handle_ptr) : 0;
}

u32 WriteAt(Caller& c, u32 handle, u32 buffer, u32 length, u64 offset) {
  const u32 status_block = c.Alloc(8);
  const u32 status = c.Kernel("NtWriteFile", {handle, 0, 0, 0, status_block, buffer, length,
                                              c.AllocQuad(static_cast<i64>(offset))});
  if (status == 0) {
    CHECK(c.Load32(status_block + 4) == length);
  }
  return status;
}

u32 ReadAt(Caller& c, u32 handle, u32 buffer, u32 length, u64 offset) {
  const u32 status_block = c.Alloc(8);
  const u32 status = c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, buffer, length,
                                             c.AllocQuad(static_cast<i64>(offset))});
  if (status == 0) {
    CHECK(c.Load32(status_block + 4) == length);
  }
  return status;
}

u32 FillBytes(Caller& c, u32 length, u8 first) {
  const u32 address = c.Alloc(length);
  for (u32 i = 0; i < length; ++i) {
    Host(c, address)[i] = static_cast<u8>(first + i);
  }
  return address;
}

u32 ReadAsync(Caller& c, std::string_view path, u32 length) {
  const u32 handle = OpenFileHandle(c, path, kReadAccess, kShareAll, 0);
  const u32 status_block = c.Alloc(8);
  const u32 status = c.Kernel(
      "NtReadFile", {handle, 0, 0, 0, status_block, c.Alloc(length), length, c.AllocQuad(0)});
  CHECK(c.Load32(status_block) == 0);
  CHECK(c.Load32(status_block + 4) == length);
  CHECK(c.Kernel("NtClose", {handle}) == 0);
  return status;
}

u32 OpenCachePartition(Caller& c) {
  return CreateFileHandle(c, "\\Device\\Harddisk0\\Cache0", 0xC0000000, 0, 1, 0x28);
}

/** Builds a zeroed parameter block for StfsCreateDevice over a raw partition handle. */
u32 AllocSTFSParameters(Caller& c, std::string_view name, u32 partition) {
  const u32 block = c.Alloc(kSTFSParametersSize);
  const u32 ansi = AllocAnsi(c, name);
  c.Store32(block, c.Load32(ansi));
  c.Store32(block + 4, c.Load32(ansi + 4));
  c.Store64(block + 0x08, 0x1000);
  c.Store64(block + 0x10, 0x80000000);
  c.Store32(block + 0x18, partition);
  return block;
}

void CopyDescriptor(Caller& c, u32 block, u32 descriptor) {
  std::memcpy(Host(c, block + 0x1C), Host(c, descriptor), kSTFSDescriptorSize);
}

void WriteCacheFile(Caller& c, std::string_view path, u32 bytes) {
  const u32 handle = CreateFileHandle(c, path, kReadWriteAccess, 0, 2, 0x20);
  CHECK(WriteAt(c, handle, bytes, 16, 0) == 0);
  CHECK(c.Kernel("NtClose", {handle}) == 0);
}

void CheckCacheFile(Caller& c, std::string_view path, u32 bytes) {
  const u32 handle = CreateFileHandle(c, path, kReadWriteAccess, 0, 1, 0x20);
  const u32 read = c.Alloc(16);
  CHECK(ReadAt(c, handle, read, 16, 0) == 0);
  CHECK(ReadBytes(c, read, 16) == ReadBytes(c, bytes, 16));
  CHECK(c.Kernel("NtClose", {handle}) == 0);
}

bool CacheFileExists(Caller& c, std::string_view path) {
  const u32 handle_ptr = c.Alloc(4);
  const u32 status_block = c.Alloc(8);
  const u32 status = c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes(path),
                                               status_block, 0, 0, 3, 1, 0x20});
  if (status == 0) {
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  }
  return status == 0;
}

}  // namespace

REX_TEST_CASE("files: a title formats a cache partition and links a name to it",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 partition0 =
        CreateFileHandle(c, "\\Device\\Harddisk0\\partition0", kReadWriteAccess, 0, 1, 0x20);
    const u32 zeros = c.Alloc(0x400);
    std::memset(Host(c, zeros), 0xFF, 0x400);
    CHECK(ReadAt(c, partition0, zeros, 0x400, 0x800) == 0);
    CHECK(ReadBytes(c, zeros, 0x400) == std::vector<u8>(0x400, 0));
    const u32 table = FillBytes(c, 0x400, 0x11);
    CHECK(WriteAt(c, partition0, table, 0x400, 0x800) == 0);
    const u32 read = c.Alloc(0x400);
    CHECK(ReadAt(c, partition0, read, 0x400, 0x800) == 0);
    CHECK(ReadBytes(c, read, 0x400) == ReadBytes(c, table, 0x400));
    CHECK(c.Kernel("NtClose", {partition0}) == 0);

    const u32 raw = OpenFileHandle(c, "\\Device\\Harddisk0\\Cache0", 0x100003, 0, 0x18);
    const u32 header = c.Alloc(12);
    std::memcpy(Host(c, header), "XTAF", 4);
    c.Store32(header + 4, 0x12345678);
    c.Store32(header + 8, 0x80);
    CHECK(WriteAt(c, raw, header, 12, 0) == 0);

    const u32 root = OpenFileHandle(c, "\\Device\\Harddisk0\\Cache0\\", 0x100001, 3, 0x800021);
    const u32 status_block = c.Alloc(8);
    const u32 info = c.Alloc(0x18);
    CHECK(c.Kernel("NtQueryVolumeInformationFile", {root, status_block, info, 0x18, 3}) == 0);
    CHECK(c.Load32(info + 0x10) == 0x80);
    CHECK(c.Load32(info + 0x14) == 0x200);

    CHECK(c.Kernel("ObCreateSymbolicLink", {AllocAnsi(c, "\\??\\cache:"),
                                            AllocAnsi(c, "\\Device\\Harddisk0\\Cache0")}) == 0);
    const u32 bytes = FillBytes(c, 16, 0x40);
    WriteCacheFile(c, "cache:\\a.bin", bytes);
    CheckCacheFile(c, "cache:\\a.bin", bytes);
    CHECK(ReadAsync(c, "cache:\\a.bin", 16) == 0);
    CHECK(c.Kernel("NtClose", {root}) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: a title mounts an STFS device over a cache partition", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    const u32 status_block = c.Alloc(8);
    const u32 info = c.Alloc(0x18);
    CHECK(c.Kernel("NtQueryVolumeInformationFile", {raw, status_block, info, 0x18, 3}) == 0);
    CHECK(u64{c.Load32(info + 4)} * c.Load32(info + 0x10) * c.Load32(info + 0x14) == 0x80000000);

    const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    CHECK(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) == 0);
    const u32 device = c.Load32(block + 0x48);
    CHECK(device != 0);

    CHECK(c.Kernel("ObCreateSymbolicLink",
                   {AllocAnsi(c, "\\??\\cache:"), AllocAnsi(c, "\\Device\\cache0")}) == 0);
    const u32 bytes = FillBytes(c, 16, 0x60);
    WriteCacheFile(c, "cache:\\b.bin", bytes);
    CheckCacheFile(c, "cache:\\b.bin", bytes);

    const u32 descriptor = c.Alloc(kSTFSDescriptorSize);
    CHECK(c.Kernel("StfsControlDevice", {device, 0, 0}) == 0);
    CHECK(c.Kernel("StfsControlDevice", {device, 2, 0}) == 0);
    CHECK(c.Kernel("StfsControlDevice", {device, 3, descriptor}) == 0);
    CHECK(c.Kernel("StfsControlDevice", {device, 4, 0}) == 0);
    CHECK(c.Kernel("StfsControlDevice", {device, 1, 0}) == 0);
    CHECK(Host(c, descriptor)[0] == kSTFSDescriptorSize);
    CHECK(((u64{c.Load32(descriptor + 8)} << 32) | c.Load32(descriptor + 12)) > 0);
    CHECK(c.Kernel("NtFlushBuffersFile", {raw, status_block}) == 0);

    CHECK(c.Kernel("StfsControlDevice", {device, 5, 0}) == 0);
    CHECK(c.Kernel("StfsControlDevice", {device, 6, 0}) ==
          rex::kernel::X_STATUS_INVALID_DEVICE_REQUEST);

    CHECK(c.Kernel("ObDeleteSymbolicLink", {AllocAnsi(c, "\\??\\cache:")}) == 0);
    CHECK(c.Kernel("ObDereferenceObject", {device}) == 0);
    CHECK(c.Kernel("StfsControlDevice", {device, 2, 0}) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: StfsCreateDevice keeps the files for its own descriptor and refuses another",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    REQUIRE(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) == 0);
    const u32 device = c.Load32(block + 0x48);
    CHECK(c.Kernel("ObCreateSymbolicLink",
                   {AllocAnsi(c, "\\??\\cache:"), AllocAnsi(c, "\\Device\\cache0")}) == 0);
    WriteCacheFile(c, "cache:\\c.bin", FillBytes(c, 16, 0x20));
    const u32 descriptor = c.Alloc(kSTFSDescriptorSize);
    CHECK(c.Kernel("StfsControlDevice", {device, 3, descriptor}) == 0);

    const u32 same = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    CopyDescriptor(c, same, descriptor);
    CHECK(c.Kernel("StfsCreateDevice", {same, kSTFSParametersSize, 0}) == 0);
    CHECK(CacheFileExists(c, "cache:\\c.bin"));

    const u32 other = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    CopyDescriptor(c, other, descriptor);
    const u64 serial = (u64{c.Load32(other + 0x1C + 8)} << 32) | c.Load32(other + 0x1C + 12);
    c.Store64(other + 0x1C + 8, serial + 1);
    CHECK(c.Kernel("StfsCreateDevice", {other, kSTFSParametersSize, 0}) ==
          rex::kernel::X_STATUS_UNSUCCESSFUL);
    CHECK(CacheFileExists(c, "cache:\\c.bin"));

    const u32 fresh = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    CHECK(c.Kernel("StfsCreateDevice", {fresh, kSTFSParametersSize, 0}) == 0);
    CHECK_FALSE(CacheFileExists(c, "cache:\\c.bin"));
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: StfsCreateDevice refuses a length, a handle and a volume it does not serve",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "data.bin", std::ios::binary);
    out.write("0123456789ABCDEF", 16);
  });
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    CHECK(c.Kernel("StfsCreateDevice", {block, 0x54, 0}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    const u32 no_handle = AllocSTFSParameters(c, "\\Device\\cache0", 0);
    CHECK(c.Kernel("StfsCreateDevice", {no_handle, kSTFSParametersSize, 0}) == kInvalidHandle);
    const u32 game_file = CreateFileHandle(c, "game:\\data.bin", 0x80100000, 0, 1, 0x20);
    const u32 game_block = AllocSTFSParameters(c, "\\Device\\cache0", game_file);
    CHECK(c.Kernel("StfsCreateDevice", {game_block, kSTFSParametersSize, 0}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(CacheFileExists(c, "game:\\data.bin"));
    CHECK(c.Kernel("NtClose", {game_file}) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: StfsControlDevice refuses an address that is no device", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.Kernel("StfsControlDevice", {0x82000100, 2, 0}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
  });
}

REX_TEST_CASE(
    "files: a guest thread's read of a cache file waits while the title holds the volume lock",
    "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    REQUIRE(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) == 0);
    const u32 device = c.Load32(block + 0x48);
    CHECK(c.Kernel("ObCreateSymbolicLink",
                   {AllocAnsi(c, "\\??\\cache:"), AllocAnsi(c, "\\Device\\cache0")}) == 0);
    WriteCacheFile(c, "cache:\\d.bin", FillBytes(c, 16, 0x30));
    rex::filesystem::IFileSystem& file_system = *StateOf(c.GetRuntime()).GetFileSystem();
    auto opened = file_system.Open("cache:\\d.bin", {});
    REQUIRE(opened);

    CHECK(c.Kernel("StfsControlDevice", {device, 0, 0}) == 0);
    std::atomic<bool> read{false};
    size_t count = 0;
    std::jthread reader([&] {
      std::array<u8, 16> bytes{};
      auto result = opened->file->Read(bytes, 0);
      count = result ? *result : 0;
      read = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(read);
    CHECK(c.Kernel("StfsControlDevice", {device, 1, 0}) == 0);
    reader.join();
    CHECK(read);
    CHECK(count == 16);
    opened->file.reset();
    CHECK(c.Kernel("ObDereferenceObject", {device}) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

namespace {
constexpr u32 kPrefill = 0xA5A5A5A5;

u32 OpenScratch(Caller& c, const char* path, u32 create_options) {
  const u32 handle_ptr = c.Alloc(4);
  const u32 status_block = c.Alloc(8);
  CHECKED_ELSE(c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, c.AllocAttributes(path),
                                         status_block, 0, 0, 3, 1, create_options}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(handle_ptr);
}

u32 PrefilledBlock(Caller& c) {
  const u32 block = c.Alloc(8);
  c.Store32(block, kPrefill);
  c.Store32(block + 4, kPrefill);
  return block;
}
}  // namespace

REX_TEST_CASE("files: an async read returns its status and completes", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "a.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\a.bin", 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(8);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, buffer, 8, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 8);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async read at end of file leaves its block and event alone",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "e.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\e.bin", 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(8);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, buffer, 8, c.AllocQuad(8)}) ==
          rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Load32(block) == kPrefill);
    CHECK(c.Load32(block + 4) == kPrefill);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async write returns its status", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\s.bin", 0);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(4);
    CHECK(c.Kernel("NtWriteFile", {handle, 0, 0, 0, block, buffer, 4, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 4);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: a synchronous read error leaves its block alone", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "y.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\y.bin", 0x20);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(8);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, block, buffer, 8, c.AllocQuad(8)}) ==
          rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Load32(block) == kPrefill);
    CHECK(c.Load32(block + 4) == kPrefill);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered async read returns pending and completes", "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "ur.bin", 1024); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\ur.bin", 0x8);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered async write that grows a file returns pending",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "uw.bin", 0); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\uw.bin", 0x8);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtWriteFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered async write inside a file returns pending", "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "ui.bin", 1024); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\ui.bin", 0x8);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtWriteFile", {handle, 0, 0, 0, block, buffer, 512, c.AllocQuad(512)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered async read at end of file leaves its block and event alone",
              "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "ue.bin", 512); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\ue.bin", 0x8);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(512)}) ==
          rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Load32(block) == kPrefill);
    CHECK(c.Load32(block + 4) == kPrefill);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered synchronous read completes inline", "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "us.bin", 1024); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\us.bin", 0x8 | 0x20);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, block, buffer, 512, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered async scatter read returns pending", "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "ug.bin", 1024); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\ug.bin", 0x8);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    const u32 segments = c.Alloc(8);
    c.Store32(segments, buffer);
    c.Store32(segments + 4, 0);
    CHECK(c.Kernel("NtReadFileScatter", {handle, 0, 0, 0, block, segments, 512, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an unbuffered async read still queues its APC", "[kernel][files][apc]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "ua.bin", 1024); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = RecordingAPC(c);
    const u32 handle = OpenScratch(c, "scratch:\\ua.bin", 0x8);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, 0, routine, 0x1234, block, buffer, 512,
                                  c.AllocQuad(0)}) == rex::kernel::X_STATUS_PENDING);
    CHECK(DeliverAPCs(c) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 1);
    CHECK(g_apc_context == 0x1234);
    CHECK(g_apc_status_block == block);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: a scatter read that meets the end of the file keeps the count",
              "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "sc.bin", 4096); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = OpenScratch(c, "scratch:\\sc.bin", 0x20);
    const u32 block = PrefilledBlock(c);
    const u32 segments = c.Alloc(16);
    c.Store32(segments, c.Alloc(4096));
    c.Store32(segments + 4, c.Alloc(4096));
    CHECK(c.Kernel("NtReadFileScatter", {handle, 0, 0, 0, block, segments, 8192, c.AllocQuad(0)}) ==
          0);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 4096);
    CHECK(c.Kernel("NtReadFileScatter", {handle, 0, 0, 0, block, segments, 8192,
                                         c.AllocQuad(4096)}) == rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

namespace {

u64 LoadGuestTime(Caller& c, u32 address) {
  return (static_cast<u64>(c.Load32(address)) << 32) | c.Load32(address + 4);
}

}  // namespace

REX_TEST_CASE(
    "files: a file time reads back the same through GetFileAttributesExA and FindFirstFileA",
    "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "t.bin", 4); });
  MountScratch(fixture);
  auto file_info = StateOf(fixture.GetRuntime()).GetFileSystem()->GetFileInfo("scratch:\\t.bin");
  REQUIRE(file_info);
  const u64 write_time = file_info->write_time;
  REQUIRE((write_time >> 32) != (write_time & 0xFFFFFFFF));
  fixture.RunOnGuestThread([&](Caller& c) {
    const u32 info = c.Alloc(36);
    CHECK(c.XAM("GetFileAttributesExA", {c.AllocString("scratch:\\t.bin"), 0, info}) == 1);
    CHECK(LoadGuestTime(c, info + 4) == file_info->create_time);
    CHECK(LoadGuestTime(c, info + 12) == file_info->access_time);
    CHECK(LoadGuestTime(c, info + 20) == write_time);

    const u32 find = c.Alloc(0x140);
    const u32 handle = c.XAM("FindFirstFileA", {c.AllocString("scratch:\\t.bin"), find});
    REQUIRE(handle != rex::kernel::kXInvalidHandleValue);
    CHECK(LoadGuestTime(c, find + 4) == file_info->create_time);
    CHECK(LoadGuestTime(c, find + 12) == file_info->access_time);
    CHECK(LoadGuestTime(c, find + 20) == write_time);
    c.Kernel("NtClose", {handle});

    constexpr u64 kNewWriteTime = 0x01D0000000000000;
    const u32 file =
        CreateFileHandle(c, "scratch:\\t.bin", kReadWriteAccess, kShareAll, 1, kSynchronousIO);
    CHECK(c.XAM("SetFileTime", {file, c.AllocQuad(-1), 0, c.AllocQuad(kNewWriteTime)}) == 1);
    CHECK(c.XAM("GetFileAttributesExA", {c.AllocString("scratch:\\t.bin"), 0, info}) == 1);
    CHECK(LoadGuestTime(c, info + 4) == file_info->create_time);
    CHECK(LoadGuestTime(c, info + 20) == kNewWriteTime);
    CHECK(c.Kernel("NtClose", {file}) == 0);
  });
}

namespace {

void CreateSave(Caller& c) {
  const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
  rex::kernel::XCONTENT_AGGREGATE_DATA data{};
  data.device_id = 1;
  data.content_type = rex::kernel::XContentType::kSavedGame;
  std::memcpy(data.file_name_raw, "rexsave", 7);
  data.xuid = xuid;
  data.title_id = 0x52455831;
  REQUIRE(c.GetRuntime().GetContentManager().CreateContent("save", xuid, data));
}

void WritePackageFile(Caller& c, std::string_view path, u32 size) {
  const u32 handle =
      CreateFileHandle(c, path, kReadWriteAccess, kShareAll, kCreateNew, kSynchronousIO);
  CHECK(WriteAt(c, handle, c.Alloc(size), size, 0) == 0);
  CHECK(c.Kernel("NtClose", {handle}) == 0);
}

void CreatePackageFolder(Caller& c, std::string_view path) {
  const u32 handle = CreateFileHandle(c, path, kReadAccess, kShareAll, kCreateNew,
                                      kDirectoryFile | kSynchronousIO);
  CHECK(c.Kernel("NtClose", {handle}) == 0);
}

bool IsError(u32 status) {
  return (status & 0xC0000000) == 0xC0000000;
}

}  // namespace

REX_TEST_CASE("files: a buffered async read in a content package returns pending and completes",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CreateSave(c);
    WritePackageFile(c, "save:\\cr.bin", 1024);
    const u32 handle = OpenFileHandle(c, "save:\\cr.bin", kReadAccess, kShareAll, 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async read past the end in a content package returns pending",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CreateSave(c);
    WritePackageFile(c, "save:\\ce.bin", 512);
    const u32 handle = OpenFileHandle(c, "save:\\ce.bin", kReadAccess, kShareAll, 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(512)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Load32(block + 4) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async read that fails in a content package returns pending", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CreateSave(c);
    CreatePackageFolder(c, "save:\\folder");
    const u32 routine = RecordingAPC(c);
    const u32 handle = OpenFileHandle(c, "save:\\folder", kReadAccess, kShareAll, 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtReadFile", {handle, event, routine, 0x1234, block, buffer, 512,
                                  c.AllocQuad(0)}) == rex::kernel::X_STATUS_PENDING);
    CHECK(IsError(c.Load32(block)));
    CHECK(c.Load32(block) != rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Load32(block + 4) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(DeliverAPCs(c) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 1);
    CHECK(g_apc_status_block == block);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: a read that fails on a synchronous handle in a content package returns it",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CreateSave(c);
    CreatePackageFolder(c, "save:\\folder");
    const u32 handle = OpenFileHandle(c, "save:\\folder", kReadAccess, kShareAll, kSynchronousIO);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    const u32 status =
        c.Kernel("NtReadFile", {handle, 0, 0, 0, block, buffer, 512, c.AllocQuad(0)});
    CHECK(IsError(status));
    CHECK(status != rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async write without write access in a content package is returned",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CreateSave(c);
    WritePackageFile(c, "save:\\cd.bin", 512);
    const u32 handle = OpenFileHandle(c, "save:\\cd.bin", kReadAccess, kShareAll, 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtWriteFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_ACCESS_DENIED);
    CHECK(c.Load32(block) == kPrefill);
    CHECK(c.Load32(block + 4) == kPrefill);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async write in a content package returns pending", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CreateSave(c);
    WritePackageFile(c, "save:\\cw.bin", 512);
    const u32 handle = OpenFileHandle(c, "save:\\cw.bin", kReadWriteAccess, kShareAll, 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(512);
    CHECK(c.Kernel("NtWriteFile", {handle, event, 0, 0, block, buffer, 512, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 512);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: an async read is pending in an STFS package and inline in a game folder",
              "[kernel]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "g.bin", std::ios::binary);
    out.write("folder!!", 8);
  });
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system);
  REQUIRE(file_system->Mount({"\\Device\\Package",
                              fs::ProviderType::kSTFS,
                              rex::test::GetFixtureFolder() / "stfs_con.bin",
                              fs::MountFlags::kNone,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("package:", "\\Device\\Package"));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 block = PrefilledBlock(c);
    const u32 buffer = c.Alloc(8);
    const u32 package = OpenFileHandle(c, "package:\\a.txt", kReadAccess, kShareAll, 0);
    CHECK(c.Kernel("NtReadFile", {package, 0, 0, 0, block, buffer, 6, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 6);
    CHECK(c.Kernel("NtClose", {package}) == 0);

    const u32 folder = OpenFileHandle(c, "game:\\g.bin", kReadAccess, kShareAll, 0);
    CHECK(c.Kernel("NtReadFile", {folder, 0, 0, 0, block, buffer, 8, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 8);
    CHECK(c.Kernel("NtClose", {folder}) == 0);
  });
}

namespace {

void CreateCacheDevice(Caller& c, u32 partition) {
  const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", partition);
  CHECK(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) == 0);
  CHECK(c.Kernel("ObCreateSymbolicLink",
                 {AllocAnsi(c, "\\??\\cache:"), AllocAnsi(c, "\\Device\\cache0")}) == 0);
}

void FormatFATX(Caller& c, u32 partition) {
  const u32 header = c.Alloc(12);
  std::memcpy(Host(c, header), "XTAF", 4);
  c.Store32(header + 4, 0x12345678);
  c.Store32(header + 8, 0x80);
  CHECK(WriteAt(c, partition, header, 12, 0) == 0);
  CHECK(c.Kernel("ObCreateSymbolicLink",
                 {AllocAnsi(c, "\\??\\fatx:"), AllocAnsi(c, "\\Device\\Harddisk0\\Cache0")}) == 0);
}

}  // namespace

REX_TEST_CASE("files: an async read of a file on an STFS device returns pending", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    CreateCacheDevice(c, raw);
    WriteCacheFile(c, "cache:\\b.bin", FillBytes(c, 16, 0x50));

    const u32 handle = OpenFileHandle(c, "cache:\\b.bin", kReadAccess, kShareAll, 0);
    const u32 event = NewEvent(c);
    const u32 block = PrefilledBlock(c);
    CHECK(c.Kernel("NtReadFile", {handle, event, 0, 0, block, c.Alloc(16), 16, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 16);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    CHECK(ReadAsync(c, "\\Device\\cache0\\b.bin", 16) == rex::kernel::X_STATUS_PENDING);

    const u32 directory = OpenFileHandle(c, "cache:\\", kReadAccess, kShareAll, kDirectoryFile);
    const u32 attributes = c.AllocAttributes("b.bin");
    c.Store32(attributes, directory);
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateFile", {handle_ptr, kReadAccess, attributes, c.Alloc(8), 0, 0,
                                      kShareAll, 1, 0}) == 0);
    const u32 relative = c.Load32(handle_ptr);
    const u32 relative_block = c.Alloc(8);
    CHECK(c.Kernel("NtReadFile", {relative, 0, 0, 0, relative_block, c.Alloc(16), 16,
                                  c.AllocQuad(0)}) == rex::kernel::X_STATUS_PENDING);
    CHECK(c.Load32(relative_block) == 0);
    CHECK(c.Load32(relative_block + 4) == 16);
    CHECK(c.Kernel("NtClose", {relative}) == 0);
    CHECK(c.Kernel("NtClose", {directory}) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: a synchronous read of a file on an STFS device returns its status",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    CreateCacheDevice(c, raw);
    WriteCacheFile(c, "cache:\\b.bin", FillBytes(c, 16, 0x50));
    const u32 handle = OpenFileHandle(c, "cache:\\b.bin", kReadAccess, kShareAll, kSynchronousIO);
    const u32 block = c.Alloc(8);
    const u32 buffer = c.Alloc(16);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, block, buffer, 16, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(block + 4) == 16);
    CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, block, buffer, 16, c.AllocQuad(16)}) ==
          rex::kernel::X_STATUS_END_OF_FILE);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: reads of the partition under an STFS device complete inline", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    CreateCacheDevice(c, raw);
    CHECK(ReadAsync(c, "\\Device\\Harddisk0\\Cache0", 16) == 0);
    FormatFATX(c, raw);
    WriteCacheFile(c, "fatx:\\d.bin", FillBytes(c, 16, 0x60));
    CHECK(ReadAsync(c, "fatx:\\d.bin", 16) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: an STFS device and its partition hold separate files", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    CreateCacheDevice(c, raw);
    const u32 bytes = FillBytes(c, 16, 0x70);
    WriteCacheFile(c, "cache:\\b.bin", bytes);
    CHECK_FALSE(CacheFileExists(c, "\\Device\\Harddisk0\\Cache0\\b.bin"));
    FormatFATX(c, raw);
    WriteCacheFile(c, "fatx:\\d.bin", bytes);
    CHECK_FALSE(CacheFileExists(c, "cache:\\d.bin"));
    CheckCacheFile(c, "cache:\\b.bin", bytes);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: StfsCreateDevice refuses a device name that is a mount", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    const u32 block = AllocSTFSParameters(c, "\\Device\\Harddisk0\\Partition1", raw);
    CHECK(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) ==
          rex::kernel::X_STATUS_OBJECT_NAME_COLLISION);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}

REX_TEST_CASE("files: CompareFileTime orders two times that differ only in the high half",
              "[kernel][files][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 lower = c.AllocQuad(0x0000000100000005);
    const u32 higher = c.AllocQuad(0x0000000200000005);
    CHECK(c.XAM("CompareFileTime", {lower, higher}) == 0xFFFFFFFFu);
    CHECK(c.XAM("CompareFileTime", {higher, lower}) == 1);
    CHECK(c.XAM("CompareFileTime", {lower, lower}) == 0);
    const u32 low_big = c.AllocQuad(0x00000001FFFFFFFF);
    CHECK(c.XAM("CompareFileTime", {low_big, higher}) == 0xFFFFFFFFu);
  });
}

namespace {

u32 NtToDos(rex::kernel::X_STATUS status) {
  return rex::kernel::xboxkrnl::RtlNtStatusToDosError(status);
}

rex::kernel::ICallingThread& CallingThread(Caller& c) {
  return *c.GetRuntime().GetThreadRegistry().GetCallingThread();
}

constexpr u32 kSentinelError = 0x4321;

}  // namespace

REX_TEST_CASE("files: CreateDirectoryA creates one level and fails on a missing parent",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "t.bin", 4); });
  MountScratch(fixture);
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  fixture.RunOnGuestThread([&](Caller& c) {
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CreateDirectoryA", {c.AllocString("scratch:\\one"), 0}) == 1);
    CHECK(file_system->GetFileInfo("scratch:\\one"));

    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CreateDirectoryA", {c.AllocString("scratch:\\missing\\two"), 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND));
    CHECK_FALSE(file_system->GetFileInfo("scratch:\\missing"));
  });
}

REX_TEST_CASE("files: CreateDirectoryA fails on an existing folder or file",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "t.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.XAM("CreateDirectoryA", {c.AllocString("scratch:\\dir"), 0}) == 1);
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CreateDirectoryA", {c.AllocString("scratch:\\dir"), 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_COLLISION));
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CreateDirectoryA", {c.AllocString("scratch:\\t.bin"), 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_COLLISION));
  });
}

REX_TEST_CASE("files: GetFileAttributesExA on a missing file sets the last error",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "t.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 info = c.Alloc(36);
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("GetFileAttributesExA", {c.AllocString("scratch:\\absent.bin"), 0, info}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND));
  });
}

REX_TEST_CASE(
    "files: basic information is set but not queried, and a file refuses the directory bit",
    "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "data.bin", std::ios::binary);
    out.put(0);
  });
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kBasicInformation = 4;
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("game:\\data.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 info = c.Alloc(40);
    // As on the console, basic information can be set but not queried.
    CHECK(c.Kernel("NtQueryInformationFile", {handle, status_block, info, 40, kBasicInformation}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtQueryInformationFile", {handle, status_block, info, 36, kBasicInformation}) ==
          rex::kernel::X_STATUS_INFO_LENGTH_MISMATCH);
    // The directory bit can't be set on a file.
    c.Store32(info + 0x20, 0x10);
    CHECK(c.Kernel("NtSetInformationFile", {handle, status_block, info, 40, kBasicInformation}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(status_block) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: setting basic information keeps the attributes", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "b.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kBasicInformation = 4;
    constexpr u32 kNetworkOpenInformation = 34;
    constexpr u32 kAttributesOffset = 0x30;
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateFile",
                          {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\b.bin"),
                           status_block, 0, 0, 3, 1, 0x20}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    const u32 open_info = c.Alloc(56);
    REQUIRE(c.Kernel("NtQueryInformationFile",
                     {handle, status_block, open_info, 56, kNetworkOpenInformation}) == 0);
    const u32 attributes = c.Load32(open_info + kAttributesOffset);
    const u32 creation_time = c.Load32(open_info);
    // Read only, hidden and system: as on the console, the file keeps none of them.
    const u32 info = c.Alloc(40);
    c.Store32(info, 0xFFFFFFFF);
    c.Store32(info + 4, 0xFFFFFFFF);
    c.Store32(info + 0x20, 0x07);
    c.Store32(status_block + 4, 0xCDCDCDCD);
    CHECK(c.Kernel("NtSetInformationFile", {handle, status_block, info, 40, kBasicInformation}) ==
          0);
    CHECK(c.Load32(status_block) == 0);
    CHECK(c.Load32(status_block + 4) == 40);
    CHECK(c.Kernel("NtQueryInformationFile",
                   {handle, status_block, open_info, 56, kNetworkOpenInformation}) == 0);
    CHECK(c.Load32(status_block + 4) == 56);
    CHECK(c.Load32(open_info + kAttributesOffset) == attributes);
    CHECK(c.Load32(open_info) == creation_time);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: a negative position is refused and leaves the position", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "p.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateFile",
                     {handle_ptr, kReadWriteAccess, c.AllocAttributes("scratch:\\p.bin"),
                      status_block, 0, 0, 3, 1, 0x20}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    REQUIRE(c.Kernel("NtSetInformationFile", {handle, status_block, c.AllocQuad(2), 8,
                                              rex::kernel::XFilePositionInformation}) == 0);
    c.Store32(status_block + 4, 0xCDCDCDCD);
    CHECK(c.Kernel("NtSetInformationFile", {handle, status_block, c.AllocQuad(-1), 8,
                                            rex::kernel::XFilePositionInformation}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(status_block) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(status_block + 4) == 0);
    const u32 position = c.Alloc(8);
    CHECK(c.Kernel("NtQueryInformationFile", {handle, status_block, position, 8,
                                              rex::kernel::XFilePositionInformation}) == 0);
    CHECK(c.Load32(position) == 0);
    CHECK(c.Load32(position + 4) == 2);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: IoDismountVolumeByFileHandle checks the handle and leaves the file readable",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.Kernel("ObCreateSymbolicLink", {AllocAnsi(c, "\\??\\cache:"),
                                            AllocAnsi(c, "\\Device\\Harddisk0\\Cache0")}) == 0);
    const u32 bytes = FillBytes(c, 16, 0x30);
    WriteCacheFile(c, "cache:\\d.bin", bytes);
    const u32 handle = CreateFileHandle(c, "cache:\\d.bin", kReadWriteAccess, 0, 1, 0x20);
    CHECK(c.Kernel("IoDismountVolumeByFileHandle", {handle}) == rex::kernel::X_STATUS_SUCCESS);
    const u32 read = c.Alloc(16);
    CHECK(ReadAt(c, handle, read, 16, 0) == 0);
    CHECK(ReadBytes(c, read, 16) == ReadBytes(c, bytes, 16));
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("IoDismountVolumeByFileHandle", {handle}) == kInvalidHandle);

    const u32 event_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(event_ptr);
    CHECK(c.Kernel("IoDismountVolumeByFileHandle", {event}) ==
          rex::kernel::X_STATUS_OBJECT_TYPE_MISMATCH);
    CHECK(c.Kernel("NtClose", {event}) == 0);
    CHECK(c.Kernel("ObDeleteSymbolicLink", {AllocAnsi(c, "\\??\\cache:")}) == 0);
  });
}

extern "C" REX_FUNC(rexshim_FindClose);
extern "C" REX_FUNC(rexshim_MoveFileA);
extern "C" REX_FUNC(rexshim_RemoveDirectoryA);

REX_TEST_CASE("files: MoveFileA and RemoveDirectoryA set the last error when they fail",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "m.bin", 4);
    std::filesystem::create_directories(root / "other");
  });
  MountScratch(fixture);
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Other",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "other",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("other:", "\\Device\\Other"));
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kErrorNotSameDevice = 17;
    const auto move_file = Caller::Resolve(rexshim_MoveFileA);
    auto* thread = rex::kernel::KernelThread::GetCallingThread();
    thread->SetLastError(0);
    CHECK(move_file(c, {c.AllocString("scratch:\\m.bin"), c.AllocString("other:\\m.bin")}) == 0);
    CHECK(thread->GetLastError() == kErrorNotSameDevice);
    CHECK(move_file(c, {c.AllocString("scratch:\\m.bin"), c.AllocString("scratch:\\n.bin")}) == 1);
    thread->SetLastError(0);
    CHECK(Caller::Resolve(rexshim_RemoveDirectoryA)(c, {c.AllocString("scratch:\\absent")}) == 0);
    CHECK(thread->GetLastError() != 0);

    constexpr u32 kErrorDirNotEmpty = 145;
    constexpr u32 kErrorDirectory = 267;
    constexpr u32 kErrorAccessDenied = 5;
    const auto remove_directory = Caller::Resolve(rexshim_RemoveDirectoryA);
    CHECK(remove_directory(c, {c.AllocString("scratch:\\n.bin")}) == 0);
    CHECK(thread->GetLastError() == kErrorDirectory);
    CHECK(remove_directory(c, {c.AllocString("scratch:\\")}) == 0);
    CHECK(c.XAM("DeleteFileA", {c.AllocString("scratch:\\")}) == 0);
    CHECK(thread->GetLastError() == kErrorAccessDenied);
    rex::filesystem::IFileSystem& files = *StateOf(c.GetRuntime()).GetFileSystem();
    REQUIRE(files.CreateDirectories("scratch:\\full\\child"));
    CHECK(remove_directory(c, {c.AllocString("scratch:\\full")}) == 0);
    CHECK(thread->GetLastError() == kErrorDirNotEmpty);
    CHECK(files.GetFileInfo("scratch:\\full\\child"));
  });
  CHECK(std::filesystem::exists(fixture.GetRoot() / "scratch" / "n.bin"));
}

REX_TEST_CASE("files: IoDeleteDevice frees what IoCreateDevice allocated", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* heap = StateOf(c.GetRuntime()).GetAddressSpace()->LookupHeapByType(false, 4096);
    const u32 device_ptr = c.Alloc(4);
    const u32 unreserved = heap->GetUnreservedPageCount();
    for (u32 i = 0; i < 100; ++i) {
      REQUIRE(c.Kernel("IoCreateDevice", {0, 0, 0, 0, 0, device_ptr}) == 0);
      c.Kernel("IoDeleteDevice", {c.Load32(device_ptr)});
    }
    CHECK(heap->GetUnreservedPageCount() == unreserved);
  });
}

REX_TEST_CASE("files: IoDeleteDevice keeps memory that IoCreateDevice did not allocate",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* heap = StateOf(c.GetRuntime()).GetAddressSpace()->LookupHeapByType(false, 4096);
    const u32 block = c.Alloc(0x1000);
    c.Store32(block + 0x18, c.Alloc(0x1000));
    const u32 unreserved = heap->GetUnreservedPageCount();
    c.Kernel("IoDeleteDevice", {block});
    CHECK(heap->GetUnreservedPageCount() == unreserved);
  });
}

REX_TEST_CASE("files: CopyFileA of a file onto itself fails and keeps the file",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "c.bin", 16); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 source = c.AllocString("scratch:\\c.bin");
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CopyFileA", {source, c.AllocString("scratch:\\C.BIN"), 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_SHARING_VIOLATION));
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CopyFileA", {source, source, 1}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_COLLISION));
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CopyFileA", {c.AllocString("scratch:\\absent"), source, 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND));
    CHECK(c.XAM("CopyFileA", {source, c.AllocString("scratch:\\copy.bin"), 0}) == 1);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "c.bin") == 16);
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "copy.bin") == 16);
}

REX_TEST_CASE("files: CopyFileA refuses one host file reached through two mounts",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "c.bin", 16);
    WriteScratch(root, "d.bin", 4);
  });
  MountScratch(fixture);
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Alias",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "scratch",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("alias:", "\\Device\\Alias"));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 source = c.AllocString("scratch:\\c.bin");
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("CopyFileA", {source, c.AllocString("alias:\\c.bin"), 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_SHARING_VIOLATION));
    CHECK(c.XAM("CopyFileA", {source, c.AllocString("alias:\\d.bin"), 0}) == 1);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "c.bin") == 16);
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "d.bin") == 16);
}

REX_TEST_CASE("files: CopyFileA compares the host file that a VFS overlay mount reads and writes",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "c.bin", 16);
    std::filesystem::create_directories(root / "overlay");
    std::ofstream(root / "overlay" / "c.bin", std::ios::binary) << "over";
    std::ofstream(root / "overlay" / "o.bin", std::ios::binary) << "only";
  });
  MountScratch(fixture);
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Layered",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "scratch",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {{fixture.GetRoot() / "overlay", {}}},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("layered:", "\\Device\\Layered"));
  REQUIRE(file_system->Mount({"\\Device\\Over",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "overlay",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("over:", "\\Device\\Over"));
  fixture.RunOnGuestThread([](Caller& c) {
    const auto refused = [&](std::string_view source, std::string_view target) {
      INFO(source << " to " << target);
      CallingThread(c).SetLastError(kSentinelError);
      CHECK(c.XAM("CopyFileA", {c.AllocString(source), c.AllocString(target), 0}) == 0);
      CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_SHARING_VIOLATION));
    };
    refused("scratch:\\c.bin", "layered:\\c.bin");
    refused("layered:\\c.bin", "over:\\c.bin");
    CHECK(c.XAM("CopyFileA",
                {c.AllocString("layered:\\c.bin"), c.AllocString("scratch:\\c.bin"), 0}) == 1);

    const u32 handle =
        c.XAM("CreateFileA", {c.AllocString("layered:\\o.bin"), 0xC0000000, 0, 0, 2, 0, 0});
    REQUIRE(handle != 0xFFFFFFFF);
    CHECK(c.XAM("WriteFile", {handle, c.AllocString("new"), 3, 0, 0}) == 1);
    CHECK(c.XAM("CloseHandle", {handle}) == 1);
    refused("layered:\\o.bin", "scratch:\\o.bin");
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "c.bin") == 4);
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "o.bin") == 3);
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "overlay" / "c.bin") == 4);
}

REX_TEST_CASE("files: CopyFileA compares the host folders of a provider mount",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "writes");
    std::filesystem::create_directories(root / "overlay");
    std::ofstream(root / "writes" / "save.bin", std::ios::binary) << "save";
    std::ofstream(root / "writes" / "both.bin", std::ios::binary) << "written";
    std::ofstream(root / "overlay" / "both.bin", std::ios::binary) << "under";
    std::ofstream(root / "overlay" / "over.bin", std::ios::binary) << "over";
  });
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Packed",
                              fs::ProviderType::kProvider,
                              {},
                              {},
                              {},
                              std::make_shared<fs::test::MemoryProvider>(),
                              {{fixture.GetRoot() / "overlay", {}}},
                              fixture.GetRoot() / "writes"}));
  REQUIRE(file_system->AddSymbolicLink("packed:", "\\Device\\Packed"));
  REQUIRE(file_system->Mount({"\\Device\\Writes",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "writes",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("writes:", "\\Device\\Writes"));
  REQUIRE(file_system->Mount({"\\Device\\Over",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "overlay",
                              fs::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("over:", "\\Device\\Over"));
  fixture.RunOnGuestThread([](Caller& c) {
    const auto refused = [&](std::string_view source, std::string_view target) {
      INFO(source << " to " << target);
      CallingThread(c).SetLastError(kSentinelError);
      CHECK(c.XAM("CopyFileA", {c.AllocString(source), c.AllocString(target), 0}) == 0);
      CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_SHARING_VIOLATION));
    };
    refused("packed:\\save.bin", "writes:\\save.bin");
    refused("writes:\\save.bin", "packed:\\save.bin");
    refused("packed:\\both.bin", "writes:\\both.bin");
    refused("packed:\\over.bin", "over:\\over.bin");
    refused("over:\\over.bin", "packed:\\over.bin");
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "writes" / "save.bin") == 4);
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "writes" / "both.bin") == 7);
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "overlay" / "over.bin") == 4);
}

REX_TEST_CASE("files: CopyFileA removes the target of a failed copy", "[kernel][files][xam]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "old.bin", 4); });
  MountScratch(fixture);
  namespace fs = rex::filesystem;
  auto provider = std::make_shared<fs::test::MemoryProvider>();
  provider->AddFile("b.bin", "bytes");
  provider->FailReads(fs::BuildError(fs::FileSystemError::kIO, "the read fails"));
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount(
      {"\\Device\\Broken", fs::ProviderType::kProvider, {}, {}, {}, provider, {}, {}}));
  REQUIRE(file_system->AddSymbolicLink("broken:", "\\Device\\Broken"));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 source = c.AllocString("broken:\\b.bin");
    for (const char* target : {"scratch:\\new.bin", "scratch:\\old.bin"}) {
      INFO(target);
      CallingThread(c).SetLastError(kSentinelError);
      CHECK(c.XAM("CopyFileA", {source, c.AllocString(target), 0}) == 0);
      CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_UNSUCCESSFUL));
    }
  });
  CHECK_FALSE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "new.bin"));
  CHECK_FALSE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "old.bin"));
}

REX_TEST_CASE("files: CopyFileA keeps a retried copy onto a target that stays open",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "good.bin", 6);
    WriteScratch(root, "save.bin", 4);
    WriteScratch(root, "temp.bin", 4);
  });
  MountScratch(fixture);
  namespace fs = rex::filesystem;
  auto provider = std::make_shared<fs::test::MemoryProvider>();
  provider->AddFile("b.bin", "bytes");
  provider->FailReads(fs::BuildError(fs::FileSystemError::kIO, "the read fails"));
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount(
      {"\\Device\\Broken", fs::ProviderType::kProvider, {}, {}, {}, provider, {}, {}}));
  REQUIRE(file_system->AddSymbolicLink("broken:", "\\Device\\Broken"));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 target = c.AllocString("scratch:\\save.bin");
    const u32 held = CreateFileHandle(c, "scratch:\\save.bin", kReadWriteAccess, 7, 1, 0x20);
    CHECK(c.XAM("CopyFileA", {c.AllocString("broken:\\b.bin"), target, 0}) == 0);
    CHECK(c.XAM("CopyFileA", {c.AllocString("scratch:\\good.bin"), target, 0}) == 1);
    CHECK(c.Kernel("NtClose", {held}) == 0);

    const u32 temp = c.AllocString("scratch:\\temp.bin");
    const u32 kept = CreateFileHandle(c, "scratch:\\temp.bin", kReadWriteAccess, 7, 1, 0x20);
    CHECK(c.XAM("CopyFileA", {c.AllocString("broken:\\b.bin"), temp, 0}) == 0);
    const u32 removing = c.XAM("CreateFileA", {temp, kReadWriteAccess, 7, 0, 3, 0x04000000, 0});
    REQUIRE(removing != 0xFFFFFFFF);
    CHECK(c.XAM("CopyFileA", {c.AllocString("scratch:\\good.bin"), temp, 0}) == 1);
    CHECK(c.XAM("CloseHandle", {removing}) == 1);
    CHECK(c.Kernel("NtClose", {kept}) == 0);
  });
  REQUIRE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "save.bin"));
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "save.bin") == 6);
  CHECK_FALSE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "temp.bin"));
}

REX_TEST_CASE("files: CreateFileA reports a failed open and a file that existed",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "e.bin", 4); });
  MountScratch(fixture);
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Package",
                              rex::filesystem::ProviderType::kSTFS,
                              rex::test::GetFixtureFolder() / "stfs_con.bin",
                              rex::filesystem::MountFlags::kNone,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("package:", "\\Device\\Package"));
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kGenericReadWrite = 0xC0000000;
    constexpr u32 kWin32CreateNew = 1;
    constexpr u32 kWin32CreateAlways = 2;
    constexpr u32 kWin32OpenExisting = 3;
    constexpr u32 kWin32OpenAlways = 4;
    constexpr u32 kErrorAlreadyExists = 183;
    const auto create = [&](std::string_view path, u32 disposition) {
      CallingThread(c).SetLastError(kSentinelError);
      return c.XAM("CreateFileA",
                   {c.AllocString(path), kGenericReadWrite, 0, 0, disposition, 0, 0});
    };
    const auto fails = [&](std::string_view path, u32 disposition, rex::kernel::X_STATUS status) {
      CHECK(create(path, disposition) == 0xFFFFFFFF);
      CHECK(CallingThread(c).GetLastError() == NtToDos(status));
    };
    const auto opens = [&](std::string_view path, u32 disposition, u32 last_error) {
      const u32 handle = create(path, disposition);
      CHECK(handle != 0xFFFFFFFF);
      CHECK(CallingThread(c).GetLastError() == last_error);
      CHECK(c.XAM("CloseHandle", {handle}) == 1);
    };

    fails("scratch:\\absent", kWin32OpenExisting, rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
    fails("scratch:\\gone\\a.bin", kWin32OpenExisting, rex::kernel::X_STATUS_OBJECT_PATH_NOT_FOUND);
    REQUIRE(c.XAM("CreateDirectoryA", {c.AllocString("scratch:\\folder"), 0}) == 1);
    for (const auto& [path, disposition] : {std::pair{"scratch:\\e.bin", kWin32CreateNew},
                                            std::pair{"scratch:\\folder", kWin32CreateNew},
                                            std::pair{"scratch:\\folder", kWin32CreateAlways}}) {
      CHECK(create(path, disposition) == 0xFFFFFFFF);
      CHECK(CallingThread(c).GetLastError() == 80);
    }
    CHECK(create("package:\\a.txt", kWin32CreateNew) == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == 5);
    opens("scratch:\\e.bin", kWin32OpenAlways, kErrorAlreadyExists);
    opens("scratch:\\e.bin", kWin32CreateAlways, kErrorAlreadyExists);
    opens("scratch:\\open.bin", kWin32OpenAlways, 0);
    opens("scratch:\\create.bin", kWin32CreateAlways, 0);
    opens("scratch:\\new.bin", kWin32CreateNew, 0);
  });
}

REX_TEST_CASE("files: CreateFileA removes a delete on close file after its last handle",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "a.bin", 8);
    std::filesystem::create_directories(root / "scratch" / "full");
    std::ofstream(root / "scratch" / "full" / "child.bin") << "child";
    std::filesystem::create_directories(root / "fixed");
    std::ofstream(root / "fixed" / "disc.bin") << "disc";
  });
  MountScratch(fixture);
  namespace fs = rex::filesystem;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Fixed",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "fixed",
                              fs::MountFlags::kNone,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("fixed:", "\\Device\\Fixed"));
  const std::filesystem::path scratch = fixture.GetRoot() / "scratch";
  fixture.RunOnGuestThread([&scratch](Caller& c) {
    constexpr u32 kGenericRead = 0x80000000;
    constexpr u32 kShareReadWriteDelete = 7;
    constexpr u32 kWin32CreateNew = 1;
    constexpr u32 kWin32OpenExisting = 3;
    constexpr u32 kBackupSemantics = 0x02000000;
    constexpr u32 kDeleteOnClose = 0x04000000;
    const auto create = [&](std::string_view path, u32 disposition, u32 flags) {
      CallingThread(c).SetLastError(kSentinelError);
      return c.XAM("CreateFileA", {c.AllocString(path), kGenericRead, kShareReadWriteDelete, 0,
                                   disposition, flags, 0});
    };

    const u32 marked = create("scratch:\\temp.bin", kWin32CreateNew, kDeleteOnClose);
    REQUIRE(marked != 0xFFFFFFFF);
    const u32 other = create("scratch:\\temp.bin", kWin32OpenExisting, 0);
    REQUIRE(other != 0xFFFFFFFF);
    CHECK(c.XAM("CloseHandle", {marked}) == 1);
    CHECK(std::filesystem::exists(scratch / "temp.bin"));
    CHECK(c.XAM("CloseHandle", {other}) == 1);
    CHECK_FALSE(std::filesystem::exists(scratch / "temp.bin"));

    const u32 copied = create("scratch:\\t.bin", kWin32CreateNew, kDeleteOnClose);
    REQUIRE(copied != 0xFFFFFFFF);
    CHECK(c.XAM("CopyFileA",
                {c.AllocString("scratch:\\a.bin"), c.AllocString("scratch:\\t.bin"), 0}) == 1);
    CHECK(std::filesystem::exists(scratch / "t.bin"));
    CHECK(c.XAM("CloseHandle", {copied}) == 1);
    CHECK_FALSE(std::filesystem::exists(scratch / "t.bin"));

    CHECK(create("scratch:\\full", kWin32OpenExisting, kBackupSemantics | kDeleteOnClose) ==
          0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_DIRECTORY_NOT_EMPTY));

    const u32 disc = create("fixed:\\disc.bin", kWin32OpenExisting, kDeleteOnClose);
    REQUIRE(disc != 0xFFFFFFFF);
    CHECK(c.XAM("CloseHandle", {disc}) == 1);
  });
  CHECK(std::filesystem::exists(scratch / "full" / "child.bin"));
  CHECK(std::filesystem::exists(fixture.GetRoot() / "fixed" / "disc.bin"));
}

REX_TEST_CASE("files: CreateFileA opens directories and asynchronous handles by its flags",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "a.bin", 8);
    std::filesystem::create_directories(root / "scratch" / "folder");
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kGenericRead = 0x80000000;
    constexpr u32 kShareReadWriteDelete = 7;
    constexpr u32 kWin32OpenExisting = 3;
    constexpr u32 kBackupSemantics = 0x02000000;
    constexpr u32 kOverlapped = 0x40000000;
    constexpr u32 kErrorHandleEof = 38;
    const auto open = [&](std::string_view path, u32 flags) {
      return c.XAM("CreateFileA", {c.AllocString(path), kGenericRead, kShareReadWriteDelete, 0,
                                   kWin32OpenExisting, flags, 0});
    };

    CHECK(open("scratch:\\folder", 0) == 0xFFFFFFFF);
    const u32 folder = open("scratch:\\folder", kBackupSemantics);
    REQUIRE(folder != 0xFFFFFFFF);
    CHECK(c.XAM("CloseHandle", {folder}) == 1);
    const u32 writable =
        c.XAM("CreateFileA", {c.AllocString("scratch:\\folder"), 0xC0000000, kShareReadWriteDelete,
                              0, kWin32OpenExisting, kBackupSemantics, 0});
    REQUIRE(writable != 0xFFFFFFFF);
    CHECK(c.XAM("CloseHandle", {writable}) == 1);

    const u32 buffer = c.Alloc(4);
    const u32 count = c.Alloc(4);
    const u32 overlapped = c.Alloc(20);
    c.Store32(overlapped + 12, 0);
    c.Store32(overlapped + 16, 0);
    const auto read = [&](u32 handle, u32 offset) {
      c.Store32(overlapped + 8, offset);
      CallingThread(c).SetLastError(kSentinelError);
      return c.XAM("ReadFile", {handle, buffer, 4, count, overlapped});
    };

    const u32 synchronous = open("scratch:\\a.bin", 0);
    REQUIRE(synchronous != 0xFFFFFFFF);
    CHECK(read(synchronous, 0) == 1);
    CHECK(c.XAM("SetFilePointer", {synchronous, 0, 0, 1}) == 4);
    CHECK(read(synchronous, 8) == 1);
    CHECK(c.Load32(count) == 0);
    CHECK(c.XAM("CloseHandle", {synchronous}) == 1);

    const u32 asynchronous = open("scratch:\\a.bin", kOverlapped);
    REQUIRE(asynchronous != 0xFFFFFFFF);
    CHECK(read(asynchronous, 0) == 1);
    CHECK(c.XAM("SetFilePointer", {asynchronous, 0, 0, 1}) == 0);
    CHECK(read(asynchronous, 8) == 0);
    CHECK(CallingThread(c).GetLastError() == kErrorHandleEof);
    CHECK(c.XAM("CloseHandle", {asynchronous}) == 1);
  });
}

REX_TEST_CASE("files: FindFirstFileA, FindNextFileA and FindClose set the last error",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 data = c.Alloc(0x140);
    const auto first = [&](std::string_view path) {
      CallingThread(c).SetLastError(kSentinelError);
      return c.XAM("FindFirstFileA", {c.AllocString(path), data});
    };
    CHECK(first("scratch:\\absent\\*") == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND));
    CHECK(first("scratch:\\*.none") == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_NO_SUCH_FILE));
    CHECK(first("scratch:\\s.bin\\*") == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == 267);
    CHECK(first("scratch:\\") == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == 87);

    const u32 search = first("scratch:\\*.bin");
    REQUIRE(search != 0xFFFFFFFF);
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("FindNextFileA", {search, data}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_NO_MORE_FILES));

    const auto find_close = Caller::Resolve(rexshim_FindClose);
    CHECK(find_close(c, {search}) == 1);
    for (const u32 closed : {search, 0u}) {
      CallingThread(c).SetLastError(kSentinelError);
      CHECK(find_close(c, {closed}) == 0);
      CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_INVALID_HANDLE));
    }

    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("FindNextFileA", {rex::kernel::kHandleBase + 0x00FFFFFC, data}) == 0);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_INVALID_HANDLE));
  });
}

REX_TEST_CASE("files: the XAM handle, size and position calls set the last error",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "h.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateFileHandle(c, "scratch:\\h.bin", kReadWriteAccess, 7, 1, 0x20);
    const u32 read_only = CreateFileHandle(c, "scratch:\\h.bin", 0x80100000, 7, 1, 0x20);
    const u32 bad = rex::kernel::kHandleBase + 0x00FFFFFC;
    const u32 out = c.Alloc(8);
    const u32 absent = c.AllocString("scratch:\\absent");
    const auto check = [&](const char* name, std::initializer_list<u64> args, u32 result,
                           u32 last_error) {
      INFO(name);
      CallingThread(c).SetLastError(kSentinelError);
      CHECK(c.XAM(name, args) == result);
      CHECK(CallingThread(c).GetLastError() == last_error);
    };
    const u32 invalid_handle = NtToDos(rex::kernel::X_STATUS_INVALID_HANDLE);
    const u32 invalid_parameter = NtToDos(rex::kernel::X_STATUS_INVALID_PARAMETER);
    const u32 not_found = NtToDos(rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);

    check("SetFilePointer", {handle, 0, 0, 2}, 8, 0);
    check("SetFilePointer", {handle, 0, 0, 3}, 0xFFFFFFFF, invalid_parameter);
    check("SetFilePointer", {bad, 0, 0, 0}, 0xFFFFFFFF, invalid_handle);
    check("SetFilePointerEx", {handle, 0, out, 3}, 0, invalid_parameter);
    check("SetFilePointerEx", {bad, 0, out, 0}, 0, invalid_handle);
    check("GetFileSize", {handle, 0}, 8, 0);
    check("GetFileSize", {bad, 0}, 0xFFFFFFFF, invalid_handle);
    check("GetFileSizeEx", {bad, out}, 0, invalid_handle);
    check("SetEndOfFile", {bad}, 0, invalid_handle);
    check("SetEndOfFile", {read_only}, 0, NtToDos(rex::kernel::X_STATUS_ACCESS_DENIED));
    check("SetFileTime", {bad, 0, 0, 0}, 0, invalid_handle);
    check("FlushFileBuffers", {bad}, 0, invalid_handle);
    check("FlushFileBuffers", {handle}, 1, kSentinelError);
    check("FlushFileBuffers", {read_only}, 1, kSentinelError);
    check("CloseHandle", {bad}, 0, invalid_handle);
    check("CloseHandle", {0}, 0, invalid_handle);
    check("GetFileAttributesA", {absent}, 0xFFFFFFFF, not_found);
    check("GetDiskFreeSpaceExA", {absent, 0, out, 0}, 0, not_found);
    CHECK(c.Kernel("NtClose", {read_only}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "h.bin") == 8);
}

REX_TEST_CASE("files: the position follows a transfer at a given offset", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "scratch");
    std::ofstream out(root / "scratch" / "p.bin", std::ios::binary);
    const char bytes[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    out.write(bytes, sizeof(bytes));
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 block = c.Alloc(8);
    const u32 buffer = c.Alloc(16);
    const auto read = [&](u32 handle, u32 offset_ptr) {
      CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, block, buffer, 4, offset_ptr}) == 0);
      return c.Load32(buffer);
    };
    const u32 handle = CreateFileHandle(c, "scratch:\\p.bin", kReadWriteAccess, 7, 1, 0x20);
    read(handle, c.AllocQuad(8));
    CHECK(read(handle, c.AllocQuad(0)) == 0x00010203);
    CHECK(read(handle, 0) == 0x04050607);

    c.Store32(buffer, 0xAABBCCDD);
    CHECK(c.Kernel("NtWriteFile", {handle, 0, 0, 0, block, buffer, 4, c.AllocQuad(4)}) == 0);
    CHECK(read(handle, 0) == 0x08090A0B);

    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("SetFilePointer", {handle, static_cast<u32>(-100), 0, 1}) == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == 131);
    CHECK(c.XAM("SetFilePointer", {handle, 0, 0, 1}) == 12);

    const u32 segments = c.Alloc(4);
    c.Store32(segments, buffer);
    CHECK(c.Kernel("NtReadFileScatter", {handle, 0, 0, 0, block, segments, 4, c.AllocQuad(0)}) ==
          0);
    CHECK(c.Load32(buffer) == 0x00010203);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    const u32 async = CreateFileHandle(c, "scratch:\\p.bin", kReadWriteAccess, 7, 1, 0);
    read(async, c.AllocQuad(8));
    CHECK(c.XAM("SetFilePointer", {async, 0, 0, 1}) == 0);
    CHECK(c.Kernel("NtClose", {async}) == 0);
  });
}

REX_TEST_CASE("files: a byte offset of -2 is the position and -1 on a write is the end",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "o.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kInvalid = rex::kernel::X_STATUS_INVALID_PARAMETER;
    const u32 block = c.Alloc(8);
    const u32 buffer = c.Alloc(8);
    const u32 segments = c.Alloc(4);
    c.Store32(segments, buffer);
    const auto transfer = [&](const char* name, u32 handle, i64 offset) {
      return c.Kernel(name, {handle, 0, 0, 0, block,
                             std::string_view(name).ends_with("Scatter") ? segments : buffer, 2,
                             c.AllocQuad(offset)});
    };
    const u32 info = c.Alloc(0x38);
    const auto size = [&](u32 handle) {
      CHECK(c.Kernel("NtQueryInformationFile",
                     {handle, block, info, 0x38, rex::kernel::XFileNetworkOpenInformation}) == 0);
      return c.Load32(info + 0x2C);
    };

    const u32 handle = CreateFileHandle(c, "scratch:\\o.bin", kReadWriteAccess, 7, 1, 0x20);
    CHECK(transfer("NtReadFile", handle, -2) == 0);
    CHECK(transfer("NtReadFileScatter", handle, -2) == 0);
    CHECK(c.XAM("SetFilePointer", {handle, 0, 0, 1}) == 4);

    c.Store32(buffer, 0x61626364);
    CHECK(transfer("NtWriteFile", handle, -1) == 0);
    CHECK(size(handle) == 10);
    CHECK(c.XAM("SetFilePointer", {handle, 0, 0, 1}) == 10);

    CHECK(transfer("NtReadFile", handle, -1) == kInvalid);
    CHECK(transfer("NtReadFileScatter", handle, -1) == kInvalid);
    CHECK(transfer("NtReadFile", handle, -3) == kInvalid);
    CHECK(transfer("NtWriteFile", handle, -3) == kInvalid);
    CHECK(c.XAM("SetFilePointer", {handle, 0, 0, 1}) == 10);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    const u32 async = CreateFileHandle(c, "scratch:\\o.bin", kReadWriteAccess, 7, 1, 0);
    CHECK(transfer("NtReadFile", async, -2) == kInvalid);
    CHECK(transfer("NtWriteFile", async, -2) == kInvalid);
    CHECK(transfer("NtReadFileScatter", async, -2) == kInvalid);
    CHECK(transfer("NtWriteFile", async, -1) == 0);
    CHECK(size(async) == 12);

    const u32 overlapped = c.Alloc(20);
    const u32 count = c.Alloc(4);
    c.Store32(overlapped + 12, 0xFFFFFFFF);
    c.Store32(overlapped + 16, 0);
    c.Store32(overlapped + 8, 0xFFFFFFFF);
    CHECK(c.XAM("WriteFile", {async, buffer, 2, count, overlapped}) == 1);
    CHECK(size(async) == 14);
    CHECK(c.XAM("ReadFile", {async, buffer, 2, count, overlapped}) == 0);
    CHECK(c.Load32(overlapped) == kInvalid);
    c.Store32(overlapped + 8, 0xFFFFFFFE);
    CHECK(c.XAM("ReadFile", {async, buffer, 2, count, overlapped}) == 0);
    CHECK(c.Load32(overlapped) == kInvalid);
    CHECK(c.Kernel("NtClose", {async}) == 0);
  });
}

REX_TEST_CASE("files: a handle with only append access writes at the end of the file",
              "[kernel][files]") {
  KernelFixture fixture;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  REQUIRE(file_system->Mount({"\\Device\\Memory",
                              rex::filesystem::ProviderType::kMemory,
                              {},
                              rex::filesystem::MountFlags::kWritable,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->AddSymbolicLink("memory:", "\\Device\\Memory"));
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kAppendAccess = 0x00100004;
    const u32 bytes = FillBytes(c, 8, 0x10);
    const u32 handle = CreateFileHandle(c, "memory:\\a.bin", kReadWriteAccess, 7, 2, 0x20);
    CHECK(WriteAt(c, handle, bytes, 4, 0) == 0);

    const u32 append = CreateFileHandle(c, "memory:\\a.bin", kAppendAccess, 7, 1, 0x20);
    const u32 block = c.Alloc(8);
    CHECK(c.Kernel("NtWriteFile", {append, 0, 0, 0, block, bytes + 4, 2, 0}) == 0);
    CHECK(WriteAt(c, append, bytes + 6, 2, 0) == 0);

    const u32 read = c.Alloc(8);
    CHECK(ReadAt(c, handle, read, 8, 0) == 0);
    CHECK(ReadBytes(c, read, 8) == ReadBytes(c, bytes, 8));
    CHECK(c.Kernel("NtClose", {append}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: appends of two threads through two handles keep every write",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "a.bin", 0); });
  MountScratch(fixture);
  constexpr int kWrites = 200;
  constexpr u64 kEndOfFile = ~u64{0};
  fixture.RunOnGuestThread([](Caller& c) {
    const auto append = [](Caller& thread) {
      const u32 bytes = FillBytes(thread, 4, 0x10);
      const u32 handle = CreateFileHandle(thread, "scratch:\\a.bin", kReadWriteAccess, 7, 1, 0x20);
      for (int i = 0; i < kWrites; ++i) {
        CHECK(WriteAt(thread, handle, bytes, 4, kEndOfFile) == 0);
      }
      CHECK(thread.Kernel("NtClose", {handle}) == 0);
    };
    const u32 first = c.Spawn(append);
    const u32 second = c.Spawn(append);
    rex::test::Join(c, first);
    rex::test::Join(c, second);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "a.bin") == u64{8} * kWrites);
}

REX_TEST_CASE("files: a transfer refuses a buffer that wraps or leaves the heaps",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "w.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 block = c.Alloc(8);
    const u32 handle = CreateFileHandle(c, "scratch:\\w.bin", kReadWriteAccess, 7, 1, 0x20);
    for (const u32 buffer : {0xFFFFFFF0u, 0x7EFFFFF0u}) {
      for (const char* transfer : {"NtReadFile", "NtWriteFile"}) {
        CHECK(c.Kernel(transfer, {handle, 0, 0, 0, block, buffer, 0x40, c.AllocQuad(0)}) ==
              rex::kernel::X_STATUS_ACCESS_VIOLATION);
      }
    }
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(std::filesystem::file_size(fixture.GetRoot() / "scratch" / "w.bin") == 4);
}

REX_TEST_CASE("files: a transfer refuses reserved, decommitted and protected virtual pages",
              "[kernel][files]") {
  KernelFixture fixture(
      [](const std::filesystem::path& root) { WriteScratch(root, "v.bin", 0x2000); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kViolation = rex::kernel::X_STATUS_ACCESS_VIOLATION;
    auto* heap = StateOf(c.GetRuntime()).GetAddressSpace()->LookupHeapByType(false, 4096);
    const auto allocate = [&](u32 type, u32 protect) {
      u32 address = 0;
      REQUIRE(heap->Alloc(0x2000, 0x1000, type, protect, false, &address));
      return address;
    };
    constexpr u32 kCommitted =
        rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;
    constexpr u32 kReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;

    const u32 reserved = allocate(rex::kernel::kMemoryAllocationReserve, kReadWrite);
    const u32 decommitted = allocate(kCommitted, kReadWrite);
    REQUIRE(heap->Decommit(decommitted + 0x1000, 0x1000));
    const u32 read_only = allocate(kCommitted, rex::kernel::kMemoryProtectRead);

    const u32 block = c.Alloc(8);
    const u32 handle = CreateFileHandle(c, "scratch:\\v.bin", kReadWriteAccess, 7, 1, 0x20);
    const auto transfer = [&](const char* name, u32 buffer) {
      return c.Kernel(name, {handle, 0, 0, 0, block, buffer, 0x2000, c.AllocQuad(0)});
    };
    for (const u32 buffer : {0x100u, reserved, decommitted}) {
      CHECK(transfer("NtReadFile", buffer) == kViolation);
      CHECK(transfer("NtWriteFile", buffer) == kViolation);
    }
    CHECK(transfer("NtReadFile", read_only) == kViolation);
    CHECK(transfer("NtWriteFile", read_only) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("files: 64 bit file values cross the XAM calls whole", "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "q.bin", 8); });
  MountScratch(fixture);
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  fixture.RunOnGuestThread([&](Caller& c) {
    const u32 handle = CreateFileHandle(c, "scratch:\\q.bin", kReadWriteAccess, 7, 1, 0x20);
    const u32 out = c.Alloc(8);
    const auto load64 = [&](u32 address) {
      return (static_cast<u64>(c.Load32(address)) << 32) | c.Load32(address + 4);
    };
    CHECK(c.XAM("SetFilePointerEx", {handle, 0x100000002ull, out, 0}) == 1);
    CHECK(load64(out) == 0x100000002ull);
    CHECK(c.XAM("SetFilePointerEx", {handle, static_cast<u64>(-3), out, 1}) == 1);
    CHECK(load64(out) == 0xFFFFFFFFull);
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("SetFilePointerEx", {handle, static_cast<u64>(-1), 0, 0}) == 0);
    CHECK(CallingThread(c).GetLastError() == 131);

    const u32 high = c.Alloc(4);
    CHECK(c.XAM("SetFilePointer", {handle, 0x80000000u, high, 0}) == 0x80000000u);
    CHECK(c.Load32(high) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    const auto volume = file_system->GetVolume("scratch:");
    REQUIRE(volume);
    const u64 total = static_cast<u64>(volume->total_allocation_units) *
                      volume->sectors_per_allocation_unit * volume->bytes_per_sector;
    const u32 total_ptr = c.Alloc(8);
    REQUIRE(c.XAM("GetDiskFreeSpaceExA", {c.AllocString("scratch:"), 0, total_ptr, 0}) == 1);
    CHECK(load64(total_ptr) == total);
  });
}

REX_TEST_CASE("files: ReadFile and WriteFile report the count, the block, the event and the error",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "x.bin", 8); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kErrorInvalidHandle = 6;
    const u32 handle = CreateFileHandle(c, "scratch:\\x.bin", kReadWriteAccess, 7, 1, 0x20);
    const u32 read_only = CreateFileHandle(c, "scratch:\\x.bin", 0x80100000, 7, 1, 0x20);
    const u32 event = NewEvent(c);
    const u32 buffer = c.Alloc(16);
    const u32 count = c.Alloc(4);
    const u32 block = c.Alloc(20);
    const auto signaled = [&] {
      return c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(0)}) == 0;
    };
    const auto call = [&](const char* name, u32 file, u32 overlapped, u32 offset) {
      c.Store32(count, 0xCDCDCDCD);
      c.Store32(block, 0xCDCDCDCD);
      c.Store32(block + 4, 0xCDCDCDCD);
      c.Store32(block + 8, offset);
      c.Store32(block + 12, 0);
      c.Store32(block + 16, event);
      CallingThread(c).SetLastError(kSentinelError);
      return c.XAM(name, {file, buffer, 4, count, overlapped});
    };

    for (const char* name : {"ReadFile", "WriteFile"}) {
      INFO(name);
      CHECK(call(name, handle, 0, 0) == 1);
      CHECK(c.Load32(count) == 4);

      c.Kernel("NtClearEvent", {event});
      CHECK(call(name, handle, block, 4) == 1);
      CHECK(c.Load32(count) == 4);
      CHECK(c.Load32(block) == 0);
      CHECK(c.Load32(block + 4) == 4);
      CHECK(signaled());

      CHECK(call(name, 0xF0000000, block, 0) == 0);
      CHECK(c.Load32(count) == 0);
      CHECK(c.Load32(block) == rex::kernel::X_STATUS_INVALID_HANDLE);
      CHECK(c.Load32(block + 4) == 0);
      CHECK(CallingThread(c).GetLastError() == kErrorInvalidHandle);
    }

    CHECK(call("ReadFile", handle, block, 16) == 1);
    CHECK(c.Load32(count) == 0);
    CHECK(c.Load32(block) == 0);
    CHECK(c.Load32(block + 4) == 0);
    CHECK(signaled());

    REQUIRE(c.Kernel("NtSetInformationFile", {handle, block, c.AllocQuad(12), 8,
                                              rex::kernel::XFilePositionInformation}) == 0);
    CHECK(call("ReadFile", handle, 0, 0) == 1);
    CHECK(c.Load32(count) == 0);

    CHECK(call("WriteFile", read_only, block, 0) == 0);
    CHECK(c.Load32(block) == rex::kernel::X_STATUS_ACCESS_DENIED);
    CHECK(CallingThread(c).GetLastError() == NtToDos(rex::kernel::X_STATUS_ACCESS_DENIED));
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtClose", {read_only}) == 0);
  });
}

REX_TEST_CASE("files: NtDeleteFile removes a file and an empty directory", "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    WriteScratch(root, "r.bin", 4);
    std::filesystem::create_directories(root / "scratch" / "full");
    std::filesystem::create_directories(root / "scratch" / "empty");
    std::ofstream(root / "scratch" / "full" / "kept.bin") << "kept";
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const auto remove = [&](const char* path) {
      return c.Kernel("NtDeleteFile", {c.AllocAttributes(path)});
    };
    CHECK(remove("scratch:\\r.bin") == 0);
    CHECK(remove("scratch:\\empty") == 0);
    CHECK(remove("scratch:\\full") == rex::kernel::X_STATUS_DIRECTORY_NOT_EMPTY);
    CHECK(remove("scratch:\\absent") == rex::kernel::X_STATUS_OBJECT_NAME_NOT_FOUND);
  });
  const std::filesystem::path scratch = fixture.GetRoot() / "scratch";
  CHECK_FALSE(std::filesystem::exists(scratch / "r.bin"));
  CHECK_FALSE(std::filesystem::exists(scratch / "empty"));
  CHECK(std::filesystem::file_size(scratch / "full" / "kept.bin") == 4);
}

REX_TEST_CASE("files: StfsCreateDevice empties a volume with nested folders", "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 raw = OpenCachePartition(c);
    const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    REQUIRE(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) == 0);
    REQUIRE(c.Kernel("ObCreateSymbolicLink",
                     {AllocAnsi(c, "\\??\\cache:"), AllocAnsi(c, "\\Device\\cache0")}) == 0);
    rex::filesystem::IFileSystem& file_system = *StateOf(c.GetRuntime()).GetFileSystem();
    REQUIRE(file_system.CreateDirectories("cache:\\d\\e"));
    WriteCacheFile(c, "cache:\\d\\e\\f.bin", FillBytes(c, 16, 0x30));

    const u32 again = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    CHECK(c.Kernel("StfsCreateDevice", {again, kSTFSParametersSize, 0}) == 0);
    CHECK_FALSE(file_system.GetFileInfo("cache:\\d"));
  });
}

REX_TEST_CASE("files: the opens of a title pass their share access", "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "s.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kErrorSharingViolation = 32;
    constexpr u32 kGenericRead = 0x80000000;
    constexpr u32 kGenericWrite = 0x40000000;
    constexpr u32 kWin32OpenExisting = 3;
    const u32 handle_ptr = c.Alloc(4);
    const u32 status_block = c.Alloc(8);
    const auto create = [&](u32 access, u32 share) {
      return c.Kernel("NtCreateFile", {handle_ptr, access, c.AllocAttributes("scratch:\\s.bin"),
                                       status_block, 0, 0, share, 1, 0x20});
    };
    const auto open = [&](u32 access, u32 share) {
      return c.Kernel("NtOpenFile", {handle_ptr, access, c.AllocAttributes("scratch:\\s.bin"),
                                     status_block, share, 0x20});
    };
    const auto win32 = [&](u32 access, u32 share) {
      CallingThread(c).SetLastError(kSentinelError);
      return c.XAM("CreateFileA",
                   {c.AllocString("scratch:\\s.bin"), access, share, 0, kWin32OpenExisting, 0, 0});
    };

    REQUIRE(create(kReadWriteAccess, 1) == 0);
    const u32 holder = c.Load32(handle_ptr);
    CHECK(create(kReadWriteAccess, 3) == rex::kernel::X_STATUS_SHARING_VIOLATION);
    CHECK(open(kReadAccess, 1) == rex::kernel::X_STATUS_SHARING_VIOLATION);
    CHECK(win32(kGenericWrite, 7) == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == kErrorSharingViolation);
    CHECK(win32(kGenericRead, 1) == 0xFFFFFFFF);
    CHECK(CallingThread(c).GetLastError() == kErrorSharingViolation);
    REQUIRE(open(kReadAccess, 3) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
    const u32 reader = win32(kGenericRead, 3);
    CHECK(reader != 0xFFFFFFFF);
    CHECK(c.XAM("CloseHandle", {reader}) == 1);
    CHECK(c.Kernel("NtClose", {holder}) == 0);

    const u32 exclusive = win32(kGenericRead, 0);
    REQUIRE(exclusive != 0xFFFFFFFF);
    CHECK(create(kReadAccess, 7) == rex::kernel::X_STATUS_SHARING_VIOLATION);
    const u32 copy_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtDuplicateObject", {exclusive, copy_ptr, 0}) == 0);
    CHECK(c.XAM("CloseHandle", {exclusive}) == 1);
    CHECK(create(kReadAccess, 7) == rex::kernel::X_STATUS_SHARING_VIOLATION);
    CHECK(c.Kernel("NtClose", {c.Load32(copy_ptr)}) == 0);
    REQUIRE(create(kReadWriteAccess, 0) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  });
}

REX_TEST_CASE("files: a file held without delete share is not deleted or moved by its path",
              "[kernel][files][xam]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "h.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kErrorSharingViolation = 32;
    const u32 held = CreateFileHandle(c, "scratch:\\h.bin", kReadAccess, 3, 1, 0x20);
    CHECK(c.Kernel("NtDeleteFile", {c.AllocAttributes("scratch:\\h.bin")}) ==
          rex::kernel::X_STATUS_SHARING_VIOLATION);
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(c.XAM("DeleteFileA", {c.AllocString("scratch:\\h.bin")}) == 0);
    CHECK(CallingThread(c).GetLastError() == kErrorSharingViolation);
    CallingThread(c).SetLastError(kSentinelError);
    CHECK(Caller::Resolve(rexshim_MoveFileA)(
              c, {c.AllocString("scratch:\\h.bin"), c.AllocString("scratch:\\i.bin")}) == 0);
    CHECK(CallingThread(c).GetLastError() == kErrorSharingViolation);
    CHECK(c.Kernel("NtClose", {held}) == 0);
    CHECK(c.Kernel("NtDeleteFile", {c.AllocAttributes("scratch:\\h.bin")}) == 0);
  });
  CHECK_FALSE(std::filesystem::exists(fixture.GetRoot() / "scratch" / "h.bin"));
}

REX_TEST_CASE("files: the SDK opens of an attribute query and an STFS device refuse no open",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) { WriteScratch(root, "q.bin", 4); });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 folder = OpenFileHandle(c, "scratch:\\", kReadAccess, kShareAll, kDirectoryFile);
    const u32 held = CreateFileHandle(c, "scratch:\\q.bin", kReadAccess, 0, 1, 0x20);
    const u32 attributes = c.AllocAttributes("q.bin");
    c.Store32(attributes, folder);
    CHECK(c.Kernel("NtQueryFullAttributesFile", {attributes, c.Alloc(56)}) == 0);
    CHECK(c.Kernel("NtClose", {held}) == 0);
    CHECK(c.Kernel("NtClose", {folder}) == 0);

    const u32 raw = OpenCachePartition(c);
    const u32 block = AllocSTFSParameters(c, "\\Device\\cache0", raw);
    REQUIRE(c.Kernel("StfsCreateDevice", {block, kSTFSParametersSize, 0}) == 0);
    const u32 root = OpenFileHandle(c, "\\Device\\cache0\\", kReadAccess, 0, kDirectoryFile);
    CHECK(c.Kernel("NtClose", {root}) == 0);
    CHECK(c.Kernel("NtClose", {raw}) == 0);
  });
}
