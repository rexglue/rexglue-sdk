/**
 * @file        tests/unit/gpu/query_events_test.cpp
 * @brief       ZPD, visibility query and screen extent packets on the shared command processor.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <rex/platform/perf.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/register.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"

namespace {

using rex::u32;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr u32 kWritePointerRegister = 0x01C5;
constexpr const char* kCounterNames[] = {"zpd_events", "viz_query_events", "extent_events"};

void Put(rex::kernel::GuestAddressSpace& memory, u32 physical, u32 value) {
  *memory.TranslatePhysical<be_u32*>(physical) = value;
}

u32 GetBig(rex::kernel::GuestAddressSpace& memory, u32 physical) {
  return memory.TranslatePhysical<const be_u32*>(physical)->Load(std::memory_order_acquire);
}

/** The value of a counter, or nothing when the counter is not registered. */
std::optional<rex::i64> ReadCounter(const char* name) {
  const auto id = rex::platform::FindCounter(name);
  if (!id) {
    return std::nullopt;
  }
  return rex::platform::GetCounter(*id);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Query and extent packets write the guest and count their events",
                     "[gpu][occlusion]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const u32 ring = memory.GetPhysicalAddress(block);
  const u32 writeback = ring + 0x1000;
  const u32 sample_counts = ring + 0x2000;
  const u32 extents = ring + 0x2100;

  // D3D marks the end of a query with 0xFFFFFEED in ZPass.
  Put(memory, sample_counts + 4 * 4, 0xFFFFFEED);
  driver.WriteRegister(std::to_underlying(rex::xenos::Register::RB_SAMPLE_COUNT_ADDR),
                       sample_counts);

  const std::vector<u32> packets = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_ZPD, 1), 0x15,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_VIZ_QUERY, 1),       0x03,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_VIZ_QUERY, 1),       0x103,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_EXT, 2), 0x00,
      extents | std::to_underlying(rex::xenos::Endian::k8in16),
  };

  std::vector<std::optional<rex::i64>> before;
  for (const char* name : kCounterNames) {
    before.push_back(ReadCounter(name));
  }

  for (u32 i = 0; i < packets.size(); ++i) {
    Put(memory, ring + i * 4, packets[i]);
  }
  driver.InitializeRingBuffer(ring, 9);
  driver.EnableReadPointerWriteBack(writeback, 6);
  driver.WriteRegister(kWritePointerRegister, static_cast<u32>(packets.size()));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (GetBig(memory, writeback) != packets.size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(GetBig(memory, writeback) == packets.size());

  // The fake sample count lands in Total_A and ZPass_A, little-endian.
  CHECK(*memory.TranslatePhysical<const u32*>(sample_counts) == 1000);
  CHECK(*memory.TranslatePhysical<const u32*>(sample_counts + 4 * 4) == 1000);
  // Max x and max y of the full-screen extent, in 8-pixel units.
  CHECK(memory.TranslatePhysical<const be_u16*>(extents + 2)->Load(std::memory_order_acquire) ==
        rex::xenos::kTexture2DCubeMaxWidthHeight >> 3);
  CHECK(memory.TranslatePhysical<const be_u16*>(extents + 6)->Load(std::memory_order_acquire) ==
        rex::xenos::kTexture2DCubeMaxWidthHeight >> 3);

#ifdef REX_TEST_PERF_COUNTERS_BUILD
  const rex::i64 expected[] = {1, 2, 1};
  for (size_t i = 0; i < std::size(kCounterNames); ++i) {
    INFO(kCounterNames[i]);
    const auto& first = before[i];
    const auto after = ReadCounter(kCounterNames[i]);
    if (!first || !after) {
      if (!rex::platform::RegisterCounter("test_counter_query_probe")) {
        SKIP("counter table full");
      }
      FAIL("the counter is not registered");
    }
    CHECK(*after - *first == expected[i]);
  }
#endif

  driver.DetachTitle();
  driver.Shutdown();
}
