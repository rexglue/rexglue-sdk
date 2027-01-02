/**
 * @file        tests/unit/kernel/threads_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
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
#include <functional>
#include <future>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <rex/logging/logger.h>
#include <rex/kernel/types/list.h>
#include <rex/kernel/types/thread.h>
#include <rex/platform/thread.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/types/status.h>

#include "kernel_fixture.h"
#include "kernel/delay_observer.h"
#include "kernel/kernel_pool.h"
#include "kernel/title_state.h"

using rex::u32;
using rex::u64;
using rex::kernel::X_STATUS;

using rex::test::Caller;
using rex::test::Join;
using rex::test::KernelFixture;

namespace {

u32 KThread(Caller& c) {
  return c.Load32(c.GetContext().r13.u32 + 0x100);
}

u32 SpawnWithStack(Caller& c, u32 stack_size, std::function<void(Caller&)> body, u32 flags = 0) {
  const u32 handle_ptr = c.Alloc(4);
  const u32 status = c.Kernel("ExCreateThread", {handle_ptr, stack_size, 0, 0, Caller::start_thunk,
                                                 Caller::RegisterBody(std::move(body)), flags});
  CHECKED_ELSE(status == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(handle_ptr);
}

u32 StackSizeOf(Caller& c, u32 stack_size) {
  auto size = std::make_shared<std::atomic<u32>>(0);
  const u32 handle = SpawnWithStack(c, stack_size, [size](Caller& t) {
    const u32 kthread = KThread(t);
    size->store(t.Load32(kthread + 0x5C) - t.Load32(kthread + 0x60));
  });
  Join(c, handle);
  return size->load();
}

bool WaitForTitlePagesAtMost(rex::kernel::GuestAddressSpace& memory, u32 pages) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (memory.GetTitlePages() > pages && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return memory.GetTitlePages() <= pages;
}

u32 ReferenceThreadObject(Caller& c, u32 handle) {
  const u32 out = c.Alloc(4);
  CHECKED_ELSE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, out}) == 0) {
    FAIL_CHECK("the check above failed");
    return 0;
  }
  return c.Load32(out);
}

u64 Load64(Caller& c, u32 address) {
  return (static_cast<u64>(c.Load32(address)) << 32) | c.Load32(address + 4);
}

u32 ExitCodeXAPI(Caller& c, u32 kthread) {
  return c.Load32(kthread + 4) ? c.Load32(kthread + 0x140) : 0x103;
}

std::chrono::milliseconds SpinCPU(std::chrono::milliseconds duration) {
  const auto start = rex::platform::GetCurrentThreadCPUTime();
  const auto cap = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  volatile u64 counter = 0;
  while (rex::platform::GetCurrentThreadCPUTime() - start < duration &&
         std::chrono::steady_clock::now() < cap) {
    counter = counter + 1;
  }
  return rex::platform::GetCurrentThreadCPUTime() - start;
}

}  // namespace

REX_TEST_CASE("threads: create suspended resume and wait for exit", "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto ran = std::make_shared<std::atomic<u32>>(0);
    const u32 handle = c.Spawn([ran](Caller&) { ran->store(1); }, 1);
    CHECK(ran->load() == 0);
    const u32 count = c.Alloc(4);
    CHECK(c.Kernel("NtResumeThread", {handle, count}) == 0);
    CHECK(c.Load32(count) == 1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(ran->load() == 1);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("threads: suspend and resume counts", "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = c.Spawn([](Caller&) {}, 1);
    const u32 count = c.Alloc(4);
    CHECK(c.Kernel("NtSuspendThread", {handle, count}) == 0);
    CHECK(c.Load32(count) == 1);
    CHECK(c.Kernel("NtResumeThread", {handle, count}) == 0);
    CHECK(c.Load32(count) == 2);
    CHECK(c.Kernel("NtResumeThread", {handle, count}) == 0);
    CHECK(c.Load32(count) == 1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("threads: a suspend count stops at 127", "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = c.Spawn([](Caller&) {}, 1);
    const u32 count = c.Alloc(4);
    for (u32 i = 1; i < 127; ++i) {
      CHECKED_ELSE(c.Kernel("NtSuspendThread", {handle, count}) == 0) {
        FAIL_CHECK("the check above failed");
        return;
      }
    }
    CHECK(c.Load32(count) == 126);
    c.Store32(count, 0xCDCDCDCD);
    CHECK(c.Kernel("NtSuspendThread", {handle, count}) ==
          rex::kernel::X_STATUS_SUSPEND_COUNT_EXCEEDED);
    CHECK(c.Load32(count) == 0xCDCDCDCD);
    for (u32 i = 127; i > 0; --i) {
      CHECKED_ELSE((c.Kernel("NtResumeThread", {handle, count}) == 0 && c.Load32(count) == i)) {
        FAIL_CHECK("resume " << i << " reported " << c.Load32(count));
        return;
      }
    }
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("threads: a handle outlives the thread", "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = c.Spawn([](Caller&) {});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(0)}) == 0);
    const u32 copy_ptr = c.Alloc(4);
    CHECK(c.Kernel("NtDuplicateObject", {handle, copy_ptr, 0}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {c.Load32(copy_ptr), 1, 0, c.AllocQuad(0)}) == 0);
    CHECK(c.Kernel("NtClose", {c.Load32(copy_ptr)}) == 0);
  });
}

REX_TEST_CASE("threads: ObLookupThreadByThreadId finds a live thread and not a dead id",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 id_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    CHECKED_ELSE(c.Kernel("ExCreateThread",
                          {handle_ptr, 0x10000, id_ptr, 0, Caller::start_thunk,
                           Caller::RegisterBody([gate](Caller&) { gate.wait(); }), 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 id = c.Load32(id_ptr);
    const u32 object_ptr = c.Alloc(4);
    CHECK(c.Kernel("ObLookupThreadByThreadId", {id, object_ptr}) == 0);
    CHECK(c.Load32(object_ptr) != 0);
    CHECK(c.Kernel("ObDereferenceObject", {c.Load32(object_ptr)}) == 0);
    release->set_value();
    CHECK(c.Kernel("NtWaitForSingleObjectEx",
                   {c.Load32(handle_ptr), 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {c.Load32(handle_ptr)});
    CHECK(c.Kernel("ObLookupThreadByThreadId", {0x7FFFFFF0, object_ptr}) ==
          rex::kernel::X_STATUS_NOT_FOUND);
  });
}

REX_TEST_CASE("threads: ExTerminateThread ends the thread and signals its handle",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = c.Spawn([](Caller& o) { o.Kernel("ExTerminateThread", {7}); });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("threads: a queued user APC runs during an alertable wait",
              "[kernel][threads][apc]") {
  static std::atomic<u32> g_apc_calls;
  g_apc_calls = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* dispatcher = StateOf(c.GetRuntime()).GetFunctionDispatcher();
    const u32 routine = dispatcher->AllocateThunk(
        +[](PPCContext& ctx, u8*) {
          ++g_apc_calls;
          ctx.r3.u64 = 0;
        },
        0);
    auto wait_result = std::make_shared<std::promise<u32>>();
    auto done = wait_result->get_future();
    auto waiting = std::make_shared<std::atomic<bool>>(false);
    const u32 thread = c.Spawn([wait_result, waiting](Caller& o) {
      const u32 event_ptr = o.Alloc(4);
      o.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0});
      waiting->store(true);
      wait_result->set_value(o.Kernel("NtWaitForSingleObjectEx",
                                      {o.Load32(event_ptr), 1, 1, o.AllocQuad(-100000000)}));
    });
    while (!waiting->load()) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(c.Kernel("NtQueueApcThread", {thread, routine, 5, 6, 7}) == 0);
    CHECK(c.Kernel("NtQueueApcThread", {0xF8001230, routine, 0, 0, 0}) ==
          rex::kernel::X_STATUS_INVALID_HANDLE);
    CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(done.get() == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 1);
    c.Kernel("NtClose", {thread});
  });
}

REX_TEST_CASE("threads: KeInsertQueueApc ends the alertable wait of another thread",
              "[kernel][threads][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(+[](PPCContext& ctx, u8*) { ctx.r3.u64 = 0; }, 0);
    auto waiting = std::make_shared<std::atomic<u32>>(0);
    auto finished = std::make_shared<std::promise<u32>>();
    auto done = finished->get_future();
    const u32 thread = c.Spawn([waiting, finished](Caller& o) {
      const u32 due = o.AllocQuad(-100000000);
      waiting->store(KThread(o));
      finished->set_value(o.Kernel("KeDelayExecutionThread", {1, 1, due}));
    });
    while (waiting->load() == 0) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const u32 apc = c.Alloc(rex::kernel::XAPC::kSize);
    c.Kernel("KeInitializeApc", {apc, waiting->load(), routine, 0, routine, 1, 0});
    CHECK(c.Kernel("KeInsertQueueApc", {apc, 0, 0, 0}) == 1);
    CHECK(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(done.get() == rex::kernel::X_STATUS_USER_APC);
    Join(c, thread);
  });
}

REX_TEST_CASE("threads: an APC queued again during its delivery keeps both argument pairs",
              "[kernel][threads][apc]") {
  constexpr u32 kQueues = 20000;
  static std::vector<u32> g_delivered;
  g_delivered.clear();
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* dispatcher = StateOf(c.GetRuntime()).GetFunctionDispatcher();
    const u32 kernel_routine =
        dispatcher->AllocateThunk(+[](PPCContext& ctx, u8*) { ctx.r3.u64 = 0; }, 0);
    const u32 normal_routine = dispatcher->AllocateThunk(
        +[](PPCContext& ctx, u8*) {
          g_delivered.push_back(ctx.r4.u32);
          ctx.r3.u64 = 0;
        },
        0);
    const u32 apc = c.Alloc(rex::kernel::XAPC::kSize);
    c.Kernel("KeInitializeApc", {apc, KThread(c), kernel_routine, 0, normal_routine, 1, 0});

    const u32 queuer = c.Spawn([apc](Caller& o) {
      for (u32 value = 1; value <= kQueues; ++value) {
        while (o.Kernel("KeInsertQueueApc", {apc, value, 0, 0}) != 1) {}
      }
    });
    const u32 interval = c.AllocQuad(0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while ((g_delivered.empty() || g_delivered.back() != kQueues) &&
           std::chrono::steady_clock::now() < deadline) {
      c.Kernel("KeDelayExecutionThread", {1, 1, interval});
    }
    Join(c, queuer);

    u32 wrong = 0;
    for (u32 i = 0; i < g_delivered.size(); ++i) {
      wrong += g_delivered[i] != i + 1 ? 1 : 0;
    }
    CHECK(g_delivered.size() == kQueues);
    CHECK(wrong == 0);
  });
}

REX_TEST_CASE("threads: a guest APC with a kernel routine is delivered without freeing its memory",
              "[kernel][threads][apc]") {
  static std::atomic<u32> g_sequence;
  static std::atomic<u32> g_kernel_at;
  static std::atomic<u32> g_normal_at;
  g_sequence = 0;
  g_kernel_at = 0;
  g_normal_at = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* dispatcher = StateOf(c.GetRuntime()).GetFunctionDispatcher();
    const u32 kernel_routine = dispatcher->AllocateThunk(
        +[](PPCContext& ctx, u8*) {
          g_kernel_at = ++g_sequence;
          ctx.r3.u64 = 0;
        },
        0);
    const u32 normal_routine = dispatcher->AllocateThunk(
        +[](PPCContext& ctx, u8*) {
          g_normal_at = ++g_sequence;
          ctx.r3.u64 = 0;
        },
        0);
    const u32 apc = c.Alloc(rex::kernel::XAPC::kSize);
    c.Kernel("KeInitializeApc", {apc, KThread(c), kernel_routine, 0, normal_routine, 1, 0x1234});
    REQUIRE(c.Kernel("KeInsertQueueApc", {apc, 5, 6, 0}) == 1);
    c.Kernel("KeDelayExecutionThread", {1, 1, c.AllocQuad(-10000)});

    CHECK(g_kernel_at == 1);
    CHECK(g_normal_at == 2);
    rex::kernel::HeapRegionInfo info{};
    REQUIRE(
        StateOf(c.GetRuntime()).GetAddressSpace()->LookupHeap(apc)->QueryRegionInfo(apc, &info));
    CHECK((info.state & rex::kernel::kMemoryAllocationCommit) != 0);
  });
}

REX_TEST_CASE("threads: a thread exit frees a queued user APC that has no rundown routine",
              "[kernel][threads][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(+[](PPCContext& ctx, u8*) { ctx.r3.u64 = 0; }, 0);
    const u32 apc = c.Kernel("ExAllocatePool", {rex::kernel::XAPC::kSize});
    Join(c, c.Spawn([apc, routine](Caller& t) {
      t.Kernel("KeInitializeApc", {apc, KThread(t), routine, 0, routine, 1, 0});
      CHECK(t.Kernel("KeInsertQueueApc", {apc, 0, 0, 0}) == 1);
    }));
    CHECK_FALSE(StateOf(c.GetRuntime()).GetAddressSpace()->GetPool().Owns(apc));
  });
}

REX_TEST_CASE("threads: KeDelayExecutionThread holds a sub millisecond interval to its tick count",
              "[kernel][threads][delay]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    using Clock = std::chrono::steady_clock;
    INFO("clock source std::chrono::steady_clock, period " << Clock::period::num << "/"
                                                           << Clock::period::den << " s");
    for (const u32 alertable : {0u, 1u}) {
      for (const rex::i64 ticks : {1, 5000, 15000}) {
        const u32 interval = c.AllocQuad(-ticks);
        const auto requested = std::chrono::nanoseconds(ticks * 100);
        for (int run = 0; run < 21; ++run) {
          const auto start = Clock::now();
          c.Kernel("KeDelayExecutionThread", {1, alertable, interval});
          const auto elapsed = Clock::now() - start;
          CAPTURE(alertable, ticks, requested.count(), elapsed.count());
          CHECK(elapsed >= requested);
        }
      }
    }
  });
}

namespace {

std::vector<std::pair<std::chrono::microseconds, bool>> g_delays;

struct DelayObserverReset {
  ~DelayObserverReset() { rex::kernel::SetDelayObserverForTest(nullptr); }
};

}  // namespace

REX_TEST_CASE("threads: KeDelayExecutionThread hands the converted interval to the sleep",
              "[kernel][threads][delay]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const DelayObserverReset reset;
    rex::kernel::SetDelayObserverForTest([](std::chrono::microseconds duration, bool alertable) {
      g_delays.emplace_back(duration, alertable);
    });
    for (const u32 alertable : {0u, 1u}) {
      for (const auto& [ticks, expected] :
           std::initializer_list<std::pair<rex::i64, int>>{{1, 1}, {10, 1}, {11, 2}, {5000, 500}}) {
        g_delays.clear();
        c.Kernel("KeDelayExecutionThread", {1, alertable, c.AllocQuad(-ticks)});
        CAPTURE(alertable, ticks);
        REQUIRE(g_delays.size() == 1);
        CHECK(g_delays[0].first == std::chrono::microseconds(expected));
        CHECK(g_delays[0].second == (alertable != 0));
      }
    }
  });
}

REX_TEST_CASE("threads: a zero delay at the normal priority yields without sleeping",
              "[kernel][threads][delay]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    // A sleep never ends early, so one zero delay under 100 us shows that the delays do not sleep.
    constexpr int kRuns = 50;
    const u32 zero = c.AllocQuad(0);
    const auto delay = Caller::Resolve("KeDelayExecutionThread");
    auto fastest = std::chrono::steady_clock::duration::max();
    int succeeded = 0;
    for (int run = 0; run < kRuns; ++run) {
      const auto start = std::chrono::steady_clock::now();
      succeeded += delay(c, {1, 0, zero}) == 0 ? 1 : 0;
      fastest = std::min(fastest, std::chrono::steady_clock::now() - start);
    }
    CHECK(succeeded == kRuns);
    CHECK(fastest < std::chrono::microseconds(100));
  });
}

REX_TEST_CASE("threads: an APC queued before a non-alertable wait runs at the next alertable wait",
              "[kernel][threads][apc]") {
  static std::atomic<u32> g_apc_calls;
  g_apc_calls = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(
                                +[](PPCContext& ctx, u8*) {
                                  ++g_apc_calls;
                                  ctx.r3.u64 = 0;
                                },
                                0);
    const u32 events = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateEvent", {events, 0, 0, 1}) == 0);
    REQUIRE(c.Kernel("NtCreateEvent", {events + 4, 0, 0, 0}) == 0);
    const u32 signaled = c.Load32(events);
    const u32 idle = c.Load32(events + 4);
    const auto queue_behind_plain_wait = [&] {
      rex::kernel::KernelThread::GetCallingThread()->EnqueueAPC(routine, 0, 0, 0);
      CHECK(c.Kernel("NtWaitForSingleObjectEx", {signaled, 1, 0, c.AllocQuad(0)}) == 0);
    };
    const u32 calls_before = g_apc_calls;

    queue_behind_plain_wait();
    CHECK(g_apc_calls == calls_before);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {idle, 1, 1, c.AllocQuad(-20000000)}) ==
          rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == calls_before + 1);

    queue_behind_plain_wait();
    CHECK(
        c.Kernel("NtWaitForMultipleObjectsEx", {1, events + 4, 1, 1, 1, c.AllocQuad(-20000000)}) ==
        rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == calls_before + 2);

    queue_behind_plain_wait();
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx",
                   {signaled, idle, 1, 1, c.AllocQuad(-20000000)}) ==
          rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == calls_before + 3);

    queue_behind_plain_wait();
    CHECK(c.Kernel("KeDelayExecutionThread", {1, 1, c.AllocQuad(-20000000)}) ==
          rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == calls_before + 4);

    c.Kernel("NtClose", {signaled});
    c.Kernel("NtClose", {idle});
  });
}

REX_TEST_CASE("threads: a signal and wait signals when a user APC is pending",
              "[kernel][threads][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(+[](PPCContext& ctx, u8*) { ctx.r3.u64 = 0; }, 0);
    const u32 events = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateEvent", {events, 0, 0, 0}) == 0);
    REQUIRE(c.Kernel("NtCreateEvent", {events + 4, 0, 0, 0}) == 0);
    const u32 request = c.Load32(events);
    const u32 idle = c.Load32(events + 4);

    rex::kernel::KernelThread::GetCallingThread()->EnqueueAPC(routine, 0, 0, 0);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx",
                   {request, idle, 1, 0, c.AllocQuad(-200000)}) == rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtClearEvent", {request}) == 0);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx",
                   {request, idle, 1, 1, c.AllocQuad(-20000000)}) ==
          rex::kernel::X_STATUS_USER_APC);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {request, 1, 0, c.AllocQuad(0)}) == 0);

    c.Kernel("NtClose", {request});
    c.Kernel("NtClose", {idle});
  });
}

REX_TEST_CASE("threads: a signal and wait releases one hold of the mutant it signals",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handles = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateMutant", {handles, 0, 1}) == 0);
    REQUIRE(c.Kernel("NtCreateEvent", {handles + 4, 0, 0, 1}) == 0);
    const u32 mutant = c.Load32(handles);
    const u32 set = c.Load32(handles + 4);
    const u32 poll = c.AllocQuad(0);
    const u32 previous = c.Alloc(4);

    REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {mutant, 1, 0, poll}) == 0);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {mutant, set, 0, 0, poll}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {mutant, previous}) == 0);
    CHECK(c.Load32(previous) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {mutant, previous}) ==
          rex::kernel::X_STATUS_MUTANT_NOT_OWNED);

    REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {mutant, 1, 0, poll}) == 0);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {mutant, set, 0, 0, poll}) == 0);
    REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {mutant, 1, 0, poll}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {mutant, previous}) == 0);
    CHECK(c.Load32(previous) == 0);

    c.Kernel("NtClose", {mutant});
    c.Kernel("NtClose", {set});
  });
}

REX_TEST_CASE("threads: a signal and wait whose signal fails acquires nothing",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handles = c.Alloc(16);
    REQUIRE(c.Kernel("NtCreateMutant", {handles, 0, 0}) == 0);
    REQUIRE(c.Kernel("NtCreateMutant", {handles + 4, 0, 0}) == 0);
    REQUIRE(c.Kernel("NtCreateSemaphore", {handles + 8, 0, 1, 1}) == 0);
    REQUIRE(c.Kernel("NtCreateTimer", {handles + 12, 0, 0}) == 0);
    const u32 unowned = c.Load32(handles);
    const u32 waited = c.Load32(handles + 4);
    const u32 full = c.Load32(handles + 8);
    const u32 timer = c.Load32(handles + 12);
    const u32 poll = c.AllocQuad(0);
    const u32 previous = c.Alloc(4);

    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {unowned, waited, 0, 0, poll}) ==
          rex::kernel::X_STATUS_MUTANT_NOT_OWNED);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {full, waited, 0, 0, poll}) ==
          rex::kernel::X_STATUS_SEMAPHORE_LIMIT_EXCEEDED);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {timer, waited, 0, 0, poll}) ==
          rex::kernel::X_STATUS_OBJECT_TYPE_MISMATCH);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {timer, 1, 0, poll}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {waited, 1, 0, poll}) == 0);
    CHECK(c.Kernel("NtReleaseMutant", {waited, previous}) == 0);
    CHECK(c.Load32(previous) == 0);

    c.Kernel("NtClose", {unowned});
    c.Kernel("NtClose", {waited});
    c.Kernel("NtClose", {full});
    c.Kernel("NtClose", {timer});
  });
}

REX_TEST_CASE("threads: a suspend and resume leaves an alertable wait waiting",
              "[kernel][threads][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(event_ptr);
    for (const bool delay : {false, true}) {
      auto entered = std::make_shared<std::atomic<bool>>(false);
      auto finished = std::make_shared<std::promise<u32>>();
      auto done = finished->get_future();
      const u32 thread = c.Spawn([event, delay, entered, finished](Caller& o) {
        const u32 due = o.AllocQuad(delay ? -10000000 : -100000000);
        const auto start = std::chrono::steady_clock::now();
        entered->store(true);
        const u32 status = delay ? o.Kernel("KeDelayExecutionThread", {1, 1, due})
                                 : o.Kernel("NtWaitForSingleObjectEx", {event, 1, 1, due});
        if (delay) {
          CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(1000));
        }
        finished->set_value(status);
      });
      while (!entered->load()) {
        std::this_thread::yield();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      CHECK(c.Kernel("NtSuspendThread", {thread, 0}) == 0);
      CHECK(c.Kernel("NtResumeThread", {thread, 0}) == 0);
      CHECK(done.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
      if (!delay) {
        CHECK(c.Kernel("NtSetEvent", {event, 0}) == 0);
      }
      CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
      CHECK(done.get() == 0);
      Join(c, thread);
    }
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("threads: an APC taken before a wait leaves the next alertable wait waiting",
              "[kernel][threads][apc]") {
  static std::atomic<u32> g_apc_calls;
  g_apc_calls = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(
                                +[](PPCContext& ctx, u8*) {
                                  ++g_apc_calls;
                                  ctx.r3.u64 = 0;
                                },
                                0);
    const u32 events = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateEvent", {events, 0, 0, 0}) == 0);
    REQUIRE(c.Kernel("NtCreateEvent", {events + 4, 0, 0, 0}) == 0);
    const u32 idle = c.Load32(events);
    const u32 other = c.Load32(events + 4);
    const u32 due = c.AllocQuad(-200000);
    const auto take_without_waiting = [&] {
      rex::kernel::KernelThread::GetCallingThread()->EnqueueAPC(routine, 0, 0, 0);
      CHECK(c.Kernel("KeDelayExecutionThread", {1, 1, due}) == rex::kernel::X_STATUS_USER_APC);
    };

    take_without_waiting();
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {idle, 1, 1, due}) == rex::kernel::X_STATUS_TIMEOUT);

    take_without_waiting();
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, events, 1, 1, 1, due}) ==
          rex::kernel::X_STATUS_TIMEOUT);

    take_without_waiting();
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, events, 0, 1, 1, due}) ==
          rex::kernel::X_STATUS_TIMEOUT);

    take_without_waiting();
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {other, idle, 1, 1, due}) ==
          rex::kernel::X_STATUS_TIMEOUT);

    take_without_waiting();
    CHECK(c.Kernel("KeDelayExecutionThread", {1, 1, due}) == 0);

    c.Kernel("KeEnterCriticalRegion", {});
    take_without_waiting();
    c.Kernel("KeLeaveCriticalRegion", {});

    rex::kernel::KernelThread::GetCallingThread()->EnqueueAPC(routine, 0, 0, 0);
    CHECK(c.Kernel("KeDelayExecutionThread", {0, 1, due}) == 0);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {idle, 0, 1, due}) == rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtWaitForMultipleObjectsEx", {2, events, 0, 0, 1, due}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(c.Kernel("NtSignalAndWaitForSingleObjectEx", {other, idle, 0, 1, due}) ==
          rex::kernel::X_STATUS_TIMEOUT);
    CHECK(g_apc_calls == 6);
    CHECK(c.Kernel("KeDelayExecutionThread", {1, 1, due}) == rex::kernel::X_STATUS_USER_APC);
    CHECK(g_apc_calls == 7);
    c.Kernel("NtClose", {idle});
    c.Kernel("NtClose", {other});
  });
}

REX_TEST_CASE("threads: title termination ends a thread that suspends itself",
              "[kernel][threads][terminate]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto handle = std::make_shared<std::atomic<u32>>(0);
    auto suspending = std::make_shared<std::atomic<bool>>(false);
    handle->store(c.Spawn([handle, suspending](Caller& o) {
      while (handle->load() == 0) {
        std::this_thread::yield();
      }
      for (;;) {
        suspending->store(true);
        o.Kernel("NtSuspendThread", {handle->load(), 0});
      }
    }));
    while (!suspending->load()) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  });
  const auto start = std::chrono::steady_clock::now();
  StateOf(fixture.GetRuntime()).TerminateTitle();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  CHECK(elapsed < 1500);
}

REX_TEST_CASE("threads: a stack of size 0 takes the process default", "[kernel][threads][stack]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 process = StateOf(c.GetRuntime()).GetTitleProcess();
    CHECK(c.Load32(process + 0x1C) == 0x10000);
    CHECK(StackSizeOf(c, 0) == 0x10000);
    c.Store32(process + 0x1C, 0x6000);
    CHECK(StackSizeOf(c, 0) == 0x6000);
    CHECK(StackSizeOf(c, 0x5001) == 0x6000);
    CHECK(StackSizeOf(c, 0x1000) == 0x4000);
    c.Store32(process + 0x1C, 0x10000);
  });
}

REX_TEST_CASE("threads: the guard page is invalid and the TLS block starts at the stack base",
              "[kernel][threads][stack]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 kthread = KThread(c);
    const u32 base = c.Load32(kthread + 0x5C);
    const u32 limit = c.Load32(kthread + 0x60);
    const u32 guard = (limit & ~0xFFFFu) - 0x10000;
    CHECK(c.Kernel("MmIsAddressValid", {guard}) == 0);
    CHECK(c.Kernel("MmIsAddressValid", {guard + 0xFFFF}) == 0);
    CHECK(c.Kernel("MmIsAddressValid", {limit}) == 1);
    CHECK(c.Kernel("MmIsAddressValid", {base - 4}) == 1);
    CHECK(c.Load32(c.GetContext().r13.u32) == base);
    CHECK(c.Load32(kthread + 0x68) == base);
  });
}

REX_TEST_CASE("threads: a guest stack counts against the budget while the thread runs",
              "[kernel][threads][stack]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    const u32 before = memory->GetTitlePages();
    auto used = std::make_shared<std::atomic<u32>>(0);
    const u32 handle = SpawnWithStack(
        c, 0x10000, [used, memory](Caller&) { used->store(memory->GetTitlePages()); });
    Join(c, handle);
    CHECK(used->load() - before >= 16);
    CHECK(used->load() - before <= 17);
    CHECK(WaitForTitlePagesAtMost(*memory, before + 1));
  });
}

REX_TEST_CASE("threads: ExCreateThread past the budget returns X_STATUS_NO_MEMORY",
              "[kernel][threads][stack]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    memory->SetBudget(memory->GetTitlePages() / 256 + 1);
    const u32 room = memory->GetBudgetPages() - memory->GetTitlePages();
    u32 filler = 0;
    if (room > 8) {
      CHECKED_ELSE(memory->LookupHeap(0x10000000)
                       ->Alloc((room - 8) * 4096, 4096,
                               rex::kernel::kMemoryAllocationReserve |
                                   rex::kernel::kMemoryAllocationCommit |
                                   rex::kernel::kMemoryAllocationTitle,
                               rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite,
                               false, &filler)) {
        FAIL_CHECK("the check above failed");
        return;
      }
    }
    const u32 handle_ptr = c.Alloc(4);
    CHECK(c.Kernel("ExCreateThread", {handle_ptr, 0x10000, 0, 0, Caller::start_thunk,
                                      Caller::RegisterBody([](Caller&) {}), 0}) == 0xC0000017);
    if (filler) {
      memory->LookupHeap(0x10000000)->Release(filler);
    }
    memory->SetBudget(480);
  });
}

REX_TEST_CASE(
    "threads: MmCreateKernelStack returns a counted stack and MmDeleteKernelStack frees it",
    "[kernel][threads][stack]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    const u32 before = memory->GetTitlePages();
    const u32 base = c.Kernel("MmCreateKernelStack", {0x4000, 0});
    CHECKED_ELSE(base != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("MmIsAddressValid", {base - 0x4000}) == 1);
    CHECK(memory->GetTitlePages() == before + 16);
    CHECK(c.Kernel("MmDeleteKernelStack", {base, base - 0x4000}) == 0);
    CHECK(memory->GetTitlePages() == before);
  });
}

REX_TEST_CASE("threads: MmDeleteKernelStack refuses a base that is not the top of a kernel stack",
              "[kernel][threads][stack]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 base = c.Kernel("MmCreateKernelStack", {0x4000, 0});
    CHECKED_ELSE(base != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(c.Kernel("MmDeleteKernelStack", {base - 0x1000, base - 0x4000}) ==
          rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("MmDeleteKernelStack", {base, base}) == rex::kernel::X_STATUS_INVALID_PARAMETER);
    CHECK(c.Kernel("MmIsAddressValid", {base - 0x4000}) == 1);
    CHECK(c.Kernel("MmDeleteKernelStack", {base, base - 0x4000}) == 0);
  });
}

REX_TEST_CASE("threads: exit writes the exit code, state 4, the exit time and the process count",
              "[kernel][threads][exit]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 process = StateOf(c.GetRuntime()).GetTitleProcess();
    const u32 count = c.Load32(process + 0x14);
    auto stage = std::make_shared<std::atomic<int>>(0);
    const u32 handle = c.Spawn([stage](Caller& t) {
      while (stage->load() == 0) {
        std::this_thread::yield();
      }
      t.Kernel("ExTerminateThread", {3});
    });
    const u32 kthread = ReferenceThreadObject(c, handle);
    CHECK(ExitCodeXAPI(c, kthread) == 0x103);
    CHECK(c.Load32(process + 0x14) == count + 1);
    stage->store(1);
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(ExitCodeXAPI(c, kthread) == 3);
    CHECK(c.Load8(kthread + 0x6C) == 4);
    CHECK(c.Load8(kthread + 0xBE) == 1);
    CHECK(Load64(c, kthread + 0x138) >= Load64(c, kthread + 0x130));
    CHECK(Load64(c, kthread + 0x138) != 0);
    CHECK(c.Load32(process + 0x14) == count);
    c.Kernel("ObDereferenceObject", {kthread});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("threads: a stop writes the same exit state before a waiter wakes",
              "[kernel][threads][exit]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 process = StateOf(c.GetRuntime()).GetTitleProcess();
    const u32 handle = c.Spawn([](Caller&) {}, 1);
    const u32 kthread = ReferenceThreadObject(c, handle);
    const u32 count = c.Load32(process + 0x14);
    auto seen = std::make_shared<std::atomic<u32>>(0);
    const u32 waiter = c.Spawn([handle, kthread, seen](Caller& w) {
      w.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, w.AllocQuad(-50000000)});
      seen->store(ExitCodeXAPI(w, kthread));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
      auto pin = c.GetRuntime().GetThreadRegistry().FindByHandle(handle);
      CHECKED_ELSE(pin) {
        FAIL_CHECK("the check above failed");
        return;
      }
      pin->RequestStop(9);
    }
    c.Kernel("NtResumeThread", {handle, 0});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {waiter, 1, 0, c.AllocQuad(-50000000)}) == 0);
    c.Kernel("NtClose", {waiter});
    CHECK(seen->load() == 9);
    CHECK(ExitCodeXAPI(c, kthread) == 9);
    CHECK(c.Load8(kthread + 0x6C) == 4);
    CHECK(c.Load8(kthread + 0xBE) == 1);
    CHECK(Load64(c, kthread + 0x138) != 0);
    CHECK(c.Load32(process + 0x14) == count - 1);
    c.Kernel("ObDereferenceObject", {kthread});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("threads: kernel time grows across a busy loop and a wait",
              "[kernel][threads][times]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 kthread = KThread(c);
    c.Kernel("NtYieldExecution");
    const u32 first = c.Load32(kthread + 0x58);
    const auto spun = SpinCPU(std::chrono::milliseconds(150));
    CHECK(spun >= std::chrono::milliseconds(150));
    const u32 event_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 event = c.Load32(event_ptr);
    c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, c.AllocQuad(-10000)});
    INFO("host thread CPU time " << spun.count() << " ms");
    CHECK(c.Load32(kthread + 0x58) - first >= 100);
    c.Kernel("NtClose", {event});
  });
}

REX_TEST_CASE("threads: a new thread starts on its creator's processor", "[kernel][threads][cpu]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.Load8(c.GetContext().r13.u32 + 0x10C) == 0);
    auto parent = std::make_shared<std::atomic<u32>>(0xFF);
    auto child = std::make_shared<std::atomic<u32>>(0xFF);
    const u32 handle = c.Spawn(
        [parent, child](Caller& t) {
          parent->store(t.Load8(t.GetContext().r13.u32 + 0x10C));
          const u32 inner = t.Spawn(
              [child](Caller& u) { child->store(u.Load8(u.GetContext().r13.u32 + 0x10C)); });
          t.Kernel("NtWaitForSingleObjectEx", {inner, 1, 0, t.AllocQuad(-50000000)});
          t.Kernel("NtClose", {inner});
        },
        0x10000000);
    Join(c, handle);
    CHECK(parent->load() == 4);
    CHECK(child->load() == 4);
  });
}

namespace {

/** Spends CPU time on the calling host thread until its CPU clock reaches at least the target. */
void BurnCPUUntil(std::chrono::milliseconds target) {
  while (rex::platform::GetCurrentThreadCPUTime() < target) {}
}

}  // namespace

