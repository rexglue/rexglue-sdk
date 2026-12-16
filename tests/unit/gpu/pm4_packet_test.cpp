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

#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <utility>
#include <vector>

#include <rex/xenos/format.h>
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
                     "[gpu][pm4]") {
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

REX_TEST_CASE_METHOD(Fixture, "EVENT_WRITE_CFL writes its fence in every endian mode",
                     "[gpu][pm4]") {
  constexpr std::array<rex::xenos::Endian, 4> kEndians = {
      rex::xenos::Endian::kNone, rex::xenos::Endian::k8in16, rex::xenos::Endian::k8in32,
      rex::xenos::Endian::k16in32};
  constexpr rex::u32 kFence = 0x12345678;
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

  std::vector<rex::u32> packets;
  for (rex::u32 i = 0; i < kEndians.size(); ++i) {
    packets.insert(packets.end(),
                   {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_CFL, 3), kInitiator,
                    (area + i * 4) | std::to_underlying(kEndians[i]), kFence});
  }
  REQUIRE(RunRing(driver, memory, ring, packets, done));
  for (rex::u32 i = 0; i < kEndians.size(); ++i) {
    CAPTURE(i);
    CHECK(GetNative(memory, area + i * 4) == rex::xenos::GPUSwap(kFence, kEndians[i]));
  }
  driver.DetachTitle();
  driver.Shutdown();
}

namespace {

// Returns how far the counter that EVENT_WRITE_SHD stores with its use counter
// bit set advances across the given number of XE_SWAP packets.
rex::u32 CounterAdvanceAcrossSwaps(bool vblank_only, rex::u32 swaps) {
  // GPUINITIATOR_CACHE_FLUSH_AND_INV_EVENT with the use counter bit.
  constexpr rex::u32 kInitiator = 22 | 0x80000000;

  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));
  REQUIRE(driver.cp_counter_vblank_only.Set(vblank_only));

  const rex::u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 ring = memory.GetPhysicalAddress(block);
  const rex::u32 area = ring + 0x2000;
  const rex::u32 done = ring + 0x3000;

  std::vector<rex::u32> packets = {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_SHD, 3),
                                   kInitiator, area, 0};
  for (rex::u32 i = 0; i < swaps; ++i) {
    packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_XE_SWAP, 4),
                                   rex::xenos::kSwapSignature, 0, 0, 0});
  }
  packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_SHD, 3),
                                 kInitiator, area + 4, 0});
  REQUIRE(RunRing(driver, memory, ring, packets, done));
  const rex::u32 advance = GetNative(memory, area + 4) - GetNative(memory, area);
  driver.DetachTitle();
  REQUIRE(driver.cp_counter_vblank_only.Reset());
  driver.Shutdown();
  return advance;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "XE_SWAP leaves the vblank counter alone when vblank only",
                     "[gpu][pm4]") {
  // Only vblanks may advance it; 64 cannot elapse while the packets run.
  constexpr rex::u32 kSwaps = 64;
  CHECK(CounterAdvanceAcrossSwaps(true, kSwaps) < kSwaps);
}

REX_TEST_CASE_METHOD(Fixture, "XE_SWAP advances the counter when not vblank only", "[gpu][pm4]") {
  constexpr rex::u32 kSwaps = 64;
  CHECK(CounterAdvanceAcrossSwaps(false, kSwaps) >= kSwaps);
}

REX_TEST_CASE_METHOD(Fixture, "A stop during WAIT_REG_MEM runs no later packet", "[gpu][pm4]") {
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

REX_TEST_CASE_METHOD(Fixture, "An unknown type 3 opcode is skipped without dropping the ring",
                     "[gpu][pm4]") {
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

  // No PM4 opcode has the value 0x7E.
  CHECK(RunRing(driver, memory, ring,
                {
                    rex::xenos::BuildPacketType3(static_cast<rex::xenos::Type3Opcode>(0x7E), 3),
                    1,
                    2,
                    3,
                },
                done));
  driver.DetachTitle();
  driver.Shutdown();
}

namespace {

// Runs a WAIT_REG_EQ or WAIT_REG_GTE on SCRATCH_REG3 against ref, then a MEM_WRITE of the done
// marker. Reports whether the marker stays unwritten while the register holds 0 and lands once the
// test writes value to the register.
bool WaitsForScratchRegister(rex::xenos::Type3Opcode opcode, rex::u32 ref, rex::u32 value) {
  constexpr rex::u32 kScratchReg3 = 0x057B;
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));
  driver.WriteRegister(kScratchReg3, 0);

  const rex::u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 ring = memory.GetPhysicalAddress(block);
  const rex::u32 done = ring + 0x2000;
  const std::vector<rex::u32> packets = {
      rex::xenos::BuildPacketType3(opcode, 4),
      kScratchReg3,
      ref,
      0xFFFFFFFF,
      0x10,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_MEM_WRITE, 2),
      done,
      kDoneMarker,
  };
  for (rex::u32 i = 0; i < packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(ring + i * 4) = packets[i];
  }
  driver.InitializeRingBuffer(ring, 9);
  driver.WriteRegister(kWritePointerRegister, static_cast<rex::u32>(packets.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  const bool waited = GetNativeAcquire(memory, done) != kDoneMarker;
  driver.WriteRegister(kScratchReg3, value);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (GetNativeAcquire(memory, done) != kDoneMarker &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const bool released = GetNativeAcquire(memory, done) == kDoneMarker;
  driver.DetachTitle();
  driver.Shutdown();
  return waited && released;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "WAIT_REG_EQ waits until the register equals the reference",
                     "[gpu][pm4]") {
  CHECK(WaitsForScratchRegister(rex::xenos::PM4_WAIT_REG_EQ, 7, 7));
}

REX_TEST_CASE_METHOD(Fixture, "WAIT_REG_GTE waits until the register reaches the reference",
                     "[gpu][pm4]") {
  CHECK(WaitsForScratchRegister(rex::xenos::PM4_WAIT_REG_GTE, 5, 9));
}
