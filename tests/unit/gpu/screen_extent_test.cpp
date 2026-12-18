/**
 * @file        tests/unit/gpu/screen_extent_test.cpp
 * @brief       Screen extent reports after SCREEN_EXT_INIT and draws.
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
#include <rex/xenos/register.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/screen_extent.h"
#include "test_memory.h"

namespace {

using rex::u16;
using rex::u32;
using rex::gpu::ScreenExtentReport;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr u32 kWritePointerRegister = 0x01C5;

void Put(rex::kernel::GuestAddressSpace& memory, u32 physical, u32 value) {
  *memory.TranslatePhysical<be_u32*>(physical) = value;
}

u32 GetBig(rex::kernel::GuestAddressSpace& memory, u32 physical) {
  return memory.TranslatePhysical<const be_u32*>(physical)->Load(std::memory_order_acquire);
}

/** The six big-endian words of a k8in16 report. */
ScreenExtentReport ReadReport(rex::kernel::GuestAddressSpace& memory, u32 physical) {
  ScreenExtentReport report{};
  for (u32 i = 0; i < report.size(); ++i) {
    report[i] =
        memory.TranslatePhysical<const be_u16*>(physical + i * 2)->Load(std::memory_order_acquire);
  }
  return report;
}

/** Feeds the ring buffer one batch at a time and waits for each. */
class Ring {
 public:
  Ring(rex::gpu::null::NullXenosGraphicsDriver& driver, rex::kernel::GuestAddressSpace& memory,
       u32 ring, u32 writeback)
      : driver_(driver), memory_(memory), ring_(ring), writeback_(writeback) {
    driver_.InitializeRingBuffer(ring_, 9);
    driver_.EnableReadPointerWriteBack(writeback_, 6);
  }

  void Run(const std::vector<u32>& packets) {
    for (u32 value : packets) {
      Put(memory_, ring_ + write_ * 4, value);
      ++write_;
    }
    driver_.WriteRegister(kWritePointerRegister, write_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (GetBig(memory_, writeback_) != write_ && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(GetBig(memory_, writeback_) == write_);
  }

 private:
  rex::gpu::null::NullXenosGraphicsDriver& driver_;
  rex::kernel::GuestAddressSpace& memory_;
  u32 ring_;
  u32 writeback_;
  u32 write_ = 0;
};

std::vector<u32> Init() {
  return {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE, 1),
          rex::xenos::SCREEN_EXT_INIT};
}

std::vector<u32> Report(u32 address) {
  return {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_EXT, 2),
          rex::xenos::SCREEN_EXT_RPT, address | std::to_underlying(rex::xenos::Endian::k8in16)};
}

/** An auto-indexed triangle list draw. */
std::vector<u32> Draw(u32 num_indices) {
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kTriangleList;
  initiator.source_select = rex::xenos::SourceSelect::kAutoIndex;
  initiator.num_indices = num_indices;
  return {rex::xenos::BuildPacketType3(rex::xenos::PM4_DRAW_INDX_2, 1), initiator.value};
}

std::vector<u32> Concat(std::initializer_list<std::vector<u32>> parts) {
  std::vector<u32> result;
  for (const auto& part : parts) {
    result.insert(result.end(), part.begin(), part.end());
  }
  return result;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "EVENT_WRITE_EXT reports the full screen after SCREEN_EXT_INIT and a draw",
                     "[gpu]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const u32 ring_address = memory.GetPhysicalAddress(block);
  const u32 writeback = ring_address + 0x1000;
  const u32 reports = ring_address + 0x2000;
  auto report_address = [&](u32 i) { return reports + i * 0x10; };

  Ring ring(driver, memory, ring_address, writeback);
  const ScreenExtentReport legacy = {0, 1024, 0, 1024, 0, 1};

  ring.Run(Concat({Init(), Report(report_address(0)), Draw(3), Report(report_address(1))}));
  CHECK(ReadReport(memory, report_address(0)) == legacy);
  CHECK(ReadReport(memory, report_address(1)) == legacy);

  driver.DetachTitle();
  driver.Shutdown();
}
