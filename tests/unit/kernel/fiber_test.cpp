/**
 * @file        tests/unit/kernel/fiber_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csetjmp>
#include <cstring>
#include <functional>
#include <thread>

#include <rex/platform/lock_order.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_state.h>
#include <rex/ppc/hook.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/seh.h>
#include <rex/ppc/stack.h>

#include "kernel_fixture.h"
#include "kernel/guest_stack.h"
#include "kernel/title_state.h"

extern "C" void rexshim_ConvertThreadToFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_ConvertFiberToThread(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_CreateFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_DeleteFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_SwitchToFiber(PPCContext& ctx, rex::u8* base);

using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::Caller;
using rex::test::Join;
using rex::test::KernelFixture;

namespace {

std::atomic<int> g_violations{0};

void CountViolation(rex::platform::LockRank, rex::platform::LockRank) {
  ++g_violations;
}

constexpr PPCRegister PPCContext::* kGPRs[] = {
    &PPCContext::r14, &PPCContext::r15, &PPCContext::r16, &PPCContext::r17, &PPCContext::r18,
    &PPCContext::r19, &PPCContext::r20, &PPCContext::r21, &PPCContext::r22, &PPCContext::r23,
    &PPCContext::r24, &PPCContext::r25, &PPCContext::r26, &PPCContext::r27, &PPCContext::r28,
    &PPCContext::r29, &PPCContext::r30, &PPCContext::r31};

constexpr PPCRegister PPCContext::* kFPRs[] = {
    &PPCContext::f14, &PPCContext::f15, &PPCContext::f16, &PPCContext::f17, &PPCContext::f18,
    &PPCContext::f19, &PPCContext::f20, &PPCContext::f21, &PPCContext::f22, &PPCContext::f23,
    &PPCContext::f24, &PPCContext::f25, &PPCContext::f26, &PPCContext::f27, &PPCContext::f28,
    &PPCContext::f29, &PPCContext::f30, &PPCContext::f31};

constexpr PPCVRegister PPCContext::* kVRs[] = {&PPCContext::v14, &PPCContext::v31, &PPCContext::v64,
                                               &PPCContext::v95, &PPCContext::v127};

u32 g_main_fiber = 0;
std::atomic<u32> g_fiber_kthread{0};

void Fill(PPCContext& ctx, u64 gpr, rex::f64 fpr, u8 vr) {
  for (const auto reg : kGPRs) {
    (ctx.*reg).u64 = gpr;
  }
  for (const auto reg : kFPRs) {
    (ctx.*reg).f64 = fpr;
  }
  for (const auto reg : kVRs) {
    std::memset(&(ctx.*reg), vr, sizeof(PPCVRegister));
  }
}

void FiberBody(PPCContext& ctx, u8* base) {
  g_fiber_kthread = Caller(ctx, base, rex::kernel::GetCurrentRuntime()).Load32(ctx.r13.u32 + 0x100);
  Fill(ctx, 0xBAD, -1.0, 0xEE);
  ctx.SetCR(0x12345678);
  ctx.lr = 0x8200BEEF;
  ctx.fpscr.StoreToHost(rex::ppc::kRoundUp);
  ctx.r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(ctx, base);
}

u32 g_detour_fiber = 0;
u32 g_outer_originals = 0;
bool g_fiber_started_clean = false;

}  // namespace

extern "C" void __imp__FiberDetourOuter(PPCContext&, u8*) {
  ++g_outer_originals;
}
extern "C" void __imp__FiberDetourInner(PPCContext&, u8*) {}

REX_DETOUR(FiberDetourInner, void, (u32 value)) {
  const rex::ppc::BoundContext bound = rex::ppc::GetBoundContext();
  g_fiber_started_clean = bound.ctx->stack_frame == nullptr &&
                          rex::ppc::detail::GetCallingThread().detour_frame->previous == nullptr;
  const rex::ppc::StackFrame frame(*bound.ctx, bound.base);
  bound.ctx->r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(*bound.ctx, bound.base);
  original(value);
}

REX_DETOUR(FiberDetourOuter, void, (u32 value)) {
  const rex::ppc::BoundContext bound = rex::ppc::GetBoundContext();
  const auto& calling = rex::ppc::detail::GetCallingThread();
  const auto* const thread_detour = calling.detour_frame;
  const auto* const context_detour = bound.ctx->detour_frame;
  const rex::ppc::StackFrame frame(*bound.ctx, bound.base);
  bound.ctx->r3.u64 = g_detour_fiber;
  rexshim_SwitchToFiber(*bound.ctx, bound.base);
  CHECK(calling.detour_frame == thread_detour);
  CHECK(bound.ctx->detour_frame == context_detour);
  CHECK(bound.ctx->stack_frame == &frame);
  original(value);
}

namespace {

void DetourFiberBody(PPCContext& ctx, u8* base) {
  FiberDetourInner(ctx, base);
}

}  // namespace

REX_TEST_CASE("fibers: a switch away and back keeps the nonvolatile state", "[kernel][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    g_main_fiber = ctx.r3.u32;
    CHECKED_ELSE(g_main_fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }

    const u32 body = StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&FiberBody, 0);
    CHECKED_ELSE(body != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 used = memory->GetTitlePages();
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    const u32 fiber = ctx.r3.u32;
    CHECKED_ELSE(fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(memory->GetTitlePages() == used + 16);

    Fill(ctx, 0x1234, 3.25, 0x5A);
    ctx.SetCR(0x89ABCDEF);
    ctx.lr = 0x82001234;
    ctx.fpscr.StoreToHost(rex::ppc::kRoundDown);
    ctx.r3.u64 = fiber;
    rexshim_SwitchToFiber(ctx, base);

    for (const auto reg : kGPRs) {
      CHECK((ctx.*reg).u64 == 0x1234);
    }
    for (const auto reg : kFPRs) {
      CHECK((ctx.*reg).f64 == 3.25);
    }
    for (const auto reg : kVRs) {
      CHECK((ctx.*reg).u64[0] == 0x5A5A5A5A5A5A5A5Aull);
      CHECK((ctx.*reg).u64[1] == 0x5A5A5A5A5A5A5A5Aull);
    }
    CHECK(ctx.GetCR() == 0x89ABCDEF);
    CHECK(ctx.lr == 0x82001234);
    CHECK(ctx.fpscr.LoadFromHost() == rex::ppc::kRoundDown);
    CHECK(g_fiber_kthread == c.Load32(ctx.r13.u32 + 0x100));

    ctx.r3.u64 = fiber;
    rexshim_DeleteFiber(ctx, base);
    CHECK(memory->GetTitlePages() == used);
    rexshim_ConvertFiberToThread(ctx, base);
    ctx.fpscr.StoreToHost(rex::ppc::kRoundNearest);
  });
}

REX_TEST_CASE("fibers: detour and stack frames stay with their fiber", "[kernel][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    u8* base = StateOf(c.GetRuntime()).GetAddressSpace()->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    g_main_fiber = ctx.r3.u32;
    REQUIRE(g_main_fiber != 0);
    const u32 body =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&DetourFiberBody, 0);
    REQUIRE(body != 0);
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    g_detour_fiber = ctx.r3.u32;
    REQUIRE(g_detour_fiber != 0);

    g_outer_originals = 0;
    g_fiber_started_clean = false;
    ctx.r3.u64 = 1;
    FiberDetourOuter(ctx, base);

    CHECK(g_fiber_started_clean);
    CHECK(g_outer_originals == 1);
    CHECK(ctx.detour_frame == nullptr);
    CHECK(ctx.stack_frame == nullptr);

    ctx.r3.u64 = g_detour_fiber;
    rexshim_DeleteFiber(ctx, base);
    rexshim_ConvertFiberToThread(ctx, base);
  });
}

REX_TEST_CASE("fibers: ResolveGuestStackSize allows 12 KB fiber stacks", "[kernel][fibers]") {
  CHECK(rex::kernel::ResolveGuestStackSize(0x2000, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0x10000, 12 * 1024) == 0x10000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x3001, 0x10000, 12 * 1024) == 0x4000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x2FFF, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x3000, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x4000, 0x10000, 12 * 1024) == 0x4000);
  CHECK(rex::kernel::ResolveGuestStackSize(1, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0x1000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0, 12 * 1024) == 0x10000);
}

REX_TEST_CASE("Teardown frees a fiber context in a physical heap without breaking the lock order",
              "[kernel][fibers][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  rex::platform::LockOrderHandler previous = nullptr;
  {
    KernelFixture fixture;
    fixture.RunOnGuestThread([](Caller& c) {
      const u32 context = StateOf(c.GetRuntime())
                              .GetAddressSpace()
                              ->Alloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
      REQUIRE(context != 0);
      c.GetRuntime().GetThreadRegistry().RegisterFiber(
          context, rex::kernel::GuestFiber{nullptr, 0, context, 0, true});
    });
    previous = rex::platform::SetLockOrderHandler(&CountViolation);
  }
  rex::platform::SetLockOrderHandler(previous);
  CHECK(g_violations == 0);
}

namespace {

u32 g_own_fiber = 0;
bool g_fiber_went_on = false;
u32 g_converted_again = 0;

/** Returns a new fiber of the calling thread that runs a function. */
u32 CreateFiberFor(Caller& c, PPCFunc* body) {
  PPCContext& ctx = c.GetContext();
  const u32 thunk = StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(body, 0);
  REQUIRE(thunk != 0);
  ctx.r3.u64 = 0;
  ctx.r4.u64 = thunk;
  ctx.r5.u64 = 0;
  rexshim_CreateFiber(ctx, c.GetBase());
  return ctx.r3.u32;
}

