/**
 * @file        tests/unit/kernel/read_watch_test.cpp
 * @brief       Read watches over guest physical memory
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <future>
#include <string>
#include <utility>
#include <vector>

#include <rex/kernel/heap.h>
#include <rex/math.h>
#include <rex/memory/virtual_memory.h>
#include <rex/platform/lock_order.h>
#include <rex/utility.h>

#include "test_memory.h"

using rex::PhysicalReadAccess;
using rex::kernel::AccessViolationResult;
using rex::kernel::GuestAddressSpace;

namespace {

constexpr rex::u32 kGuestPage = 0x1000;

struct ReadCall {
  rex::u32 address = 0;
  rex::u32 length = 0;
  PhysicalReadAccess access = PhysicalReadAccess::kRead;
  bool watch_lock_free = false;

  bool operator==(const ReadCall&) const = default;
};

/** Records the read and invalidation callbacks in the order they run. */
struct Recorder {
  GuestAddressSpace* memory = nullptr;
  rex::platform::RankedMutex* watch_mutex = nullptr;
  std::vector<ReadCall> reads;
  std::vector<std::string> events;
  /** Written to the first word of the range by the first read callback, when not 0. */
  rex::u32 provided_value = 0;
};

bool IsWatchLockFree(rex::platform::RankedMutex* mutex) {
  return std::async(std::launch::async,
                    [mutex] {
                      if (!mutex->try_lock()) {
                        return false;
                      }
                      mutex->unlock();
                      return true;
                    })
      .get();
}

void RecordRead(void* context, rex::u32 address, rex::u32 length, PhysicalReadAccess access) {
  auto* recorder = static_cast<Recorder*>(context);
  recorder->reads.push_back({address, length, access, IsWatchLockFree(recorder->watch_mutex)});
  recorder->events.push_back("read");
  if (recorder->provided_value) {
    std::memcpy(recorder->memory->TranslatePhysical(address), &recorder->provided_value,
                sizeof(recorder->provided_value));
    recorder->provided_value = 0;
  }
}

std::pair<rex::u32, rex::u32> RecordWrite(void* context, rex::u32, rex::u32, bool) {
  static_cast<Recorder*>(context)->events.push_back("write");
  return {0, UINT32_MAX};
}

rex::memory::PageAccess HostAccess(void* address) {
  size_t length = rex::memory::GetPageSize();
  rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
  REQUIRE(rex::memory::QueryProtect(address, length, access));
  return access;
}

/** A host page aligned physical allocation with the read callback registered. */
class WatchedBlock {
 public:
  explicit WatchedBlock(rex::u32 size = 0)
      : memory_(rex::test::GetTestMemory()),
        host_page_(static_cast<rex::u32>(rex::memory::GetPageSize())) {
    size_ = size ? size : host_page_;
    address_ = memory_.SystemHeapAlloc(size_, host_page_, rex::kernel::kSystemHeapPhysical);
    REQUIRE(address_ != 0);
    host_ = memory_.TranslateVirtual<rex::u8*>(address_);
    REQUIRE((reinterpret_cast<uintptr_t>(host_) & (host_page_ - 1)) == 0);
    physical_ = memory_.GetPhysicalAddress(address_);
    heap_ = static_cast<rex::kernel::PhysicalHeap*>(memory_.LookupHeap(address_));
    auto probe = memory_.LockWatches();
    recorder_.watch_mutex = probe.mutex();
    probe.unlock();
    recorder_.memory = &memory_;
    read_handle_ = memory_.RegisterPhysicalMemoryReadCallback(RecordRead, &recorder_);
  }

  ~WatchedBlock() {
    UnregisterRead();
    if (write_handle_) {
      memory_.UnregisterPhysicalMemoryInvalidationCallback(write_handle_);
    }
    if (address_) {
      memory_.SystemHeapFree(address_);
    }
  }

  void RegisterWrite() {
    write_handle_ = memory_.RegisterPhysicalMemoryInvalidationCallback(RecordWrite, &recorder_);
  }

  void UnregisterRead() {
    if (read_handle_) {
      memory_.UnregisterPhysicalMemoryReadCallback(read_handle_);
      read_handle_ = nullptr;
    }
  }

  void ArmRead(rex::u32 length = 0) {
    memory_.EnablePhysicalMemoryAccessCallbacks(physical_, length ? length : size_, false, true);
  }

  void ArmWrite() { memory_.EnablePhysicalMemoryAccessCallbacks(physical_, size_, true, false); }

  /** Frees the block now, so the destructor does not. */
  void Free() {
    memory_.SystemHeapFree(address_);
    address_ = 0;
  }

  GuestAddressSpace& GetMemory() { return memory_; }
  rex::kernel::PhysicalHeap& GetHeap() { return *heap_; }
  Recorder& GetRecorder() { return recorder_; }
  rex::u32 GetHostPage() const { return host_page_; }
  rex::u32 size() const { return size_; }
  rex::u32 GetAddress() const { return address_; }
  rex::u32 GetPhysical() const { return physical_; }
  rex::u8* GetHost() const { return host_; }

