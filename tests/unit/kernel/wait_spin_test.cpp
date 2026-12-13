/**
 * @file        tests/unit/kernel/wait_spin_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/title_runtime.h>
#include <rex/platform/thread.h>
#include <rex/utility.h>

#include "kernel_fixture.h"
#include "kernel/thread_wait.h"
#include "kernel/title_state.h"
#include "thread_wait_state.h"

using rex::i32;
using rex::u32;
using rex::test::Caller;
using rex::test::Join;
using rex::test::KernelFixture;

namespace {

constexpr u32 kSignalState = 4;
constexpr u32 kLockCount = 16;
constexpr u32 kRecursionCount = 20;
constexpr u32 kOwningThread = 24;
constexpr std::chrono::nanoseconds kLongSpin = std::chrono::milliseconds(200);
constexpr int kContentionRounds = 2000;
/** The time the contention tests may spend on rounds, well under the fixture timeout. */
constexpr std::chrono::seconds kContentionBudget{8};
/** The rounds a contention test must finish within its budget. */
constexpr int kMinimumContentionRounds = 100;
constexpr int kLeaveDelaySteps = 64;
constexpr std::chrono::microseconds kHoldForOther{50};

u32 KThread(Caller& c) {
  return c.Load32(c.GetContext().r13.u32 + 0x100);
}

/** Sets the spin bound of guest waits for a scope and restores it after. */
class SpinBoundScope {
 public:
  explicit SpinBoundScope(std::chrono::nanoseconds bound)
      : saved_(rex::kernel::GetWaitSpinBound()) {
    rex::kernel::SetWaitSpinBoundForTest(bound);
  }
  ~SpinBoundScope() { rex::kernel::SetWaitSpinBoundForTest(saved_); }

  SpinBoundScope(const SpinBoundScope&) = delete;
  SpinBoundScope& operator=(const SpinBoundScope&) = delete;

 private:
  std::chrono::nanoseconds saved_;
};

/** Waits until the predicate holds or 5 seconds pass, and returns the predicate. */
template <typename Predicate>
bool WaitUntil(Predicate predicate) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!predicate() && std::chrono::steady_clock::now() < until) {
    std::this_thread::yield();
  }
  return predicate();
}

struct Fields {
  i32 lock_count;
  i32 recursion_count;
  u32 owning_thread;
};

Fields ReadFields(Caller& c, u32 section) {
  return {static_cast<i32>(c.LoadAcquire32(section + kLockCount)),
          static_cast<i32>(c.Load32(section + kRecursionCount)), c.Load32(section + kOwningThread)};
}

/** Returns 1 when the host event behind the section is signaled, and 0 otherwise. */
u32 HostEventState(Caller& c, u32 section) {
  auto event = c.GetRuntime().GetObjectTable().Resolve<rex::kernel::EventObject>(section);
  if (!event) {
    return 0;
  }
  u32 state = 0;
  event->Query(nullptr, &state);
  return state;
}

}  // namespace

