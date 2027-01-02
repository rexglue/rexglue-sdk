/**
 * @file        tests/unit/kernel/overlapped_test.cpp
 * @brief       Overlapped request completion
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
#include <cstddef>
#include <future>
#include <memory>
#include <thread>

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/types/io.h>
#include <rex/platform/thread.h>

#include "kernel_fixture.h"
#include "kernel/dispatcher.h"
#include "kernel/title_state.h"
#include "thread_wait_state.h"

using rex::kernel::XOVERLAPPED;
using rex::test::Caller;
using rex::test::KernelFixture;

REX_TEST_CASE("Complete writes the result, the extended error and the length", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .Complete(overlapped,
                  {.result = rex::kernel::X_ERROR_SUCCESS, .extended_error = 5, .length = 64});
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, result)) == rex::kernel::X_ERROR_SUCCESS);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 64);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) == 5);
  });
}

namespace {

template <typename Ready>
void SpinUntil(Ready ready) {
  constexpr u32 kSpins = 256;
  u32 spins = 0;
  while (!ready()) {
    if (++spins == kSpins) {
      spins = 0;
      std::this_thread::yield();
    }
  }
}

}  // namespace

REX_TEST_CASE("Complete derives the extended error and the length from a failure", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .Complete(overlapped, {.result = rex::kernel::X_ERROR_NO_SUCH_USER});
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_NO_SUCH_USER);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0xFFFFFFFF);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
            rex::kernel::X_ERROR_NO_SUCH_USER);
  });
}

REX_TEST_CASE("CompleteDeferred writes an explicit length on a failure", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime()).GetOverlappedDispatcher().CompleteDeferred(overlapped, [] {
      return rex::kernel::OverlappedResult{.result = rex::kernel::X_ERROR_FUNCTION_FAILED,
                                           .length = 0};
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
               rex::kernel::X_ERROR_IO_PENDING &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_FUNCTION_FAILED);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
            rex::kernel::X_ERROR_FUNCTION_FAILED);
  });
}

REX_TEST_CASE("XamGetOverlappedResult sees the event set once the result is complete", "[kernel]") {
  constexpr u32 kRounds = 20000;
  constexpr u32 kQuit = 0xFFFFFFFF;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(handle_ptr);
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    const u32 length = c.Alloc(4);
    const u32 poll = c.AllocQuad(0);
    c.Store32(overlapped + offsetof(XOVERLAPPED, event), event);

    std::atomic<u32> go{0};
    std::atomic<u32> completed{0};
    const u32 completer = c.Spawn([&](Caller& s) {
      u32 seen = 0;
      for (;;) {
        SpinUntil([&] { return go.load(std::memory_order_acquire) != seen; });
        const u32 round = go.load(std::memory_order_acquire);
        if (round == kQuit) {
          return;
        }
        seen = round;
        s.XAM("XMsgCompleteIORequest", {overlapped, 0, 0, 8});
        completed.store(round, std::memory_order_release);
      }
    });

    u32 wrong = 0;
    u32 unset = 0;
    // A busy host runs fewer rounds.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (u32 round = 1; round <= kRounds && std::chrono::steady_clock::now() < deadline; ++round) {
      c.Store32(overlapped + offsetof(XOVERLAPPED, result), rex::kernel::X_ERROR_IO_PENDING);
      c.Kernel("NtClearEvent", {event});
      go.store(round, std::memory_order_release);
      SpinUntil([&] {
        return c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) !=
               rex::kernel::X_ERROR_IO_PENDING;
      });
      if (c.XAM("XamGetOverlappedResult", {overlapped, length, 0}) != 0) {
        ++wrong;
      }
      if (c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, poll}) != 0) {
        ++unset;
      }
      while (completed.load(std::memory_order_acquire) != round) {
        std::this_thread::yield();
      }
    }
    go.store(kQuit, std::memory_order_release);
    Join(c, completer);
    CHECK(wrong == 0);
    CHECK(unset == 0);
  });
}

REX_TEST_CASE("The completion routine runs on a thread whose creation handle is closed",
              "[kernel]") {
  static std::atomic<u32> g_routine_calls;
  g_routine_calls = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 routine = StateOf(c.GetRuntime())
                            .GetFunctionDispatcher()
                            ->AllocateThunk(
                                +[](PPCContext& ctx, u8*) {
                                  ++g_routine_calls;
                                  ctx.r3.u64 = 0;
                                },
                                0);
    auto release = std::make_shared<std::promise<void>>();
    auto gate = release->get_future().share();
    auto finished = std::make_shared<std::promise<void>>();
    auto done = finished->get_future();
    const u32 handle = c.Spawn([gate, finished, routine](Caller& t) {
      gate.wait();
      const u32 overlapped = t.Alloc(sizeof(XOVERLAPPED));
      t.Store32(overlapped + offsetof(XOVERLAPPED, completion_routine), routine);
      StateOf(t.GetRuntime())
          .GetOverlappedDispatcher()
          .Complete(overlapped, {.result = rex::kernel::X_ERROR_SUCCESS});
      t.Kernel("KeDelayExecutionThread", {1, 1, t.AllocQuad(-10000)});
      finished->set_value();
    });
    CHECK(c.Kernel("NtClose", {handle}) == 0);
    release->set_value();
    CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(g_routine_calls == 1);
  });
}

REX_TEST_CASE("XamGetOverlappedResult reports a pending block as incomplete without a wait",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 1}) == 0);
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    c.Store32(overlapped + offsetof(XOVERLAPPED, result), rex::kernel::X_ERROR_IO_PENDING);
    c.Store32(overlapped + offsetof(XOVERLAPPED, event), c.Load32(handle_ptr));
    CHECK(c.XAM("XamGetOverlappedResult", {overlapped, 0, 0}) ==
          rex::kernel::X_ERROR_IO_INCOMPLETE);
  });
}

REX_TEST_CASE("XMsgCancelIORequest with wait returns after a pending block completes", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 signaled = c.Load32(handle_ptr);
    REQUIRE(c.Kernel("NtSetEvent", {signaled, 0}) == 0);
    for (const u32 event : {0u, signaled}) {
      CAPTURE(event);
      const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
      c.Store32(overlapped + offsetof(XOVERLAPPED, event), event);
      StateOf(c.GetRuntime()).GetOverlappedDispatcher().CompleteDeferred(overlapped, [] {
        return rex::kernel::OverlappedResult{.result = rex::kernel::X_ERROR_SUCCESS, .length = 8};
      });
      CHECK(c.XAM("XMsgCancelIORequest", {overlapped, 1}) == 0);
      CHECK(c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_SUCCESS);
      CHECK(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 8);
    }
    CHECK(c.Kernel("NtClose", {signaled}) == 0);
  });
}

REX_TEST_CASE("XMsgCancelIORequest with wait ends when the dispatcher stops", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    c.Store32(overlapped + offsetof(XOVERLAPPED, result), rex::kernel::X_ERROR_IO_PENDING);
    std::atomic<u32> id{0};
    const u32 canceler = c.Spawn([&id, overlapped](Caller& s) {
      id.store(rex::platform::GetCallerSystemThreadID());
      id.notify_one();
      s.XAM("XMsgCancelIORequest", {overlapped, 1});
    });
    id.wait(0);
    CHECK(rex::test::WaitUntilThreadWaitsOnObject(id.load()));
    static_cast<rex::kernel::Dispatcher&>(StateOf(c.GetRuntime()).GetOverlappedDispatcher())
        .RequestStop();
    Join(c, canceler);
  });
}
