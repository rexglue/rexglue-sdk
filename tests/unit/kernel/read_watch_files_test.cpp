/**
 * @file        tests/unit/kernel/read_watch_files_test.cpp
 * @brief       Kernel file reads and writes, host copies and title context read watches
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include <rex/filesystem/file_system.h>
#include <rex/filesystem/mount.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>
#include <rex/memory/virtual_memory.h>

#include "kernel/title_context.h"
#include "kernel/title_state.h"
#include "kernel_fixture.h"

using rex::PhysicalReadAccess;
using rex::u32;
using rex::u8;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kReadWriteAccess = 0xC0100000;
constexpr u32 kGuestPage = 0x1000;
constexpr u8 kProvided = 0xAB;

/**
 * Gives each 4 KiB page the provided byte on its first read or write, as a resolve copy would,
 * unless a discard came first.
 */
struct Provider {
  rex::kernel::GuestAddressSpace* memory = nullptr;
  std::vector<PhysicalReadAccess> calls;
  std::set<u32> settled_pages;

  static void Callback(void* context, u32 address, u32 length, PhysicalReadAccess access) {
    auto* provider = static_cast<Provider*>(context);
    provider->calls.push_back(access);
    for (u32 page = address; page < address + length; page += kGuestPage) {
      if (provider->settled_pages.insert(page).second && access != PhysicalReadAccess::kDiscard) {
        std::memset(provider->memory->TranslatePhysical(page), kProvided, kGuestPage);
      }
    }
  }
};

/** A host page aligned physical block with a provider registered. */
class ProvidedBlock {
 public:
  ProvidedBlock(rex::kernel::GuestAddressSpace& memory, u32 size) : memory_(memory), size_(size) {
    const auto host_page = static_cast<u32>(rex::memory::GetPageSize());
    address_ = memory_.SystemHeapAlloc(size_, host_page, rex::kernel::kSystemHeapPhysical);
    REQUIRE(address_ != 0);
    physical_ = memory_.GetPhysicalAddress(address_);
    provider_.memory = &memory_;
    handle_ = memory_.RegisterPhysicalMemoryReadCallback(Provider::Callback, &provider_);
  }

  ~ProvidedBlock() {
    memory_.UnregisterPhysicalMemoryReadCallback(handle_);
    memory_.SystemHeapFree(address_);
  }

  void ArmRead() { memory_.EnablePhysicalMemoryAccessCallbacks(physical_, size_, false, true); }

  /** Reads a byte through the raw physical view, which no watch protects. */
  u8 Byte(u32 offset) const { return *memory_.TranslatePhysical<const u8*>(physical_ + offset); }

  u32 GetAddress() const { return address_; }
  u32 GetPhysical() const { return physical_; }
  const Provider& GetProvider() const { return provider_; }

 private:
  rex::kernel::GuestAddressSpace& memory_;
  u32 size_;
  u32 address_ = 0;
  u32 physical_ = 0;
  Provider provider_;
  void* handle_ = nullptr;
};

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
  REQUIRE(file_system->Link("scratch:", "\\Device\\Scratch"));
}

u32 OpenScratch(Caller& c, const char* path) {
  const u32 handle_ptr = c.Alloc(4);
  const u32 status_block = c.Alloc(8);
  REQUIRE(c.Kernel("NtCreateFile", {handle_ptr, kReadWriteAccess, c.AllocAttributes(path),
                                    status_block, 0, 0, 3, 1, 0x20}) == 0);
  return c.Load32(handle_ptr);
}

u8 FileByte(u32 offset) {
  return static_cast<u8>(offset * 7 + 1);
}

}  // namespace