REX_TEST_CASE("A contended critical section reaches every waiter under a nonstop owner",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr int kWaiters = 3;
    constexpr int kAcquisitions = 200;
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    auto stop = std::make_shared<std::atomic<bool>>(false);
    auto inside = std::make_shared<std::atomic<u32>>(0);
    auto overlaps = std::make_shared<std::atomic<u32>>(0);
    auto foreign_owner = std::make_shared<std::atomic<u32>>(0);
    auto owner_rounds = std::make_shared<std::atomic<u32>>(0);
    auto owner_entered = std::make_shared<std::atomic<bool>>(false);
    auto counts = std::make_shared<std::array<std::atomic<u32>, kWaiters>>();
    const auto hold = [section, inside, overlaps, foreign_owner](
                          Caller& t, std::atomic<bool>* entered = nullptr) {
      t.Kernel("RtlEnterCriticalSection", {section});
      if (entered) {
        entered->store(true);
      }
      if (inside->fetch_add(1) != 0) {
        overlaps->fetch_add(1);
      }
      if (t.Load32(section + kOwningThread) != KThread(t)) {
        foreign_owner->fetch_add(1);
      }
      inside->fetch_sub(1);
      t.Kernel("RtlLeaveCriticalSection", {section});
    };
    const u32 owner = c.Spawn([stop, owner_rounds, owner_entered, hold](Caller& t) {
      while (!stop->load()) {
        hold(t, owner_entered.get());
        owner_rounds->fetch_add(1);
      }
    });
    REQUIRE(WaitUntil([&] { return owner_entered->load(); }));
    std::vector<u32> waiters;
    waiters.reserve(kWaiters);
    for (int i = 0; i < kWaiters; ++i) {
      waiters.push_back(c.Spawn([i, counts, hold](Caller& t) {
        for (int n = 0; n < kAcquisitions; ++n) {
          hold(t);
          (*counts)[i].fetch_add(1);
        }
      }));
    }
    for (const u32 waiter : waiters) {
      Join(c, waiter);
    }
    stop->store(true);
    Join(c, owner);
    for (int i = 0; i < kWaiters; ++i) {
      CAPTURE(i);
      CHECK((*counts)[i].load() == kAcquisitions);
    }
    CHECK(owner_rounds->load() > 0);
    CHECK(overlaps->load() == 0);
    CHECK(foreign_owner->load() == 0);
    const Fields after = ReadFields(c, section);
    CHECK(after.lock_count == -1);
    CHECK(after.recursion_count == 0);
    CHECK(after.owning_thread == 0);
  });
}

REX_TEST_CASE("Critical section fields follow the console sequence for 1, 2 and 4 threads",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const std::chrono::nanoseconds measured = rex::kernel::GetWaitSpinBound();
    for (const std::chrono::nanoseconds bound : {measured, kLongSpin}) {
      SpinBoundScope scope(bound);
      for (const int threads : {1, 2, 4}) {
        CAPTURE(bound.count(), threads);
        const u32 section = c.Alloc(28);
        c.Kernel("RtlInitializeCriticalSection", {section});
        const u32 header = c.Load32(section);
        const u32 header_state = c.Load32(section + 4);
        const u32 self = KThread(c);

        c.Kernel("RtlEnterCriticalSection", {section});
        Fields step = ReadFields(c, section);
        CHECK(step.lock_count == 0);
        CHECK(step.recursion_count == 1);
        CHECK(step.owning_thread == self);
        c.Kernel("RtlEnterCriticalSection", {section});
        step = ReadFields(c, section);
        CHECK(step.lock_count == 1);
        CHECK(step.recursion_count == 2);
        c.Kernel("RtlLeaveCriticalSection", {section});
        step = ReadFields(c, section);
        CHECK(step.lock_count == 0);
        CHECK(step.recursion_count == 1);
        CHECK(step.owning_thread == self);

        const int waiters = threads - 1;
        auto seen = std::make_shared<std::vector<Fields>>();
        auto owners = std::make_shared<std::vector<u32>>();
        std::vector<u32> handles;
        handles.reserve(static_cast<size_t>(waiters));
        for (int i = 0; i < waiters; ++i) {
          handles.push_back(c.Spawn([section, seen, owners](Caller& t) {
            t.Kernel("RtlEnterCriticalSection", {section});
            seen->push_back(ReadFields(t, section));
            owners->push_back(KThread(t));
            t.Kernel("RtlLeaveCriticalSection", {section});
          }));
        }
        CHECK(WaitUntil([&] { return ReadFields(c, section).lock_count == waiters; }));
        step = ReadFields(c, section);
        CHECK(step.recursion_count == 1);
        CHECK(step.owning_thread == self);
        c.Kernel("RtlLeaveCriticalSection", {section});
        for (const u32 handle : handles) {
          Join(c, handle);
        }
        CHECKED_ELSE(seen->size() == static_cast<size_t>(waiters)) {
          FAIL_CHECK("the check above failed");
          return;
        }
        for (int k = 0; k < waiters; ++k) {
          CAPTURE(k);
          CHECK((*seen)[k].lock_count == waiters - 1 - k);
          CHECK((*seen)[k].recursion_count == 1);
          CHECK((*seen)[k].owning_thread == (*owners)[k]);
        }
        step = ReadFields(c, section);
        CHECK(step.lock_count == -1);
        CHECK(step.recursion_count == 0);
        CHECK(step.owning_thread == 0);
        CHECK(c.Load32(section) == header);
        CHECK(c.Load32(section + 4) == header_state);
      }
    }
  });
}

