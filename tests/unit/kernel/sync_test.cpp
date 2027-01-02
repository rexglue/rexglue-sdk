/**
 * @file        tests/unit/kernel/sync_test.cpp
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
#include <functional>
#include <future>
#include <memory>
#include <thread>

#include <rex/platform.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/types/thread.h>
#include <rex/kernel/xboxkrnl.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform/sync.h>
#include <rex/platform/thread.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/timer_object.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"
#include "kernel/kernel_fixture.h"
#include "elapsed.h"
#include "thread_wait_state.h"

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::SystemTime;

namespace {
constexpr u32 kInvalidHandle = rex::kernel::X_STATUS_INVALID_HANDLE;
constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
u32 Poll(Caller& c) {
  return c.AllocQuad(0);
}

/** Waits until the predicate holds or 5 seconds pass, and returns the predicate. */
template <typename Predicate>
bool WaitUntil(Predicate predicate) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= until) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

/** True when the thread published its id and sleeps in a wait on a sync object. */
bool Asleep(const std::atomic<u32>& system_thread_id) {
  const u32 id = system_thread_id.load();
  return id != 0 && rex::test::IsThreadWaitingOnObject(id);
}
}  // namespace

REX_TEST_CASE("semaphores: create release wait and limit", "[kernel][semaphores]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 previous = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateSemaphore", {handle_ptr, 0, 1, 2}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, previous}) == 0);
    CHECK(c.Load32(previous) == 1);
    c.Store32(previous, 0xCDCDCDCD);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, previous}) ==
          rex::kernel::X_STATUS_SEMAPHORE_LIMIT_EXCEEDED);
    CHECK(c.Load32(previous) == 0xCDCDCDCD);
    CHECK(c.Kernel("NtReleaseSemaphore", {0xF8001230, 1, previous}) == kInvalidHandle);
    CHECK(c.Kernel("NtReleaseSemaphore", {0xF8001230, 0, previous}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 0xFFFFFFFF, previous}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(previous) == 0xCDCDCDCD);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("semaphores: guest KSEMAPHORE", "[kernel][semaphores][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 sem = c.Alloc(0x14);
    c.Kernel("KeInitializeSemaphore", {sem, 1, 3});
    CHECK(c.Kernel("KeWaitForSingleObject", {sem, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {sem, 0, 0, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("KeReleaseSemaphore", {sem, 0, 2, 0}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {sem, 0, 0, 0, Poll(c)}) == 0);
  });
}

REX_TEST_CASE("read/write locks: an exclusive release wakes a waiting writer",
              "[kernel][read_write_locks]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    // X_ERWLOCK: lock_count at 0, writers_waiting_count at 4.
    const u32 lock = c.Alloc(0x38);
    c.Kernel("ExInitializeReadWriteLock", {lock});
    c.Kernel("ExAcquireReadWriteLockExclusive", {lock});
    auto acquired = std::make_shared<std::atomic<bool>>(false);
    const u32 writer = c.Spawn([lock, acquired](Caller& o) {
      o.Kernel("ExAcquireReadWriteLockExclusive", {lock});
      acquired->store(true);
      o.Kernel("ExReleaseReadWriteLock", {lock});
    });
    const u32 one_ms = c.AllocQuad(-10000);
    for (int i = 0; i < 5000 && c.Load32(lock + 4) == 0; ++i) {
      c.Kernel("KeDelayExecutionThread", {1, 0, one_ms});
    }
    REQUIRE(c.Load32(lock + 4) == 1);
    CHECK_FALSE(acquired->load());
    c.Kernel("ExReleaseReadWriteLock", {lock});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {writer, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(acquired->load());
    CHECK(c.Load32(lock) == 0xFFFFFFFF);
    c.Kernel("NtClose", {writer});
  });
}

REX_TEST_CASE("mutants: recursive ownership and release", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateMutant", {handle_ptr, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    // PreviousCount receives the signal state before the release, 1 minus the holds.
    const u32 previous_ptr = c.Alloc(4);
    c.Store32(previous_ptr, 0xDEADBEEFu);
    CHECK(c.Kernel("NtReleaseMutant", {handle, previous_ptr}) == 0);
    CHECK(c.Load32(previous_ptr) == static_cast<u32>(-1));
    CHECK(c.Kernel("NtReleaseMutant", {handle, previous_ptr}) == 0);
    CHECK(c.Load32(previous_ptr) == 0u);
    c.Store32(previous_ptr, 0xDEADBEEFu);
    CHECK(c.Kernel("NtReleaseMutant", {handle, previous_ptr}) ==
          rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    CHECK(c.Load32(previous_ptr) == 0xDEADBEEFu);
    CHECK(c.Kernel("NtReleaseMutant", {0xF8001230, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("mutants: another thread cannot take an owned mutant", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateMutant", {handle_ptr, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    auto other_result = std::make_shared<std::promise<u32>>();
    auto other_done = other_result->get_future();
    const u32 other = c.Spawn([handle, other_result](Caller& o) {
      other_result->set_value(
          o.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, o.AllocQuad(-10000)}));
    });
    CHECK(other_done.get() == kTimeout);
    CHECK(c.Kernel("NtReleaseMutant", {handle, 0}) == 0);
    c.Kernel("NtClose", {other});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("timers: create set wait cancel", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), 0, 1, 0, 0, 0, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-5000000)}) == 0);
    // CurrentState is a BOOLEAN, and the bytes after it are untouched.
    const u32 state_ptr = c.Alloc(4);
    c.Store32(state_ptr, 0xAABBCCDDu);
    CHECK(c.Kernel("NtCancelTimer", {handle, state_ptr}) == 0);
    CHECK(c.Load32(state_ptr) == 0x01BBCCDDu);
    CHECK(c.Kernel("NtCancelTimer", {handle, 0}) == 0);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), 0, 1, 0, 1, 0, 0}) ==
          rex::kernel::X_STATUS_TIMER_RESUME_IGNORED);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-5000000)}) == 0);
    CHECK(c.Kernel("NtSetTimerEx", {0xF8001230, c.AllocQuad(-100000), 0, 1, 0, 0, 0, 0}) ==
          kInvalidHandle);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    // A notification timer is type 0, a synchronization timer type 1.
    for (const u32 type : {0u, 1u}) {
      REQUIRE(c.Kernel("NtCreateTimer", {handle_ptr, 0, type}) == 0);
      const u32 timer = c.Load32(handle_ptr);
      const auto object = c.GetRuntime().GetObjectTable().Get<rex::kernel::TimerObject>(timer);
      REQUIRE(object);
      const auto cancel = [&c, timer, state_ptr] {
        CHECK(c.Kernel("NtCancelTimer", {timer, state_ptr}) == 0);
        return c.Load8(state_ptr);
      };
      const auto set = [&c, timer](rex::i64 due, u32 period_ms) {
        return c.Kernel("NtSetTimerEx", {timer, c.AllocQuad(due), 0, 1, 0, 0, period_ms, 0});
      };
      const auto poll = [&c, timer] {
        return c.Kernel("NtWaitForSingleObjectEx", {timer, 1, 0, Poll(c)});
      };

      CHECK(cancel() == 0);
      CHECK(set(-100000000, 0) == 0);
      CHECK(cancel() == 0);
      CHECK(poll() == kTimeout);
      CHECK(set(-10000, 0) == 0);
      // A wait on the object would take the signal of a synchronization timer.
      REQUIRE(WaitUntil([&] { return object->expiry.expired(); }));
      CHECK(cancel() == 1);
      CHECK(cancel() == 1);
      CHECK(poll() == 0);
      CHECK(cancel() == (type == 0 ? 1 : 0));
      for (const rex::i64 due : {0, 1}) {
        for (const u32 period_ms : {0u, 60000u}) {
          CHECK(set(due, period_ms) == 0);
          CHECK(cancel() == 1);
          CHECK(poll() == 0);
        }
      }
      for (const u32 previous_state : {type == 0 ? 1u : 0u, 1u}) {
        c.Store32(state_ptr, 0xAABBCCDDu);
        CHECK(c.Kernel("NtSetTimerEx", {timer, c.AllocQuad(0), 0, 1, 0, 0, 0, state_ptr}) == 0);
        CHECK(c.Load32(state_ptr) == (previous_state << 24 | 0x00BBCCDDu));
      }
      if (type == 0) {
        CHECK(set(-10000, 1000) == 0);
        CHECK(c.Kernel("NtWaitForSingleObjectEx", {timer, 1, 0, c.AllocQuad(-50000000)}) == 0);
        CHECK(cancel() == 1);
      }
      CHECK(c.Kernel("NtClose", {timer}) == 0);
    }
  });
}

