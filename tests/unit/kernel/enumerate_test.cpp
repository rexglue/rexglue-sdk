/**
 * @file        tests/unit/kernel/enumerate_test.cpp
 * @brief       Enumeration writes the full batch for any buffer size the title passes
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include <rex/kernel/title_runtime.h>
#include "xam/enumerator_object.h"
#include <rex/kernel/types/io.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_table.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kDeviceCount = 2;
constexpr u32 kXAMApp = 0xFE;
constexpr u32 kEnumerateAggregate = 0x0002000E;
constexpr u32 kItemSize = 0x40;
constexpr u32 kShortBufferSize = 4;
}  // namespace

REX_TEST_CASE("enumerate: a buffer size smaller than 1 item still takes the full batch",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.XAM("XamContentCreateDeviceEnumerator", {0, 0, kDeviceCount, size_ptr, handle_ptr}) ==
            0);
    const u32 handle = c.Load32(handle_ptr);
    const u32 items_ptr = c.Alloc(4);
    const u32 buffer = c.Alloc(c.Load32(size_ptr));
    CHECK(c.XAM("XamEnumerate", {handle, 0, buffer, kShortBufferSize, items_ptr, 0}) ==
          rex::kernel::X_ERROR_SUCCESS);
    CHECK(c.Load32(items_ptr) == kDeviceCount);
    CHECK(c.XAM("XamEnumerate", {handle, 0, buffer, kShortBufferSize, items_ptr, 0}) ==
          rex::kernel::X_ERROR_NO_MORE_FILES);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("enumerate: the aggregate message takes an item with a buffer size below 1 item",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::StaticItemList items(1, kItemSize);
    std::memset(items.Append(), 0xAB, kItemSize);
    std::memset(items.Append(), 0xCD, kItemSize);
    rex::kernel::X_HANDLE handle = 0;
    void* extra_buffer = nullptr;
    const auto status = rex::xam::CreateEnumerator(
        &handle, {0xFF, kXAMApp, kEnumerateAggregate, 0x00020010, 0},
        rex::xam::EnumeratorObject(
            1, kItemSize,
            [items = std::move(items)](u32, u8* buffer_data, u32* written_count) mutable {
              return items.Write(buffer_data, written_count);
            }),
        sizeof(rex::xam::X_KENUMERATOR_CONTENT_AGGREGATE), &extra_buffer);
    REQUIRE(status == rex::kernel::X_STATUS_SUCCESS);
    auto* extra = static_cast<rex::xam::X_KENUMERATOR_CONTENT_AGGREGATE*>(extra_buffer);
    extra->magic = rex::kernel::kStashSignature;
    extra->handle = handle;

    const u32 buffer = c.Alloc(kItemSize);
    const u32 length_ptr = c.Alloc(4);
    const u32 message = c.Alloc(0x20);
    c.Store32(message + 0x08,
              StateOf(c.GetRuntime()).GetAddressSpace()->HostToGuestAddress(extra_buffer));
    c.Store32(message + 0x0C, buffer);
    c.Store32(message + 0x10, kShortBufferSize);
    c.Store32(message + 0x18, length_ptr);
    CHECK(c.XAM("XMsgInProcessCall", {kXAMApp, kEnumerateAggregate, message, 0x20}) ==
          rex::kernel::X_E_SUCCESS);
    CHECK(c.Load32(length_ptr) == 1);
    CHECK(c.Load8(buffer) == 0xAB);
    CHECK(c.XAM("XMsgInProcessCall", {kXAMApp, kEnumerateAggregate, message, 0x20}) ==
          rex::kernel::X_E_SUCCESS);
    CHECK(c.Load8(buffer) == 0xCD);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("enumerate: ObDereferenceObject on an enumerator leaves its body and handle intact",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.XAM("XamContentCreateDeviceEnumerator", {0, 0, kDeviceCount, size_ptr, handle_ptr}) ==
            0);
    const rex::kernel::X_HANDLE handle = c.Load32(handle_ptr);
    auto& table = c.GetRuntime().GetObjectTable();
    auto enumerator = table.Get<rex::xam::EnumeratorObject>(handle);
    REQUIRE(enumerator);
    const u32 body = enumerator.GetGuestAddress();
    REQUIRE(body != 0);
    std::vector<u8> before(sizeof(rex::xam::X_KENUMERATOR));
    std::memcpy(before.data(), StateOf(c.GetRuntime()).GetAddressSpace()->TranslateVirtual(body),
                before.size());
    REQUIRE(table.Reference(enumerator.GetSlot()));

    {
      const rex::kernel::ObjectPin resolved = table.ResolveObject(body, -1);
      REQUIRE(resolved);
      CHECK(&resolved.GetKernelObject() == &enumerator.GetSlot().GetKernelObject());
    }
    CHECK(c.Kernel("ObDereferenceObject", {body}) == 0);

    std::vector<u8> after(before.size());
    std::memcpy(after.data(), StateOf(c.GetRuntime()).GetAddressSpace()->TranslateVirtual(body),
                after.size());
    CHECK(after == before);
    CHECK(table.Get<rex::xam::EnumeratorObject>(handle));
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("enumerate: the aggregate message writes a count of 0 when no item is left",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::kernel::X_HANDLE handle = 0;
    void* extra_buffer = nullptr;
    const auto status = rex::xam::CreateEnumerator(
        &handle, {0xFF, kXAMApp, kEnumerateAggregate, 0x00020010, 0},
        rex::xam::EnumeratorObject(1, kItemSize,
                                   [](u32, u8*, u32* written_count) {
                                     *written_count = 0;
                                     return rex::kernel::X_ERROR_NO_MORE_FILES;
                                   }),
        sizeof(rex::xam::X_KENUMERATOR_CONTENT_AGGREGATE), &extra_buffer);
    REQUIRE(status == rex::kernel::X_STATUS_SUCCESS);
    auto* extra = static_cast<rex::xam::X_KENUMERATOR_CONTENT_AGGREGATE*>(extra_buffer);
    extra->magic = rex::kernel::kStashSignature;
    extra->handle = handle;

    constexpr u32 kSentinel = 0x5A5A5A5A;
    const u32 buffer = c.Alloc(kItemSize);
    const u32 length_ptr = c.Alloc(4);
    c.Store32(length_ptr, kSentinel);
    const u32 message = c.Alloc(0x20);
    c.Store32(message + 0x08,
              StateOf(c.GetRuntime()).GetAddressSpace()->HostToGuestAddress(extra_buffer));
    c.Store32(message + 0x0C, buffer);
    c.Store32(message + 0x10, kItemSize);
    c.Store32(message + 0x18, length_ptr);
    CHECK(c.XAM("XMsgInProcessCall", {kXAMApp, kEnumerateAggregate, message, 0x20}) ==
          rex::kernel::X_E_NO_MORE_FILES);
    CHECK(c.Load32(length_ptr) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("enumerate: XamEnumerate with an invalid handle reports 0 items",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSentinel = 0x5A5A5A5A;
    const u32 items_ptr = c.Alloc(4);
    c.Store32(items_ptr, kSentinel);
    const u32 buffer = c.Alloc(kItemSize);
    CHECK(c.XAM("XamEnumerate", {0xBADBAD, 0, buffer, kItemSize, items_ptr, 0}) ==
          rex::kernel::X_ERROR_INVALID_HANDLE);
    CHECK(c.Load32(items_ptr) == 0);
  });
}

REX_TEST_CASE("enumerate: an overlapped enumeration of an empty enumerator fails with the HRESULT",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.XAM("XamContentCreateDeviceEnumerator", {0, 0, kDeviceCount, size_ptr, handle_ptr}) ==
            0);
    const u32 handle = c.Load32(handle_ptr);
    const u32 items_ptr = c.Alloc(4);
    const u32 buffer = c.Alloc(c.Load32(size_ptr));
    REQUIRE(c.XAM("XamEnumerate", {handle, 0, buffer, kShortBufferSize, items_ptr, 0}) ==
            rex::kernel::X_ERROR_SUCCESS);

    using rex::kernel::XOVERLAPPED;
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    CHECK(c.XAM("XamEnumerate", {handle, 0, buffer, kShortBufferSize, 0, overlapped}) ==
          rex::kernel::X_ERROR_IO_PENDING);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
               rex::kernel::X_ERROR_IO_PENDING &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
          rex::kernel::X_ERROR_FUNCTION_FAILED);
    CHECK(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0);
    CHECK(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
          rex::kernel::X_E_NO_MORE_FILES);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("enumerate: a content enumerator refuses a buffer size above 32 bits",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSentinel = 0x5A5A5A5A;
    constexpr u32 kSavedGame = 1;
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    c.Store32(size_ptr, kSentinel);
    c.Store32(handle_ptr, kSentinel);
    CHECK(c.XAM("XamContentCreateEnumerator", {0, 0, kSavedGame, 0, 0x01000000, size_ptr,
                                               handle_ptr}) == rex::kernel::X_E_INVALIDARG);
    CHECK(c.Load32(size_ptr) == 0);
    CHECK(c.Load32(handle_ptr) == kSentinel);

    c.Store32(size_ptr, kSentinel);
    CHECK(c.XAM("XamContentCreateDeviceEnumerator", {0, 0, 0x04000000, size_ptr, handle_ptr}) ==
          rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.Load32(size_ptr) == kSentinel);
    CHECK(c.Load32(handle_ptr) == kSentinel);
  });
}

namespace {

constexpr u32 kStatsSpecSize = 136;

u32 PutStatsSpecs(Caller& c, std::initializer_list<std::pair<u32, u32>> specs) {
  const u32 address = c.Alloc(static_cast<u32>(specs.size()) * kStatsSpecSize);
  u32 offset = 0;
  for (const auto& [view, columns] : specs) {
    c.Store32(address + offset, view);
    c.Store32(address + offset + 4, columns);
    offset += kStatsSpecSize;
  }
  return address;
}

}  // namespace

REX_TEST_CASE("enumerate: a stats enumerator reports its buffer size and hands out the views",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 specs = PutStatsSpecs(c, {{0x10, 3}, {0x20, 1}});
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 2, specs, size_ptr, handle_ptr}) ==
            rex::kernel::X_ERROR_SUCCESS);
    CHECK(c.Load32(size_ptr) == 1960);
    const u32 handle = c.Load32(handle_ptr);
    const u32 buffer = c.Alloc(c.Load32(size_ptr));
    const u32 items_ptr = c.Alloc(4);
    CHECK(c.XAM("XamEnumerate", {handle, 0, buffer, c.Load32(size_ptr), items_ptr, 0}) ==
          rex::kernel::X_ERROR_SUCCESS);
    CHECK(c.Load32(buffer) == 2);
    const u32 views = c.Load32(buffer + 4);
    CHECK(views == buffer + 8);
    CHECK(c.Load32(views) == 0x10);
    CHECK(c.Load32(views + 4) == 0);
    CHECK(c.Load32(views + 8) == 0);
    CHECK(c.Load32(views + 12) == 0);
    CHECK(c.Load32(views + 16) == 0x20);
    CHECK(c.XAM("XamEnumerate", {handle, 0, buffer, c.Load32(size_ptr), items_ptr, 0}) ==
          rex::kernel::X_ERROR_NO_MORE_FILES);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("enumerate: a stats enumerator rejects arguments outside the documented limits",
              "[kernel][enumerate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 specs = PutStatsSpecs(c, {{0x10, 3}});
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    constexpr u32 kInvalid = rex::kernel::X_ERROR_INVALID_PARAMETER;
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 0, 1, specs, size_ptr, handle_ptr}) ==
          kInvalid);
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 101, 1, specs, size_ptr, handle_ptr}) ==
          kInvalid);
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 0, specs, size_ptr, handle_ptr}) ==
          kInvalid);
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 11, specs, size_ptr, handle_ptr}) ==
          kInvalid);
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 1, 0, size_ptr, handle_ptr}) ==
          kInvalid);
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 1, specs, 0, handle_ptr}) ==
          kInvalid);
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 1, specs, size_ptr, 0}) == kInvalid);
    const u32 wide = PutStatsSpecs(c, {{0x10, 65}});
    CHECK(c.XAM("XamUserCreateStatsEnumerator", {0, 1, 1, 10, 1, wide, size_ptr, handle_ptr}) ==
          kInvalid);
  });
}
