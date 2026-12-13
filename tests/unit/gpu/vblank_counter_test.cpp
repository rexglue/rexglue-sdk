/**
 * @file        tests/unit/gpu/vblank_counter_test.cpp
 * @brief       The vblank counter that EVENT_WRITE_SHD stores, against vblanks and swaps.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>

#include "fake_title_context.h"
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"

namespace {

using rex::u32;

/** A command processor with no worker, so queued calls run only when the test runs them. */
class CounterCommandProcessor final : public rex::gpu::CommandProcessor {
 public:
  CounterCommandProcessor(rex::gpu::null::NullXenosGraphicsDriver& driver,
                          rex::test::FakeTitleContext& title)
      : CommandProcessor(&driver, rex::TitleInfo{}, title, title, title) {}

  void IssueSwap(u32, u32, u32) override { ++swaps; }

  using CommandProcessor::RunPendingFns;

  u32 swaps = 0;

 protected:
  bool SetupContext() override { return true; }
  void ShutdownContext() override {}
  rex::gpu::Shader* LoadShader(rex::xenos::ShaderType, u32, const u32*, u32) override {
    return nullptr;
  }
  bool IssueDraw(rex::xenos::PrimitiveType, u32, IndexBuffer*, bool) override { return true; }
  bool IssueCopy() override { return true; }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr u32 kPackets = 0x1000;
constexpr u32 kStored = 0x2000;
constexpr u32 kWriteCounter = 1u << 31;

/** Runs the packets from physical memory and returns what EVENT_WRITE_SHD stored after them. */
u32 RunAndStoreCounter(CounterCommandProcessor& cp, rex::kernel::GuestAddressSpace& memory,
                       const std::vector<u32>& packets) {
  std::vector<u32> all = packets;
  all.insert(all.end(), {
                            rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_SHD, 3),
                            kWriteCounter,
                            kStored | std::to_underlying(rex::xenos::Endian::k8in32),
                            0xDEADBEEF,
                        });
  for (u32 i = 0; i < all.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(kPackets + i * 4) = all[i];
  }
  cp.ExecutePacket(kPackets, static_cast<u32>(all.size()));
  return memory.TranslatePhysical<const be_u32*>(kStored)->Load(std::memory_order_acquire);
}

std::vector<u32> Swaps(u32 count) {
  std::vector<u32> packets;
  for (u32 i = 0; i < count; ++i) {
    packets.insert(packets.end(), {
                                      rex::xenos::BuildPacketType3(rex::xenos::PM4_XE_SWAP, 4),
                                      rex::xenos::kSwapSignature,
                                      0,
                                      1280,
                                      720,
                                  });
  }
  return packets;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "EVENT_WRITE_SHD stores the vblank count", "[gpu]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::gpu::null::NullXenosGraphicsDriver driver;
  CounterCommandProcessor cp(driver, title);

  CHECK(RunAndStoreCounter(cp, memory, {}) == 0);
  for (u32 i = 0; i < 3; ++i) {
    cp.IncrementCounter();
  }
  cp.RunPendingFns();
  CHECK(cp.GetCounter() == 3);
  CHECK(RunAndStoreCounter(cp, memory, {}) == 3);
}

REX_TEST_CASE_METHOD(Fixture, "a swap leaves the vblank count alone", "[gpu]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::gpu::null::NullXenosGraphicsDriver driver;
  CounterCommandProcessor cp(driver, title);

  cp.IncrementCounter();
  cp.IncrementCounter();
  cp.RunPendingFns();
  CHECK(RunAndStoreCounter(cp, memory, Swaps(5)) == 2);
  CHECK(cp.swaps == 5);
  CHECK(cp.GetCounter() == 2);

  cp.IncrementCounter();
  cp.RunPendingFns();
  CHECK(RunAndStoreCounter(cp, memory, Swaps(1)) == 3);
  CHECK(cp.swaps == 6);
}