REX_TEST_CASE("timers: a timer is canceled when the thread that set it ends", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    const auto set = [handle](Caller& t, rex::i64 due, u32 period_ms) {
      return t.Kernel("NtSetTimerEx", {handle, t.AllocQuad(due), 0, 1, 0, 0, period_ms, 0});
    };
    for (const u32 period_ms : {0u, 100u}) {
      rex::test::Join(
          c, c.Spawn([set, period_ms](Caller& t) { CHECK(set(t, -5000000, period_ms) == 0); }));
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-10000000)}) ==
            kTimeout);
    }

    auto armed = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    const u32 thread = c.Spawn([set, armed, release](Caller& t) {
      CHECK(set(t, -100000000, 0) == 0);
      armed->store(true);
      CHECK(WaitUntil([&] { return release->load(); }));
    });
    CHECK(WaitUntil([&] { return armed->load(); }));
    CHECK(set(c, -5000000, 0) == 0);
    release->store(true);
    rex::test::Join(c, thread);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("timers: completion routine runs as an APC on the setting thread",
              "[kernel][timers][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    static std::atomic<u32> g_routine_calls;
    g_routine_calls = 0;
    auto* dispatcher = StateOf(c.GetRuntime()).GetFunctionDispatcher();
    const u32 routine = dispatcher->AllocateThunk(
        +[](PPCContext& ctx, u8*) {
          ++g_routine_calls;
          ctx.r3.u64 = 0;
        },
        0);
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), routine, 1, 0, 0, 0, 0}) ==
                 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 event_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {c.Load32(event_ptr), 1, 1, c.AllocQuad(-5000000)}) ==
          rex::kernel::X_STATUS_USER_APC);
    CHECK(g_routine_calls == 1);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(0), routine, 1, 0, 0, 0, 0}) == 0);
    CHECK(c.Kernel("KeDelayExecutionThread", {1, 1, Poll(c)}) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_routine_calls == 2);
    c.Kernel("NtClose", {handle});
    c.Kernel("NtClose", {c.Load32(event_ptr)});
  });
}

namespace {

std::atomic<u32> g_routine_args;

void CollectRoutineArg(PPCContext& ctx, u8*) {
  g_routine_args |= ctx.r3.u32;
  ctx.r3.u64 = 0;
}

/**
 * Expires a timer set with argument 1 on the calling thread, cancels it or sets it again, and
 * checks that only the routine of a later NtSetTimerEx, with argument 2, runs.
 *
 * @param set_again True to set the same timer again, false to cancel it.
 * @param hold_dispatcher True to cancel or set again before the dispatch thread queues the APC.
 */
void ReplaceExpiredTimer(Caller& c, bool set_again, bool hold_dispatcher) {
  g_routine_args = 0;
  const u32 routine =
      StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&CollectRoutineArg, 0);
  const u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0);
  const u32 timer = c.Load32(handle_ptr);
  REQUIRE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0);
  const u32 other = c.Load32(handle_ptr);
  const auto set = [&c, routine](u32 handle, u32 arg) {
    return c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-10000), routine, 1, arg, 0, 0, 0});
  };

  auto release = std::make_shared<std::atomic<bool>>(false);
  if (hold_dispatcher) {
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .CompleteDeferred(
            c.Alloc(sizeof(rex::kernel::XOVERLAPPED)), [] {}, rex::kernel::OverlappedResult{},
            [release] { WaitUntil([&] { return release->load(); }); });
  }

  REQUIRE(set(timer, 1) == 0);
  if (hold_dispatcher) {
    REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {timer, 1, 0, c.AllocQuad(-50000000)}) == 0);
  } else {
    REQUIRE(
        WaitUntil([] { return rex::kernel::KernelThread::GetCallingThread()->HasPendingAPCs(); }));
  }
  if (set_again) {
    CHECK(set(timer, 2) == 0);
  } else {
    CHECK(c.Kernel("NtCancelTimer", {timer, 0}) == 0);
    CHECK(set(other, 2) == 0);
  }
  release->store(true);

  // The dispatch thread queues in expiry order, so the later APC follows any APC of argument 1.
  CHECK(WaitUntil([] { return rex::kernel::KernelThread::GetCallingThread()->HasPendingAPCs(); }));
  c.Kernel("KeDelayExecutionThread", {1, 1, Poll(c)});
  CHECK(g_routine_args == 2);
  CHECK(c.Kernel("NtClose", {timer}) == 0);
  CHECK(c.Kernel("NtClose", {other}) == 0);
}

}  // namespace

REX_TEST_CASE("timers: NtCancelTimer cancels the completion routine of an expired timer",
              "[kernel][timers][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    ReplaceExpiredTimer(c, false, false);
    ReplaceExpiredTimer(c, false, true);
  });
}

REX_TEST_CASE("timers: NtSetTimerEx cancels the completion routine of an expired timer",
              "[kernel][timers][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    ReplaceExpiredTimer(c, true, false);
    ReplaceExpiredTimer(c, true, true);
  });
}

namespace {

u32 WaitObject(Caller& c, u32 object, i64 timeout) {
  return c.Kernel("KeWaitForSingleObject", {object, 0, 0, 0, c.AllocQuad(timeout)});
}

u32 WaitAll(Caller& c, std::initializer_list<u32> objects, i64 timeout) {
  const u32 array = c.Alloc(static_cast<u32>(objects.size() * 4));
  u32 offset = 0;
  for (const u32 object : objects) {
    c.Store32(array + offset, object);
    offset += 4;
  }
  return c.Kernel("KeWaitForMultipleObjects",
                  {static_cast<u32>(objects.size()), array, 0, 0, 1, 0, c.AllocQuad(timeout), 0});
}

}  // namespace

