/**
 * @file        tests/unit/kernel/handoff_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <array>
#include <atomic>
#include <format>
#include <memory>
#include <optional>
#include <string_view>

#include <rex/platform/perf.h>

#include "benchmark_pool.h"
#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::ThreadPool;

namespace {

constexpr int kThreads = 2;
constexpr std::array<int, 2> kWideThreads = {4, 8};
constexpr u32 kPairsPerThread = 2000;
constexpr u32 kRoundTrips = 2000;
constexpr u32 kLockCount = 16;
constexpr u32 kSynchronizationEvent = 1;

/** Returns the counter when counters are built and live, or empty. */
std::optional<rex::platform::CounterID> LiveCounter(std::string_view name) {
  const auto active = rex::platform::FindCounter("active_threads");
  if (!active || rex::platform::GetCounter(*active) == 0) {
    return std::nullopt;
  }
  return rex::platform::FindCounter(name);
}

/** One critical section entered and left from several guest threads, with the counts it saw. */
struct SectionRow {
  int threads = 0;
  u32 section = 0;
  u32 guarded = 0;
  std::atomic<u32> contended{0};
  std::unique_ptr<ThreadPool> pool;
  std::unique_ptr<ThreadPool> idle;
};

}  // namespace

REX_TEST_CASE("A contended critical section and an auto-reset event handoff on 2 threads",
              "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const auto enter = Caller::Resolve("RtlEnterCriticalSection");
    const auto leave = Caller::Resolve("RtlLeaveCriticalSection");
    const auto set = Caller::Resolve("KeSetEvent");
    const auto wait = Caller::Resolve("KeWaitForSingleObject");

    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    u32 guarded = 0;
    std::atomic<u32> contended{0};
    ThreadPool sections(
        kThreads,
        [&](int, Caller* t) {
          u32 seen = 0;
          for (u32 n = 0; n < kPairsPerThread; ++n) {
            if (static_cast<i32>(t->LoadAcquire32(section + kLockCount)) != -1) {
              ++seen;
            }
            enter(*t, {section});
            ++guarded;
            leave(*t, {section});
          }
          contended.fetch_add(seen, std::memory_order_relaxed);
        },
        &c);

    const u32 ping = c.Alloc(0x10);
    const u32 pong = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {ping, kSynchronizationEvent, 0});
    c.Kernel("KeInitializeEvent", {pong, kSynchronizationEvent, 0});
    std::atomic<u32> satisfied{0};
    ThreadPool events(
        kThreads,
        [&](int index, Caller* t) {
          u32 done = 0;
          for (u32 n = 0; n < kRoundTrips; ++n) {
            if (index == 0) {
              set(*t, {ping, 1, 0});
              done += wait(*t, {pong, 0, 0, 0, 0}) == 0 ? 1u : 0u;
            } else {
              done += wait(*t, {ping, 0, 0, 0, 0}) == 0 ? 1u : 0u;
              set(*t, {pong, 1, 0});
            }
          }
          satisfied.fetch_add(done, std::memory_order_relaxed);
        },
        &c);

    ThreadPool idle(kThreads, [](int, Caller*) {}, &c);
    BENCHMARK("baseline: 2 threads released and joined, no work") {
      idle.Run();
      return 0;
    };
    BENCHMARK("critical section enter and leave, 2 threads, 2000 pairs each") {
      sections.Run();
      return guarded;
    };
    BENCHMARK("auto-reset event handoff, 2 threads, 2000 round trips") {
      events.Run();
      return satisfied.load(std::memory_order_relaxed);
    };

    const u32 section_rounds = guarded / (kThreads * kPairsPerThread);
    CHECK(guarded == section_rounds * kThreads * kPairsPerThread);
    CHECK(section_rounds > 0);
    const double section_overlap = sections.GetOverlap();
    const auto blocks = LiveCounter("critical_section_blocks");
    const i64 blocks_before = blocks ? rex::platform::GetCounter(*blocks) : 0;
    const u32 guarded_before = guarded;
    contended.store(0);
    sections.Run();
    const u32 enters = guarded - guarded_before;
    CHECK(enters == kThreads * kPairsPerThread);
    if (blocks) {
      WARN("one round of critical section enters: "
           << contended.load() << " of " << enters << " found the section held, "
           << rex::platform::GetCounter(*blocks) - blocks_before
           << " waits blocked, the rest took the section while spinning");
    } else {
      WARN("one round of critical section enters: " << contended.load() << " of " << enters
                                                    << " found the section held, wait counts "
                                                       "not built");
    }
    WARN("critical section rounds overlapped for " << section_overlap * 100.0 << " percent");
    const u32 event_waits = satisfied.load();
    CHECK(event_waits % (kThreads * kRoundTrips) == 0);
    CHECK(event_waits > 0);
    WARN("event waits that returned success: " << event_waits << ", rounds overlapped for "
                                               << events.GetOverlap() * 100.0 << " percent");
    CHECK(static_cast<i32>(c.Load32(section + kLockCount)) == -1);
  });
}