void DeleteThreadFiberBody(PPCContext& ctx, u8* base) {
  ctx.r3.u64 = g_main_fiber;
  rexshim_DeleteFiber(ctx, base);
  g_fiber_went_on = true;
  ctx.r3.u64 = g_own_fiber;
  rexshim_DeleteFiber(ctx, base);
}

void ConvertedBody(PPCContext& ctx, u8* base) {
  Caller c(ctx, base, rex::kernel::GetCurrentRuntime());
  rexshim_ConvertFiberToThread(ctx, base);
  g_fiber_went_on = ctx.r3.u32 == 1 && c.Alloc(4) != 0;
  ctx.r3.u64 = 0;
  rexshim_ConvertThreadToFiber(ctx, base);
  g_converted_again = ctx.r3.u32;
  ctx.r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(ctx, base);
  rexshim_ConvertFiberToThread(ctx, base);
  c.Kernel("ExTerminateThread", {0});
}

void SwitchBackBody(PPCContext& ctx, u8* base) {
  ctx.r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(ctx, base);
}

}  // namespace

REX_TEST_CASE("fibers: a thread ends after a created fiber deleted the thread fiber",
              "[kernel][fibers]") {
  g_fiber_went_on = false;
  KernelFixture fixture;
  bool returned = false;
  fixture.RunUntilGuestThreadEnds([&returned](Caller& c) {
    PPCContext& ctx = c.GetContext();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, c.GetBase());
    g_main_fiber = ctx.r3.u32;
    g_own_fiber = CreateFiberFor(c, &DeleteThreadFiberBody);
    REQUIRE(g_own_fiber != 0);
    ctx.r3.u64 = g_own_fiber;
    rexshim_SwitchToFiber(ctx, c.GetBase());
    returned = true;
  });
  CHECK(g_fiber_went_on);
  CHECK_FALSE(returned);
  auto& registry = fixture.GetRuntime().GetThreadRegistry();
  CHECK_FALSE(registry.FindFiber(g_main_fiber));
  CHECK_FALSE(registry.FindFiber(g_own_fiber));
}