REX_TEST_CASE("threads: kernel time at exit is the final CPU time", "[kernel][threads][times]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    struct Seen {
      std::atomic<u32> after_wait{0};
      std::atomic<u32> object{0};
    };
    auto seen = std::make_shared<Seen>();
    const u32 event = c.Alloc(0x10);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 handle = c.Spawn([seen, event](Caller& t) {
      auto* thread = rex::kernel::KernelThread::GetCallingThread();
      auto* object = thread->GetGuestObject<rex::kernel::X_KTHREAD>();
      seen->object.store(thread->GetGuestObject());
      BurnCPUUntil(std::chrono::milliseconds(50));
      t.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, t.AllocQuad(0)});
      seen->after_wait.store(object->kernel_time);
      BurnCPUUntil(std::chrono::milliseconds(70));
    });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    const u32 object = seen->object.load();
    REQUIRE(object != 0);
    CHECK(seen->after_wait.load() >= 50);
    const u32 at_exit = StateOf(c.GetRuntime())
                            .GetAddressSpace()
                            ->TranslateVirtual<rex::kernel::X_KTHREAD*>(object)
                            ->kernel_time;
    CHECK(at_exit >= 70);
    CHECK(at_exit >= seen->after_wait.load());
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("A new thread links its wait, timer and spare lists to themselves",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* object =
        rex::kernel::KernelThread::GetCallingThread()->GetGuestObject<rex::kernel::X_KTHREAD>();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    for (auto* list :
         {&object->wait_timeout_block.wait_list_entry, &object->timer_list, &object->unk_154}) {
      const rex::u32 address = rex::kernel::GuestListAddress(list, memory);
      CHECK(list->flink_ptr == address);
      CHECK(list->blink_ptr == address);
    }
  });
}