REX_TEST_CASE("A contended critical section on 4 and 8 threads", "[kernel][waits][benchmark]") {
  KernelFixture fixture;
  fixture.RunBenchmarkOnGuestThread([](Caller& c) {
    const auto enter = Caller::Resolve("RtlEnterCriticalSection");
    const auto leave = Caller::Resolve("RtlLeaveCriticalSection");

    std::array<SectionRow, kWideThreads.size()> rows;
    for (size_t i = 0; i < rows.size(); ++i) {
      SectionRow& row = rows[i];
      row.threads = kWideThreads[i];
      row.section = c.Alloc(28);
      c.Kernel("RtlInitializeCriticalSection", {row.section});
      row.pool = std::make_unique<ThreadPool>(
          row.threads,
          [&enter, &leave, &row](int, Caller* t) {
            u32 seen = 0;
            for (u32 n = 0; n < kPairsPerThread; ++n) {
              if (static_cast<i32>(t->LoadAcquire32(row.section + kLockCount)) != -1) {
                ++seen;
              }
              enter(*t, {row.section});
              ++row.guarded;
              leave(*t, {row.section});
            }
            row.contended.fetch_add(seen, std::memory_order_relaxed);
          },
          &c);
      row.idle = std::make_unique<ThreadPool>(row.threads, [](int, Caller*) {}, &c);
    }

    for (SectionRow& row : rows) {
      BENCHMARK(std::format("baseline: {} threads released and joined, no work", row.threads)) {
        row.idle->Run();
        return 0;
      };
      BENCHMARK(std::format("critical section enter and leave, {} threads, {} pairs each",
                            row.threads, kPairsPerThread)) {
        row.pool->Run();
        return row.guarded;
      };
    }

    const auto blocks = LiveCounter("critical_section_blocks");
    for (SectionRow& row : rows) {
      const u32 per_round = static_cast<u32>(row.threads) * kPairsPerThread;
      const u32 section_rounds = row.guarded / per_round;
      CHECK(row.guarded == section_rounds * per_round);
      CHECK(section_rounds > 0);
      const double section_overlap = row.pool->GetOverlap();
      const i64 blocks_before = blocks ? rex::platform::GetCounter(*blocks) : 0;
      const u32 guarded_before = row.guarded;
      row.contended.store(0);
      row.pool->Run();
      const u32 enters = row.guarded - guarded_before;
      CHECK(enters == per_round);
      if (blocks) {
        WARN("one round of critical section enters on "
             << row.threads << " threads: " << row.contended.load() << " of " << enters
             << " found the section held, " << rex::platform::GetCounter(*blocks) - blocks_before
             << " waits blocked, the rest took the section while spinning");
      } else {
        WARN("one round of critical section enters on "
             << row.threads << " threads: " << row.contended.load() << " of " << enters
             << " found the section held, wait counts not built");
      }
      WARN("critical section rounds on " << row.threads << " threads overlapped for "
                                         << section_overlap * 100.0 << " percent");
      CHECK(static_cast<i32>(c.Load32(row.section + kLockCount)) == -1);
    }
  });
}