REX_TEST_CASE("A waiter asleep on a critical section is stopped by a thread stop",
              "[kernel][waits][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    SpinBoundScope scope(std::chrono::nanoseconds(0));
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    auto entered = std::make_shared<std::atomic<bool>>(false);
    const u32 waiter = c.Spawn([section, entered](Caller& t) {
      t.Kernel("RtlEnterCriticalSection", {section});
      entered->store(true);
    });
    CHECK(WaitUntil([&] { return ReadFields(c, section).lock_count == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
      auto pin = c.GetRuntime().GetThreadRegistry().FindByHandle(waiter);
      CHECKED_ELSE(pin) {
        FAIL_CHECK("the check above failed");
        return;
      }
      pin->RequestStop(9);
    }
    Join(c, waiter);
    CHECK_FALSE(entered->load());
    const Fields after = ReadFields(c, section);
    CHECK(after.recursion_count == 1);
    CHECK(after.owning_thread == KThread(c));
  });
}

REX_TEST_CASE("A permit published while a waiter goes to sleep is taken", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    SpinBoundScope scope(std::chrono::nanoseconds(0));
    constexpr int kThreads = 4;
    constexpr int kRounds = 5000;
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    auto start = std::make_shared<std::latch>(kThreads);
    auto guarded = std::make_shared<u32>(0);
    std::vector<u32> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
      threads.push_back(c.Spawn([section, start, guarded](Caller& t) {
        start->arrive_and_wait();
        for (int n = 0; n < kRounds; ++n) {
          t.Kernel("RtlEnterCriticalSection", {section});
          ++*guarded;
          t.Kernel("RtlLeaveCriticalSection", {section});
        }
      }));
    }
    for (const u32 thread : threads) {
      Join(c, thread);
    }
    CHECK(*guarded == static_cast<u32>(kThreads) * kRounds);
    const Fields after = ReadFields(c, section);
    CHECK(after.lock_count == -1);
    CHECK(after.recursion_count == 0);
    CHECK(after.owning_thread == 0);
  });
}

REX_TEST_CASE("A critical section first contended while its owner leaves has one owner at a time",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    SpinBoundScope scope(std::chrono::nanoseconds(0));
    struct Shared {
      std::atomic<u32> section{0};
      std::atomic<int> round{-1};
      std::atomic<int> finished{0};
      std::atomic<int> inside{0};
      std::atomic<int> overlaps{0};
      std::atomic<bool> stop{false};
    };
    auto shared = std::make_shared<Shared>();
    rex::ScopeGuard release_helpers([shared] { shared->stop.store(true); });
    const auto enter = Caller::Resolve("RtlEnterCriticalSection");
    const auto leave = Caller::Resolve("RtlLeaveCriticalSection");
    const auto hold = [shared, enter, leave](Caller& t, u32 section, bool wait_for_other) {
      enter(t, {section});
      if (shared->inside.fetch_add(1) != 0) {
        shared->overlaps.fetch_add(1);
      }
      if (wait_for_other) {
        const auto until = std::chrono::steady_clock::now() + kHoldForOther;
        while (shared->inside.load() < 2 &&
               (static_cast<i32>(t.LoadAcquire32(section + kLockCount)) < 1 ||
                std::chrono::steady_clock::now() < until)) {
          if (shared->stop.load()) {
            break;
          }
        }
      }
      shared->inside.fetch_sub(1);
      leave(t, {section});
    };
    const auto helper = [shared, hold](bool first) {
      return [shared, hold, first](Caller& t) {
        for (int seen = 0; seen < kContentionRounds; ++seen) {
          while (shared->round.load() < seen) {
            if (shared->stop.load()) {
              return;
            }
            std::this_thread::yield();
          }
          const u32 section = shared->section.load();
          if (!first) {
            while (shared->inside.load() == 0 && !shared->stop.load()) {
              std::this_thread::yield();
            }
          }
          hold(t, section, first);
          shared->finished.fetch_add(1);
        }
      };
    };
    const u32 first = c.Spawn(helper(true));
    const u32 second = c.Spawn(helper(false));
    const auto budget_end = std::chrono::steady_clock::now() + kContentionBudget;
    int completed = 0;
    for (int round = 0; round < kContentionRounds && std::chrono::steady_clock::now() < budget_end;
         ++round) {
      const u32 section = c.Alloc(28);
      c.Kernel("RtlInitializeCriticalSection", {section});
      enter(c, {section});
      shared->section.store(section);
      shared->round.store(round);
      const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      bool queued = false;
      while (!(queued = static_cast<i32>(c.LoadAcquire32(section + kLockCount)) == 1) &&
             std::chrono::steady_clock::now() < until) {}
      for (int spin = 0; spin < (round % kLeaveDelaySteps) * 64; ++spin) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
      }
      leave(c, {section});
      const bool finished = WaitUntil([&] { return shared->finished.load() == 2 * (round + 1); });
      CHECKED_ELSE((queued && finished)) {
        CAPTURE(round, queued, finished);
        FAIL_CHECK("a round did not finish");
        break;
      }
      ++completed;
    }
    CHECK(completed >= kMinimumContentionRounds);
    shared->stop.store(true);
    Join(c, first);
    Join(c, second);
    CHECK(shared->overlaps.load() == 0);
  });
}

