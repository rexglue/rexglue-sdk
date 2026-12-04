/**
 * @file        tests/unit/kernel/lock_order_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <thread>

#include <rex/logging/log_category.h>
#include <rex/platform/lock_order.h>

using rex::platform::LockRank;
using rex::platform::RankedMutex;
using rex::platform::RankedSharedMutex;
namespace lock_rank = rex::platform::lock_rank;

namespace {
std::atomic<int> g_violations{0};
void CountViolation(LockRank, LockRank) {
  ++g_violations;
}
}  // namespace

REX_TEST_CASE("lock order accepts ascending ranks", "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  {
    RankedMutex identity(lock_rank::kObjectIdentityMap);
    RankedSharedMutex table(lock_rank::kObjectTable);
    RankedMutex name(lock_rank::kObjectNameMap);
    RankedMutex object(lock_rank::kObjectState);
    std::lock_guard identity_lock(identity);
    std::shared_lock table_lock(table);
    std::lock_guard name_lock(name);
    std::lock_guard object_lock(object);
  }
  rex::platform::SetLockOrderHandler(previous);
  CHECK(g_violations == 0);
}

REX_TEST_CASE("lock order reports a descending acquire", "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  {
    RankedMutex name(lock_rank::kObjectNameMap);
    RankedSharedMutex table(lock_rank::kObjectTable);
    std::lock_guard name_lock(name);
    std::unique_lock table_lock(table);
  }
  rex::platform::SetLockOrderHandler(previous);
  CHECK(g_violations == 1);
}

REX_TEST_CASE("a leaf lock may follow any lock and nothing may follow a leaf",
              "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  {
    RankedMutex registry(lock_rank::kThreadRegistry);
    RankedMutex leaf(LockRank::kLeaf);
    RankedMutex object(lock_rank::kObjectState);
    std::lock_guard registry_lock(registry);
    std::lock_guard leaf_lock(leaf);
    CHECK(g_violations == 0);
    std::lock_guard object_lock(object);
    CHECK(g_violations == 1);
  }
  rex::platform::SetLockOrderHandler(previous);
}

REX_TEST_CASE("logging while a leaf lock is held is reported", "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  RankedMutex registry(lock_rank::kThreadRegistry);
  RankedMutex leaf(LockRank::kLeaf);
  {
    std::lock_guard registry_lock(registry);
    REXSYS_ERROR("logged under a lock below the leaf rank");
    CHECK(g_violations == 0);
    CHECK_FALSE(rex::platform::IsLeafLockHeld());
  }
  {
    std::lock_guard leaf_lock(leaf);
    CHECK(rex::platform::IsLeafLockHeld());
    REXSYS_ERROR("logged under a leaf lock");
    CHECK(g_violations == 1);
    REXSYS_CRITICAL("a critical line before the process stops is not reported");
    CHECK(g_violations == 1);
  }
  CHECK_FALSE(rex::platform::IsLeafLockHeld());
  REXSYS_ERROR("logged after the leaf lock is released");
  CHECK(g_violations == 1);
  rex::platform::SetLockOrderHandler(previous);
}

REX_TEST_CASE("an interrupt lock comes before every other rank", "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  {
    RankedMutex interrupt(lock_rank::kInterruptState);
    RankedMutex identity(lock_rank::kObjectIdentityMap);
    RankedMutex leaf(LockRank::kLeaf);
    {
      std::lock_guard interrupt_lock(interrupt);
      std::lock_guard identity_lock(identity);
      std::lock_guard leaf_lock(leaf);
    }
    CHECK(g_violations == 0);
    std::lock_guard identity_lock(identity);
    rex::platform::PushLockRank(lock_rank::kInterruptState);
    rex::platform::PopLockRank(lock_rank::kInterruptState);
    CHECK(g_violations == 1);
  }
  rex::platform::SetLockOrderHandler(previous);
}

REX_TEST_CASE("lock order is tracked per thread", "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  RankedMutex object(lock_rank::kObjectState);
  RankedMutex name(lock_rank::kObjectNameMap);
  std::lock_guard object_lock(object);
  std::thread other([&] { std::lock_guard name_lock(name); });
  other.join();
  rex::platform::SetLockOrderHandler(previous);
  CHECK(g_violations == 0);
}

REX_TEST_CASE("lock order compares the numbers of ranks a module defines", "[kernel][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
  {
    RankedMutex low(LockRank{10});
    RankedMutex high(LockRank{20});
    {
      std::lock_guard low_lock(low);
      std::lock_guard high_lock(high);
    }
    CHECK(g_violations == 0);
    std::lock_guard high_lock(high);
    std::lock_guard low_lock(low);
    CHECK(g_violations == 1);
  }
  rex::platform::SetLockOrderHandler(previous);
}

REX_TEST_CASE("ranked mutex cost", "[kernel][lock_order][benchmark]") {
  RankedMutex ranked(lock_rank::kObjectState);
  RankedSharedMutex shared(lock_rank::kObjectTable);
  std::mutex plain;
  BENCHMARK("baseline: an empty body") {
    return 0;
  };
  BENCHMARK("RankedMutex lock and unlock") {
    ranked.lock();
    ranked.unlock();
  };
  BENCHMARK("RankedSharedMutex lock_shared and unlock_shared") {
    shared.lock_shared();
    shared.unlock_shared();
  };
  BENCHMARK("std::mutex lock and unlock") {
    plain.lock();
    plain.unlock();
  };
}