namespace {

u32 CPUOfThreadCreatedWith(Caller& c, u32 creation_flags) {
  auto cpu = std::make_shared<std::atomic<u32>>(0xFF);
  const u32 handle = c.Spawn(
      [cpu](Caller&) { cpu->store(rex::kernel::KernelThread::GetCallingThread()->GetActiveCPU()); },
      creation_flags);
  Join(c, handle);
  return cpu->load();
}

u32 CPUAfterSetAffinity(Caller& c, u32 affinity) {
  auto* thread = rex::kernel::KernelThread::GetCallingThread();
  const u32 object = thread->GetGuestObject();
  c.Kernel("KeSetAffinityThread", {object, affinity, 0});
  return thread->GetActiveCPU();
}

}  // namespace

REX_TEST_CASE("A rejected creation mask still creates the thread on its initial processor",
              "[kernel][threads][affinity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 creator = rex::kernel::KernelThread::GetCallingThread()->GetActiveCPU();
    CHECK(CPUOfThreadCreatedWith(c, 0xC0000000) == creator);
    CHECK(CPUOfThreadCreatedWith(c, 0x80000000) == creator);
  });
}

REX_TEST_CASE("A creation mask with several bits picks the highest processor",
              "[kernel][threads][affinity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 creator = rex::kernel::KernelThread::GetCallingThread()->GetActiveCPU();
    CHECK(CPUOfThreadCreatedWith(c, 0x28000000) == 5);
    CHECK(CPUOfThreadCreatedWith(c, 0x3F000000) == 5);
    CHECK(CPUOfThreadCreatedWith(c, 0xFF000000) == creator);
    CHECK(CPUOfThreadCreatedWith(c, 0x60000000) == creator);
  });
}