REX_TEST_CASE("A file read into read watched memory lands over the contents of its edge pages",
              "[kernel][read_watch]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "scratch");
    std::ofstream out(root / "scratch" / "r.bin", std::ios::binary);
    for (u32 i = 0; i < 4 * kGuestPage; ++i) {
      out.put(static_cast<char>(FileByte(i)));
    }
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    ProvidedBlock block(memory, 4 * kGuestPage);
    const u32 handle = OpenScratch(c, "scratch:\\r.bin");
    block.ArmRead();
    const u32 status_block = c.Alloc(8);
    REQUIRE(
        c.Kernel("NtReadFile", {handle, 0, 0, 0, status_block, block.GetAddress() + kGuestPage / 2,
                                rex::u64{2} * kGuestPage, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(status_block + 4) == 2 * kGuestPage);
    REQUIRE_FALSE(block.GetProvider().calls.empty());
    CHECK(block.GetProvider().calls.front() == PhysicalReadAccess::kWrite);
    CHECK(block.Byte(0) == kProvided);
    CHECK(block.Byte(kGuestPage / 2 - 1) == kProvided);
    bool file_bytes = true;
    for (u32 i = 0; i < 2 * kGuestPage; ++i) {
      file_bytes = file_bytes && block.Byte(kGuestPage / 2 + i) == FileByte(i);
    }
    CHECK(file_bytes);
    CHECK(block.Byte(kGuestPage / 2 + 2 * kGuestPage) == kProvided);
    CHECK(block.Byte(3 * kGuestPage - 1) == kProvided);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("A file write from read watched memory writes what the read callbacks provide",
              "[kernel][read_watch]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "scratch");
    std::ofstream(root / "scratch" / "w.bin", std::ios::binary);
  });
  MountScratch(fixture);
  fixture.RunOnGuestThread([](Caller& c) {
    auto& memory = *StateOf(c.GetRuntime()).GetAddressSpace();
    ProvidedBlock block(memory, kGuestPage);
    const u32 handle = OpenScratch(c, "scratch:\\w.bin");
    block.ArmRead();
    const u32 status_block = c.Alloc(8);
    CHECK(c.Kernel("NtWriteFile",
                   {handle, 0, 0, 0, status_block, block.GetAddress(), 16, c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(status_block + 4) == 16);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  std::ifstream in(fixture.GetRoot() / "scratch" / "w.bin", std::ios::binary);
  const std::string written((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(written == std::string(16, static_cast<char>(kProvided)));
}

REX_TEST_CASE("A copy to physical memory over a read watch lands over its edge pages",
              "[kernel][read_watch]") {
  KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ProvidedBlock block(memory, 4 * kGuestPage);
  block.ArmRead();
  const std::vector<std::byte> data(size_t{2} * kGuestPage, std::byte{0x5A});
  REQUIRE(context.CopyToPhysical(block.GetPhysical() + kGuestPage / 2, data).has_value());
  REQUIRE_FALSE(block.GetProvider().calls.empty());
  CHECK(block.GetProvider().calls.front() == PhysicalReadAccess::kWrite);
  CHECK(block.Byte(kGuestPage / 2 - 1) == kProvided);
  CHECK(block.Byte(kGuestPage / 2) == 0x5A);
  CHECK(block.Byte(kGuestPage / 2 + 2 * kGuestPage - 1) == 0x5A);
  CHECK(block.Byte(kGuestPage / 2 + 2 * kGuestPage) == kProvided);
}

namespace {

struct RecordingReadListener final : rex::IPhysicalReadListener {
  void OnPhysicalRead(rex::PhysicalRange range, PhysicalReadAccess access) override {
    calls.push_back({range.address, range.length, access});
  }
  struct Call {
    u32 address = 0;
    u32 length = 0;
    PhysicalReadAccess access = PhysicalReadAccess::kRead;
    bool operator==(const Call&) const = default;
  };
  std::vector<Call> calls;
};

}  // namespace

REX_TEST_CASE("The title context arms read watches and calls its read listeners",
              "[kernel][read_watch]") {
  KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::IPhysicalWriteWatch& write_watch = context;
  REQUIRE(write_watch.GetReadWatch() == static_cast<rex::IPhysicalReadWatch*>(&context));
  const auto host_page = static_cast<u32>(rex::memory::GetPageSize());
  const u32 address =
      memory.SystemHeapAlloc(host_page, host_page, rex::kernel::kSystemHeapPhysical);
  REQUIRE(address != 0);
  const u32 physical = memory.GetPhysicalAddress(address);
  RecordingReadListener listener;
  {
    const rex::ScopeGuard guard = context.AddReadListener(listener);
    context.WatchPhysicalReads({physical, host_page});
    CHECK(memory.HandleAccessViolation(memory.TranslateVirtual(address), false) ==
          rex::kernel::AccessViolationResult::kResumed);
    const RecordingReadListener::Call read{physical, host_page, PhysicalReadAccess::kRead};
    CHECK(listener.calls == std::vector<RecordingReadListener::Call>{read, read});
    context.WatchPhysicalReads({physical, host_page});
  }
  CHECK(memory.HandleAccessViolation(memory.TranslateVirtual(address), false) ==
        rex::kernel::AccessViolationResult::kResumed);
  CHECK(listener.calls.size() == 2);
  memory.SystemHeapFree(address);
}
