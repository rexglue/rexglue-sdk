/**
 * @file        kernel/shim/threading.cpp
 * @brief       Shim fiber routines
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>

#include <rex/kernel/types/thread.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/ppc/seh.h>
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include "kernel/shim/function.h"
#include <rex/kernel/thread_registry.h>
#include <rex/types.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/types/status.h>
#include <rex/platform/thread.h>
#include "kernel/guest_stack.h"
#include <rex/kernel/thread_state.h>
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace rex::kernel::shim {
using namespace rex::kernel;

namespace {

struct GuestThreadPtrs {
  X_KTHREAD* kthread;
  X_KPCR* pcr;
  PPCContext* ctx;
  kernel::GuestAddressSpace* mem;
};

GuestThreadPtrs GetGuestThreadPtrs(KernelThread* thread) {
  auto* ctx = thread->GetThreadState()->GetContext();
  auto* mem = StateOf(thread->GetRuntime()).GetAddressSpace();
  auto* pcr = mem->TranslateVirtual<X_KPCR*>(static_cast<u32>(ctx->r13.u64));
  auto* kthread =
      mem->TranslateVirtual<X_KTHREAD*>(static_cast<u32>(pcr->prcb_data.current_thread));
  return {kthread, pcr, ctx, mem};
}

thread_local u32 t_deleted_fiber = 0;
/** The created fiber the thread runs on after ConvertFiberToThread, 0 for none. */
thread_local u32 t_converted_fiber = 0;

/**
 * Converts the fiber of a thread back to a plain thread. A created fiber keeps its registry entry,
 * context block and stack, because the thread goes on running on it.
 *
 * @return 1 on success, 0 when the thread is not a fiber.
 */
u32 ResetThreadFiber(KernelThread* thread) {
  TitleRuntime& runtime = thread->GetRuntime();
  auto [kthread, pcr, ctx, mem] = GetGuestThreadPtrs(thread);

  u32 fiber_addr = kthread->fiber_ptr;
  if (!fiber_addr) {
    // ERROR_ALREADY_THREAD
    kthread->last_error = 0x501;
    return 0;
  }

  kthread->fiber_ptr = 0u;

  auto info = runtime.GetThreadRegistry().FindFiber(fiber_addr);
  if (info && !info->is_thread_fiber) {
    t_converted_fiber = fiber_addr;
    return 1;
  }

  runtime.GetThreadRegistry().UnregisterFiber(fiber_addr);
  mem->Free(fiber_addr);

  return 1;
}

/**
 * Releases a fiber the calling thread is not running on: its guest stack, host fiber,
 * registry entry and context block. The stack and host fiber of a thread fiber stay with the
 * thread.
 */
void ReleaseFiber(TitleRuntime& runtime, kernel::GuestAddressSpace* mem, u32 fiber_addr) {
  auto info = runtime.GetThreadRegistry().FindFiber(fiber_addr);
  if (info) {
    if (!info->is_thread_fiber) {
      FreeGuestStack(*mem, info->guest_stack_bottom);
      if (info->host_fiber) {
        info->host_fiber->Destroy();
      }
    }
    runtime.GetThreadRegistry().UnregisterFiber(fiber_addr);
  }
  mem->Free(fiber_addr);
}

/** The values of a fiber that the host frame which left it keeps while it is suspended. */
struct SuspendedFiber {
  PPCContext* ctx;
  u32 address; /**< Guest address of the fiber, 0 for a frame that runs no fiber. */
  u32 stack_alloc_base;
  u32 stack_base;
  u32 stack_limit;
  rex::ppc::detail::DetourFrame* detour_frame = nullptr;
  xd3d::ShimFrame* shim_frame = nullptr;
  rex::platform::SEHThreadState seh = {};
};

/**
 * Sets up the calling thread to run a fiber. Every host fiber calls it when it starts and after
 * each switch. Not inlined, to read no thread local address from before the switch.
 */