REX_TEST_CASE(
    "KeSetAffinityThread picks the highest set bit and rejects masks past the 6 hardware threads",
    "[kernel][threads][affinity]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(CPUAfterSetAffinity(c, 0x04) == 2);
    CHECK(CPUAfterSetAffinity(c, 0xC0) == 2);
    CHECK(CPUAfterSetAffinity(c, 0x00) == 2);
    CHECK(c.Kernel("KeSetAffinityThread",
                   {rex::kernel::KernelThread::GetCallingThread()->GetGuestObject(), 0xC0, 0}) ==
          0xC000000D);
    CHECK(CPUAfterSetAffinity(c, 0x3F) == 5);
    CHECK(CPUAfterSetAffinity(c, 0x0A) == 3);
    CHECK(CPUAfterSetAffinity(c, 0xFF) == 3);
    CHECK(CPUAfterSetAffinity(c, 0x40) == 3);
  });
}

namespace {

std::string NameAfterSetThreadNameRecord(Caller& c, u32 type, u32 name) {
  const u32 record = c.Alloc(0x50);
  c.Store32(record, 0x406D1388);
  c.Store32(record + 16, 4);
  c.Store32(record + 20, type);
  c.Store32(record + 24, name);
  c.Store32(record + 28, 0xFFFFFFFF);
  c.Kernel("RtlRaiseException", {record});
  return rex::kernel::KernelThread::GetCallingThread()->GetName();
}

}  // namespace