REX_TEST_CASE("events: KeWaitForMultipleObjects takes at most 64 objects", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kEventSize = 0x10;
    constexpr u32 kMostObjects = 64;
    const u32 events = c.Alloc((kMostObjects + 1) * kEventSize);
    const u32 array = c.Alloc((kMostObjects + 1) * 4);
    for (u32 i = 0; i <= kMostObjects; ++i) {
      c.Kernel("KeInitializeEvent", {events + i * kEventSize, 0, 0});
      c.Store32(array + i * 4, events + i * kEventSize);
    }
    c.Kernel("KeSetEvent", {events + (kMostObjects - 1) * kEventSize, 0, 0});
    const auto wait_any = [&c, array](u32 count) {
      return c.Kernel("KeWaitForMultipleObjects", {count, array, 1, 0, 1, 0, Poll(c), 0});
    };

    CHECK(wait_any(kMostObjects) == kMostObjects - 1);
    CHECK(wait_any(kMostObjects + 1) == rex::kernel::X_STATUS_INVALID_PARAMETER);
  });
}

REX_TEST_CASE("mutants: a Ke mutant initialized with an owner is owned by the caller",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    CHECK(c.Load32(mutant + 4) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    CHECK(c.Load32(mutant + 4) == 1);
  });
}

REX_TEST_CASE("mutants: a Ke mutant counts recursive acquisitions", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0xFFFFFFFF);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE("mutants: a Ke mutant release by a thread that does not own it fails",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    const u32 thread = c.Spawn([mutant](Caller& o) {
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) ==
            rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE("mutants: a wait all takes the Ke mutant only when every object is signaled",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 thread = c.Spawn([mutant, event](Caller& o) {
      CHECK(WaitAll(o, {mutant, event}, -500000) == kTimeout);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) ==
            rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
      o.Kernel("KeSetEvent", {event, 0, 0});
      CHECK(WaitAll(o, {mutant, event}, -10000000) == 0);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE("events: KeInitializeEvent on an initialized event reuses its object",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 1});
    auto& table = c.GetRuntime().GetObjectTable();
    const auto registered = table.GetByAddress(event);
    REQUIRE(registered);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const auto again = table.GetByAddress(event);
    REQUIRE(again);
    CHECK(&again.GetKernelObject() == &registered.GetKernelObject());
    CHECK(c.Load32(event + 8) == event + 8);
    CHECK(c.Load32(event + 0xC) == event + 8);
    CHECK(WaitObject(c, event, 0) == kTimeout);
  });
}

namespace {

std::atomic<int> g_timer_dpc_runs{0};
std::atomic<u64> g_timer_dpc_time{0};

void TimerDPC(PPCContext& ctx, u8*) {
  g_timer_dpc_time = (static_cast<u64>(ctx.r6.u32) << 32) | ctx.r5.u32;
  ++g_timer_dpc_runs;
  ctx.r3.u64 = 0;
}

u32 KeTimer(Caller& c, u32 type) {
  const u32 timer = c.Alloc(0x28);
  c.Kernel("KeInitializeTimerEx", {timer, type, 0});
  return timer;
}

u32 WaitTimer(Caller& c, u32 timer, i64 timeout) {
  return c.Kernel("KeWaitForSingleObject", {timer, 0, 0, 0, c.AllocQuad(timeout)});
}

}  // namespace

REX_TEST_CASE("timers: a notification Ke timer stays signaled", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    CHECK(c.Load8(timer) == 8);
    CHECK(WaitTimer(c, timer, 0) == kTimeout);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000), 0, 0}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
    CHECK(WaitTimer(c, timer, 0) == 0);
    CHECK(c.Load8(timer + 3) == 0);
  });
}

REX_TEST_CASE("timers: a synchronization Ke timer resets on a satisfied wait", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 1);
    CHECK(c.Load8(timer) == 9);
    CHECK(c.Kernel("KeSetTimer", {timer, static_cast<u64>(-100000), 0}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
    CHECK(WaitTimer(c, timer, 0) == kTimeout);
  });
}

REX_TEST_CASE("timers: KeSetTimerEx replaces a set timer and KeCancelTimer reports it",
              "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000000), 0, 0}) == 0);
    const u32 dpc = c.Alloc(0x20);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-200000000), 40, dpc}) == 1);
    CHECK(c.Load32(timer + 0x14) == static_cast<u32>(static_cast<u64>(-200000000)));
    CHECK(c.Load32(timer + 0x20) == dpc);
    CHECK(c.Load32(timer + 0x24) == 40);
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 1);
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 0);
    CHECK(WaitTimer(c, timer, -500000) == kTimeout);
  });
}

REX_TEST_CASE("timers: a Ke timer queues its DPC with the expiry time", "[kernel][timers][dpc]") {
  g_timer_dpc_runs = 0;
  g_timer_dpc_time = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&TimerDPC, 0);
    const u32 dpc = c.Alloc(0x20);
    c.Kernel("KeInitializeDpc", {dpc, routine, 0});
    const u32 timer = KeTimer(c, 0);
    const u64 before = SystemTime(c);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000), 0, dpc}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (g_timer_dpc_runs == 0 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(g_timer_dpc_runs == 1);
    CHECK(g_timer_dpc_time >= before);
    CHECK(g_timer_dpc_time <= SystemTime(c));
  });
}

REX_TEST_CASE("timers: a periodic Ke timer rearms until canceled", "[kernel][timers][dpc]") {
  g_timer_dpc_runs = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&TimerDPC, 0);
    const u32 dpc = c.Alloc(0x20);
    c.Kernel("KeInitializeDpc", {dpc, routine, 0});
    const u32 timer = KeTimer(c, 1);
    CHECK(c.Kernel("KeSetTimerEx", {timer, static_cast<u64>(-100000), 20, dpc}) == 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (g_timer_dpc_runs < 3 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 1);
    CHECK(g_timer_dpc_runs >= 3);
  });
}

REX_TEST_CASE("interrupts: connect, double connect and disconnect", "[kernel][interrupts]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 interrupt = c.Alloc(0x14);
    c.Kernel("KeInitializeInterrupt", {interrupt, 0x82000000, 0x1234, 0x1C, 0x1D, 1, 2});
    CHECK(c.Load32(interrupt) == 0x82000000);
    CHECK(c.Load32(interrupt + 4) == 0x1234);
    CHECK(c.Load32(interrupt + 0xC) == 0);
    CHECK(c.Load8(interrupt + 0x10) == 0x1C);
    CHECK(c.Load8(interrupt + 0x11) == 0x1D);
    CHECK(c.Load8(interrupt + 0x12) == 0x02);
    CHECK(c.Load8(interrupt + 0x13) == 2);
    CHECK(c.Kernel("KeConnectInterrupt", {interrupt}) == 1);
    CHECK(c.Load8(interrupt + 0x12) == 0x03);
    CHECK(c.Kernel("KeConnectInterrupt", {interrupt}) == 0);
    CHECK(c.Kernel("KeDisconnectInterrupt", {interrupt}) == 1);
    CHECK(c.Kernel("KeDisconnectInterrupt", {interrupt}) == 0);
    CHECK(c.Load8(interrupt + 0x12) == 0x02);
  });
}

REX_TEST_CASE("interrupts: KeQueryInterruptTime grows in 100 ns units", "[kernel][interrupts]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    c.Kernel("KeQueryInterruptTime");
    const u64 first = c.GetContext().r3.u64;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    c.Kernel("KeQueryInterruptTime");
    const u64 second = c.GetContext().r3.u64;
    CHECK(second - first >= 300000);
  });
}