__attribute__((noinline)) void ResumeFiber(const SuspendedFiber& fiber) {
  auto* thread = KernelThread::GetCallingThread();
  TitleRuntime& runtime = thread->GetRuntime();
  thread->GetThreadState()->SetContext(*fiber.ctx);
  auto [kthread, pcr, ctx, mem] = GetGuestThreadPtrs(thread);

  u32 fiber_ptr = 0;
  if (const auto info = runtime.GetThreadRegistry().FindFiber(fiber.address);
      info && info->host_fiber == rex::platform::Fiber::GetCurrent()) {
    fiber_ptr = fiber.address;
  }
  kthread->fiber_ptr = fiber_ptr;
  kthread->stack_alloc_base = fiber.stack_alloc_base;
  kthread->stack_base = fiber.stack_base;
  kthread->stack_limit = fiber.stack_limit;
  pcr->stack_base_ptr = fiber.stack_base;
  pcr->stack_end_ptr = fiber.stack_limit;

  rex::ppc::detail::GetCallingThread().detour_frame = fiber.detour_frame;
  xd3d::SetShimFrame(fiber.shim_frame);
  rex::platform::GetSEHThreadState() = fiber.seh;
  ctx->fpscr.SetCSR(ctx->fpscr.csr);

  if (t_deleted_fiber) {
    ReleaseFiber(runtime, mem, std::exchange(t_deleted_fiber, 0u));
  }
  KernelThread::ThrowIfStopRequested();
}

/** Runs the function of a created fiber on the register file of the fiber. */
void RunFiber(u32 fiber_addr) {
  auto* thread = KernelThread::GetCallingThread();
  TitleRuntime& runtime = thread->GetRuntime();
  auto* mem = StateOf(runtime).GetAddressSpace();
  u8* base = mem->GetVirtualMembase();

  // No reference to the register file stays here, a destroyed fiber would leak it.
  PPCContext* ctx = nullptr;
  PPCFunc* start_fn = nullptr;
  {
    const auto info = runtime.GetThreadRegistry().FindFiber(fiber_addr);
    if (!info) {
      return;
    }
    ctx = info->context.get();
    start_fn = info->start_fn;
  }
  const auto* fiber = mem->TranslateVirtual<const X_FIBER_CONTEXT*>(fiber_addr);
  ctx->fpscr.InitHost();
  ctx->fpscr.RestoreGuestBits(0);
  ctx->r3.u64 = static_cast<u32>(fiber->fiber_data);
  ResumeFiber({.ctx = ctx,
               .address = fiber_addr,
               .stack_alloc_base = fiber->stack_alloc_base,
               .stack_base = fiber->stack_base,
               .stack_limit = fiber->stack_limit});

  start_fn(*ctx, base);
}

/**
 * Ends a created fiber on the thread that runs it now and switches to the host fiber of that
 * thread. Not inlined, to read no thread local address from before a switch.
 *
 * @param stop The stop that unwound the fiber function, empty when the function returned.
 */
__attribute__((noinline)) void LeaveFiber(u32 fiber_addr,
                                          const std::optional<rex::ThreadStop>& stop) {
  auto* thread = KernelThread::GetCallingThread();
  if (stop) {
    thread->RequestStop(stop->exit_code);
  }
  if (t_converted_fiber == fiber_addr) {
    t_deleted_fiber = std::exchange(t_converted_fiber, 0u);
  }

  if (thread->GetMainFiber()) {
    REX_PROFILE_FIBER_LEAVE();
    rex::platform::Fiber::SwitchTo(thread->GetMainFiber());
  }
  REXKRNL_WARN("FiberEntryPoint: fiber function returned with no main fiber, terminating");
  std::terminate();
}

void FiberEntryPoint(void* raw_arg) {
  TitleRuntime& runtime = KernelThread::GetCallingThread()->GetRuntime();
  const u32 fiber_addr = StateOf(runtime).GetAddressSpace()->HostToGuestAddress(raw_arg);
  std::optional<rex::ThreadStop> stop;
  try {
    RunFiber(fiber_addr);
  } catch (const rex::ThreadStop& thrown) {
    stop = thrown;
  }
  LeaveFiber(fiber_addr, stop);
}

}  // namespace