REX_TEST_CASE("A thread name entry of another type leaves the thread name alone",
              "[kernel][threads][name]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 name = c.AllocString("Worker");
    const std::string before = rex::kernel::KernelThread::GetCallingThread()->GetName();
    CHECK(NameAfterSetThreadNameRecord(c, 0x2000, name) == before);
    CHECK(NameAfterSetThreadNameRecord(c, 0x1000, name).rfind("Worker", 0) == 0);
  });
}

REX_TEST_CASE("A thread name without a terminator is cut at a fixed length",
              "[kernel][threads][name]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 name = c.AllocString(std::string(2000, 'A'));
    const std::string applied = NameAfterSetThreadNameRecord(c, 0x1000, name);
    CHECK(applied.rfind(std::string(256, 'A') + " (", 0) == 0);
  });
}

#if !REX_PLATFORM_WIN32
REX_TEST_CASE("RtlRaiseException logs the record of an exception it does not handle",
              "[kernel][threads][exception]") {
  KernelFixture fixture;
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 record = c.Alloc(0x50);
    c.Store32(record, 0xC0000017);
    c.Store32(record + 4, 1);
    c.Store32(record + 12, 0x82000100);
    c.Store32(record + 16, 2);
    c.Store32(record + 20, 0x11);
    c.Store32(record + 24, 0xABCDEF01);
    c.Kernel("RtlRaiseException", {record});
  });
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.level == rex::log::Level::kError &&
           entry.text ==
               "RtlRaiseException: code C0000017, flags 00000001, address 82000100, parameters "
               "[00000011 ABCDEF01]";
  }));
}
#endif