REX_TEST_CASE("fibers: ConvertFiberToThread on a created fiber keeps the thread running on it",
              "[kernel][fibers]") {
  g_fiber_went_on = false;
  g_converted_again = 0;
  KernelFixture fixture;
  fixture.RunUntilGuestThreadEnds([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, c.GetBase());
    g_main_fiber = ctx.r3.u32;
    g_own_fiber = CreateFiberFor(c, &ConvertedBody);
    REQUIRE(g_own_fiber != 0);
    ctx.r3.u64 = g_own_fiber;
    rexshim_SwitchToFiber(ctx, c.GetBase());
    ctx.r3.u64 = g_own_fiber;
    rexshim_SwitchToFiber(ctx, c.GetBase());
  });
  CHECK(g_fiber_went_on);
  CHECK(g_converted_again == g_own_fiber);
  CHECK_FALSE(fixture.GetRuntime().GetThreadRegistry().FindFiber(g_own_fiber));
}

REX_TEST_CASE("fibers: fibers created, deleted and converted again keep the heap use equal",
              "[kernel][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    auto* heap = memory->LookupHeapByType(false, 4096);
    auto& registry = c.GetRuntime().GetThreadRegistry();
    auto* thread = rex::kernel::KernelThread::GetCallingThread();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, c.GetBase());
    const auto* const host_fiber = thread->GetMainFiber();
    rexshim_ConvertFiberToThread(ctx, c.GetBase());
    CHECK(thread->GetMainFiber() == host_fiber);
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, c.GetBase());
    g_main_fiber = ctx.r3.u32;
    REQUIRE(g_main_fiber != 0);
    CHECKED_ELSE(registry.FindFiber(g_main_fiber)) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(registry.FindFiber(g_main_fiber)->host_fiber == host_fiber);

    const u32 body =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&SwitchBackBody, 0);
    const auto create = [&] {
      ctx.r3.u64 = 0;
      ctx.r4.u64 = body;
      ctx.r5.u64 = 0;
      rexshim_CreateFiber(ctx, c.GetBase());
      return ctx.r3.u32;
    };
    const u32 first = create();
    REQUIRE(first != 0);
    ctx.r3.u64 = first;
    rexshim_SwitchToFiber(ctx, c.GetBase());
    ctx.r3.u64 = first;
    rexshim_DeleteFiber(ctx, c.GetBase());

    const u32 title_pages = memory->GetTitlePages();
    const u32 unreserved = heap->GetUnreservedPageCount();
    for (u32 i = 0; i < 100; ++i) {
      const u32 fiber = create();
      REQUIRE(fiber != 0);
      ctx.r3.u64 = fiber;
      rexshim_DeleteFiber(ctx, c.GetBase());
    }
    CHECK(memory->GetTitlePages() == title_pages);
    CHECK(heap->GetUnreservedPageCount() == unreserved);
    rexshim_ConvertFiberToThread(ctx, c.GetBase());
  });
}

