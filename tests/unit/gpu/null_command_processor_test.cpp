/**
 * @file        tests/unit/gpu/null_command_processor_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <thread>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/graphics_system.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"

namespace {

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Shutdown stops vblanks before the command processor goes away",
                     "[gpu]") {
  for (rex::u32 cycle = 0; cycle < 10; ++cycle) {
    rex::test::FakeTitleContext title(rex::test::GetTestMemory());
    rex::test::FakeDriverContext context;
    rex::gpu::null::NullXenosGraphicsDriver driver;
    REQUIRE(driver.Initialize(context));
    rex::gpu::GraphicsSystem graphics;
    REQUIRE(graphics.GetSettings().vblank_rate.Set(1000.0));
    REQUIRE(graphics.AttachDriver(driver));
    REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, title, title, title));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    graphics.DetachTitle();
    graphics.DetachDriver();
    driver.Shutdown();
  }
}

REX_TEST_CASE_METHOD(Fixture, "The command processor shuts down promptly while it waits idle",
                     "[gpu]") {
  constexpr auto kIdleTime = std::chrono::milliseconds(200);
  constexpr auto kShutdownBound = std::chrono::seconds(2);

  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  std::this_thread::sleep_for(kIdleTime);
  const auto start = std::chrono::steady_clock::now();
  driver.DetachTitle();
  CHECK(std::chrono::steady_clock::now() - start < kShutdownBound);
  driver.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "Enabling the read pointer write back stores the read pointer",
                     "[gpu]") {
  constexpr rex::u32 kWriteBackAddress = 0x100;
  constexpr auto kStoreBound = std::chrono::seconds(2);

  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  driver.EnableReadPointerWriteBack(kWriteBackAddress, 6);

  const auto start = std::chrono::steady_clock::now();
  bool stored = false;
  while (!stored && std::chrono::steady_clock::now() - start < kStoreBound) {
    for (const auto& store : title.GetStores()) {
      stored = stored || store.address == kWriteBackAddress;
    }
    if (!stored) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  CHECK(stored);
  driver.DetachTitle();
  driver.Shutdown();
}
