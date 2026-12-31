/**
 * @file        tests/unit/kernel/guest_global_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <thread>
#include <utility>

#include <rex/kernel/memory_view.h>
#include <rex/kernel/thread_state.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/title_state.h"

namespace {

struct Pair {
  rex::be_u32 first;
  rex::be_u32 second;
};

constexpr u32 kRegion = 0x50000000;
constexpr u32 kNamedRegion = kRegion + 0x80;

}  // namespace

REX_GUEST_GLOBAL(rex::be_u32, kCounter, kRegion + 0x10);
REX_GUEST_GLOBAL(Pair, kPair, kRegion + 0x20);
REX_GUEST_GLOBAL(
    (rex::kernel::GuestStdVector<rex::be_u32, rex::kernel::GuestStdVectorLayout::kWithAllocator>),
    kList, kRegion + 0x40);
REX_GUEST_GLOBAL((Pair), kParenPair, kRegion + 0x60);

static_assert(kCounter.GetAddress() == kRegion + 0x10);
static_assert(kPair.GetAddress() == kRegion + 0x20);
static_assert(kList.GetAddress() == kRegion + 0x40);
static_assert(
    std::is_same_v<decltype(kList),
                   const rex::kernel::GuestGlobal<
                       rex::kernel::GuestStdVector<
                           rex::be_u32, rex::kernel::GuestStdVectorLayout::kWithAllocator>,
                       kRegion + 0x40>>);
static_assert(kParenPair.GetAddress() == kRegion + 0x60);
static_assert(
    std::is_same_v<decltype(kParenPair), const rex::kernel::GuestGlobal<Pair, kRegion + 0x60>>);
static_assert(std::is_empty_v<decltype(kCounter)>);

enum : u32 { kEnumAddress = kRegion + 0x90 };
REX_GUEST_GLOBAL(rex::be_u32, kFromEnumerator, kEnumAddress);
static_assert(kFromEnumerator.GetAddress() == kRegion + 0x90);
static_assert(std::is_same_v<decltype(kFromEnumerator),
                             const rex::kernel::GuestGlobal<rex::be_u32, kRegion + 0x90>>);

REX_GUEST_GLOBAL(rex::be_u32, kFromConstant, kNamedRegion);
static_assert(kFromConstant.GetAddress() == kRegion + 0x80);

namespace {

void MapRegion(rex::test::Caller& c, u32 protect = 0x04) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  c.Store32(base_ptr, kRegion);
  c.Store32(size_ptr, 0x10000);
  REQUIRE(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, 0x3000, protect, 0}) == 0);
  REQUIRE(c.Load32(base_ptr) == kRegion);
}

}  // namespace

REX_TEST_CASE("GuestGlobal resolves its address in guest memory", "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](rex::test::Caller& c) {
    MapRegion(c);
    const auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
    CHECK(kCounter.GetHost() == memory->TranslateVirtual<rex::be_u32*>(kRegion + 0x10));
    CHECK(kPair.GetHost() == memory->TranslateVirtual<Pair*>(kRegion + 0x20));
    CHECK(kCounter.TryGetHost() == kCounter.GetHost());
    c.Store32(kRegion + 0x10, 0xCAFE);
    CHECK(kCounter->Get() == 0xCAFE);
    CHECK(*kCounter == 0xCAFE);
    c.Store32(kRegion + 0x20, 11);
    c.Store32(kRegion + 0x24, 22);
    CHECK(kPair->first == 11);
    CHECK(kPair->second == 22);
    kPair->second = 33;
    CHECK(c.Load32(kRegion + 0x24) == 33);
    (*kCounter).Set(7);
    CHECK(c.Load32(kRegion + 0x10) == 7);
  });
}

REX_TEST_CASE("GuestGlobal resolves through a memory view without a bound thread",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](rex::test::Caller& c) {
    MapRegion(c);
    c.Store32(kRegion + 0x10, 0xBEEF);
    const rex::kernel::MemoryView view(*StateOf(fixture.GetRuntime()).GetAddressSpace());
    CHECK(kCounter.GetHost(view) == kCounter.GetHost());
    u32 seen = 0;
    const rex::be_u32* host_pointer = nullptr;
    const rex::be_u32* unbound = host_pointer + 1;
    std::thread host([&] {
      unbound = kCounter.TryGetHost();
      host_pointer = kCounter.GetHost(view);
      seen = *host_pointer;
    });
    host.join();
    CHECK(unbound == kCounter.GetHost());
    CHECK(host_pointer == kCounter.GetHost());
    CHECK(seen == 0xBEEF);
  });
}

REX_TEST_CASE("GuestGlobal TryGetHost is null until the title can read the address",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    CHECK(kCounter.TryGetHost() == nullptr);
    MapRegion(c);
    CHECK(kCounter.TryGetHost() != nullptr);
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    c.Store32(base_ptr, kRegion);
    c.Store32(size_ptr, 0x10000);
    REQUIRE(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, 0x01, old_ptr, 0}) == 0);
    CHECK(kCounter.TryGetHost() == nullptr);
    CHECK(kPair.TryGetHost() == nullptr);
  });
}

REX_TEST_CASE("GuestGlobal TryGetHost through a memory view needs no bound thread",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](rex::test::Caller& c) {
    const rex::kernel::MemoryView view(*StateOf(fixture.GetRuntime()).GetAddressSpace());
    CHECK(kCounter.TryGetHost(view) == nullptr);
    MapRegion(c);
    CHECK(kCounter.TryGetHost(view) == kCounter.GetHost());
    const rex::be_u32* seen = nullptr;
    std::thread host([&] { seen = kCounter.TryGetHost(view); });
    host.join();
    CHECK(seen == kCounter.GetHost());
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 old_ptr = c.Alloc(4);
    c.Store32(base_ptr, kRegion);
    c.Store32(size_ptr, 0x10000);
    REQUIRE(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, 0x01, old_ptr, 0}) == 0);
    CHECK(kCounter.TryGetHost(view) == nullptr);
  });
}

REX_TEST_CASE("GuestGlobal resolves on a host thread through the process runtime",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    MapRegion(c);
    c.Store32(kRegion + 0x10, 0xBEEF);
    const rex::be_u32* expected = kCounter.GetHost();
    const rex::be_u32* got = nullptr;
    const rex::be_u32* tried = nullptr;
    u32 seen = 0;
    std::thread host([&] {
      got = kCounter.GetHost();
      tried = kCounter.TryGetHost();
      seen = got->Get();
    });
    host.join();
    CHECK(got == expected);
    CHECK(tried == expected);
    CHECK(seen == 0xBEEF);
  });
}

REX_TEST_CASE("GuestGlobal TryGetHost is null on a host thread with no title loaded",
              "[kernel][guest_global]") {
  const rex::be_u32 sentinel{};
  const rex::be_u32* tried = &sentinel;
  std::thread host([&] { tried = kCounter.TryGetHost(); });
  host.join();
  CHECK(tried == nullptr);
}

REX_TEST_CASE("REX_GUEST_PTR and REX_GUEST_LOAD read through the process runtime on a host thread",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    MapRegion(c);
    c.Store32(kRegion + 0x10, 0xCAFE);
    const u32 unmapped = kRegion + 0x20000;
    const Pair* mapped_pair = nullptr;
    const Pair sentinel{};
    const Pair* unmapped_pair = &sentinel;
    u32 mapped_load = 0;
    u32 unmapped_load = 0;
    std::thread host([&] {
      mapped_pair = REX_GUEST_PTR(const Pair, kRegion + 0x20);
      unmapped_pair = REX_GUEST_PTR(const Pair, unmapped);
      mapped_load = REX_GUEST_LOAD(u32, kRegion + 0x10, 7);
      unmapped_load = REX_GUEST_LOAD(u32, unmapped, 7);
    });
    host.join();
    CHECK(mapped_pair == kPair.GetHost());
    CHECK(unmapped_pair == nullptr);
    CHECK(mapped_load == 0xCAFE);
    CHECK(unmapped_load == 7);
  });
}

REX_TEST_CASE("REX_GUEST_PTR refuses a value that ends past mapped memory",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    MapRegion(c);
    CHECK(REX_GUEST_PTR(const Pair, kRegion + 0x10000 - sizeof(Pair)) != nullptr);
    CHECK(REX_GUEST_PTR(const Pair, kRegion + 0x10000 - 4) == nullptr);
  });
}

namespace {

struct Wide {
  u8 bytes[0x30000];
};

struct Sixteen {
  u8 bytes[16];
};

constexpr u32 kWideRegion = 0x51000000;

void ProtectRange(rex::test::Caller& c, u32 base, u32 size, u32 protect) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  const u32 old_ptr = c.Alloc(4);
  c.Store32(base_ptr, base);
  c.Store32(size_ptr, size);
  REQUIRE(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, protect, old_ptr, 0}) == 0);
}

}  // namespace

REX_TEST_CASE("REX_GUEST_PTR refuses a range with an inaccessible page in the middle",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const u32 base_ptr = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(base_ptr, kWideRegion);
    c.Store32(size_ptr, sizeof(Wide));
    REQUIRE(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, 0x3000, 0x04, 0}) == 0);
    CHECK(REX_GUEST_PTR(const Wide, kWideRegion) != nullptr);
    ProtectRange(c, kWideRegion + 0x10000, 0x10000, 0x01);
    CHECK(REX_GUEST_PTR(const u8, kWideRegion) != nullptr);
    CHECK(REX_GUEST_PTR(const u8, kWideRegion + 0x2FFFF) != nullptr);
    CHECK(REX_GUEST_PTR(const Wide, kWideRegion) == nullptr);
  });
}

REX_TEST_CASE("REX_GUEST_PTR refuses a range across 0xE0000000", "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread(
      [](rex::test::Caller&) { CHECK(REX_GUEST_PTR(const Sixteen, 0xDFFFFFF8) == nullptr); });
}

REX_TEST_CASE("REX_GUEST_PTR needs write access for a type that is not const",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    MapRegion(c);
    CHECK(REX_GUEST_PTR(Pair, kRegion + 0x20) != nullptr);
    ProtectRange(c, kRegion, 0x10000, 0x02);
    CHECK(REX_GUEST_PTR(const Pair, kRegion + 0x20) != nullptr);
    CHECK(REX_GUEST_PTR(Pair, kRegion + 0x20) == nullptr);
  });
}

REX_TEST_CASE("REX_GUEST_PTR takes a type in parentheses", "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    MapRegion(c);
    std::pair<u32, u32>* pair = REX_GUEST_PTR((std::pair<u32, u32>), kRegion + 0x20);
    CHECK(reinterpret_cast<const void*>(pair) == reinterpret_cast<const void*>(kPair.GetHost()));
  });
}

REX_TEST_CASE("REX_GUEST_PTR and REX_GUEST_LOAD give null and the fallback with no title loaded",
              "[kernel][guest_global]") {
  const Pair sentinel{};
  const Pair* pointer = &sentinel;
  u32 loaded = 0;
  std::thread host([&] {
    pointer = REX_GUEST_PTR(const Pair, kRegion + 0x20);
    loaded = REX_GUEST_LOAD(u32, kRegion + 0x10, 7);
  });
  host.join();
  CHECK(pointer == nullptr);
  CHECK(loaded == 7);
}

REX_TEST_CASE("A guest global loads and stores a number only when the title could",
              "[kernel][guest_global]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    MapRegion(c);
    CHECK(kCounter.TryStore(0xCAFE));
    CHECK(c.Load32(kRegion + 0x10) == 0xCAFE);
    CHECK(kCounter.TryLoad(7) == 0xCAFE);
    bool stored = false;
    u32 loaded = 0;
    std::thread host([&] {
      stored = REX_GUEST_STORE(u32, kRegion + 0x10, 5);
      loaded = kCounter.TryLoad(7);
    });
    host.join();
    CHECK(stored);
    CHECK(loaded == 5);
    ProtectRange(c, kRegion, 0x10000, 0x02);
    CHECK(kCounter.TryLoad(7) == 5);
    CHECK_FALSE(kCounter.TryStore(9));
    CHECK_FALSE(REX_GUEST_STORE(u32, kRegion + 0x10, 9));
    CHECK_FALSE(REX_GUEST_STORE(u32, kRegion + 0x20000, 9));
    CHECK(kCounter.TryLoad(7) == 5);
  });
}