REX_TEST_CASE("A reinitialized critical section drops a release its stopped waiter never took",
              "[kernel][waits][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    SpinBoundScope scope(std::chrono::nanoseconds(0));
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    auto stopped_id = std::make_shared<std::atomic<u32>>(0);
    const u32 stopped = c.Spawn([section, stopped_id](Caller& t) {
      stopped_id->store(rex::platform::GetCallerSystemThreadID());
      t.Kernel("RtlEnterCriticalSection", {section});
    });
    REQUIRE(WaitUntil([&] {
      const u32 id = stopped_id->load();
      return ReadFields(c, section).lock_count == 1 && id != 0 &&
             rex::test::IsThreadWaitingOnObject(id);
    }));
    {
      auto pin = c.GetRuntime().GetThreadRegistry().FindByHandle(stopped);
      REQUIRE(pin);
      pin->RequestStop(9);
    }
    Join(c, stopped);
    c.Kernel("RtlLeaveCriticalSection", {section});

    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    auto next_id = std::make_shared<std::atomic<u32>>(0);
    auto entered = std::make_shared<std::atomic<bool>>(false);
    const u32 next = c.Spawn([section, next_id, entered](Caller& t) {
      next_id->store(rex::platform::GetCallerSystemThreadID());
      t.Kernel("RtlEnterCriticalSection", {section});
      entered->store(true);
      t.Kernel("RtlLeaveCriticalSection", {section});
    });
    CHECK(WaitUntil([&] {
      const u32 id = next_id->load();
      return entered->load() || (ReadFields(c, section).lock_count == 1 && id != 0 &&
                                 rex::test::IsThreadWaitingOnObject(id));
    }));
    CHECK_FALSE(entered->load());
    c.Kernel("RtlLeaveCriticalSection", {section});
    Join(c, next);
    CHECK(entered->load());
    const Fields after = ReadFields(c, section);
    CHECK(after.lock_count == -1);
    CHECK(after.owning_thread == 0);
  });
}

REX_TEST_CASE("A contended leave with no waiter asleep leaves the host event unsignaled",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    c.Store32(section + kLockCount, 1);
    c.Kernel("RtlLeaveCriticalSection", {section});
    CHECK(static_cast<i32>(c.Load32(section + kLockCount)) == 0);
    CHECK(c.Load32(section + kSignalState) == 1);
    CHECK(HostEventState(c, section) == 0);
  });
}

