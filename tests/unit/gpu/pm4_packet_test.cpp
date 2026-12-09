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

#include <chrono>
#include <thread>
#include <vector>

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
  while (GetNative(memory, done_address) != kDoneMarker &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return GetNative(memory, done_address) == kDoneMarker;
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
