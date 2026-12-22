/**
 * @file        tests/unit/gpu/pm4_packet_test.cpp
 * @brief       PM4 packets run through the null command processor.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include <rex/chrono.h>
#include <rex/utility.h>
#include <rex/xenos/packet.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"

namespace {

constexpr rex::u32 kWritePointerRegister = 0x01C5;
constexpr rex::u32 kDoneMarker = 0xD0E0D0E0;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

rex::u32 GetNative(rex::kernel::GuestAddressSpace& memory, rex::u32 physical) {
  return *memory.TranslatePhysical<const volatile rex::u32*>(physical);
}

// Pairs with the CP thread's release store so later plain reads see its writes.
rex::u32 GetNativeAcquire(rex::kernel::GuestAddressSpace& memory, rex::u32 physical) {
  return std::atomic_ref<rex::u32>(*memory.TranslatePhysical<rex::u32*>(physical))
      .load(std::memory_order_acquire);
}

// Runs the packets from the primary ring, then a MEM_WRITE of kDoneMarker to
// done_address. Returns whether the marker landed, which needs every packet
// before it to be handled.
bool RunRing(rex::gpu::null::NullXenosGraphicsDriver& driver,
             rex::kernel::GuestAddressSpace& memory, rex::u32 ring, std::vector<rex::u32> packets,
             rex::u32 done_address) {
  packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
                                 done_address, kDoneMarker});
  for (rex::u32 i = 0; i < packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(ring + i * 4) = packets[i];
  }
  driver.InitializeRingBuffer(ring, 9);
  driver.WriteRegister(kWritePointerRegister, static_cast<rex::u32>(packets.size()));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (GetNativeAcquire(memory, done_address) != kDoneMarker &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return GetNativeAcquire(memory, done_address) == kDoneMarker;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "WAIT_IB_PFD_COMPLETE is skipped without dropping the ring",
                     "[gpu]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const rex::u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 ring = memory.GetPhysicalAddress(block);
  const rex::u32 done = ring + 0x2000;

  CHECK(RunRing(driver, memory, ring,
                {
                    rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_IB_PFD_COMPLETE, 1),
                    0,
                },
                done));
  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "EVENT_WRITE_CFL is skipped without writing memory", "[gpu]") {
  constexpr rex::u32 kUntouched = 0xEEEEEEEE;
  // GPUINITIATOR_CACHE_FLUSH_AND_INV_EVENT.
  constexpr rex::u32 kInitiator = 22;

  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const rex::u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 ring = memory.GetPhysicalAddress(block);
  const rex::u32 area = ring + 0x2000;
  const rex::u32 done = ring + 0x3000;
  *memory.TranslatePhysical<be_u32*>(area) = kUntouched;

  CHECK(RunRing(driver, memory, ring,
                {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_CFL, 3), kInitiator, area,
                 0x12345678},
                done));
  CHECK(*memory.TranslatePhysical<be_u32*>(area) == kUntouched);
  driver.DetachTitle();
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "A stop during WAIT_REG_MEM runs no later packet", "[gpu]") {
  constexpr rex::u32 kStarted = 0x57A27ED0;
  constexpr rex::u32 kAfter = 0xAF7E20D0;

  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const rex::u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 ring = memory.GetPhysicalAddress(block);
  const rex::u32 indirect = ring + 0x1000;
  const rex::u32 flag = ring + 0x2000;
  const rex::u32 started = ring + 0x2004;
  const rex::u32 after_wait = ring + 0x2008;
  const rex::u32 after_indirect = ring + 0x200C;

  // Waits for the flag in memory to become 1, which never happens.
  const std::vector<rex::u32> indirect_packets = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_WAIT_REG_MEM, 5),
      0x10 | 0x3,
      flag,
      1,
      0xFFFFFFFF,
      0x100,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      after_wait,
      kAfter,
  };
  for (rex::u32 i = 0; i < indirect_packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(indirect + i * 4) = indirect_packets[i];
  }
  const std::vector<rex::u32> packets = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      started,
      kStarted,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_INDIRECT_BUFFER, 2),
      indirect,
      static_cast<rex::u32>(indirect_packets.size()),
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      after_indirect,
      kAfter,
  };
  for (rex::u32 i = 0; i < packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(ring + i * 4) = packets[i];
  }
  driver.InitializeRingBuffer(ring, 9);
  driver.WriteRegister(kWritePointerRegister, static_cast<rex::u32>(packets.size()));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (GetNativeAcquire(memory, started) != kStarted &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(GetNativeAcquire(memory, started) == kStarted);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  // Stops the command processor while it waits.
  driver.DetachTitle();
  CHECK(GetNative(memory, after_wait) != kAfter);
  CHECK(GetNative(memory, after_indirect) != kAfter);
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "EVENT_WRITE_SHD stores the GPU clock for the counter bit", "[gpu]") {
  // GPUINITIATOR_CACHE_FLUSH_AND_INV_EVENT with the counter bit.
  constexpr rex::u32 kInitiator = 22 | 0x80000000;
  const rex::u64 frequency = rex::Clock::GetGuestTickFrequency();
  const rex::f64 scalar = rex::Clock::GetGuestTimeScalar();
  const rex::ScopeGuard restore_clock([frequency, scalar] {
    rex::Clock::SetGuestTickFrequency(frequency);
    rex::Clock::SetGuestTimeScalar(scalar);
  });
  rex::Clock::SetGuestTickFrequency(50000000);

  for (const rex::f64 speed : {1.0, 4.0}) {
    CAPTURE(speed);
    rex::Clock::SetGuestTimeScalar(speed);
    auto& memory = rex::test::GetTestMemory();
    rex::test::FakeTitleContext title(memory);
    rex::test::FakeDriverContext context;
    rex::gpu::null::NullXenosGraphicsDriver driver;
    REQUIRE(driver.Initialize(context));
    REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

    const rex::u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
    REQUIRE(block != 0);
    const rex::u32 ring = memory.GetPhysicalAddress(block);
    const rex::u32 area = ring + 0x2000;
    const rex::u32 done = ring + 0x3000;

    const rex::u64 before = rex::Clock::QueryGuestTickCount();
    REQUIRE(RunRing(driver, memory, ring,
                    {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_SHD, 3), kInitiator,
                     area, 0x12345678},
                    done));
    const rex::u64 after = rex::Clock::QueryGuestTickCount();
    // 10 GPU clocks a tick, with 32 bits stored.
    const rex::u32 elapsed = GetNative(memory, area) - static_cast<rex::u32>(before * 10);
    CHECK(elapsed <= (after - before) * 10);
    driver.DetachTitle();
    driver.Shutdown();
  }
}