REX_TEST_CASE("timers: a Ke timer with an absolute due time of 0 expires inside the call",
              "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    CHECK(c.Kernel("KeSetTimer", {timer, 0, 0}) == 0);
    CHECK(c.Kernel("KeCancelTimer", {timer}) == 0);
    CHECK(WaitTimer(c, timer, -10000000) == 0);
  });
}

REX_TEST_CASE("mutants: a Ke mutant abandoned by its owner is released by the next owner",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    const u32 thread =
        c.Spawn([mutant](Caller& o) { CHECK(WaitObject(o, mutant, -10000000) == 0); });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(WaitObject(c, mutant, -10000000) == rex::kernel::X_STATUS_ABANDONED_WAIT_0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE(
    "mutants: a Ke mutant abandoned by a release from its owner is free and reports it once",
    "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 0});
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(WaitObject(c, mutant, -10000000) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 1, 0}) == 0xFFFFFFFF);
    CHECK(c.Load32(mutant + 4) == 1);
    CHECK(c.Load32(mutant + 0x18) == 0);
    CHECK(c.Load8(mutant + 0x1C) == 1);
    const u32 thread = c.Spawn([mutant](Caller& o) {
      CHECK(WaitObject(o, mutant, -10000000) == rex::kernel::X_STATUS_ABANDONED_WAIT_0);
      CHECK(o.Load8(mutant + 0x1C) == 0);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
      CHECK(WaitObject(o, mutant, -10000000) == 0);
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE("mutants: a Ke mutant abandon by a thread that does not own it fails",
              "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    const u32 thread = c.Spawn([mutant](Caller& o) {
      CHECK(o.Kernel("KeReleaseMutant", {mutant, 0, 1, 0}) ==
            rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(c.Load32(mutant + 4) == 0);
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
  });
}

REX_TEST_CASE("timers: a timer type other than 0 or 1 fails and creates no handle",
              "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    c.Store32(handle_ptr, 0x1234);
    CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, 2}) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0xFFFFFFFF}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Load32(handle_ptr) == 0x1234);
    CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, 1}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(handle_ptr)}) == 0);
  });
}

REX_TEST_CASE("A title initialized semaphore with a limit above the int range works",
              "[kernel][semaphore]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 semaphore = c.Alloc(0x14);
    c.Kernel("KeInitializeSemaphore", {semaphore, 0, 0x80000000});
    CHECK(c.Kernel("KeReleaseSemaphore", {semaphore, 0, 1, 0}) == 0);
    CHECK(c.Kernel("KeReleaseSemaphore", {semaphore, 0, 1, 0}) == 1);
  });
}

using rex::u32;

REX_TEST_CASE(
    "InterlockedPushEntrySList returns the old head and Pop returns entries last in first out",
    "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 header = c.Alloc(8);
    const u32 first = c.Alloc(8);
    const u32 second = c.Alloc(8);
    const u32 third = c.Alloc(8);
    CHECK(c.Kernel("InterlockedPushEntrySList", {header, first}) == 0);
    CHECK(c.Kernel("InterlockedPushEntrySList", {header, second}) == first);
    CHECK(c.Kernel("InterlockedPushEntrySList", {header, third}) == second);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == third);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == second);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == first);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == 0);
  });
}

REX_TEST_CASE("InterlockedFlushSList returns the head and empties the list",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 header = c.Alloc(8);
    const u32 first = c.Alloc(8);
    const u32 second = c.Alloc(8);
    c.Kernel("InterlockedPushEntrySList", {header, first});
    c.Kernel("InterlockedPushEntrySList", {header, second});
    CHECK(c.Kernel("InterlockedFlushSList", {header}) == second);
    CHECK(c.Kernel("InterlockedPopEntrySList", {header}) == 0);
  });
}

REX_TEST_CASE("A critical section counts recursion and excludes another thread",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    c.Kernel("RtlEnterCriticalSection", {section});
    CHECK(c.Kernel("RtlTryEnterCriticalSection", {section}) == 1);

    auto other = std::make_shared<std::atomic<int>>(-1);
    const u32 thread = c.Spawn([section, other](Caller& t) {
      other->store(static_cast<int>(t.Kernel("RtlTryEnterCriticalSection", {section})));
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(other->load() == 0);

    for (int i = 0; i < 3; ++i) {
      c.Kernel("RtlLeaveCriticalSection", {section});
    }
    CHECK(c.Kernel("RtlTryEnterCriticalSection", {section}) == 1);
    c.Kernel("RtlLeaveCriticalSection", {section});
  });
}

REX_TEST_CASE("A critical section keeps its lock count as a big endian word",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kLockCountOffset = 16;
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    CHECK(c.Load32(section + kLockCountOffset) == 0xFFFFFFFF);
    c.Kernel("RtlEnterCriticalSection", {section});
    CHECK(c.Load32(section + kLockCountOffset) == 0);
    c.Kernel("RtlEnterCriticalSection", {section});
    CHECK(c.Load32(section + kLockCountOffset) == 1);

    auto entered = std::make_shared<std::atomic<bool>>(false);
    const u32 thread = c.Spawn([section, entered](Caller& t) {
      t.Kernel("RtlEnterCriticalSection", {section});
      entered->store(true);
      t.Kernel("RtlLeaveCriticalSection", {section});
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.Load32(section + kLockCountOffset) != 2 && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(c.Load32(section + kLockCountOffset) == 2);
    CHECK(c.Load8(section + kLockCountOffset + 3) == 2);
    CHECK_FALSE(entered->load());

    c.Kernel("RtlLeaveCriticalSection", {section});
    c.Kernel("RtlLeaveCriticalSection", {section});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
    CHECK(entered->load());
    CHECK(c.Load32(section + kLockCountOffset) == 0xFFFFFFFF);
  });
}

namespace wait_tests {

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;
using rex::test::SystemTime;

namespace {

using rex::test::MillisSince;

constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
constexpr i64 kTicksPerMs = 10000;

u32 Event(Caller& c, u32 initial_state) {
  const u32 handle = c.Alloc(4);
  CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle, 0, 0, initial_state}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(handle);
}

}  // namespace

REX_TEST_CASE("waits: an absolute deadline in the past returns the timeout status",
              "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = Event(c, 0);
    const u32 deadline = c.AllocQuad(static_cast<i64>(SystemTime(c)) - 1000 * kTicksPerMs);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, deadline}) == kTimeout);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: an absolute deadline of now returns the timeout status", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = Event(c, 0);
    const u32 deadline = c.AllocQuad(static_cast<i64>(SystemTime(c)));
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, deadline}) == kTimeout);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: an absolute deadline in the future waits until it", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = Event(c, 0);
    const u32 deadline = c.AllocQuad(static_cast<i64>(SystemTime(c)) + 100 * kTicksPerMs);
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, deadline}) == kTimeout);
    const i64 elapsed = MillisSince(start);
    CHECK(elapsed >= 80);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("waits: KeDelayExecutionThread honors an absolute deadline", "[kernel][waits]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.Kernel("KeDelayExecutionThread",
                   {1, 0, c.AllocQuad(static_cast<i64>(SystemTime(c)) + 100 * kTicksPerMs)}) == 0);
    const i64 elapsed = MillisSince(start);
    CHECK(elapsed >= 80);
    CHECK(c.Kernel("KeDelayExecutionThread",
                   {1, 0, c.AllocQuad(static_cast<i64>(SystemTime(c)) - 100 * kTicksPerMs)}) == 0);
  });
}

