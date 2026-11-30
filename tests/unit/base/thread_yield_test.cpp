/**
 * @file        tests/unit/base/thread_yield_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/platform/thread.h>
#include <rex/types.h>

#if REX_PLATFORM_MAC
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#endif

namespace {

unsigned CoreCount() {
  return std::max(1U, std::thread::hardware_concurrency());
}

/**
 * One busy thread per core until destroyed. On macOS they run in the default QoS class, below a
 * user interactive caller, like the work of other programs on a loaded machine.
 */
class BusyCores {
 public:
  BusyCores() {
    const unsigned count = CoreCount();
    threads_.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
      threads_.emplace_back([this] {
#if REX_PLATFORM_MAC
        pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
#endif
        started_.fetch_add(1, std::memory_order_release);
        rex::u64 x = 1;
        while (!stop_.load(std::memory_order_relaxed)) {
          x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        }
        sink_.store(x, std::memory_order_relaxed);
      });
    }
    while (started_.load(std::memory_order_acquire) < count) {
      std::this_thread::yield();
    }
  }

  ~BusyCores() {
    stop_.store(true, std::memory_order_relaxed);
    for (std::thread& thread : threads_) {
      thread.join();
    }
  }

  BusyCores(const BusyCores&) = delete;
  BusyCores& operator=(const BusyCores&) = delete;

 private:
  std::vector<std::thread> threads_;
  std::atomic<bool> stop_{false};
  std::atomic<unsigned> started_{0};
  std::atomic<rex::u64> sink_{0};
};

/** Moves the calling thread to the user interactive QoS class on macOS until destroyed. */
class InteractiveClass {
 public:
  InteractiveClass() {
#if REX_PLATFORM_MAC
    pthread_get_qos_class_np(pthread_self(), &previous_, &relative_);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
  }

  ~InteractiveClass() {
#if REX_PLATFORM_MAC
    // A thread can't go back to no class, and the default class runs at the same priority.
    pthread_set_qos_class_self_np(
        previous_ == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : previous_, relative_);
#endif
  }

  InteractiveClass(const InteractiveClass&) = delete;
  InteractiveClass& operator=(const InteractiveClass&) = delete;

 private:
#if REX_PLATFORM_MAC
  qos_class_t previous_ = QOS_CLASS_UNSPECIFIED;
  int relative_ = 0;
#endif
};

}  // namespace

REX_TEST_CASE("A yield with nothing else to run", "[base][thread][benchmark]") {
  BENCHMARK("baseline: the barrier the yield also issues") {
    rex::platform::SyncMemory();
  };
  BENCHMARK("MaybeYield, 1 thread") {
    rex::platform::MaybeYield();
  };
}

REX_TEST_CASE("A user interactive yield while default QoS threads keep every core busy",
              "[base][thread][benchmark]") {
  // A batch of calls per sample, since a yield that gives up its core does so on a few calls in a
  // thousand, for milliseconds each.
  constexpr int kCalls = 1000;
  InteractiveClass interactive;
  BusyCores busy;
  BENCHMARK("baseline: 1000 barriers the yield also issues") {
    for (int i = 0; i < kCalls; ++i) {
      rex::platform::SyncMemory();
    }
  };
  BENCHMARK("1000 MaybeYield calls, every core busy at a lower QoS") {
    for (int i = 0; i < kCalls; ++i) {
      rex::platform::MaybeYield();
    }
  };
}

REX_TEST_CASE("Yield peers can join and leave in any order", "[base][thread]") {
  std::atomic<int> yields{0};
  auto peer = [&] {
    rex::platform::LeaveYieldPeers();
    rex::platform::JoinYieldPeers();
    rex::platform::JoinYieldPeers();
    for (int i = 0; i < 1000; ++i) {
      rex::platform::MaybeYield();
      yields.fetch_add(1, std::memory_order_relaxed);
    }
    rex::platform::LeaveYieldPeers();
    rex::platform::LeaveYieldPeers();
  };
  std::vector<std::thread> threads;
  threads.reserve(4);
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back(peer);
  }
  for (int i = 0; i < 1000; ++i) {
    rex::platform::MaybeYield();
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(yields.load() == 4000);
}

#if REX_PLATFORM_MAC
REX_TEST_CASE("MaybeYield keeps the core of a user interactive caller from lower QoS threads",
              "[base][thread]") {
  using Clock = std::chrono::steady_clock;
  InteractiveClass interactive;
  BusyCores busy;
  // Windows that spin, call MaybeYield or call sched_yield take turns, so each sees the same load
  // from other programs. sched_yield drops the caller to priority 0, which lets the busy threads
  // take its core for up to a 10 ms quantum per call.
  enum Kind : rex::u8 { kSpin, kMaybeYield, kSchedYield, kKinds };
  std::array<Clock::duration, kKinds> lost{};
  for (int round = 0; round < 60; ++round) {
    for (size_t kind = 0; kind < kKinds; ++kind) {
      const auto window = Clock::now();
      auto last = window;
      while (last - window < std::chrono::milliseconds(10)) {
        if (kind == kMaybeYield) {
          rex::platform::MaybeYield();
        } else if (kind == kSchedYield) {
          sched_yield();
        }
        const auto now = Clock::now();
        if (now - last > std::chrono::milliseconds(1)) {
          lost[kind] += now - last;
        }
        last = now;
      }
    }
  }
  // Under 60% of the extra loss of sched_yield, which measures near 100% when MaybeYield is
  // sched_yield and under 30% with the switch that keeps the priority.
  CHECK((lost[kMaybeYield] - lost[kSpin]) * 5 < (lost[kSchedYield] - lost[kSpin]) * 3);
}
#endif