REX_TEST_CASE("XamTaskSchedule returns a task handle that XamTaskCloseHandle closes", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto release = std::make_shared<std::promise<void>>();
    auto finished = std::make_shared<std::promise<void>>();
    std::shared_future<void> released = release->get_future().share();
    std::future<void> done = finished->get_future();
    const u32 handle_ptr = c.Alloc(4);
    c.Store32(handle_ptr, 0xFFFFFFFF);
    REQUIRE(c.XAM("XamTaskSchedule",
                  {Caller::start_thunk, Caller::RegisterBody([released, finished](Caller&) {
                     released.wait();
                     finished->set_value();
                   }),
                   0, handle_ptr}) == rex::kernel::X_STATUS_SUCCESS);
    const u32 handle = c.Load32(handle_ptr);
    const u32 object_ptr = c.Alloc(4);
    CHECK(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) ==
          rex::kernel::X_STATUS_SUCCESS);
    c.Kernel("ObDereferenceObject", {c.Load32(object_ptr)});

    CHECK(c.XAM("XamTaskCloseHandle", {handle}) == rex::kernel::X_STATUS_SUCCESS);
    CHECK(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) ==
          rex::kernel::X_STATUS_INVALID_HANDLE);
    CHECK(c.XAM("XamTaskCloseHandle", {handle}) == rex::kernel::X_STATUS_INVALID_HANDLE);
    CHECK(c.XAM("XamTaskCloseHandle", {rex::kernel::kHandleBase + 0x00FFFFFC}) ==
          rex::kernel::X_STATUS_INVALID_HANDLE);

    release->set_value();
    CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  });
}