REX_TEST_CASE("waits: NetDll_WSAWaitForMultipleEvents waits its millisecond timeout",
              "[kernel][waits][net]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 unsignaled = Event(c, 0);
    const u32 signaled = Event(c, 1);
    const u32 events = c.Alloc(4);
    c.Store32(events, unsignaled);
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.XAM("NetDll_WSAWaitForMultipleEvents", {1, events, 0, 100, 0}) == kTimeout);
    const i64 elapsed = MillisSince(start);
    CHECK(elapsed >= 80);
    c.Store32(events, signaled);
    CHECK(c.XAM("NetDll_WSAWaitForMultipleEvents", {1, events, 0, 100, 0}) == 0);
    c.Kernel("NtClose", {unsignaled});
    c.Kernel("NtClose", {signaled});
  });
}

}  // namespace wait_tests

namespace events_tests {

using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kInvalidHandle = rex::kernel::X_STATUS_INVALID_HANDLE;
constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;
u32 Poll(Caller& c) {
  return c.AllocQuad(0);
}
}  // namespace

REX_TEST_CASE("events: manual reset create set wait clear", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECKED_ELSE(handle != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    const u32 previous = c.Alloc(4);
    CHECK(c.Kernel("NtSetEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtClearEvent", {handle}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("events: auto reset is consumed by one wait", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtSetEvent", {handle, 0}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("events: query reports type and state", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 out = c.Alloc(8);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 manual = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtQueryEvent", {manual, out}) == 0);
    CHECK(c.Load32(out + 4) == 1);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 1, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 sync = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtQueryEvent", {sync, out}) == 0);
    CHECK(c.Load32(out + 4) == 0);
    CHECK(c.Kernel("NtQueryEvent", {0xF8001230, out}) == kInvalidHandle);
    c.Kernel("NtClose", {manual});
    c.Kernel("NtClose", {sync});
  });
}

// The results a console records for the same calls.
REX_TEST_CASE("events: set, reset and pulse report the state before the call", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 previous = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtSetEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtSetEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 1);
    CHECK(c.Kernel("NtPulseEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 1);
    CHECK(c.Kernel("NtPulseEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    const u32 kevent = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {kevent, 0, 0});
    CHECK(c.Kernel("KeSetEvent", {kevent, 0, 0}) == 0);
    CHECK(c.Kernel("KeSetEvent", {kevent, 0, 0}) == 1);
    CHECK(c.Kernel("KeResetEvent", {kevent}) == 1);
    CHECK(c.Kernel("KeResetEvent", {kevent}) == 0);
    CHECK(c.Kernel("KeSetEvent", {kevent, 0, 0}) == 0);
    CHECK(c.Kernel("KePulseEvent", {kevent, 0, 0}) == 1);
    CHECK(c.Kernel("KePulseEvent", {kevent, 0, 0}) == 0);
  });
}

REX_TEST_CASE("events: pulse and invalid handles", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    const u32 previous = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 handle = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtPulseEvent", {handle, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtSetEvent", {0, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtSetEvent", {0xF8001230, 0}) == kInvalidHandle);
    CHECK(c.Kernel("NtClearEvent", {0xF8001230}) == kInvalidHandle);
    CHECK(c.Kernel("NtPulseEvent", {0xF8001230, 0}) == kInvalidHandle);
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("events: guest KEVENT initialized and lazily created", "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 initialized = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {initialized, 1, 1});
    CHECK(c.Load32(initialized + 8) == initialized + 8);
    CHECK(c.Load32(initialized + 12) == initialized + 8);
    CHECK(c.Kernel("KeWaitForSingleObject", {initialized, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {initialized, 0, 0, 0, Poll(c)}) == kTimeout);
    CHECK(c.Kernel("KeSetEvent", {initialized, 0, 0}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {initialized, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeResetEvent", {initialized}) == 0);

    const u32 inlined = c.Alloc(0x10);
    c.Store32(inlined, 0x01000000);
    c.Store32(inlined + 4, 1);
    CHECK(c.Kernel("KeWaitForSingleObject", {inlined, 0, 0, 0, Poll(c)}) == 0);
    c.Kernel("KeSetEvent", {inlined, 0, 0});
    CHECK(c.Kernel("KeWaitForSingleObject", {inlined, 0, 0, 0, Poll(c)}) == 0);
  });
}

REX_TEST_CASE("events: a block re-initialized as a semaphore can be waited on",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 reused = c.Alloc(32);
    c.Kernel("KeInitializeEvent", {reused, 0, 0});
    c.Kernel("KeInitializeSemaphore", {reused, 1, 1});
    CHECK(c.Kernel("KeWaitForSingleObject", {reused, 0, 0, 0, Poll(c)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {reused, 0, 0, 0, Poll(c)}) == kTimeout);
  });
}

}  // namespace events_tests

namespace reinit_tests {

using rex::u32;

u32 CreateNt(Caller& c, const char* name, u64 first = 0, u64 second = 0, u64 third = 0) {
  const u32 handle_ptr = c.Alloc(4);
  CHECKED_ELSE(c.Kernel(name, {handle_ptr, first, second, third}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(handle_ptr);
}

u32 BodyOf(Caller& c, u32 handle) {
  const u32 object_ptr = c.Alloc(4);
  CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(object_ptr);
}

u32 WaitHandleFor(Caller& c, u32 handle, i64 timeout) {
  return c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(timeout)});
}

u32 WaitBodyFor(Caller& c, u32 body, i64 timeout) {
  return c.Kernel("KeWaitForSingleObject", {body, 0, 0, 0, c.AllocQuad(timeout)});
}

REX_TEST_CASE("NtCreateEvent gives the handle a guest body with an event header",
              "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 notification = BodyOf(c, CreateNt(c, "NtCreateEvent", 0, 0, 1));
    REQUIRE(notification != 0);
    CHECK(c.Load8(notification) == 0);
    CHECK(c.Load32(notification + 4) == 1);
    CHECK(c.Load32(notification + 8) == notification + 8);
    CHECK(c.Load32(notification + 0xC) == notification + 8);
    const u32 synchronization = BodyOf(c, CreateNt(c, "NtCreateEvent", 0, 1, 0));
    REQUIRE(synchronization != 0);
    CHECK(c.Load8(synchronization) == 1);
    CHECK(c.Load32(synchronization + 4) == 0);
  });
}

REX_TEST_CASE("NtCreateSemaphore gives the handle a guest body with a semaphore header",
              "[kernel][semaphores][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 body = BodyOf(c, CreateNt(c, "NtCreateSemaphore", 0, 2, 5));
    REQUIRE(body != 0);
    CHECK(c.Load8(body) == 5);
    CHECK(c.Load32(body + 4) == 2);
    CHECK(c.Load32(body + 0x10) == 5);
    CHECK(c.Load32(body + 8) == body + 8);
    CHECK(c.Load32(body + 0xC) == body + 8);
  });
}

