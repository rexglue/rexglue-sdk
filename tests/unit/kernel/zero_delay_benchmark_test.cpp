/**
 * @file        tests/unit/kernel/zero_delay_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/platform.h>

#if REX_PLATFORM_MAC

#include <algorithm>
#include <atomic>
#include <thread>

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/ppc/recompiled_code.h>

#include "benchmark_pool.h"
#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::ThreadPool;

namespace {

constexpr u32 kUserMode = 1;
constexpr u32 kWorkSteps = 1'000'000;

/** A fixed job of dependent integer steps, a few milliseconds on one core. */
u64 Work() {
  u64 x = 0x9E3779B97F4A7C15ULL;
  for (u32 n = 0; n < kWorkSteps; ++n) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  return x;
}

}  // namespace

REX_TEST_CASE("A worker that zero delay spinners wait for", "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    // Twice as many spinners as cores, so the worker has to win a core from them.
    const int spinners = 2 * static_cast<int>(std::max(1U, std::thread::hardware_concurrency()));
    const u32 zero = c.AllocQuad(0);
    const auto delay = Caller::Resolve("KeDelayExecutionThread");
    std::atomic<bool> done{false};
    std::atomic<u64> sink{0};
    ThreadPool alone(
        1, [&](int, Caller*) { sink.fetch_add(Work(), std::memory_order_relaxed); }, &c);
    ThreadPool crowd(
        spinners + 1,
        [&](int index, Caller* caller) {
          if (index == 0) {
            sink.fetch_add(Work(), std::memory_order_relaxed);
            done.store(true, std::memory_order_release);
            return;
          }
          while (!done.load(std::memory_order_acquire)) {
            delay(*caller, {kUserMode, 0, zero});
          }
        },
        &c);
    BENCHMARK("baseline: the worker alone") {
      alone.Run();
      return sink.load(std::memory_order_relaxed);
    };
    BENCHMARK("the worker and 2 zero delay spinners per core") {
      done.store(false, std::memory_order_relaxed);
      crowd.Run();
      return sink.load(std::memory_order_relaxed);
    };
    CHECK(sink.load() != 0);
  });
}

#endif
