/**
 * @file        tests/unit/kernel/memory_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/kernel/heap.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/types/status.h>
#include <rex/platform.h>

#include <cstdint>
#include <utility>

#if REX_PLATFORM_LINUX
#include <sys/mman.h>
#endif

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kMemCommit = 0x1000;
constexpr u32 kMemReserve = 0x2000;
constexpr u32 kMemDecommit = 0x4000;
constexpr u32 kMemRelease = 0x8000;
constexpr u32 kMemReset = 0x80000;
constexpr u32 kMemTopDown = 0x100000;
constexpr u32 kMemNoZero = 0x800000;
constexpr u32 kPageNoAccess = 0x01;
constexpr u32 kPageReadOnly = 0x02;
constexpr u32 kPageReadWrite = 0x04;
constexpr u32 kPageSize = 0x10000;
constexpr u32 kStateOffset = 16;
constexpr u32 kConflictingAddresses = 0xC0000018;
constexpr u32 kFreeVMNotAtBase = 0xC000009F;
}  // namespace

REX_TEST_CASE("memory: a reset leaves committed pages committed", "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    CHECKED_ELSE(c.Kernel("NtAllocateVirtualMemory",
                          {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 base = c.Load32(base_ptr);
    c.Store32(size_ptr, kPageSize);
    CHECK(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, kMemReset, kPageReadWrite, 0}) ==
          0);
    CHECK(c.Load32(base_ptr) == base);
    const u32 info = c.Alloc(28);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {base, info, 0}) == 0);
    CHECK(c.Load32(info + kStateOffset) == kMemCommit);
    c.Store32(size_ptr, 0);
    REQUIRE(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
    c.Store32(base_ptr, base);
    c.Store32(size_ptr, 1);
    CHECK(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, kMemReset, kPageReadWrite, 0}) ==
          kConflictingAddresses);
    CHECK(c.Load32(size_ptr) == 1);
    c.Store32(base_ptr, 0);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemReset, kPageReadWrite, 0}) == 0);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {c.Load32(base_ptr), info, 0}) == 0);
    CHECK(c.Load32(info + kStateOffset) == kMemReserve);
  });
}

REX_TEST_CASE("memory: a commit zeroes only the pages that it commits", "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSmallPageSize = 0x1000;
    constexpr u32 kKept = 0x12345678;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const auto allocate = [&](u32 base, u32 size, u32 type) {
      c.Store32(base_ptr, base);
      c.Store32(size_ptr, size);
      return c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, type, kPageReadWrite, 0});
    };
    REQUIRE(allocate(0, 3 * kSmallPageSize, kMemReserve) == 0);
    const u32 base = c.Load32(base_ptr);
    const u32 middle = base + kSmallPageSize;
    const u32 last = base + 2 * kSmallPageSize;
    REQUIRE(allocate(middle, kSmallPageSize, kMemCommit) == 0);
    c.Store32(middle, kKept);

    REQUIRE(allocate(base, 3 * kSmallPageSize, kMemCommit) == 0);
    CHECK(c.Load32(base) == 0);
    CHECK(c.Load32(middle) == kKept);

    c.Store32(base, kKept);
    c.Store32(last, kKept);
    c.Store32(base_ptr, last);
    c.Store32(size_ptr, kSmallPageSize);
    REQUIRE(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemDecommit, 0}) == 0);
    REQUIRE(allocate(base, 3 * kSmallPageSize, kMemCommit) == 0);
    CHECK(c.Load32(base) == kKept);
    CHECK(c.Load32(middle) == kKept);
    CHECK(c.Load32(last) == 0);

    CHECK(allocate(base, 3 * kSmallPageSize, kMemReserve | kMemCommit) == kConflictingAddresses);
    CHECK(allocate(last, kSmallPageSize, kMemReserve | kMemCommit) == kConflictingAddresses);
    CHECK(c.Load32(middle) == kKept);

    c.Store32(base_ptr, base);
    c.Store32(size_ptr, 3 * kSmallPageSize);
    REQUIRE(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemDecommit, 0}) == 0);
    REQUIRE(allocate(middle - 1, 1, kMemCommit) == 0);
    CHECK(c.Load32(base_ptr) == middle);
    CHECK(c.Load32(size_ptr) == 0);
    CHECK(c.Kernel("MmIsAddressValid", {base}) == 0);
    CHECK(c.Kernel("MmIsAddressValid", {middle}) == 0);
    CHECK(allocate(last + kSmallPageSize - 1, 1, kMemCommit) == kConflictingAddresses);

    REQUIRE(allocate(middle - 1, 2, kMemCommit) == 0);
    CHECK(c.Load32(base_ptr) == middle);
    CHECK(c.Load32(size_ptr) == kSmallPageSize);
    CHECK(c.Kernel("MmIsAddressValid", {base}) == 0);
    c.Store32(middle, kKept);
    CHECK(c.Load32(middle) == kKept);
  });
}

REX_TEST_CASE("memory: a reserve over a used page reserves nothing and a second commit keeps data",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSmallPageSize = 0x1000;
    constexpr u32 kKept = 0x12345678;
    constexpr u32 kMemFree = 0x10000;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 info = c.Alloc(28);
    const auto allocate = [&](u32 base, u32 size, u32 type) {
      c.Store32(base_ptr, base);
      c.Store32(size_ptr, size);
      return c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, type, kPageReadWrite, 0});
    };
    REQUIRE(allocate(0, 2 * kSmallPageSize, kMemReserve) == 0);
    const u32 base = c.Load32(base_ptr);
    const u32 second = base + kSmallPageSize;
    c.Store32(size_ptr, kSmallPageSize);
    REQUIRE(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
    REQUIRE(allocate(second, kSmallPageSize, kMemCommit) == 0);
    c.Store32(second, kKept);

    CHECK(allocate(base, 2 * kSmallPageSize, kMemReserve | kMemCommit) == kConflictingAddresses);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {base, info, 0}) == 0);
    CHECK(c.Load32(info + kStateOffset) == kMemFree);

    REQUIRE(allocate(base, kSmallPageSize, kMemReserve | kMemCommit) == 0);
    c.Store32(base, kKept);
    REQUIRE(allocate(base, kSmallPageSize, kMemCommit) == 0);
    REQUIRE(allocate(second, kSmallPageSize, kMemCommit) == 0);
    CHECK(c.Load32(base) == kKept);
    CHECK(c.Load32(second) == kKept);

    CHECK(allocate(base, 2 * kSmallPageSize, kMemCommit) == kConflictingAddresses);
    CHECK(allocate(second + kSmallPageSize, kSmallPageSize, kMemCommit) == kConflictingAddresses);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {second + kSmallPageSize, info, 0}) == 0);
    CHECK(c.Load32(info + kStateOffset) == kMemFree);
  });
}

REX_TEST_CASE("memory: a reserve at a given base rounds it down to 64 KB", "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSmallPageSize = 0x1000;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const auto allocate = [&](u32 base, u32 size, u32 type) {
      c.Store32(base_ptr, base);
      c.Store32(size_ptr, size);
      return c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, type, kPageReadWrite, 0});
    };
    const auto release = [&](u32 base) {
      c.Store32(base_ptr, base);
      c.Store32(size_ptr, 0);
      return c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0});
    };
    REQUIRE(allocate(0, kPageSize, kMemReserve) == 0);
    const u32 region = c.Load32(base_ptr);
    REQUIRE(release(region) == 0);

    for (const u32 type : {kMemReserve, kMemReserve | kMemCommit}) {
      INFO(type);
      REQUIRE(allocate(region + kSmallPageSize, kSmallPageSize, type) == 0);
      CHECK(c.Load32(base_ptr) == region);
      CHECK(c.Load32(size_ptr) == 2 * kSmallPageSize);
      CHECK(release(region) == 0);
    }

    REQUIRE(allocate(kSmallPageSize, kSmallPageSize, kMemReserve) == 0);
    const u32 chosen = c.Load32(base_ptr);
    CHECK(chosen >= kPageSize);
    CHECK(chosen % kPageSize == 0);
    CHECK(c.Load32(size_ptr) == 2 * kSmallPageSize);
    CHECK(release(chosen) == 0);
  });
}

REX_TEST_CASE("memory: an export size within a page of 4 GiB fails", "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kNear4GiB = 0xFFFFFFF0;
    constexpr u32 kXamAllocPhysical = 0x40000000;
    CHECK(c.Kernel("MmAllocatePhysicalMemory", {0, kNear4GiB, kPageReadWrite}) == 0);
    CHECK(c.Kernel("MmAllocatePhysicalMemoryEx",
                   {0, kNear4GiB, kPageReadWrite, 0, 0xFFFFFFFF, 0}) == 0);
    CHECK(c.Kernel("ExAllocatePool", {kNear4GiB}) == 0);
    CHECK(c.Kernel("ExAllocatePoolWithTag", {kNear4GiB, 0}) == 0);
    CHECK(c.Kernel("ExAllocatePoolTypeWithTag", {kNear4GiB, 0, 1}) == 0);
    CHECK(c.Kernel("MmCreateKernelStack", {kNear4GiB, 0}) == 0);

    const u32 handle_ptr = c.Alloc(4);
    const u32 body = Caller::RegisterBody([](Caller&) {});
    CHECK(c.Kernel("ExCreateThread", {handle_ptr, kNear4GiB, 0, 0, Caller::start_thunk, body, 0}) ==
          rex::kernel::X_STATUS_NO_MEMORY);

    const u32 address_ptr = c.Alloc(4);
    CHECK(c.Kernel("NtAllocateEncryptedMemory", {0, kNear4GiB, address_ptr}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(address_ptr) == 0);
    CHECK(c.XAM("XamAllocEx", {0, kXamAllocPhysical, kNear4GiB, address_ptr}) ==
          static_cast<u32>(rex::kernel::kXEOutOfMemory));
    CHECK(c.Load32(address_ptr) == 0);

    const u32 size_ptr = c.Alloc(4);
    for (const auto [base, size] :
         {std::pair{0u, kNear4GiB}, std::pair{0x7EFF0000u, 2 * kPageSize}}) {
      INFO(base);
      c.Store32(address_ptr, base);
      c.Store32(size_ptr, size);
      CHECK(c.Kernel("NtAllocateVirtualMemory", {address_ptr, size_ptr, kMemReserve, kPageReadWrite,
                                                 0}) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    }
  });
}

REX_TEST_CASE("memory: a protection change covers every page that the range touches",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSmallPageSize = 0x1000;
    constexpr u32 kProtectOffset = 20;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    const u32 info = c.Alloc(28);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, 2 * kSmallPageSize);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, 0}) == 0);
    const u32 base = c.Load32(base_ptr);
    for (const u32 size : {2u, static_cast<u32>(-2)}) {
      c.Store32(base_ptr, base + kSmallPageSize - 1);
      c.Store32(size_ptr, size);
      REQUIRE(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, kPageReadOnly, old_ptr, 0}) ==
              0);
      CHECK(c.Load32(base_ptr) == base);
      CHECK(c.Load32(size_ptr) == 2 * kSmallPageSize);
      REQUIRE(c.Kernel("NtQueryVirtualMemory", {base + kSmallPageSize, info, 0}) == 0);
      CHECK(c.Load32(info + kProtectOffset) == kPageReadOnly);
      REQUIRE(c.Kernel("NtProtectVirtualMemory",
                       {base_ptr, size_ptr, kPageReadWrite, old_ptr, 0}) == 0);
    }
  });
}

REX_TEST_CASE("memory: encrypted memory is freed from the first 4 KB of its allocation",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 address_ptr = c.Alloc(4);
    const auto allocate = [&] {
      REQUIRE(c.Kernel("NtAllocateEncryptedMemory", {0, u64{2} * kPageSize, address_ptr}) == 0);
      return c.Load32(address_ptr);
    };
    const auto free_at = [&](u32 address) {
      return c.Kernel("NtFreeEncryptedMemory", {0, address});
    };
    const u32 address = allocate();
    CHECK(free_at(address + kPageSize) == kFreeVMNotAtBase);
    CHECK(free_at(address + 0x1000) == kFreeVMNotAtBase);
    CHECK(free_at(0x80000000) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(free_at(address + 0xFFF) == 0);
    CHECK(free_at(address) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(allocate() == address);
    CHECK(free_at(address) == 0);
  });
}

REX_TEST_CASE("memory: a query rounds the address down and gives reserved pages no protection",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSmallPageSize = 0x1000;
    constexpr u32 kProtectOffset = 20;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, 2 * kSmallPageSize);
    CHECKED_ELSE(c.Kernel("NtAllocateVirtualMemory",
                          {base_ptr, size_ptr, kMemReserve, kPageReadWrite, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 base = c.Load32(base_ptr);
    const u32 info = c.Alloc(28);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {base + 0x123, info, 0}) == 0);
    CHECK(c.Load32(info) == base);
    CHECK(c.Load32(info + kStateOffset) == kMemReserve);
    CHECK(c.Load32(info + kProtectOffset) == 0);
    CHECK(c.Kernel("MmQueryAddressProtect", {base}) == 0);

    c.Store32(size_ptr, kSmallPageSize);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit, kPageReadWrite, 0}) == 0);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {base + 0x123, info, 0}) == 0);
    CHECK(c.Load32(info) == base);
    CHECK(c.Load32(info + kStateOffset) == kMemCommit);
    CHECK(c.Load32(info + kProtectOffset) == kPageReadWrite);
    CHECK(c.Kernel("MmQueryAddressProtect", {base}) == kPageReadWrite);
    c.Store32(base_ptr, base);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
  });
}

REX_TEST_CASE("memory: MmIsAddressValid accepts a committed page only", "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    CHECKED_ELSE(c.Kernel("NtAllocateVirtualMemory",
                          {base_ptr, size_ptr, kMemReserve, kPageReadWrite, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 base = c.Load32(base_ptr);
    CHECK(c.Kernel("MmIsAddressValid", {base}) == 0);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit, kPageReadWrite, 0}) == 0);
    CHECK(c.Kernel("MmIsAddressValid", {base}) == 1);
    REQUIRE(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemDecommit, 0}) == 0);
    CHECK(c.Kernel("MmIsAddressValid", {base}) == 0);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
  });
}

REX_TEST_CASE("memory: an address outside every heap fails instead of reaching a null heap",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kUnmapped = 0x7F100000;
    constexpr u32 kUnmappedHigh = 0xFFE00000;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    for (const u32 address : {kUnmapped, kUnmappedHigh}) {
      c.Store32(base_ptr, address);
      c.Store32(size_ptr, kPageSize);
      CHECK(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, kPageReadWrite, old_ptr, 0}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
      c.Store32(base_ptr, address);
      c.Store32(size_ptr, 0);
      CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
      c.Kernel("MmFreePhysicalMemory", {0, address});
      CHECK(c.Kernel("MmQueryAddressProtect", {address}) == 0);
      CHECK(c.Kernel("MmQueryAllocationSize", {address}) == 0);
    }
  });
}

REX_TEST_CASE("memory: regions 0 to 2 use the guest heap and larger values are rejected",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    for (const u32 region : {0u, 1u, 2u}) {
      c.Store32(base_ptr, 0);
      c.Store32(size_ptr, kPageSize);
      CHECKED_ELSE(
          c.Kernel("NtAllocateVirtualMemory",
                   {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, region}) == 0) {
        FAIL_CHECK("the check above failed");
        return;
      }
      CHECK(c.Kernel("NtProtectVirtualMemory",
                     {base_ptr, size_ptr, kPageReadWrite, old_ptr, region}) == 0);
      c.Store32(size_ptr, 0);
      CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, region}) == 0);
    }
    for (const u32 region : {3u, 0x100u, 0xFFFFFFFFu}) {
      c.Store32(base_ptr, 0);
      c.Store32(size_ptr, kPageSize);
      CHECK(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, region}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
      CHECK(c.Load32(base_ptr) == 0);
      CHECK(c.Kernel("NtProtectVirtualMemory",
                     {base_ptr, size_ptr, kPageReadWrite, old_ptr, region}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
      CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, region}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
    }
  });
}

REX_TEST_CASE("memory: an allocation type outside the accepted set is rejected",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    for (const u32 type :
         {0u, kMemDecommit, kMemRelease, kMemCommit | kMemDecommit, kMemReserve | 0x80000000u,
          kMemReset | kMemCommit, kMemReset | kMemTopDown, kMemTopDown, kMemNoZero}) {
      INFO(type);
      c.Store32(base_ptr, 0);
      c.Store32(size_ptr, kPageSize);
      CHECK(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, type, kPageReadWrite, 0}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
      CHECK(c.Load32(base_ptr) == 0);
    }
  });
}

REX_TEST_CASE("memory: top down and no zero allocations are accepted", "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 low_ptr = c.Alloc(4);
    const u32 high_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(low_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    CHECK(c.Kernel("NtAllocateVirtualMemory",
                   {low_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, 0}) == 0);
    c.Store32(high_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    CHECK(c.Kernel("NtAllocateVirtualMemory",
                   {high_ptr, size_ptr, kMemCommit | kMemReserve | kMemTopDown | kMemNoZero,
                    kPageReadWrite, 0}) == 0);
    CHECK(c.Load32(high_ptr) > c.Load32(low_ptr));
  });
}

REX_TEST_CASE("memory: an allocation without a base is sized in pages on a 64 KB boundary",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSmallPageSize = 0x1000;
    constexpr u32 kRegionSizeOffset = 12;
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, 3 * kSmallPageSize);
    CHECKED_ELSE(c.Kernel("NtAllocateVirtualMemory",
                          {base_ptr, size_ptr, kMemReserve, kPageReadWrite, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 base = c.Load32(base_ptr);
    CHECK(base % kPageSize == 0);
    CHECK(c.Load32(size_ptr) == 3 * kSmallPageSize);
    const u32 info = c.Alloc(28);
    REQUIRE(c.Kernel("NtQueryVirtualMemory", {base, info, 0}) == 0);
    CHECK(c.Load32(info + kRegionSizeOffset) == 3 * kSmallPageSize);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
  });
}

REX_TEST_CASE("memory: a free type other than decommit or release is rejected",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, 0}) == 0);
    const u32 base = c.Load32(base_ptr);
    for (const u32 type : {0u, kMemCommit, kMemDecommit | kMemRelease, kMemRelease | kMemReset}) {
      INFO(type);
      c.Store32(base_ptr, base);
      c.Store32(size_ptr, 0);
      CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, type, 0}) ==
            rex::kernel::X_STATUS_INVALID_PARAMETER);
    }
    c.Store32(base_ptr, base);
    c.Store32(size_ptr, kPageSize);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemDecommit, 0}) == 0);
    c.Store32(base_ptr, base);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
  });
}

REX_TEST_CASE("memory: allocation and protection accept only the kernel protection set",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    for (const u32 protect :
         {kPageNoAccess, kPageReadOnly, kPageReadWrite, 0x20u, 0x40u, 0x104u, 0x1002u, 0x2004u}) {
      INFO(protect);
      c.Store32(base_ptr, 0);
      c.Store32(size_ptr, kPageSize);
      CHECKED_ELSE(c.Kernel("NtAllocateVirtualMemory",
                            {base_ptr, size_ptr, kMemCommit | kMemReserve, protect, 0}) == 0) {
        FAIL_CHECK("the check above failed");
        continue;
      }
      CHECK(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, protect, old_ptr, 0}) == 0);
      c.Store32(size_ptr, 0);
      CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
    }
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    REQUIRE(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, 0}) == 0);
    const u32 base = c.Load32(base_ptr);
    for (const u32 protect :
         {0u, 0x08u, 0x10u, 0x80u, 0x200u, 0x400u, 0x206u, 0x404u, 0x800u, 0x4000u, 0x03u, 0x24u,
          0x60u, 0x21u, 0x41u, 0x1001u, 0x2001u, 0x101u, 0xFFFF0004u}) {
      INFO(protect);
      c.Store32(base_ptr, 0);
      c.Store32(size_ptr, kPageSize);
      CHECK(c.Kernel("NtAllocateVirtualMemory",
                     {base_ptr, size_ptr, kMemCommit | kMemReserve, protect, 0}) ==
            rex::kernel::X_STATUS_INVALID_PAGE_PROTECTION);
      c.Store32(base_ptr, base);
      c.Store32(size_ptr, kPageSize);
      CHECK(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, protect, old_ptr, 0}) ==
            rex::kernel::X_STATUS_INVALID_PAGE_PROTECTION);
    }
  });
}

REX_TEST_CASE("memory: NtProtectVirtualMemory reports the old protection as page flags",
              "[kernel][memory]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    c.Store32(base_ptr, 0);
    c.Store32(size_ptr, kPageSize);
    CHECKED_ELSE(c.Kernel("NtAllocateVirtualMemory",
                          {base_ptr, size_ptr, kMemCommit | kMemReserve, kPageReadWrite, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 base = c.Load32(base_ptr);
    CHECK(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, kPageReadOnly, old_ptr, 0}) == 0);
    CHECK(c.Load32(old_ptr) == kPageReadWrite);
    c.Store32(base_ptr, base);
    CHECK(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, kPageReadWrite, old_ptr, 0}) ==
          0);
    CHECK(c.Load32(old_ptr) == kPageReadOnly);
    c.Store32(base_ptr, base);
    c.Store32(size_ptr, 0);
    CHECK(c.Kernel("NtFreeVirtualMemory", {base_ptr, size_ptr, kMemRelease, 0}) == 0);
  });
}

#if REX_PLATFORM_LINUX
REX_TEST_CASE("memory: a host mapping at 4 GB survives guest memory init", "[kernel][memory]") {
  // NOLINTNEXTLINE(performance-no-int-to-ptr): mmap takes the address hint as a pointer
  auto* const four_gb = reinterpret_cast<void*>(uintptr_t{1} << 32);
  void* page = mmap(four_gb, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (page != four_gb) {
    if (page != MAP_FAILED) {
      munmap(page, 4096);
    }
    SKIP("the host has a mapping at 4 GB already");
  }
  static_cast<u8*>(page)[0] = 0x5A;

  u8* guest_base = nullptr;
  {
    KernelFixture fixture;
    fixture.RunOnGuestThread([&](Caller&) {
      guest_base = rex::kernel::ThreadState::Get()->GetAddressSpace()->GetVirtualMembase();
    });
    CHECK(static_cast<u8*>(page)[0] == 0x5A);
  }
  munmap(page, 4096);

  CHECK(guest_base != nullptr);
  CHECK(guest_base != four_gb);
}
#endif