 private:
  GuestAddressSpace& memory_;
  rex::u32 host_page_;
  rex::u32 size_ = 0;
  rex::u32 address_ = 0;
  rex::u32 physical_ = 0;
  rex::u8* host_ = nullptr;
  rex::kernel::PhysicalHeap* heap_ = nullptr;
  Recorder recorder_;
  void* read_handle_ = nullptr;
  void* write_handle_ = nullptr;
};

}  // namespace

template <>
struct Catch::StringMaker<ReadCall> {
  static std::string convert(const ReadCall& call) {
    return std::format("{{{:08X}, {:X}, {}, {}}}", call.address, call.length,
                       static_cast<int>(call.access), call.watch_lock_free ? "free" : "held");
  }
};

REX_TEST_CASE("A read watch makes the host page no access until a read runs the read callbacks",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kNoAccess);
  CHECK(block.GetRecorder().reads.empty());

  CHECK(block.GetMemory().HandleAccessViolation(block.GetHost() + 4, false) ==
        AccessViolationResult::kResumed);
  const ReadCall unlocked{block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kRead,
                          true};
  const ReadCall locked{block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kRead, false};
  CHECK(block.GetRecorder().reads == std::vector<ReadCall>{unlocked, locked});
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);

  // The watch is one shot.
  CHECK(*reinterpret_cast<volatile rex::u32*>(block.GetHost() + 4) == 0);
  CHECK(block.GetRecorder().reads.size() == 2);
}

REX_TEST_CASE("A read callback writes the page through the raw physical view before the read",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  block.GetRecorder().provided_value = 0x5EEDF00D;
  REQUIRE(block.GetMemory().HandleAccessViolation(block.GetHost(), false) ==
          AccessViolationResult::kResumed);
  rex::u32 value = 0;
  std::memcpy(&value, block.GetHost(), sizeof(value));
  CHECK(value == 0x5EEDF00D);
}

REX_TEST_CASE("A read watch covers the other guest views of the physical page",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  rex::u8* alias = block.GetMemory().TranslateVirtual<rex::u8*>(0xA0000000 + block.GetPhysical());
  CHECK(HostAccess(alias) == rex::memory::PageAccess::kNoAccess);
  CHECK(block.GetMemory().HandleAccessViolation(alias, false) == AccessViolationResult::kResumed);
  REQUIRE(block.GetRecorder().reads.size() == 2);
  CHECK(block.GetRecorder().reads[0].address == block.GetPhysical());
  CHECK(block.GetRecorder().reads[0].access == PhysicalReadAccess::kRead);
  CHECK(HostAccess(alias) != rex::memory::PageAccess::kNoAccess);
  // The view the read went through is the only one unwatched.
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kNoAccess);
}

REX_TEST_CASE("A read of a page with read and write watches keeps it read only until a write",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.RegisterWrite();
  block.ArmWrite();
  block.ArmRead();
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kNoAccess);

  CHECK(block.GetMemory().HandleAccessViolation(block.GetHost(), false) ==
        AccessViolationResult::kResumed);
  CHECK(block.GetRecorder().events == std::vector<std::string>{"read", "read"});
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadOnly);

  CHECK(block.GetMemory().HandleAccessViolation(block.GetHost(), true) ==
        AccessViolationResult::kResumed);
  CHECK(block.GetRecorder().events == std::vector<std::string>{"read", "read", "write"});
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);
}

REX_TEST_CASE("A write to a read watched page runs the read callbacks before invalidation",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.RegisterWrite();
  block.ArmWrite();
  block.ArmRead();
  CHECK(block.GetMemory().HandleAccessViolation(block.GetHost() + 8, true) ==
        AccessViolationResult::kResumed);
  CHECK(block.GetRecorder().events == std::vector<std::string>{"read", "read", "write"});
  const ReadCall unlocked{block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kWrite,
                          true};
  const ReadCall locked{block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kWrite,
                        false};
  CHECK(block.GetRecorder().reads == std::vector<ReadCall>{unlocked, locked});
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);
}

REX_TEST_CASE("Releasing a read watched allocation discards it", "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  const rex::u32 physical = block.GetPhysical();
  const rex::u32 size = block.size();
  block.Free();
  CHECK(block.GetRecorder().reads ==
        std::vector<ReadCall>{{physical, size, PhysicalReadAccess::kDiscard, false}});
}