REX_SHIM_FN(ConvertThreadToFiber, u32, MappedVoid lpParameter) {
  auto* thread = KernelThread::GetCallingThread();
  TitleRuntime& runtime = thread->GetRuntime();
  auto [kthread, pcr, ctx, mem] = GetGuestThreadPtrs(thread);

  if (kthread->fiber_ptr) {
    // ERROR_ALREADY_FIBER
    kthread->last_error = 0x500;
    return 0;
  }

  if (t_converted_fiber) {
    const u32 converted_addr = std::exchange(t_converted_fiber, 0u);
    mem->TranslateVirtual<X_FIBER_CONTEXT*>(converted_addr)->fiber_data =
        lpParameter.GetGuestAddress();
    kthread->fiber_ptr = converted_addr;
    REXKRNL_DEBUG("ConvertThreadToFiber: fiber={:#010x} param={:#010x}", converted_addr,
                  lpParameter.GetGuestAddress());
    return converted_addr;
  }

  u32 buf_addr = mem->Alloc(sizeof(X_FIBER_CONTEXT));
  if (!buf_addr) {
    // ERROR_NOT_ENOUGH_MEMORY
    kthread->last_error = 8;
    return 0;
  }
  auto* fiber = mem->TranslateVirtual<X_FIBER_CONTEXT*>(buf_addr);
  std::memset(fiber, 0, sizeof(X_FIBER_CONTEXT));

  fiber->fiber_data = lpParameter.GetGuestAddress();
  fiber->stack_alloc_base = kthread->stack_alloc_base;
  fiber->stack_base = kthread->stack_base;
  fiber->stack_limit = kthread->stack_limit;
  fiber->sp_save = ctx->r1.u64;

  kthread->fiber_ptr = buf_addr;

  auto* host_fiber = thread->GetMainFiber();
  if (!host_fiber) {
    host_fiber = rex::platform::Fiber::ConvertCurrentThread();
    thread->SetMainFiber(host_fiber);
  }

  // Holds no ownership, the thread state keeps the register file.
  std::shared_ptr<PPCContext> context(std::shared_ptr<PPCContext>(), ctx);
  runtime.GetThreadRegistry().RegisterFiber(
      buf_addr, GuestFiber{host_fiber, kernel::GetCurrentState().fiber_count++, buf_addr, 0, true,
                           nullptr, std::move(context)});

  REXKRNL_DEBUG("ConvertThreadToFiber: fiber={:#010x} param={:#010x}", buf_addr,
                lpParameter.GetGuestAddress());
  return buf_addr;
}

REX_SHIM_FN(ConvertFiberToThread, u32) {
  auto* thread = KernelThread::GetCallingThread();
  auto result = ResetThreadFiber(thread);
  if (result) {
    REXKRNL_DEBUG("ConvertFiberToThread: success");
  }
  return result;
}

REX_SHIM_FN(CreateFiber, u32, u32 dwStackSize, u32 lpStartAddress, MappedVoid lpParameter) {
  auto* thread = KernelThread::GetCallingThread();
  TitleRuntime& runtime = thread->GetRuntime();
  auto* mem = StateOf(runtime).GetAddressSpace();
  auto [kthread, pcr, ctx, _mem] = GetGuestThreadPtrs(thread);

  const auto* process =
      mem->TranslateVirtual<const X_KPROCESS*>(static_cast<u32>(kthread->process));
  const u32 guest_stack_size =
      ResolveGuestStackSize(dwStackSize, process->kernel_stack_size, kMinimumFiberStackSize);
  Result<GuestStack> stack = AllocateGuestStack(*mem, guest_stack_size, 0, true);
  if (!stack) {
    // ERROR_NOT_ENOUGH_MEMORY
    kthread->last_error = 8;
    return 0;
  }
  const u32 stack_top = stack->base;
  const u32 stack_bottom = stack->limit;
  const u32 initial_sp = stack_top - 0x50;
  std::memset(mem->TranslateVirtual(initial_sp), 0, 0x50);

  PPCFunc* start_fn = StateOf(runtime).GetFunctionDispatcher()->GetFunction(lpStartAddress);

  u32 buf_addr = mem->Alloc(sizeof(X_FIBER_CONTEXT));
  if (!buf_addr) {
    FreeGuestStack(*mem, stack->alloc_base);
    kthread->last_error = 8;
    return 0;
  }
  auto* fiber = mem->TranslateVirtual<X_FIBER_CONTEXT*>(buf_addr);
  std::memset(fiber, 0, sizeof(X_FIBER_CONTEXT));

  fiber->fiber_data = lpParameter.GetGuestAddress();
  fiber->stack_alloc_base = stack_top;
  fiber->stack_base = stack_top;
  fiber->stack_limit = stack_bottom;
  fiber->sp_save = initial_sp;

  size_t host_stack =
      std::max(static_cast<size_t>(guest_stack_size), static_cast<size_t>(256u * 1024u));
  auto* host_fiber = rex::platform::Fiber::Create(host_stack, FiberEntryPoint, fiber);
  if (!host_fiber) {
    mem->Free(buf_addr);
    FreeGuestStack(*mem, stack->alloc_base);
    // ERROR_NOT_ENOUGH_MEMORY
    kthread->last_error = 8;
    return 0;
  }

  auto context = std::make_shared<PPCContext>();
  context->r1.u64 = initial_sp;
  context->vscr.nj = 1;

  runtime.GetThreadRegistry().RegisterFiber(
      buf_addr, GuestFiber{host_fiber, kernel::GetCurrentState().fiber_count++, buf_addr,
                           stack->alloc_base, false, start_fn, std::move(context)});

  REXKRNL_DEBUG("CreateFiber: fiber={:#010x} start={:#010x} stack={:#x} param={:#010x}", buf_addr,
                lpStartAddress, guest_stack_size, lpParameter.GetGuestAddress());
  return buf_addr;
}

