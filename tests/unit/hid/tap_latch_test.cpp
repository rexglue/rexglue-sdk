/**
 * @file        tests/unit/hid/tap_latch_test.cpp
 * @brief       Unit tests for TapLatch short-press buffering
 *
 * @copyright   Copyright (c) 2026 Dwreck
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <latch>
#include <thread>
#include <vector>

#include "hid/tap_latch.h"
#include "rex_test.h"

namespace {

using rex::u16;
using rex::hid::detail::TapLatch;
using std::chrono::milliseconds;

constexpr u16 kA = 0x1000;
constexpr u16 kB = 0x2000;

/** Ids of threads that ran concurrently so every id is distinct. */
std::vector<std::thread::id> ThreadIds(size_t count) {
  std::latch created(1);
  std::vector<std::jthread> threads;
  std::vector<std::thread::id> ids;
  for (size_t i = 0; i < count; ++i) {
    threads.emplace_back([&created] { created.wait(); });
    ids.push_back(threads.back().get_id());
  }
  created.count_down();
  threads.clear();
  return ids;
}

const TapLatch::Clock::time_point kStart = TapLatch::Clock::now();

TapLatch::Clock::time_point At(int ms) {
  return kStart + milliseconds(ms);
}

}  // namespace

REX_TEST_CASE("a tap is returned by one read", "[hid][tap]") {
  const auto ids = ThreadIds(1);
  TapLatch latch;
  CHECK(latch.Take(ids[0], 0, At(0)) == 0);
  latch.Add(kA);
  latch.Add(kB);
  CHECK(latch.Take(ids[0], 0, At(16)) == (kA | kB));
  CHECK(latch.Take(ids[0], 0, At(16)) == 0);
  CHECK(latch.Take(ids[0], 0, At(33)) == 0);
}

REX_TEST_CASE("a button still down at the read is no tap, then or later", "[hid][tap]") {
  const auto ids = ThreadIds(1);
  TapLatch latch;
  CHECK(latch.Take(ids[0], 0, At(0)) == 0);
  latch.Add(kA | kB);
  CHECK(latch.Take(ids[0], kA, At(16)) == kB);
  CHECK(latch.Take(ids[0], 0, At(33)) == 0);
}

REX_TEST_CASE("every thread that reads gets the tap once", "[hid][tap]") {
  const auto ids = ThreadIds(4);
  TapLatch latch;
  for (const auto id : ids) {
    CHECK(latch.Take(id, 0, At(0)) == 0);
  }
  latch.Add(kA);
  for (const auto id : ids) {
    CHECK(latch.Take(id, 0, At(16)) == kA);
    CHECK(latch.Take(id, 0, At(17)) == 0);
  }
}

REX_TEST_CASE("a new thread takes the place of the one that read longest ago", "[hid][tap]") {
  const auto ids = ThreadIds(5);
  TapLatch latch;
  for (int i = 0; i < 4; ++i) {
    CHECK(latch.Take(ids[i], 0, At(i)) == 0);
  }
  CHECK(latch.Take(ids[0], 0, At(10)) == 0);
  latch.Add(kA);
  // A press from before the first read of a thread is not delivered to it.
  CHECK(latch.Take(ids[4], 0, At(12)) == 0);
  CHECK(latch.Take(ids[0], 0, At(13)) == kA);
  CHECK(latch.Take(ids[2], 0, At(13)) == kA);
  CHECK(latch.Take(ids[3], 0, At(13)) == kA);
  CHECK(latch.Take(ids[1], 0, At(13)) == 0);
}

REX_TEST_CASE("a tap from a gap in the reads is discarded", "[hid][tap]") {
  const auto ids = ThreadIds(1);
  TapLatch latch;
  CHECK(latch.Take(ids[0], 0, At(0)) == 0);
  latch.Add(kA);
  CHECK(latch.Take(ids[0], 0, At(100)) == kA);
  latch.Add(kA);
  CHECK(latch.Take(ids[0], 0, At(201)) == 0);
  CHECK(latch.Take(ids[0], 0, At(217)) == 0);
  latch.Add(kB);
  CHECK(latch.Take(ids[0], 0, At(233)) == kB);
}

REX_TEST_CASE("discarded presses stay gone", "[hid][tap]") {
  const auto ids = ThreadIds(1);
  TapLatch latch;
  CHECK(latch.Take(ids[0], 0, At(0)) == 0);
  latch.Add(kA);
  latch.Drop();
  CHECK(latch.Take(ids[0], 0, At(16)) == 0);
  latch.Add(kB);
  CHECK(latch.Take(ids[0], 0, At(33)) == kB);
}