REX_TEST_CASE("A discarding write over part of a read watch discards only its whole 4 KiB pages",
              "[kernel][read_watch]") {
  WatchedBlock block(
      std::max<rex::u32>(4 * kGuestPage, static_cast<rex::u32>(rex::memory::GetPageSize())));
  block.ArmRead(4 * kGuestPage);
  const rex::u32 written = 2 * kGuestPage;
  CHECK(block.GetHeap().TriggerCallbacks(block.GetAddress() + kGuestPage / 2, written, true, true,
                                         true, true));
  const rex::u32 span_end = rex::RoundUpPow2(kGuestPage / 2 + written, block.GetHostPage());
  const rex::u32 physical = block.GetPhysical();
  CHECK(block.GetRecorder().reads ==
        std::vector<ReadCall>{
            {physical + kGuestPage, kGuestPage, PhysicalReadAccess::kDiscard, false},
            {physical, kGuestPage, PhysicalReadAccess::kWrite, false},
            {physical + 2 * kGuestPage, span_end - 2 * kGuestPage, PhysicalReadAccess::kWrite,
             false}});
}

REX_TEST_CASE("A read watch skips a page the title cannot access", "[kernel][read_watch]") {
  WatchedBlock block;
  REQUIRE(block.GetHeap().Protect(block.GetAddress(), block.size(),
                                  rex::kernel::kMemoryProtectNoAccess));
  block.ArmRead();
  REQUIRE(
      block.GetHeap().Protect(block.GetAddress(), block.size(),
                              rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);
  CHECK(block.GetRecorder().reads.empty());
}

REX_TEST_CASE("Protecting a read watched page read only keeps it no access until a read",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  REQUIRE(
      block.GetHeap().Protect(block.GetAddress(), block.size(), rex::kernel::kMemoryProtectRead));
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kNoAccess);
  CHECK(block.GetMemory().HandleAccessViolation(block.GetHost(), false) ==
        AccessViolationResult::kResumed);
  CHECK(block.GetRecorder().reads.size() == 2);
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadOnly);
  REQUIRE(
      block.GetHeap().Protect(block.GetAddress(), block.size(),
                              rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));
}

REX_TEST_CASE("Making a read watched page writable writes its contents first",
              "[kernel][read_watch]") {
  WatchedBlock block;
  REQUIRE(
      block.GetHeap().Protect(block.GetAddress(), block.size(), rex::kernel::kMemoryProtectRead));
  block.ArmRead();
  REQUIRE(
      block.GetHeap().Protect(block.GetAddress(), block.size(),
                              rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite));
  CHECK(block.GetRecorder().reads ==
        std::vector<ReadCall>{
            {block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kWrite, false}});
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);
}

REX_TEST_CASE("An unregistered read callback is not called and the watch ends on access",
              "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  block.UnregisterRead();
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kNoAccess);
  CHECK(block.GetMemory().HandleAccessViolation(block.GetHost(), false) ==
        AccessViolationResult::kResumed);
  CHECK(block.GetRecorder().reads.empty());
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);
}

REX_TEST_CASE("The edge pages of a host write get the read callbacks and stay watched",
              "[kernel][read_watch]") {
  WatchedBlock block(
      std::max<rex::u32>(4 * kGuestPage, static_cast<rex::u32>(rex::memory::GetPageSize())));
  block.ArmRead();
  CHECK_FALSE(block.GetHeap().ProvideReadWatchedEdgePages(block.GetAddress(), 2 * kGuestPage));
  CHECK(block.GetRecorder().reads.empty());

  CHECK(
      block.GetHeap().ProvideReadWatchedEdgePages(block.GetAddress() + kGuestPage / 2, kGuestPage));
  const rex::u32 physical = block.GetPhysical();
  const rex::u32 host_page = block.GetHostPage();
  if (host_page >= 2 * kGuestPage) {
    CHECK(block.GetRecorder().reads ==
          std::vector<ReadCall>{{physical, host_page, PhysicalReadAccess::kWrite, true}});
  } else {
    CHECK(
        block.GetRecorder().reads ==
        std::vector<ReadCall>{{physical, host_page, PhysicalReadAccess::kWrite, true},
                              {physical + host_page, host_page, PhysicalReadAccess::kWrite, true}});
  }
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kNoAccess);
}

REX_TEST_CASE(
    "A host read runs the read callbacks without and then with the lock and ends the watch",
    "[kernel][read_watch]") {
  WatchedBlock block;
  block.ArmRead();
  CHECK(block.GetHeap().TriggerReadCallbacks(block.GetAddress(), 8));
  const ReadCall unlocked{block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kRead,
                          true};
  const ReadCall locked{block.GetPhysical(), block.GetHostPage(), PhysicalReadAccess::kRead, false};
  CHECK(block.GetRecorder().reads == std::vector<ReadCall>{unlocked, locked});
  CHECK(HostAccess(block.GetHost()) == rex::memory::PageAccess::kReadWrite);
  CHECK_FALSE(block.GetHeap().TriggerReadCallbacks(block.GetAddress(), 8));
  CHECK(block.GetRecorder().reads.size() == 2);
}