REX_TEST_CASE("threads: the current thread pseudo handle works after the creation handle closed",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    auto finished = std::make_shared<std::promise<void>>();
    auto done = finished->get_future();
    const u32 handle = c.Spawn([gate, finished](Caller& t) {
      gate.wait();
      const u32 copy_ptr = t.Alloc(4);
      const u32 object_ptr = t.Alloc(4);
      CHECK(t.Kernel("NtDuplicateObject", {0xFFFFFFFE, copy_ptr, 0}) == 0);
      CHECK(t.Kernel("ObReferenceObjectByHandle", {0xFFFFFFFE, 0, object_ptr}) == 0);
      CHECK(t.Load32(object_ptr) == KThread(t));
      t.Kernel("ObDereferenceObject", {t.Load32(object_ptr)});
      CHECK(t.Kernel("NtResumeThread", {0xFFFFFFFE, t.Alloc(4)}) == 0);
      CHECK(t.Kernel("NtClose", {t.Load32(copy_ptr)}) == 0);
      finished->set_value();
    });
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    release->set_value();
    CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  });
}

REX_TEST_CASE("threads: closing the current thread pseudo handle leaves the creation handle open",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = c.Spawn([](Caller& t) { CHECK(t.Kernel("NtClose", {0xFFFFFFFE}) == 0); });
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("threads: an APC for an ended thread is rejected and takes no pool memory",
              "[kernel][threads][apc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(+[](PPCContext& ctx, u8*) { ctx.r3.u64 = 0; }, 0);
    const u32 handle = c.Spawn([](Caller&) {});
    CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
    const u32 object_ptr = c.Alloc(4);
    CHECK(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0);
    const u32 apc = c.Alloc(rex::kernel::XAPC::kSize);
    c.Kernel("KeInitializeApc", {apc, c.Load32(object_ptr), routine, 0, routine, 1, 0});
    CHECK(c.Kernel("KeInsertQueueApc", {apc, 0, 0, 0}) == 0);

    CHECK(c.Kernel("NtQueueApcThread", {handle, routine, 0, 0, 0}) ==
          rex::kernel::X_STATUS_UNSUCCESSFUL);
    const u32 used = memory->GetTitlePages();
    for (u32 i = 0; i < 2000; ++i) {
      c.Kernel("NtQueueApcThread", {handle, routine, 0, 0, 0});
    }
    CHECK(memory->GetTitlePages() == used);

    c.Kernel("ObDereferenceObject", {c.Load32(object_ptr)});
    c.Kernel("NtClose", {handle});
  });
}