REX_TEST_CASE("NtCreateMutant gives the handle a guest body with a mutant header",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 free_body = BodyOf(c, CreateNt(c, "NtCreateMutant", 0, 0));
    REQUIRE(free_body != 0);
    CHECK(c.Load8(free_body) == static_cast<u32>(rex::kernel::kDispatcherMutant));
    CHECK(c.Load32(free_body + 4) == 1);
    CHECK(c.Load32(free_body + 0x18) == 0);
    CHECK(c.Load32(free_body + 8) == free_body + 8);
    CHECK(c.Load32(free_body + 0xC) == free_body + 8);
    const u32 owned_body = BodyOf(c, CreateNt(c, "NtCreateMutant", 0, 1));
    REQUIRE(owned_body != 0);
    CHECK(c.Load8(owned_body) == static_cast<u32>(rex::kernel::kDispatcherMutant));
    CHECK(c.Load32(owned_body + 4) == 0);
    CHECK(c.Load32(owned_body + 0x18) != 0);
  });
}

REX_TEST_CASE("NtCreateTimer gives the handle a guest body with a timer header",
              "[kernel][timers][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    for (const u32 type : {0u, 1u}) {
      const u32 body = BodyOf(c, CreateNt(c, "NtCreateTimer", 0, type));
      REQUIRE(body != 0);
      CHECK(c.Load8(body) == static_cast<u32>(rex::kernel::kDispatcherManualResetTimer) + type);
      CHECK(c.Load32(body + 4) == 0);
      CHECK(c.Load32(body + 8) == body + 8);
      CHECK(c.Load32(body + 0xC) == body + 8);
    }
  });
}

REX_TEST_CASE("A thread body starts with an empty wait list", "[kernel][threads][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 thread = c.Spawn([](Caller&) {});
    const u32 body = BodyOf(c, thread);
    REQUIRE(body != 0);
    CHECK(c.Load32(body + 8) == body + 8);
    CHECK(c.Load32(body + 0xC) == body + 8);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {thread, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE(
    "A KeInitializeSemaphore over an NtCreateSemaphore body resets the count of the same object",
    "[kernel][semaphores][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateSemaphore", 0, 2, 2);
    const u32 body = BodyOf(c, handle);
    auto& table = c.GetRuntime().GetObjectTable();
    const auto before = table.Get(handle);
    REQUIRE(before);
    c.Kernel("KeInitializeSemaphore", {body, 0, 2});
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
    CHECK(WaitBodyFor(c, body, 0) == kTimeout);
    const auto by_body = table.GetByAddress(body);
    REQUIRE(by_body);
    CHECK(&by_body.GetKernelObject() == &before.GetKernelObject());
    CHECK(c.Kernel("NtReleaseSemaphore", {handle, 1, c.Alloc(4)}) == 0);
    CHECK(WaitBodyFor(c, body, 0) == 0);
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
  });
}

REX_TEST_CASE("A KeInitializeMutant over an owned NtCreateMutant body leaves it free to acquire",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateMutant", 0, 1);
    const u32 body = BodyOf(c, handle);
    c.Kernel("KeInitializeMutant", {body, 0});
    auto taken = std::make_shared<std::promise<u32>>();
    auto done = taken->get_future();
    const u32 other = c.Spawn([handle, taken](Caller& o) {
      taken->set_value(o.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, o.AllocQuad(-10000000)}));
    });
    CHECK(done.get() == 0);
    c.Kernel("NtClose", {other});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE(
    "A KeInitializeEvent of another type over an NtCreateEvent body resets the same object",
    "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateEvent", 0, 0, 1);
    const u32 body = BodyOf(c, handle);
    auto& table = c.GetRuntime().GetObjectTable();
    const auto before = table.Get(handle);
    REQUIRE(before);
    c.Kernel("KeInitializeEvent", {body, 1, 0});
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
    CHECK(WaitBodyFor(c, body, 0) == kTimeout);
    c.Kernel("KeSetEvent", {body, 0, 0});
    CHECK(WaitHandleFor(c, handle, 0) == 0);
    CHECK(WaitHandleFor(c, handle, 0) == kTimeout);
    const auto by_body = table.GetByAddress(body);
    REQUIRE(by_body);
    CHECK(&by_body.GetKernelObject() == &before.GetKernelObject());
    const auto by_handle = table.Get(handle);
    REQUIRE(by_handle);
    CHECK(&by_handle.GetKernelObject() == &before.GetKernelObject());
  });
}

REX_TEST_CASE("A KeInitializeTimerEx over an armed NtCreateTimer body never signals",
              "[kernel][timers][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateTimer");
    const u32 body = BodyOf(c, handle);
    CHECK(c.Kernel("NtSetTimerEx", {handle, c.AllocQuad(-100000), 0, 1, 0, 0, 0, 0}) == 0);
    c.Kernel("KeInitializeTimerEx", {body, 0, 0});
    CHECK(WaitHandleFor(c, handle, -3000000) == kTimeout);
    CHECK(WaitBodyFor(c, body, 0) == kTimeout);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("A thread waiting on a replaced event stays blocked and still stops on RequestStop",
              "[kernel][events][shutdown]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateEvent");
    const u32 body = BodyOf(c, handle);
    auto id = std::make_shared<std::atomic<u32>>(0);
    auto woken = std::make_shared<std::atomic<bool>>(false);
    const u32 thread = c.Spawn([handle, id, woken](Caller& t) {
      id->store(rex::platform::GetCallerSystemThreadID());
      t.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0});
      woken->store(true);
    });
    REQUIRE(WaitUntil([&] { return Asleep(*id); }));
    c.Kernel("KeInitializeEvent", {body, 1, 0});
    c.Kernel("NtSetEvent", {handle, 0});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(woken->load());
    auto pin = c.GetRuntime().GetThreadRegistry().FindByHandle(thread);
    REQUIRE(pin);
    pin->RequestStop();
    CHECK(WaitHandleFor(c, thread, -50000000) == 0);
    c.Kernel("NtClose", {thread});
  });
}

struct MutantHandoff {
  std::promise<u32> handle;
  std::promise<u32> release;
  std::atomic<bool> proceed{false};
};

REX_TEST_CASE("A KeReleaseMutant by the old owner after a KeInitializeMutant is refused",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto handoff = std::make_shared<MutantHandoff>();
    auto published = handoff->handle.get_future();
    auto released = handoff->release.get_future();
    const u32 owner = c.Spawn([handoff](Caller& o) {
      const u32 handle = CreateNt(o, "NtCreateMutant", 0, 1);
      handoff->handle.set_value(handle);
      while (!handoff->proceed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      handoff->release.set_value(o.Kernel("KeReleaseMutant", {BodyOf(o, handle), 0, 0, 0}));
    });
    const u32 handle = published.get();
    c.Kernel("KeInitializeMutant", {BodyOf(c, handle), 0});
    handoff->proceed.store(true);
    CHECK(released.get() == rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    c.Kernel("NtClose", {owner});
  });
}