namespace {

constexpr u32 kJumpAddress = 0x82000100;

/** What a fiber reads about itself once a second thread continued it. */
struct ContinuedFiber {
  bool registers;
  bool cr;
  bool lr;
  bool rounding;
  bool r13;
  bool kthread;
  bool context;
  bool detour;
  u32 originals;
};

ContinuedFiber g_continued{};
u32 g_moved_fiber = 0;
u32 g_second_pcr = 0;
u32 g_second_kthread = 0;
u32 g_switch_back = 0;
u32 g_trap_r13 = 0;
u32 g_call_r13 = 0;
bool g_jumped = false;

bool IsFilled(const PPCContext& ctx, u64 gpr, rex::f64 fpr, u8 vr) {
  const u64 lane = vr * 0x0101010101010101ull;
  return std::ranges::all_of(kGPRs, [&](auto reg) { return (ctx.*reg).u64 == gpr; }) &&
         std::ranges::all_of(kFPRs, [&](auto reg) { return (ctx.*reg).f64 == fpr; }) &&
         std::ranges::all_of(kVRs, [&](auto reg) {
           return (ctx.*reg).u64[0] == lane && (ctx.*reg).u64[1] == lane;
         });
}

}  // namespace

extern "C" void __imp__FiberMigrate(PPCContext&, u8*) {
  ++g_continued.originals;
}

REX_DETOUR(FiberMigrate, void, (u32 value)) {
  const rex::ppc::BoundContext bound = rex::ppc::GetBoundContext();
  const auto* const frame = rex::ppc::detail::ReloadCallingThread().detour_frame;
  bound.ctx->r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(*bound.ctx, bound.base);
  g_continued.detour = rex::ppc::detail::ReloadCallingThread().detour_frame == frame;
  original(value);
}

