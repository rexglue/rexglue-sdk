/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <cstdlib>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/types/thread.h>
#include <rex/ppc/context.h>
#include <rex/platform/thread.h>

namespace rex::kernel {

void detail::AbortNoRuntime() {
  REXSYS_FATAL("GetCurrentRuntime() called on thread 0x{:X}, which has no runtime",
               rex::platform::GetCallerThreadID());
}

thread_local ThreadState* thread_state = nullptr;

ThreadState::ThreadState(u32 thread_id, u32 stack_base, u32 pcr_address, GuestAddressSpace* memory,
                         TitleRuntime* runtime)
    : memory_(memory), runtime_(runtime), thread_id_(thread_id), pcr_address_(pcr_address) {
  if (thread_id_ == UINT_MAX) {
    // System thread IDs set bit 31.
    u32 system_thread_id = rex::platform::GetCallerSystemThreadID();
    thread_id_ = 0x80000000 | system_thread_id;
  }

  context_->r1.u64 = stack_base;
  context_->r13.u64 = pcr_address;
  context_->thread_state = this;
  context_->stop_requested = &stop_requested_;
  context_->vscr.nj = 1;
  rex::ppc::FPSCRPlatform::InitHostExceptions(dpc_save_area_.csr);
}

ThreadState::~ThreadState() {
  if (thread_state == this) {
    Bind(nullptr);
  }
}

void ThreadState::SetContext(::PPCContext& context) {
  context_ = &context;
  context.r13.u64 = pcr_address_;
  context.thread_state = this;
  context.stop_requested = &stop_requested_;
  if (memory_ != nullptr && pcr_address_ != 0) {
    memory_->TranslateVirtual<X_KPCR*>(pcr_address_)->host_stash = reinterpret_cast<u64>(&context);
  }
  if (thread_state == this) {
    Bind(this);
  }
}

void ThreadState::Bind(ThreadState* state) {
  thread_state = state;
  rex::ppc::BoundContext bound{nullptr, nullptr};
  if (state != nullptr) {
    bound.ctx = state->context_;
    bound.base = state->memory_ != nullptr ? state->memory_->GetVirtualMembase() : nullptr;
  }
  rex::ppc::detail::GetCallingThread().bound = bound;
}

ThreadState* ThreadState::Get() {
  return thread_state;
}

u32 ThreadState::GetBoundThreadID() {
  auto* current = Get();
  return current ? current->thread_id_ : 0xFFFFFFFF;
}

}  // namespace rex::kernel