REX_SHIM_FN(DeleteFiber, void, MappedVoid lpFiber) {
  auto* thread = KernelThread::GetCallingThread();
  TitleRuntime& runtime = thread->GetRuntime();
  auto* mem = StateOf(runtime).GetAddressSpace();
  auto [kthread, pcr, ctx, _mem] = GetGuestThreadPtrs(thread);
  u32 fiber_addr = lpFiber.GetGuestAddress();

  if (fiber_addr && fiber_addr == t_converted_fiber) {
    REXKRNL_DEBUG("DeleteFiber: self delete fiber={:#010x}", fiber_addr);
    t_deleted_fiber = std::exchange(t_converted_fiber, 0u);
    thread->Exit(1);
    return;
  }

  if (static_cast<u32>(kthread->fiber_ptr) == fiber_addr) {
    REXKRNL_DEBUG("DeleteFiber: self delete fiber={:#010x}", fiber_addr);
    auto self = runtime.GetThreadRegistry().FindFiber(fiber_addr);
    if (self && self->host_fiber != thread->GetMainFiber()) {
      t_deleted_fiber = fiber_addr;
      thread->Exit(1);
      return;
    }
    REX_PROFILE_FIBER_LEAVE();
    ResetThreadFiber(thread);
    thread->Exit(1);
    return;
  }

  REXKRNL_DEBUG("DeleteFiber: fiber={:#010x}", fiber_addr);

  ReleaseFiber(runtime, mem, fiber_addr);
}

REX_SHIM_FN(SwitchToFiber, void, MappedVoid lpFiber) {
  auto* thread = KernelThread::GetCallingThread();
  TitleRuntime& runtime = thread->GetRuntime();
  auto [kthread, pcr, ctx, mem] = GetGuestThreadPtrs(thread);
  u32 target_addr = lpFiber.GetGuestAddress();

  // No reference to a register file stays on this stack, which can be destroyed while suspended.
  rex::platform::Fiber* target = nullptr;
  u32 target_uid = 0;
  if (const auto info = runtime.GetThreadRegistry().FindFiber(target_addr)) {
    target = info->host_fiber;
    target_uid = info->uid;
  }
  if (!target) {
    REXKRNL_WARN("SwitchToFiber: no valid fiber for {:#010x}, skipping", target_addr);
    return;
  }

  u32 current_addr = static_cast<u32>(kthread->fiber_ptr);
  if (current_addr) {
    auto* current_fiber = mem->TranslateVirtual<X_FIBER_CONTEXT*>(current_addr);
    ctx->SaveNonVolatiles(current_fiber->register_save_area);
    current_fiber->sp_save = ctx->r1.u64;
    current_fiber->cr_save = ctx->GetCR();
    current_fiber->lr_save = static_cast<u32>(ctx->lr);
  }

  const SuspendedFiber suspended{.ctx = ctx,
                                 .address = current_addr,
                                 .stack_alloc_base = kthread->stack_alloc_base,
                                 .stack_base = kthread->stack_base,
                                 .stack_limit = kthread->stack_limit,
                                 .detour_frame = rex::ppc::detail::GetCallingThread().detour_frame,
                                 .shim_frame = xd3d::GetShimFrame(),
                                 .seh = rex::platform::GetSEHThreadState()};

  if (target == thread->GetMainFiber()) {
    REX_PROFILE_FIBER_LEAVE();
  } else {
    REX_PROFILE_FIBER_ENTER(
        runtime.GetThreadRegistry().GetOrCreateFiberName(target_uid, thread->GetName().c_str()));
  }

  rex::platform::Fiber::SwitchTo(target);
  // Another thread can run from here. Everything read above about the thread is stale.
  ResumeFiber(suspended);
}

}  // namespace rex::kernel::shim