namespace {

void MigratingBody(PPCContext& ctx, u8* base) {
  Fill(ctx, 0xBAD, -1.0, 0xEE);
  ctx.SetCR(0x12345678);
  ctx.lr = 0x82000200;
  ctx.fpscr.StoreToHost(rex::ppc::kRoundUp);
  ctx.r3.u64 = 1;
  FiberMigrate(ctx, base);

  Caller c(ctx, base, rex::kernel::GetCurrentRuntime());
  g_continued.registers = IsFilled(ctx, 0xBAD, -1.0, 0xEE);
  g_continued.cr = ctx.GetCR() == 0x12345678;
  g_continued.lr = ctx.lr == 0x82000200;
  g_continued.rounding = ctx.fpscr.LoadFromHost() == rex::ppc::kRoundUp;
  g_continued.r13 = ctx.r13.u32 == g_second_pcr;
  g_continued.kthread = c.Load32(ctx.r13.u32 + 0x100) == g_second_kthread;
  g_continued.context = &ctx == rex::kernel::ThreadState::Get()->GetContext() &&
                        &ctx == rex::ppc::GetBoundContext().ctx;
}

void TrappingBody(PPCContext& ctx, u8*) {
  StateOf(rex::kernel::GetCurrentRuntime())
      .GetFunctionDispatcher()
      ->ExecuteTrap(rex::kernel::ThreadState::Get(), g_switch_back, nullptr, 0);
  g_trap_r13 = ctx.r13.u32;
}

void CallingBody(PPCContext& ctx, u8* base) {
  if (setjmp(rex::ppc::GetJumpBuffer(kJumpAddress)) == 0) {
    rex::ppc::Call<void>(ctx, base, TrappingBody);
    g_call_r13 = ctx.r13.u32;
    rex::ppc::LongJump(kJumpAddress, 1);
  }
  g_jumped = true;
}

void TerminatingBody(PPCContext& ctx, u8* base) {
  SwitchBackBody(ctx, base);
  Caller(ctx, base, rex::kernel::GetCurrentRuntime()).Kernel("ExTerminateThread", {0});
}

/**
 * Runs a new fiber on one guest thread until it switches back, then runs a body on a second thread
 * that the first one waits for. The second thread is a fiber and continues g_moved_fiber.
 */
void ContinueOnSecondThread(Caller& c, PPCFunc* body, const std::function<void(Caller&)>& second) {
  Join(c, c.Spawn([body, second](Caller& first) {
    PPCContext& ctx = first.GetContext();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, first.GetBase());
    g_main_fiber = ctx.r3.u32;
    g_moved_fiber = CreateFiberFor(first, body);
    REQUIRE(g_moved_fiber != 0);
    ctx.r3.u64 = g_moved_fiber;
    rexshim_SwitchToFiber(ctx, first.GetBase());
    Join(first, first.Spawn([second](Caller& t) {
      PPCContext& other = t.GetContext();
      other.r3.u64 = 0;
      rexshim_ConvertThreadToFiber(other, t.GetBase());
      g_main_fiber = other.r3.u32;
      g_second_pcr = other.r13.u32;
      g_second_kthread = t.Load32(other.r13.u32 + 0x100);
      second(t);
    }));
    rexshim_ConvertFiberToThread(ctx, first.GetBase());
  }));
}

/** Switches to g_moved_fiber and deletes it once it switched back. */
void FinishMovedFiber(Caller& t) {
  PPCContext& ctx = t.GetContext();
  ctx.r3.u64 = g_moved_fiber;
  rexshim_SwitchToFiber(ctx, t.GetBase());
  CHECK(ctx.r13.u32 == g_second_pcr);
  ctx.r3.u64 = g_moved_fiber;
  rexshim_DeleteFiber(ctx, t.GetBase());
  rexshim_ConvertFiberToThread(ctx, t.GetBase());
}

}  // namespace

REX_TEST_CASE("fibers: a fiber continued on a second thread runs with its own registers",
              "[kernel][fibers]") {
  g_continued = {};
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    ContinueOnSecondThread(c, &MigratingBody, [](Caller& t) {
      PPCContext& ctx = t.GetContext();
      Fill(ctx, 0x1234, 3.25, 0x5A);
      ctx.SetCR(0x89ABCDEF);
      ctx.lr = 0x82000300;
      ctx.fpscr.StoreToHost(rex::ppc::kRoundDown);
      FinishMovedFiber(t);
      CHECK(IsFilled(ctx, 0x1234, 3.25, 0x5A));
      CHECK(ctx.GetCR() == 0x89ABCDEF);
      CHECK(ctx.lr == 0x82000300);
      CHECK(ctx.fpscr.LoadFromHost() == rex::ppc::kRoundDown);
      ctx.fpscr.StoreToHost(rex::ppc::kRoundNearest);
    });
  });
  CHECK(g_continued.registers);
  CHECK(g_continued.cr);
  CHECK(g_continued.lr);
  CHECK(g_continued.rounding);
  CHECK(g_continued.r13);
  CHECK(g_continued.kthread);
  CHECK(g_continued.context);
  CHECK(g_continued.detour);
  CHECK(g_continued.originals == 1);
}

REX_TEST_CASE("fibers: guest calls that return on a second thread keep its r13",
              "[kernel][fibers]") {
  g_trap_r13 = 0;
  g_call_r13 = 0;
  g_jumped = false;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    g_switch_back =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&SwitchBackBody, 0);
    REQUIRE(g_switch_back != 0);
    ContinueOnSecondThread(c, &CallingBody, &FinishMovedFiber);
  });
  CHECK(g_trap_r13 == g_second_pcr);
  CHECK(g_call_r13 == g_second_pcr);
  CHECK(g_jumped);
}

