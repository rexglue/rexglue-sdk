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

#pragma once

#include <array>
#include <atomic>
#include <string>

#include <rex/platform.h>
#include <rex/types.h>
#include <rex/kernel/heap.h>
#include <rex/ppc/context.h>

namespace rex {
namespace kernel {
class TitleRuntime;
}  // namespace kernel
}  // namespace rex

namespace rex::kernel {

/** FP and vector state the Ke save exports hold for the routine running on this thread. */
struct DPCSaveArea {
  std::array<PPCRegister, 32> fpr{};
  /** Host FP control word with the guest rounding and flush bits. */
  u32 csr = 0;
  std::array<PPCVRegister, 128> vr{};
  PPCVSCRRegister vscr;
};

class ThreadState {
 public:
  /**
   * Constructs the state of a guest thread.
   *
   * @param thread_id The guest thread ID, UINT32_MAX for a host thread ID.
   * @param stack_base The guest stack pointer.
   * @param pcr_address The guest PCR address, loaded into r13.
   * @param runtime The runtime the thread belongs to, null in tests that run without one.
   */
  REX_KERNEL_API ThreadState(u32 thread_id, u32 stack_base, u32 pcr_address,
                             GuestAddressSpace* memory, TitleRuntime* runtime);
  /** Unbinds the state from the calling host thread when it is the bound one. */
  REX_KERNEL_API ~ThreadState();

  GuestAddressSpace* GetAddressSpace() const { return memory_; }

  /** Asks the thread to stop at its next kernel boundary. */
  void RequestStop() { stop_requested_.store(true, std::memory_order_release); }

  bool IsStopRequested() const { return stop_requested_.load(std::memory_order_acquire); }

  /** Clears the stop request once the thread runs its exit sequence. */
  void ClearStop() { stop_requested_.store(false, std::memory_order_release); }
  ::PPCContext* GetContext() const { return context_; }

  /**
   * Makes a register file the one the thread runs on. Loads r13, the thread state and the stop flag
   * of this thread into it, stores its address in the PCR and binds it when this state is bound.
   * Runs on the thread of this state.
   *
   * @param context The register file, which must outlive its use by this state.
   */
  REX_KERNEL_API void SetContext(::PPCContext& context);

  u32 GetThreadID() const { return thread_id_; }

  /** Returns the runtime the thread belongs to, null for a state built without one. */
  TitleRuntime* GetRuntime() const { return runtime_; }

  DPCSaveArea& GetDPCSaveArea() { return dpc_save_area_; }

  /** Returns the scan position of the shim strtok on this thread. */
  char*& GetStrtokContext() { return strtok_context_; }

  /**
   * Binds a thread state to the calling host thread.
   *
   * @param state The state, null to unbind.
   */
  REX_KERNEL_API static void Bind(ThreadState* state);
  /** Returns the thread state bound to the calling host thread, null when none is bound. */
  REX_KERNEL_API static ThreadState* Get();
  /**
   * @return The ID, 0xFFFFFFFF when none is bound.
   */
  REX_KERNEL_API static u32 GetBoundThreadID();

 private:
  GuestAddressSpace* memory_;
  TitleRuntime* runtime_;

  u32 thread_id_ = 0;
  u32 pcr_address_ = 0;

  alignas(64)::PPCContext context_storage_{};
  ::PPCContext* context_ = &context_storage_;
  DPCSaveArea dpc_save_area_;
  char* strtok_context_ = nullptr;
  std::atomic<bool> stop_requested_{false};
};

namespace detail {

/** Logs that GetCurrentRuntime() ran on a thread with no runtime and aborts, in every build. */
[[noreturn]] REX_KERNEL_API void AbortNoRuntime();

}  // namespace detail

/** Returns the runtime the calling thread belongs to. Aborts on a host thread. */
inline TitleRuntime& GetCurrentRuntime() {
  ThreadState* state = ThreadState::Get();
  if (state == nullptr || state->GetRuntime() == nullptr) [[unlikely]] {
    detail::AbortNoRuntime();
  }
  return *state->GetRuntime();
}

}  // namespace rex::kernel