REX_TEST_CASE("threads: ExCreateThread with no handle pointer leaves the thread no handle",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 id_ptr = c.Alloc(4);
    auto ran = std::make_shared<std::promise<void>>();
    auto done = ran->get_future();
    const u32 body = Caller::RegisterBody([ran](Caller&) { ran->set_value(); });
    REQUIRE(c.Kernel("ExCreateThread", {0, 0x10000, id_ptr, 0, Caller::start_thunk, body, 1}) == 0);
    auto thread = c.GetRuntime().GetThreadRegistry().Find(c.Load32(id_ptr));
    REQUIRE(thread);
    {
      const auto object = c.GetRuntime().GetObjectTable().GetByAddress(thread->GetGuestObject());
      REQUIRE(object);
      CHECK(object.GetKernelObject().handles.empty());
    }
    CHECK(thread->Resume() == rex::kernel::X_STATUS_SUCCESS);
    CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  });
}

REX_TEST_CASE("threads: ObDereferenceObject frees a thread ExCreateThread returned as an object",
              "[kernel][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 object_ptr = c.Alloc(4);
    const u32 id_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("ExCreateThread", {object_ptr, 0x10000, id_ptr, 0, Caller::start_thunk,
                                             Caller::RegisterBody([](Caller&) {}), 0x80}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 object = c.Load32(object_ptr);
    REQUIRE(object != 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {object, 0, 0, 0, c.AllocQuad(-50000000)}) == 0);
    auto& table = c.GetRuntime().GetObjectTable();
    CHECK(table.GetByAddress(object));
    c.Kernel("ObDereferenceObject", {object});
    CHECK_FALSE(table.GetByAddress(object));
    CHECK_FALSE(c.GetRuntime().GetThreadRegistry().Find(c.Load32(id_ptr)));
  });
}
