/**
 * @file        tests/unit/kernel/guest_thread_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

#include <catch2/benchmark/catch_benchmark.hpp>

#include "benchmark_pool.h"
#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::ThreadPool;

namespace {

constexpr u32 kWorkSteps = 100'000;

/** A short job of dependent integer steps, a fraction of a millisecond on one core. */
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

REX_TEST_CASE("Guest threads that wake for a short job", "[kernel][threads][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    // Each round wakes the threads from a wait, as a frame wakes the jobs of a title.
    std::atomic<u64> sink{0};
    const ThreadPool::Body job = [&](int, Caller*) {
      sink.fetch_add(Work(), std::memory_order_relaxed);
    };
    const int cores = static_cast<int>(std::max(1U, std::thread::hardware_concurrency()));
    ThreadPool one(1, job, &c);
    ThreadPool four(4, job, &c);
    ThreadPool every(cores, job, &c);
    BENCHMARK("1 guest thread woken for a short job") {
      one.Run();
      return sink.load(std::memory_order_relaxed);
    };
    BENCHMARK("4 guest threads woken for a short job each") {
      four.Run();
      return sink.load(std::memory_order_relaxed);
    };
    BENCHMARK("1 guest thread per core woken for a short job each") {
      every.Run();
      return sink.load(std::memory_order_relaxed);
    };
    WARN("4 threads ran together for " << four.GetOverlap() * 100.0 << " percent of a round");
    CHECK(sink.load() != 0);
  });
}

REX_TEST_CASE("Guest threads that wake for a short job while host threads keep every core busy",
              "[kernel][threads][benchmark]") {
  // One busy host thread per core, made on this host thread so that they keep its scheduling
  // class, as the other threads of a busy host do.
  const int cores = static_cast<int>(std::max(1U, std::thread::hardware_concurrency()));
  std::atomic<bool> stop{false};
  std::atomic<u64> spins{0};
  std::vector<std::thread> load;
  load.reserve(static_cast<size_t>(cores));
  for (int i = 0; i < cores; ++i) {
    load.emplace_back([&] {
      u64 x = 1;
      while (!stop.load(std::memory_order_relaxed)) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
      }
      spins.fetch_add(x | 1, std::memory_order_relaxed);
    });
  }
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    std::atomic<u64> sink{0};
    const ThreadPool::Body job = [&](int, Caller*) {
      sink.fetch_add(Work(), std::memory_order_relaxed);
    };
    ThreadPool one(1, job, &c);
    ThreadPool four(4, job, &c);
    BENCHMARK("1 guest thread woken for a short job, every core busy") {
      one.Run();
      return sink.load(std::memory_order_relaxed);
    };
    BENCHMARK("4 guest threads woken for a short job each, every core busy") {
      four.Run();
      return sink.load(std::memory_order_relaxed);
    };
    CHECK(sink.load() != 0);
  });
  stop.store(true, std::memory_order_relaxed);
  for (std::thread& thread : load) {
    thread.join();
  }
  CHECK(spins.load() != 0);
}
