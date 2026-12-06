/**
 * @file        tests/unit/base/thread_start_data_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <thread>

#include <rex/platform/thread.h>
#include <rex/platform/sync.h>

namespace {

struct Token {
  Token(std::atomic<int>& freed_in, std::latch& done_in) : freed(freed_in), done(done_in) {}
  ~Token() {
    ++freed;
    done.count_down();
  }
  std::atomic<int>& freed;
  std::latch& done;
};

}  // namespace

REX_TEST_CASE("Thread start data runs once and is freed once", "[base][thread]") {
  std::atomic<int> ran{0};
  std::atomic<int> freed{0};
  std::latch done(1);
  {
    auto token = std::make_shared<Token>(freed, done);
    auto thread = rex::platform::Thread::Create({}, [token, &ran] { ++ran; });
    REQUIRE(thread != nullptr);
    token.reset();
    REQUIRE(rex::platform::Wait(thread.get(), false) == rex::platform::WaitResult::kSuccess);
    done.wait();
  }
  CHECK(ran.load() == 1);
  CHECK(freed.load() == 1);
}

REX_TEST_CASE("A thread created suspended and resumed still pauses on its next Suspend", "[base]") {
  std::atomic<bool> started{false};
  std::atomic<bool> stop{false};
  std::atomic<rex::u64> ticks{0};

  rex::platform::Thread::CreationParameters params{};
  params.create_suspended = true;
  auto thread = rex::platform::Thread::Create(params, [&] {
    started.store(true, std::memory_order_release);
    while (!stop.load(std::memory_order_relaxed)) {
      ticks.fetch_add(1, std::memory_order_relaxed);
      std::this_thread::yield();
    }
  });
  REQUIRE(thread != nullptr);

  rex::u32 prev_count = 0;
  REQUIRE(thread->Resume(&prev_count));
  CHECK(prev_count == 1);

  const auto start_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!started.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < start_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(started.load(std::memory_order_acquire));

  REQUIRE(thread->Suspend(&prev_count));
  CHECK(prev_count == 0);
  // The thread is parked once the counter reads the same value twice, 20 ms apart.
  const auto park_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  rex::u64 paused_at = ticks.load(std::memory_order_relaxed);
  bool parked = false;
  while (!parked && std::chrono::steady_clock::now() < park_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const rex::u64 now = ticks.load(std::memory_order_relaxed);
    parked = now == paused_at;
    paused_at = now;
  }
  CHECK(parked);

  REQUIRE(thread->Resume(&prev_count));
  CHECK(prev_count == 1);
  const auto run_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (ticks.load(std::memory_order_relaxed) == paused_at &&
         std::chrono::steady_clock::now() < run_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(ticks.load(std::memory_order_relaxed) > paused_at);

  stop.store(true, std::memory_order_relaxed);
  REQUIRE(rex::platform::Wait(thread.get(), false) == rex::platform::WaitResult::kSuccess);
}
