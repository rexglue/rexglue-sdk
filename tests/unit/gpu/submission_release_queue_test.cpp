/**
 * @file        tests/unit/gpu/submission_release_queue_test.cpp
 * @brief       Objects released once the submission they are stamped with completes.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include "gpu/xenos/submission_release_queue.h"

using rex::u32;
using rex::u64;
using rex::gpu::SubmissionReleaseQueue;

REX_TEST_CASE("An object added on another thread waits for a stamp", "[gpu]") {
  SubmissionReleaseQueue<u32> queue;
  std::thread adder([&queue] { queue.Add(7); });
  adder.join();
  std::vector<u32> released;
  queue.TakeReleasable(UINT64_MAX, false, released);
  CHECK(released.empty());
  queue.Stamp(1);
  queue.TakeReleasable(UINT64_MAX, false, released);
  CHECK(released == std::vector<u32>{7});
}

REX_TEST_CASE("An object is released exactly when its submission completes", "[gpu]") {
  SubmissionReleaseQueue<u32> queue;
  queue.Add(1);
  queue.Stamp(5);
  std::vector<u32> released;
  queue.TakeReleasable(4, false, released);
  CHECK(released.empty());
  queue.TakeReleasable(5, false, released);
  CHECK(released == std::vector<u32>{1});
  queue.TakeReleasable(6, false, released);
  CHECK(released == std::vector<u32>{1});
}

REX_TEST_CASE("Objects are released in submission order", "[gpu]") {
  SubmissionReleaseQueue<u32> queue;
  queue.Add(10);
  queue.Stamp(3);
  queue.Add(20);
  queue.Stamp(4);
  std::vector<u32> released;
  queue.TakeReleasable(3, false, released);
  CHECK(released == std::vector<u32>{10});
  released.clear();
  queue.TakeReleasable(4, false, released);
  CHECK(released == std::vector<u32>{20});
}

REX_TEST_CASE("Taking all releases stamped and unstamped objects", "[gpu]") {
  SubmissionReleaseQueue<u32> queue;
  queue.Add(1);
  queue.Stamp(100);
  queue.Add(2);
  std::vector<u32> released;
  queue.TakeReleasable(0, true, released);
  CHECK(released == std::vector<u32>{1, 2});
  released.clear();
  queue.TakeReleasable(UINT64_MAX, true, released);
  CHECK(released.empty());
}

REX_TEST_CASE("Objects added from several threads are each released once", "[gpu]") {
  constexpr u32 kThreadCount = 4;
  constexpr u32 kAddsPerThread = 1000;
  SubmissionReleaseQueue<u32> queue;
  std::atomic<u32> threads_done{0};
  std::vector<std::thread> adders;
  adders.reserve(kThreadCount);
  for (u32 t = 0; t < kThreadCount; ++t) {
    adders.emplace_back([&queue, &threads_done, t] {
      for (u32 i = 0; i < kAddsPerThread; ++i) {
        queue.Add(t * kAddsPerThread + i);
      }
      threads_done.fetch_add(1, std::memory_order_release);
    });
  }
  std::vector<u32> released;
  for (u64 submission = 2; threads_done.load(std::memory_order_acquire) < kThreadCount;
       ++submission) {
    queue.Stamp(submission);
    queue.TakeReleasable(submission - 2, false, released);
  }
  for (std::thread& adder : adders) {
    adder.join();
  }
  queue.TakeReleasable(0, true, released);
  std::vector<u32> release_counts(size_t{kThreadCount} * kAddsPerThread, 0);
  for (u32 value : released) {
    REQUIRE(value < release_counts.size());
    ++release_counts[value];
  }
  CHECK(released.size() == release_counts.size());
  for (u32 count : release_counts) {
    REQUIRE(count == 1);
  }
}
