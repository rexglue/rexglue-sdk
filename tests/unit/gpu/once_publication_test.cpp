/**
 * @file        tests/unit/gpu/once_publication_test.cpp
 * @brief       Shader wide data written once and published before any other writer returns.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <latch>
#include <thread>
#include <vector>

#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/once_publication.h"

namespace {

using rex::u32;
using rex::gpu::OncePublication;

}  // namespace

REX_TEST_CASE("A once publication lets one caller enter and is unpublished until it publishes",
              "[gpu][shader][publication]") {
  OncePublication publication;
  CHECK_FALSE(publication.IsPublished());
  CHECK(publication.Enter());
  CHECK_FALSE(publication.Enter());
  CHECK_FALSE(publication.IsPublished());
  publication.Publish();
  CHECK(publication.IsPublished());
  // Waiting after the publish returns at once, and a late caller does not enter.
  publication.Wait();
  CHECK_FALSE(publication.EnterOrWait());
  CHECK(publication.IsPublished());
}

REX_TEST_CASE("Every caller of a once publication returns with the data written",
              "[gpu][shader][publication]") {
  constexpr u32 kThreads = 8;
  constexpr u32 kRounds = 64;
  std::atomic<u32> entered_total{0};
  std::atomic<u32> unpublished{0};
  for (u32 round = 0; round < kRounds; ++round) {
    OncePublication publication;
    std::vector<u32> data;
    std::atomic<u32> entered{0};
    std::latch start(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (u32 i = 0; i < kThreads; ++i) {
      threads.emplace_back([&] {
        start.arrive_and_wait();
        if (publication.EnterOrWait()) {
          entered.fetch_add(1, std::memory_order_relaxed);
          // A slow writer, so the other callers reach the wait before the publish.
          for (u32 j = 0; j < 64; ++j) {
            data.push_back(round + j);
            if (!(j & 15)) {
              std::this_thread::yield();
            }
          }
          publication.Publish();
        }
        if (!publication.IsPublished() || data.size() != 64 || data.back() != round + 63) {
          unpublished.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    CHECK(entered.load() == 1);
    entered_total.fetch_add(entered.load(), std::memory_order_relaxed);
  }
  CHECK(entered_total.load() == kRounds);
  CHECK(unpublished.load() == 0);
}

REX_TEST_CASE("A once publication waiter blocks until the writer publishes",
              "[gpu][shader][publication]") {
  OncePublication publication;
  REQUIRE(publication.Enter());
  std::atomic<bool> waiter_returned{false};
  u32 data = 0;
  u32 seen = 0;
  std::thread waiter([&] {
    CHECK_FALSE(publication.EnterOrWait());
    seen = data;
    waiter_returned.store(true, std::memory_order_release);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK_FALSE(waiter_returned.load(std::memory_order_acquire));
  data = 42;
  publication.Publish();
  waiter.join();
  CHECK(waiter_returned.load());
  CHECK(seen == 42);
}