REX_TEST_CASE("fibers: a second thread ends from a fiber that it continued", "[kernel][fibers]") {
  std::atomic<bool> returned{false};
  KernelFixture fixture;
  fixture.RunOnGuestThread([&returned](Caller& c) {
    ContinueOnSecondThread(c, &TerminatingBody, [&returned](Caller& t) {
      PPCContext& ctx = t.GetContext();
      ctx.r3.u64 = g_moved_fiber;
      rexshim_SwitchToFiber(ctx, t.GetBase());
      returned = true;
    });
  });
  CHECK_FALSE(returned.load());
}

REX_TEST_CASE("fibers: a thread that ends as a fiber keeps the heap use equal",
              "[kernel][fibers]") {
  g_main_fiber = 0;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    auto* heap = memory->LookupHeapByType(false, 4096);
    const u32 handle_address = c.Alloc(4);
    const u32 timeout = c.AllocQuad(-50000000);
    const u32 body = Caller::RegisterBody([](Caller& t) {
      t.GetContext().r3.u64 = 0;
      rexshim_ConvertThreadToFiber(t.GetContext(), t.GetBase());
      g_main_fiber = t.GetContext().r3.u32;
    });
    const u32 unreserved = heap->GetUnreservedPageCount();
    REQUIRE(c.Kernel("ExCreateThread",
                     {handle_address, 0x10000, 0, 0, Caller::start_thunk, body, 0}) == 0);
    const u32 handle = c.Load32(handle_address);
    REQUIRE(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, timeout}) == 0);
    c.Kernel("NtClose", {handle});
    REQUIRE(g_main_fiber != 0);
    CHECK_FALSE(c.GetRuntime().GetThreadRegistry().FindFiber(g_main_fiber));

    // The ended thread frees its last pages after the wait on it returns.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (heap->GetUnreservedPageCount() != unreserved &&
           std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    CHECK(heap->GetUnreservedPageCount() == unreserved);
  });
}

namespace {

std::atomic<const rex::platform::Fiber*> g_apc_host_fiber{nullptr};

void ConvertAndBackRoutine(PPCContext& ctx, u8* base) {
  ctx.r3.u64 = 0;
  rexshim_ConvertThreadToFiber(ctx, base);
  g_apc_host_fiber = rex::kernel::KernelThread::GetCallingThread()->GetMainFiber();
  rexshim_ConvertFiberToThread(ctx, base);
  ctx.r3.u64 = 0;
}

}  // namespace

REX_TEST_CASE("fibers: a start routine keeps the host fiber an earlier APC made",
              "[kernel][fibers]") {
  g_apc_host_fiber = nullptr;
  std::atomic<const rex::platform::Fiber*> at_start{nullptr};
  KernelFixture fixture;
  fixture.RunOnGuestThread([&at_start](Caller& c) {
    const u32 routine =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&ConvertAndBackRoutine, 0);
    const u32 thread = c.Spawn(
        [&at_start](Caller&) {
          at_start = rex::kernel::KernelThread::GetCallingThread()->GetMainFiber();
        },
        1);
    REQUIRE(c.Kernel("NtQueueApcThread", {thread, routine, 0, 0, 0}) == 0);
    REQUIRE(c.Kernel("NtResumeThread", {thread, 0}) == 0);
    Join(c, thread);
  });
  CHECK(g_apc_host_fiber.load() != nullptr);
  CHECK(at_start.load() == g_apc_host_fiber.load());
}

#if !REX_PLATFORM_WIN32
REX_TEST_CASE("fibers: a switch away and back keeps the SEH host depth", "[kernel][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, c.GetBase());
    g_main_fiber = ctx.r3.u32;
    const u32 fiber = CreateFiberFor(c, &SwitchBackBody);
    REQUIRE(fiber != 0);

    const u32 depth = rex::platform::GetSEHThreadState().host_depth;
    ctx.r3.u64 = fiber;
    rexshim_SwitchToFiber(ctx, c.GetBase());
    CHECK(rex::platform::GetSEHThreadState().host_depth == depth);

    ctx.r3.u64 = fiber;
    rexshim_DeleteFiber(ctx, c.GetBase());
    rexshim_ConvertFiberToThread(ctx, c.GetBase());
  });
}
#endif
