/**
 * @file        tests/unit/base/fiber_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include <rex/platform/thread.h>

#include <latch>
#include <thread>

using rex::platform::Fiber;

// Fiber entry functions cannot capture closures, so these are globals.
static Fiber* g_main = nullptr;
static int g_count = 0;

static void CountingFiber(void*) {
  ++g_count;
  Fiber::SwitchTo(g_main);
  ++g_count;
  Fiber::SwitchTo(g_main);
}

REX_TEST_CASE("rex::platform::Fiber switches context", "[base][fiber]") {
  g_count = 0;
  g_main = Fiber::ConvertCurrentThread();
  auto* f = Fiber::Create(size_t{256} * 1024, CountingFiber, nullptr);

  REQUIRE(g_count == 0);
  Fiber::SwitchTo(f);
  REQUIRE(g_count == 1);
  Fiber::SwitchTo(f);
  REQUIRE(g_count == 2);

  f->Destroy();
  g_main->Destroy();
  g_main = nullptr;
}

#if REX_PLATFORM_ANDROID
namespace {
constexpr u64 kRoundingModeMask = u64{3} << 22;
constexpr u64 kRoundTowardZero = u64{3} << 22;
constexpr u64 kRoundToNearest = 0;

u64 g_fiber_mode_after_resume = ~u64{0};

u64 ReadFpcr() {
  u64 value;
  asm volatile("mrs %0, fpcr" : "=r"(value));
  return value;
}

void WriteFpcr(u64 value) {
  asm volatile("msr fpcr, %0" : : "r"(value));
}

void RoundingFiber(void*) {
  WriteFpcr((ReadFpcr() & ~kRoundingModeMask) | kRoundToNearest);
  Fiber::SwitchTo(g_main);
  g_fiber_mode_after_resume = ReadFpcr() & kRoundingModeMask;
  Fiber::SwitchTo(g_main);
}
}  // namespace

REX_TEST_CASE("rex::platform::Fiber keeps its own FPCR rounding mode", "[base][fiber]") {
  const u64 saved = ReadFpcr();
  g_fiber_mode_after_resume = ~u64{0};
  g_main = Fiber::ConvertCurrentThread();
  auto* f = Fiber::Create(size_t{256} * 1024, RoundingFiber, nullptr);

  WriteFpcr((saved & ~kRoundingModeMask) | kRoundTowardZero);
  Fiber::SwitchTo(f);
  const u64 main_mode = ReadFpcr() & kRoundingModeMask;
  Fiber::SwitchTo(f);
  const u64 main_mode_again = ReadFpcr() & kRoundingModeMask;
  WriteFpcr(saved);

  f->Destroy();
  g_main->Destroy();
  g_main = nullptr;

  CHECK(main_mode == kRoundTowardZero);
  CHECK(main_mode_again == kRoundTowardZero);
  CHECK(g_fiber_mode_after_resume == kRoundToNearest);
}
#endif

REX_TEST_CASE("rex::platform::Fiber switching to the running fiber returns", "[base][fiber]") {
  g_main = Fiber::ConvertCurrentThread();
  Fiber::SwitchTo(g_main);
  CHECK(Fiber::GetCurrent() == g_main);

  g_count = 0;
  auto* f = Fiber::Create(size_t{256} * 1024, CountingFiber, nullptr);
  Fiber::SwitchTo(f);
  Fiber::SwitchTo(g_main);
  CHECK(g_count == 1);
  Fiber::SwitchTo(f);
  CHECK(g_count == 2);

  f->Destroy();
  g_main->Destroy();
  g_main = nullptr;
}

REX_TEST_CASE(
    "rex::platform::Fiber destroying another thread's fiber keeps the caller's current fiber",
    "[base][fiber]") {
  Fiber* other = nullptr;
  std::latch converted(1);
  std::latch destroyed(1);
  std::thread owner([&] {
    other = Fiber::ConvertCurrentThread();
    converted.count_down();
    destroyed.wait();
  });
  converted.wait();

  Fiber* mine = Fiber::ConvertCurrentThread();
  other->Destroy();
  Fiber* current = Fiber::GetCurrent();
  destroyed.count_down();
  owner.join();

  REQUIRE(current == mine);
  mine->Destroy();
}