REX_TEST_CASE("A waiter woken on a replaced mutant leaves the new owner in place",
              "[kernel][mutants][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto handoff = std::make_shared<MutantHandoff>();
    auto published = handoff->handle.get_future();
    const u32 owner = c.Spawn([handoff](Caller& o) {
      handoff->handle.set_value(CreateNt(o, "NtCreateMutant", 0, 1));
      while (!handoff->proceed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    const rex::ScopeGuard release_owner([handoff] { handoff->proceed.store(true); });
    const u32 handle = published.get();
    const u32 body = BodyOf(c, handle);
    auto id = std::make_shared<std::atomic<u32>>(0);
    auto woken = std::make_shared<std::atomic<bool>>(false);
    const u32 waiter = c.Spawn([handle, id, woken](Caller& w) {
      id->store(rex::platform::GetCallerSystemThreadID());
      w.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, 0});
      woken->store(true);
    });
    REQUIRE(WaitUntil([&] { return Asleep(*id); }));
    c.Kernel("KeInitializeMutant", {body, 1});
    handoff->proceed.store(true);
    CHECK(WaitHandleFor(c, owner, -50000000) == 0);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!woken->load() && std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    CHECK(woken->load());
    CHECK(c.Kernel("KeReleaseMutant", {body, 0, 0, 0}) == 0);
    c.Kernel("NtClose", {owner});
    c.Kernel("NtClose", {waiter});
  });
}

REX_TEST_CASE("KeSetEvent and NtSetEvent from other threads run safely during a reinitialization",
              "[kernel][events][identity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = CreateNt(c, "NtCreateEvent", 0, 0, 0);
    const u32 body = BodyOf(c, handle);
    auto stop = std::make_shared<std::atomic<bool>>(false);
    const u32 setter = c.Spawn([handle, body, stop](Caller& t) {
      while (!stop->load()) {
        t.Kernel("KeSetEvent", {body, 0, 0});
        t.Kernel("NtSetEvent", {handle, 0});
      }
    });
    const u32 poller = c.Spawn([handle, stop](Caller& t) {
      while (!stop->load()) {
        t.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, t.AllocQuad(-1000)});
        t.Kernel("NtClearEvent", {handle, 0});
      }
    });
    for (u32 i = 0; i < 500; ++i) {
      c.Kernel("KeInitializeEvent", {body, i & 1, 0});
    }
    stop->store(true);
    CHECK(WaitHandleFor(c, setter, -50000000) == 0);
    CHECK(WaitHandleFor(c, poller, -50000000) == 0);
    c.Kernel("NtClose", {setter});
    c.Kernel("NtClose", {poller});
  });
}

}  // namespace reinit_tests

namespace handoff_tests {

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kLockCount = 16;
constexpr u32 kSynchronizationEvent = 1;
constexpr i64 kFiveSeconds = -50000000;

/** Spawns a thread that publishes its system thread id and then waits on the event forever. */
u32 SpawnEventWaiter(Caller& c, u32 event, const std::shared_ptr<std::atomic<u32>>& id,
                     const std::function<void(Caller&)>& after) {
  return c.Spawn([event, id, after](Caller& t) {
    id->store(rex::platform::GetCallerSystemThreadID());
    CHECK(t.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, 0}) == 0);
    after(t);
  });
}

}  // namespace

REX_TEST_CASE("A released critical section goes to a queued waiter before its owner enters again",
              "[kernel][interlocked]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr int kRounds = 10;
    constexpr int kOwnerIterations = 100;
    const auto enter = Caller::Resolve("RtlEnterCriticalSection");
    const auto leave = Caller::Resolve("RtlLeaveCriticalSection");
    for (int round = 0; round < kRounds; ++round) {
      CAPTURE(round);
      const u32 section = c.Alloc(28);
      c.Kernel("RtlInitializeCriticalSection", {section});
      enter(c, {section});
      auto iterations = std::make_shared<std::atomic<int>>(0);
      auto entered_at = std::make_shared<std::array<std::atomic<int>, 2>>();
      auto ids = std::make_shared<std::array<std::atomic<u32>, 2>>();
      std::array<u32, 2> waiters{};
      for (size_t i = 0; i < waiters.size(); ++i) {
        (*entered_at)[i] = -1;
        waiters[i] = c.Spawn([i, section, iterations, entered_at, ids](Caller& t) {
          (*ids)[i].store(rex::platform::GetCallerSystemThreadID());
          t.Kernel("RtlEnterCriticalSection", {section});
          (*entered_at)[i].store(iterations->load());
          t.Kernel("RtlLeaveCriticalSection", {section});
        });
        REQUIRE(WaitUntil([&] {
          return static_cast<i32>(c.LoadAcquire32(section + kLockCount)) ==
                     static_cast<i32>(i + 1) &&
                 Asleep((*ids)[i]);
        }));
      }
      for (int n = 0; n < kOwnerIterations && ((*entered_at)[0] < 0 || (*entered_at)[1] < 0); ++n) {
        leave(c, {section});
        enter(c, {section});
        iterations->fetch_add(1);
      }
      leave(c, {section});
      for (const u32 waiter : waiters) {
        Join(c, waiter);
      }
      CHECK((*entered_at)[0].load() == 0);
      CHECK((*entered_at)[1].load() == 0);
      CHECK(static_cast<i32>(c.Load32(section + kLockCount)) == -1);
    }
  });
}

REX_TEST_CASE("An auto-reset event set with a queued waiter wakes it before the setter waits",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr int kRounds = 20;
    const auto set = Caller::Resolve("KeSetEvent");
    const auto wait = Caller::Resolve("KeWaitForSingleObject");
    const u32 timeout = c.AllocQuad(kFiveSeconds);
    for (int round = 0; round < kRounds; ++round) {
      CAPTURE(round);
      const u32 event = c.Alloc(0x10);
      c.Kernel("KeInitializeEvent", {event, kSynchronizationEvent, 0});
      auto sequence = std::make_shared<std::atomic<int>>(0);
      auto waiter_rank = std::make_shared<std::atomic<int>>(-1);
      auto id = std::make_shared<std::atomic<u32>>(0);
      const u32 waiter = SpawnEventWaiter(c, event, id, [event, sequence, waiter_rank](Caller& t) {
        waiter_rank->store(sequence->fetch_add(1));
        t.Kernel("KeSetEvent", {event, 0, 0});
      });
      REQUIRE(WaitUntil([&] { return Asleep(*id); }));
      set(c, {event, 0, 0});
      const u32 status = wait(c, {event, 0, 0, 0, timeout});
      const int setter_rank = sequence->fetch_add(1);
      set(c, {event, 0, 0});
      Join(c, waiter);
      CHECK(status == 0);
      CHECK(waiter_rank->load() == 0);
      CHECK(setter_rank == 1);
    }
  });
}

REX_TEST_CASE("2 sets of an auto-reset event with 2 queued waiters wake both", "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const auto set = Caller::Resolve("KeSetEvent");
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, kSynchronizationEvent, 0});
    std::array<u32, 2> waiters{};
    for (u32& waiter : waiters) {
      auto id = std::make_shared<std::atomic<u32>>(0);
      waiter = SpawnEventWaiter(c, event, id, [](Caller&) {});
      REQUIRE(WaitUntil([&] { return Asleep(*id); }));
    }
    set(c, {event, 0, 0});
    set(c, {event, 0, 0});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {waiters[0], 1, 0, c.AllocQuad(kFiveSeconds)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {waiters[1], 1, 0, c.AllocQuad(kFiveSeconds)}) == 0);
    set(c, {event, 0, 0});
    set(c, {event, 0, 0});
    for (const u32 waiter : waiters) {
      Join(c, waiter);
    }
  });
}