REX_TEST_CASE("A waiter that goes to sleep while the owner leaves takes the section",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    SpinBoundScope scope(std::chrono::nanoseconds(0));
    struct Shared {
      std::atomic<u32> section{0};
      std::atomic<int> round{-1};
      std::atomic<int> finished{0};
      std::atomic<bool> stop{false};
    };
    auto shared = std::make_shared<Shared>();
    rex::ScopeGuard release_helpers([shared] { shared->stop.store(true); });
    const auto enter = Caller::Resolve("RtlEnterCriticalSection");
    const auto leave = Caller::Resolve("RtlLeaveCriticalSection");
    const u32 waiter = c.Spawn([shared, enter, leave](Caller& t) {
      for (int seen = 0; seen < kContentionRounds; ++seen) {
        while (shared->round.load() < seen) {
          if (shared->stop.load()) {
            return;
          }
          std::this_thread::yield();
        }
        const u32 section = shared->section.load();
        enter(t, {section});
        leave(t, {section});
        shared->finished.fetch_add(1);
      }
    });
    const auto budget_end = std::chrono::steady_clock::now() + kContentionBudget;
    int completed = 0;
    for (int round = 0; round < kContentionRounds && std::chrono::steady_clock::now() < budget_end;
         ++round) {
      const u32 section = c.Alloc(28);
      c.Kernel("RtlInitializeCriticalSection", {section});
      enter(c, {section});
      shared->section.store(section);
      shared->round.store(round);
      const bool queued =
          WaitUntil([&] { return static_cast<i32>(c.LoadAcquire32(section + kLockCount)) == 1; });
      for (int spin = 0; spin < (round % kLeaveDelaySteps) * 64; ++spin) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
      }
      leave(c, {section});
      const bool finished = WaitUntil([&] { return shared->finished.load() == round + 1; });
      CHECKED_ELSE((queued && finished)) {
        CAPTURE(round, queued, finished);
        FAIL_CHECK("a round did not finish");
        break;
      }
      const Fields after = ReadFields(c, section);
      const u32 permit = c.Load32(section + kSignalState);
      const u32 signaled = HostEventState(c, section);
      CHECKED_ELSE((after.lock_count == -1 && permit == 0 && signaled == 0)) {
        CAPTURE(round, after.lock_count, permit, signaled);
        FAIL_CHECK("a round left a release behind");
        break;
      }
      ++completed;
    }
    CHECK(completed >= kMinimumContentionRounds);
    shared->stop.store(true);
    Join(c, waiter);
  });
}

REX_TEST_CASE("A waiter asleep on a critical section takes it before a spinner and its owner",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr int kSleeper = 0;
    constexpr int kSpinner = 1;
    constexpr int kOwner = 2;
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    auto order = std::make_shared<std::vector<int>>();
    const auto take = [section, order](Caller& t, int who) {
      t.Kernel("RtlEnterCriticalSection", {section});
      order->push_back(who);
      t.Kernel("RtlLeaveCriticalSection", {section});
    };
    auto sleeper_id = std::make_shared<std::atomic<u32>>(0);
    u32 sleeper = 0;
    {
      SpinBoundScope scope(std::chrono::nanoseconds(0));
      sleeper = c.Spawn([take, sleeper_id](Caller& t) {
        sleeper_id->store(rex::platform::GetCallerSystemThreadID());
        take(t, kSleeper);
      });
      REQUIRE(WaitUntil([&] {
        const u32 id = sleeper_id->load();
        return ReadFields(c, section).lock_count == 1 && id != 0 &&
               rex::test::IsThreadWaitingOnObject(id);
      }));
    }
    SpinBoundScope scope(kLongSpin);
    const u32 spinner = c.Spawn([take](Caller& t) { take(t, kSpinner); });
    REQUIRE(WaitUntil([&] { return ReadFields(c, section).lock_count == 2; }));
    c.Kernel("RtlLeaveCriticalSection", {section});
    take(c, kOwner);
    Join(c, sleeper);
    Join(c, spinner);
    REQUIRE(order->size() == 3);
    CHECK(order->front() == kSleeper);
    const Fields after = ReadFields(c, section);
    CHECK(after.lock_count == -1);
    CHECK(after.owning_thread == 0);
    CHECK(c.Load32(section + kSignalState) == 0);
  });
}