REX_TEST_CASE("A reset after a set of an auto-reset event wakes the queued waiter",
              "[kernel][events]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const auto set = Caller::Resolve("KeSetEvent");
    const auto reset = Caller::Resolve("KeResetEvent");
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, kSynchronizationEvent, 0});
    auto id = std::make_shared<std::atomic<u32>>(0);
    const u32 waiter = SpawnEventWaiter(c, event, id, [](Caller&) {});
    REQUIRE(WaitUntil([&] { return Asleep(*id); }));
    set(c, {event, 0, 0});
    reset(c, {event});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {waiter, 1, 0, c.AllocQuad(kFiveSeconds)}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, c.AllocQuad(0)}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    set(c, {event, 0, 0});
    Join(c, waiter);
  });
}

REX_TEST_CASE("mutants: a Ke mutant release hands ownership to 1 waiter", "[kernel][mutants]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 mutant = c.Alloc(0x20);
    c.Kernel("KeInitializeMutant", {mutant, 1});
    constexpr size_t kNoOwner = 2;
    auto acquired = std::make_shared<std::atomic<int>>(0);
    auto first = std::make_shared<std::atomic<size_t>>(kNoOwner);
    auto held = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto ids = std::make_shared<std::array<std::atomic<u32>, 2>>();
    std::array<u32, 2> waiters{};
    for (size_t i = 0; i < waiters.size(); ++i) {
      waiters[i] = c.Spawn([i, mutant, acquired, first, held, release, ids](Caller& t) {
        (*ids)[i].store(rex::platform::GetCallerSystemThreadID());
        CHECK(WaitObject(t, mutant, kFiveSeconds) == 0);
        CHECK_FALSE(held->exchange(true));
        if (acquired->fetch_add(1) == 0) {
          first->store(i);
        }
        while (!release->load()) {
          std::this_thread::yield();
        }
        held->store(false);
        CHECK(t.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
      });
    }
    CHECK(WaitUntil([&] { return Asleep((*ids)[0]) && Asleep((*ids)[1]); }));
    CHECK(c.Kernel("KeReleaseMutant", {mutant, 0, 0, 0}) == 0);
    const bool handed = WaitUntil([&] { return first->load() != kNoOwner; });
    CHECK(handed);
    if (handed) {
      CHECK(WaitUntil([&] { return Asleep((*ids)[1 - first->load()]); }));
      CHECK(acquired->load() == 1);
    }
    release->store(true);
    for (const u32 waiter : waiters) {
      Join(c, waiter);
    }
    CHECK(acquired->load() == 2);
  });
}

#if !REX_PLATFORM_WIN32
REX_TEST_CASE("A set of an auto-reset event whose waiter is stopping leaves the event signaled",
              "[kernel][events][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, kSynchronizationEvent, 0});
    auto id = std::make_shared<std::atomic<u32>>(0);
    auto returned = std::make_shared<std::atomic<bool>>(false);
    const u32 waiter = c.Spawn([event, id, returned](Caller& t) {
      id->store(rex::platform::GetCallerSystemThreadID());
      t.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, 0});
      returned->store(true);
    });
    REQUIRE(WaitUntil([&] { return Asleep(*id); }));
    {
      auto pin = c.GetRuntime().GetThreadRegistry().FindByHandle(waiter);
      REQUIRE(pin);
      rex::platform::Thread* host = pin->GetThread();
      REQUIRE(host->Suspend());
      pin->RequestStop(9);
      c.Kernel("KeSetEvent", {event, 0, 0});
      REQUIRE(host->Resume());
    }
    Join(c, waiter);
    CHECK_FALSE(returned->load());
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, c.AllocQuad(0)}) == 0);
  });
}
#endif

}  // namespace handoff_tests

REX_TEST_CASE("timers: sets from 2 threads leave no expiry after the timer closed",
              "[kernel][timers]") {
  static std::atomic<u32> g_expiries;
  g_expiries = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSets = 500;
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(
                                +[](PPCContext& ctx, u8*) {
                                  ++g_expiries;
                                  ctx.r3.u64 = 0;
                                },
                                0);
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateTimer", {handle_ptr, 0, 0}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    auto refused = std::make_shared<std::atomic<u32>>(0);
    const auto set_many = [handle, routine, refused](Caller& t) {
      const u32 due = t.AllocQuad(-10000);
      for (u32 i = 0; i < kSets; ++i) {
        if (t.Kernel("NtSetTimerEx", {handle, due, routine, 1, 0, 0, 1, 0}) != 0) {
          ++*refused;
        }
      }
    };
    const auto run_apcs = [](Caller& t) {
      const u32 interval = t.AllocQuad(-10000);
      const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
      while (std::chrono::steady_clock::now() < until) {
        t.Kernel("KeDelayExecutionThread", {1, 1, interval});
      }
    };

    auto other_set = std::make_shared<std::atomic<bool>>(false);
    auto stop = std::make_shared<std::atomic<bool>>(false);
    const u32 other = c.Spawn([set_many, other_set, stop](Caller& t) {
      set_many(t);
      other_set->store(true);
      const u32 interval = t.AllocQuad(-10000);
      while (!stop->load()) {
        t.Kernel("KeDelayExecutionThread", {1, 1, interval});
      }
    });
    set_many(c);
    CHECK(WaitUntil([&] { return other_set->load(); }));
    CHECK(*refused == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);

    run_apcs(c);
    const u32 expiries = g_expiries;
    run_apcs(c);
    CHECK(g_expiries == expiries);

    stop->store(true);
    rex::test::Join(c, other);
  });
}

REX_TEST_CASE("timers: a KeCancelTimer beside a KeSetTimer leaves the KTIMER and the expiry alike",
              "[kernel][timers]") {
  constexpr u32 kRounds = 5000;
  constexpr u32 kQuit = 0xFFFFFFFF;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 timer = KeTimer(c, 0);
    auto object = c.GetRuntime().GetObjectTable().Resolve<rex::kernel::TimerObject>(timer);
    REQUIRE(object);

    std::atomic<u32> go{0};
    std::atomic<u32> canceled{0};
    const u32 canceler = c.Spawn([&](Caller& s) {
      u32 seen = 0;
      for (;;) {
        u32 round = 0;
        while ((round = go.load(std::memory_order_acquire)) == seen) {}
        if (round == kQuit) {
          return;
        }
        seen = round;
        s.Kernel("KeCancelTimer", {timer});
        canceled.store(round, std::memory_order_release);
      }
    });

    u32 unlike = 0;
    for (u32 round = 1; round <= kRounds; ++round) {
      go.store(round, std::memory_order_release);
      c.Kernel("KeSetTimer", {timer, static_cast<u64>(-1000000000), 0});
      while (canceled.load(std::memory_order_acquire) != round) {
        std::this_thread::yield();
      }
      const bool inserted = c.Load8(timer + 3) != 0;
      if (inserted == object->expiry.expired()) {
        ++unlike;
      }
      c.Kernel("KeCancelTimer", {timer});
    }
    go.store(kQuit, std::memory_order_release);
    Join(c, canceler);
    CHECK(unlike == 0);
  });
}
