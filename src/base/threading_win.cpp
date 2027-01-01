/**
 * @file        base/threading_win.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include <rex/platform/timer.h>

static_assert(REX_PLATFORM_WIN32, "This file is Windows-only");

#include "platform_win.h"
#include "base/sleep_state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/chrono.h>
#include <rex/utility.h>

#define REX_LOG_LAST_ERROR() \
  { REXLOG_ERROR("Win32 error 0x{:08X} in {}", GetLastError(), __FUNCTION__); }

using SetThreadDescriptionFn = HANDLE (*)(HANDLE hThread, PCWSTR lpThreadDescription);

namespace rex::platform {

void WidenProcessAffinity() {
  HANDLE process_handle = GetCurrentProcess();
  DWORD_PTR process_affinity_mask;
  DWORD_PTR system_affinity_mask;
  GetProcessAffinityMask(process_handle, &process_affinity_mask, &system_affinity_mask);
  SetProcessAffinityMask(process_handle, system_affinity_mask);
}

u32 GetCallerSystemThreadID() {
  return static_cast<u32>(GetCurrentThreadId());
}

// https://msdn.microsoft.com/en-us/library/xcb2z8hs.aspx
#pragma pack(push, 8)
struct THREADNAME_INFO {
  DWORD dwType;     /**< Must be 0x1000. */
  LPCSTR szName;    /**< Pointer to the name in user address space. */
  DWORD dwThreadID; /**< Thread ID, -1 for the caller thread. */
  DWORD dwFlags;    /**< Reserved, must be zero. */
};
#pragma pack(pop)

void RaiseThreadNameException(HANDLE thread, const std::string& name) {
  if (!IsDebuggerPresent()) {
    return;
  }
  THREADNAME_INFO info;
  info.dwType = 0x1000;
  info.szName = name.c_str();
  info.dwThreadID = ::GetThreadId(thread);
  info.dwFlags = 0;
  __try {
    RaiseException(0x406D1388, 0, sizeof(info) / sizeof(ULONG_PTR),
                   reinterpret_cast<ULONG_PTR*>(&info));
  } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void ApplyThreadName(HANDLE thread, const std::string_view name) {
  auto kernel = GetModuleHandleW(L"kernel32.dll");
  if (kernel) {
    auto func =
        reinterpret_cast<SetThreadDescriptionFn>(GetProcAddress(kernel, "SetThreadDescription"));
    if (func) {
      int size_required =
          MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
      std::wstring u16name(size_required, 0);
      MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), u16name.data(),
                          size_required);
      func(thread, u16name.c_str());
    }
  }
  RaiseThreadNameException(thread, std::string(name));
}

void SetCurrentThreadName(const std::string_view name) {
  ApplyThreadName(GetCurrentThread(), name);
}

void SetCurrentThreadPriority(i32 priority) {
  SetThreadPriority(GetCurrentThread(), priority);
}

void YieldWithBarrier() {
  SwitchToThread();
  MemoryBarrier();
}

void FullMemoryBarrier() {
  MemoryBarrier();
}

namespace {

struct SleepTimer {
  SleepTimer()
      : handle(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_ALL_ACCESS)),
        create_error(handle ? ERROR_SUCCESS : GetLastError()) {}
  ~SleepTimer() {
    if (handle) {
      CloseHandle(handle);
    }
  }
  HANDLE handle;
  DWORD create_error;
};

enum class TimerWait : u8 { kFailed, kElapsed, kAlerted };

std::atomic<u64> g_sleep_timer_fallbacks{0};

TimerWait FailSleepTimer(const char* step, DWORD error) {
  g_sleep_timer_fallbacks.fetch_add(1, std::memory_order_relaxed);
  static rex::log::OncePerKey<1> seen;
  REXLOG_WARN_ONCE(seen, 0,
                   "High resolution sleep timer failed at {} with Win32 error 0x{:08X}, sleeping "
                   "with the system timer period instead",
                   step, error);
  return TimerWait::kFailed;
}

TimerWait WaitOnSleepTimer(std::chrono::microseconds duration, bool alertable) {
  thread_local SleepTimer timer;
  if (!timer.handle) {
    return FailSleepTimer("create", timer.create_error);
  }
  LARGE_INTEGER due;
  due.QuadPart = -duration.count() * 10;
  if (!SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) {
    return FailSleepTimer("set", GetLastError());
  }
  switch (WaitForSingleObjectEx(timer.handle, INFINITE, alertable ? TRUE : FALSE)) {
    case WAIT_OBJECT_0:
      return TimerWait::kElapsed;
    case WAIT_IO_COMPLETION:
      return TimerWait::kAlerted;
    default:
      return FailSleepTimer("wait", GetLastError());
  }
}

}  // namespace

u64 detail::SleepTimerFallbackCount() {
  return g_sleep_timer_fallbacks.load(std::memory_order_relaxed);
}

void SleepFor(std::chrono::microseconds duration) {
  if (duration <= std::chrono::microseconds::zero()) {
    YieldWithBarrier();
    return;
  }
  constexpr std::chrono::microseconds kSpinTail{250};
  const auto target = std::chrono::steady_clock::now() + duration;
  if (duration > kSpinTail &&
      WaitOnSleepTimer(duration - kSpinTail, false) != TimerWait::kElapsed) {
    ::Sleep(static_cast<DWORD>(
        std::chrono::duration_cast<std::chrono::milliseconds>(duration - kSpinTail).count()));
  }
  while (std::chrono::steady_clock::now() < target) {
    YieldProcessor();
  }
}

std::chrono::milliseconds GetCurrentThreadCPUTime() {
  FILETIME creation{};
  FILETIME exit{};
  FILETIME kernel{};
  FILETIME user{};
  if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) {
    return std::chrono::milliseconds(0);
  }
  const u64 kernel_ticks = (static_cast<u64>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
  const u64 user_ticks = (static_cast<u64>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
  return std::chrono::milliseconds((kernel_ticks + user_ticks) / 10000);
}

SleepResult AlertableSleep(std::chrono::microseconds duration) {
  if (duration <= std::chrono::microseconds::zero()) {
    return SleepEx(0, TRUE) == WAIT_IO_COMPLETION ? SleepResult::kAlerted : SleepResult::kSuccess;
  }
  constexpr std::chrono::microseconds kSpinTail{250};
  const auto target = std::chrono::steady_clock::now() + duration;
  if (duration > kSpinTail) {
    switch (WaitOnSleepTimer(duration - kSpinTail, true)) {
      case TimerWait::kAlerted:
        return SleepResult::kAlerted;
      case TimerWait::kFailed:
        if (SleepEx(
                static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(duration).count()),
                TRUE) == WAIT_IO_COMPLETION) {
          return SleepResult::kAlerted;
        }
        return SleepResult::kSuccess;
      case TimerWait::kElapsed:
        break;
    }
  } else if (SleepEx(0, TRUE) == WAIT_IO_COMPLETION) {
    return SleepResult::kAlerted;
  }
  while (std::chrono::steady_clock::now() < target) {
    YieldProcessor();
  }
  return SleepResult::kSuccess;
}

TLSHandle AllocateTLSHandle() {
  return TlsAlloc();
}

bool FreeTLSHandle(TLSHandle handle) {
  return TlsFree(handle) ? true : false;
}

uintptr_t GetTLSValue(TLSHandle handle) {
  return reinterpret_cast<uintptr_t>(TlsGetValue(handle));
}

bool SetTLSValue(TLSHandle handle, uintptr_t value) {
  // NOLINTNEXTLINE(performance-no-int-to-ptr): TlsSetValue takes the value as a void pointer
  return TlsSetValue(handle, reinterpret_cast<void*>(value)) ? true : false;
}

template <typename T>
class Win32Handle : public T {
 public:
  explicit Win32Handle(HANDLE handle) : handle_(handle) { REX_ASSERT(handle != nullptr); }
  ~Win32Handle() override {
    CloseHandle(handle_);
    handle_ = nullptr;
  }

 protected:
  void* GetNativeHandle() const override { return handle_; }

  HANDLE handle_ = nullptr;
};

template <typename Fn>
DWORD WaitUntilDeadline(std::chrono::milliseconds timeout, Fn&& wait) {
  using Clock = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds kInfinite{INFINITE};
  if (timeout >= kInfinite) {
    return wait(INFINITE);
  }
  timeout = std::max(timeout, std::chrono::milliseconds::zero());
  const auto deadline = Clock::now() + timeout;
  DWORD result = wait(static_cast<DWORD>(timeout.count()));
  while (result == WAIT_TIMEOUT) {
    const auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero()) {
      break;
    }
    result =
        wait(static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count()));
  }
  return result;
}

WaitResult Wait(WaitHandle* wait_handle, bool is_alertable, std::chrono::milliseconds timeout) {
  HANDLE handle = wait_handle->GetNativeHandle();
  DWORD result = WaitUntilDeadline(timeout, [&](DWORD milliseconds) {
    return WaitForSingleObjectEx(handle, milliseconds, is_alertable ? TRUE : FALSE);
  });
  switch (result) {
    case WAIT_OBJECT_0:
      return WaitResult::kSuccess;
    case WAIT_ABANDONED:
      return WaitResult::kAbandoned;
    case WAIT_IO_COMPLETION:
      return WaitResult::kUserCallback;
    case WAIT_TIMEOUT:
      return WaitResult::kTimeout;
    default:
    case WAIT_FAILED:
      return WaitResult::kFailed;
  }
}

WaitResult SignalAndWait(WaitHandle* wait_handle_to_signal, WaitHandle* wait_handle_to_wait_on,
                         bool is_alertable, std::chrono::milliseconds timeout) {
  HANDLE handle_to_signal = wait_handle_to_signal->GetNativeHandle();
  HANDLE handle_to_wait_on = wait_handle_to_wait_on->GetNativeHandle();
  bool signaled = false;
  DWORD result = WaitUntilDeadline(timeout, [&](DWORD milliseconds) {
    if (signaled) {
      return WaitForSingleObjectEx(handle_to_wait_on, milliseconds, is_alertable ? TRUE : FALSE);
    }
    signaled = true;
    return SignalObjectAndWait(handle_to_signal, handle_to_wait_on, milliseconds,
                               is_alertable ? TRUE : FALSE);
  });
  switch (result) {
    case WAIT_OBJECT_0:
      return WaitResult::kSuccess;
    case WAIT_ABANDONED:
      return WaitResult::kAbandoned;
    case WAIT_IO_COMPLETION:
      return WaitResult::kUserCallback;
    case WAIT_TIMEOUT:
      return WaitResult::kTimeout;
    default:
    case WAIT_FAILED:
      return WaitResult::kFailed;
  }
}

std::pair<WaitResult, size_t> WaitMultiple(WaitHandle* wait_handles[], size_t wait_handle_count,
                                           bool wait_all, bool is_alertable,
                                           std::chrono::milliseconds timeout) {
  std::vector<HANDLE> handles(wait_handle_count);
  for (size_t i = 0; i < wait_handle_count; ++i) {
    handles[i] = wait_handles[i]->GetNativeHandle();
  }
  DWORD result = WaitUntilDeadline(timeout, [&](DWORD milliseconds) {
    return WaitForMultipleObjectsEx(static_cast<DWORD>(handles.size()), handles.data(),
                                    wait_all ? TRUE : FALSE, milliseconds,
                                    is_alertable ? TRUE : FALSE);
  });
  if (result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + handles.size()) {
    return std::pair<WaitResult, size_t>(WaitResult::kSuccess, result - WAIT_OBJECT_0);
  } else if (result >= WAIT_ABANDONED_0 && result < WAIT_ABANDONED_0 + handles.size()) {
    return std::pair<WaitResult, size_t>(WaitResult::kAbandoned, result - WAIT_ABANDONED_0);
  }
  switch (result) {
    case WAIT_IO_COMPLETION:
      return std::pair<WaitResult, size_t>(WaitResult::kUserCallback, 0);
    case WAIT_TIMEOUT:
      return std::pair<WaitResult, size_t>(WaitResult::kTimeout, 0);
    default:
    case WAIT_FAILED:
      return std::pair<WaitResult, size_t>(WaitResult::kFailed, 0);
  }
}

/** An ntdll event call that writes the state the event had before it. */
using NtEventCallFn = LONG(NTAPI*)(HANDLE event, PLONG previous_state);

struct EventBasicInformation {
  LONG type;
  LONG state;
};

using NtQueryEventFn = LONG(NTAPI*)(HANDLE event, int information_class, PVOID information,
                                    ULONG length, PULONG return_length);

/**
 * The ntdll calls behind SetEvent, ResetEvent and PulseEvent. Unlike those, they report the
 * previous state, read atomically in the same system call.
 */
struct NtEventCalls {
  NtEventCallFn set;
  NtEventCallFn reset;
  NtEventCallFn pulse;
  NtQueryEventFn query;
};

static const NtEventCalls& GetNtEventCalls() {
  static const NtEventCalls kCalls = [] {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    REX_ASSERT(ntdll);
    const NtEventCalls resolved{
        .set = reinterpret_cast<NtEventCallFn>(GetProcAddress(ntdll, "NtSetEvent")),
        .reset = reinterpret_cast<NtEventCallFn>(GetProcAddress(ntdll, "NtResetEvent")),
        .pulse = reinterpret_cast<NtEventCallFn>(GetProcAddress(ntdll, "NtPulseEvent")),
        .query = reinterpret_cast<NtQueryEventFn>(GetProcAddress(ntdll, "NtQueryEvent")),
    };
    REX_ASSERT(resolved.set && resolved.reset && resolved.pulse && resolved.query);
    return resolved;
  }();
  return kCalls;
}

class Win32Event : public Win32Handle<Event> {
 public:
  explicit Win32Event(HANDLE handle) : Win32Handle(handle) {}
  ~Win32Event() override = default;
  bool Set() override { return Call(GetNtEventCalls().set); }
  bool Reset() override { return Call(GetNtEventCalls().reset); }
  bool Pulse() override { return Call(GetNtEventCalls().pulse); }
  bool IsSignaled() override {
    EventBasicInformation information{};
    GetNtEventCalls().query(handle_, 0, &information, sizeof(information), nullptr);
    return information.state != 0;
  }

 private:
  bool Call(NtEventCallFn call) const {
    LONG previous_state = 0;
    call(handle_, &previous_state);
    return previous_state != 0;
  }
};

std::unique_ptr<Event> Event::CreateManualResetEvent(bool initial_state) {
  HANDLE handle = CreateEvent(nullptr, TRUE, initial_state ? TRUE : FALSE, nullptr);
  if (handle) {
    return std::make_unique<Win32Event>(handle);
  } else {
    REX_LOG_LAST_ERROR();
    return nullptr;
  }
}

std::unique_ptr<Event> Event::CreateAutoResetEvent(bool initial_state) {
  HANDLE handle = CreateEvent(nullptr, FALSE, initial_state ? TRUE : FALSE, nullptr);
  if (handle) {
    return std::make_unique<Win32Event>(handle);
  } else {
    REX_LOG_LAST_ERROR();
    return nullptr;
  }
}

class Win32Semaphore : public Win32Handle<Semaphore> {
 public:
  explicit Win32Semaphore(HANDLE handle) : Win32Handle(handle) {}
  ~Win32Semaphore() override = default;
  bool Release(int release_count, int* out_previous_count) override {
    return ReleaseSemaphore(handle_, release_count, reinterpret_cast<LPLONG>(out_previous_count))
               ? true
               : false;
  }
};

std::unique_ptr<Semaphore> Semaphore::Create(int initial_count, int maximum_count) {
  HANDLE handle = CreateSemaphore(nullptr, initial_count, maximum_count, nullptr);
  if (handle) {
    return std::make_unique<Win32Semaphore>(handle);
  } else {
    REX_LOG_LAST_ERROR();
    return nullptr;
  }
}

class Win32Mutant : public Win32Handle<Mutant> {
 public:
  explicit Win32Mutant(HANDLE handle) : Win32Handle(handle) {}
  ~Win32Mutant() = default;
  bool Release() override { return ReleaseMutex(handle_) ? true : false; }
};

std::unique_ptr<Mutant> Mutant::Create(bool initial_owner) {
  HANDLE handle = CreateMutex(nullptr, initial_owner ? TRUE : FALSE, nullptr);
  if (handle) {
    return std::make_unique<Win32Mutant>(handle);
  } else {
    REX_LOG_LAST_ERROR();
    return nullptr;
  }
}

class Win32Timer : public Win32Handle<Timer> {
  using GClock = Timer::SteadyClock;

 public:
  explicit Win32Timer(HANDLE handle) : Win32Handle(handle) {}
  ~Win32Timer() = default;

  bool SetOnceAfter(rex::HundredNanoseconds rel_time, std::function<void()> opt_callback) override {
    return SetOnceAt(HostSystemClock::now() + rel_time, std::move(opt_callback));
  }
  bool SetOnceAt(GClock::time_point due_time, std::function<void()> opt_callback) override {
    return SetOnceAt(std::chrono::clock_cast<HostSystemClock>(due_time), std::move(opt_callback));
  }
  bool SetOnceAt(HostSystemClock::time_point due_time,
                 std::function<void()> opt_callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(opt_callback);
    LARGE_INTEGER due_time_li;
    due_time_li.QuadPart = static_cast<LONGLONG>(HostSystemClock::ToFileTime(due_time));
    auto completion_routine =
        callback_ ? reinterpret_cast<PTIMERAPCROUTINE>(CompletionRoutine) : nullptr;
    return SetWaitableTimer(handle_, &due_time_li, 0, completion_routine, this, FALSE) ? true
                                                                                       : false;
  }

  bool SetRepeatingAfter(rex::HundredNanoseconds rel_time, std::chrono::milliseconds period,
                         std::function<void()> opt_callback = nullptr) override {
    return SetRepeatingAt(HostSystemClock::now() + rel_time, period, std::move(opt_callback));
  }
  bool SetRepeatingAt(GClock::time_point due_time, std::chrono::milliseconds period,
                      std::function<void()> opt_callback = nullptr) override {
    return SetRepeatingAt(std::chrono::clock_cast<HostSystemClock>(due_time), period,
                          std::move(opt_callback));
  }
  bool SetRepeatingAt(HostSystemClock::time_point due_time, std::chrono::milliseconds period,
                      std::function<void()> opt_callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(opt_callback);
    LARGE_INTEGER due_time_li;
    due_time_li.QuadPart = static_cast<LONGLONG>(HostSystemClock::ToFileTime(due_time));
    auto completion_routine =
        callback_ ? reinterpret_cast<PTIMERAPCROUTINE>(CompletionRoutine) : nullptr;
    return SetWaitableTimer(handle_, &due_time_li, static_cast<i32>(period.count()),
                            completion_routine, this, FALSE)
               ? true
               : false;
  }

  bool Cancel() override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = nullptr;
    return CancelWaitableTimer(handle_) ? true : false;
  }

  bool Reset() override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = nullptr;
    LARGE_INTEGER due_time_li;
    due_time_li.QuadPart =
        -std::chrono::duration_cast<rex::HundredNanoseconds>(std::chrono::hours(1)).count();
    return SetWaitableTimer(handle_, &due_time_li, 0, nullptr, nullptr, FALSE) &&
           CancelWaitableTimer(handle_);
  }

 private:
  static void CompletionRoutine(Win32Timer* timer, [[maybe_unused]] DWORD timer_low,
                                [[maybe_unused]] DWORD timer_high) {
    std::function<void()> callback;
    {
      std::lock_guard<std::mutex> lock(timer->mutex_);
      callback = timer->callback_;
    }
    callback();
  }

  std::mutex mutex_;
  std::function<void()> callback_;
};

std::unique_ptr<Timer> Timer::CreateManualResetTimer() {
  HANDLE handle = CreateWaitableTimer(nullptr, TRUE, nullptr);
  if (handle) {
    return std::make_unique<Win32Timer>(handle);
  } else {
    REX_LOG_LAST_ERROR();
    return nullptr;
  }
}

std::unique_ptr<Timer> Timer::CreateSynchronizationTimer() {
  HANDLE handle = CreateWaitableTimer(nullptr, FALSE, nullptr);
  if (handle) {
    return std::make_unique<Win32Timer>(handle);
  } else {
    REX_LOG_LAST_ERROR();
    return nullptr;
  }
}

extern "C" void rex_redirect_stub();

#if REX_ARCH_AMD64
__asm__(
    ".text\n"
    ".globl rex_redirect_stub\n"
    ".p2align 4\n"
    "rex_redirect_stub:\n"
    ".seh_proc rex_redirect_stub\n"
    ".seh_pushframe\n"
    "subq $32, %rsp\n"
    ".seh_stackalloc 32\n"
    ".seh_endprologue\n"
    "callq *%rax\n"
    "int3\n"
    ".seh_endproc\n");
#elif REX_ARCH_ARM64
__asm__(
    ".text\n"
    ".globl rex_redirect_stub\n"
    ".p2align 2\n"
    "rex_redirect_stub:\n"
    ".seh_proc rex_redirect_stub\n"
    ".seh_context\n"
    ".seh_endprologue\n"
    "blr x16\n"
    "brk #0xf000\n"
    ".seh_endfunclet\n"
    ".seh_endproc\n");
#endif

class Win32Thread : public Win32Handle<Thread> {
 public:
  explicit Win32Thread(HANDLE handle) : Win32Handle(handle) {}
  ~Win32Thread() = default;

  void SetName(std::string name) override {
    ApplyThreadName(handle_, name);
    Thread::SetName(name);
  }

  i32 GetPriority() override { return GetThreadPriority(handle_); }
  u32 GetSystemID() const override { return GetThreadId(handle_); }

  void SetPriority(i32 new_priority) override { SetThreadPriority(handle_, new_priority); }

  u64 GetAffinityMask() override {
    DWORD_PTR prev = SetThreadAffinityMask(handle_, 1);
    if (prev) {
      SetThreadAffinityMask(handle_, prev);
    }
    return static_cast<u64>(prev);
  }

  void SetAffinityMask(u64 new_affinity_mask) override {
    SetThreadAffinityMask(handle_, new_affinity_mask);
  }

  struct QueuedCallback {
    rex::MoveOnlyFunction<void()> callback;
  };
  static void NTAPI DispatchAPC(ULONG_PTR parameter) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr): QueueUserAPC delivers its parameter as a ULONG_PTR
    std::unique_ptr<QueuedCallback> apc_data(reinterpret_cast<QueuedCallback*>(parameter));
    apc_data->callback();
  }

  void QueueUserCallback(rex::MoveOnlyFunction<void()> callback) override {
    auto apc_data = std::make_unique<QueuedCallback>(std::move(callback));
    auto* const apc = apc_data.release();
    if (!QueueUserAPC(DispatchAPC, handle_, reinterpret_cast<ULONG_PTR>(apc))) {
      apc_data.reset(apc);
      const DWORD error = GetLastError();
      if (WaitForSingleObject(handle_, 0) != WAIT_OBJECT_0) {
        SetLastError(error);
        REX_LOG_LAST_ERROR();
      }
    }
  }

  bool Resume(u32* out_previous_suspend_count = nullptr) override {
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = 0;
    }
    DWORD result = ResumeThread(handle_);
    if (result == UINT_MAX) {
      return false;
    }
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = result;
    }
    return true;
  }

  bool Suspend(u32* out_previous_suspend_count = nullptr) override {
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = 0;
    }
    DWORD result = SuspendThread(handle_);
    if (result == UINT_MAX) {
      return false;
    }
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = result;
    }
    return true;
  }

  bool Redirect(RedirectFilter filter, void* context, void (*target)()) override {
    if (SuspendThread(handle_) == UINT_MAX) {
      return false;
    }
    CONTEXT state{};
    state.ContextFlags = CONTEXT_FULL;
    bool redirected = false;
#if REX_ARCH_AMD64
    if (GetThreadContext(handle_, &state) && filter(state.Rip, context)) {
      const u64 frame = (state.Rsp - 5 * sizeof(u64)) & ~u64{0xF};
      const std::array<u64, 5> machine_frame{state.Rip, state.SegCs, state.EFlags, state.Rsp,
                                             state.SegSs};
      // NOLINTNEXTLINE(performance-no-int-to-ptr): CONTEXT stores the stack pointer as a DWORD64
      std::memcpy(reinterpret_cast<void*>(frame), machine_frame.data(), sizeof(machine_frame));
      state.Rsp = frame;
      state.Rip = reinterpret_cast<u64>(&rex_redirect_stub);
      state.Rax = reinterpret_cast<u64>(target);
      redirected = SetThreadContext(handle_, &state) != 0;
    }
#elif REX_ARCH_ARM64
    if (GetThreadContext(handle_, &state) && filter(state.Pc, context)) {
      const u64 frame = (state.Sp - sizeof(CONTEXT)) & ~u64{0xF};
      std::memcpy(reinterpret_cast<void*>(frame), &state, sizeof(CONTEXT));
      state.Sp = frame;
      state.Pc = reinterpret_cast<u64>(&rex_redirect_stub);
      state.X16 = reinterpret_cast<u64>(target);
      redirected = SetThreadContext(handle_, &state) != 0;
    }
#endif
    ResumeThread(handle_);
    return redirected;
  }

  bool SuspendIf(RedirectFilter filter, void* context) override {
    if (SuspendThread(handle_) == UINT_MAX) {
      return false;
    }
    CONTEXT state{};
    state.ContextFlags = CONTEXT_CONTROL;
#if REX_ARCH_AMD64
    const bool accepted = GetThreadContext(handle_, &state) && filter(state.Rip, context);
#elif REX_ARCH_ARM64
    const bool accepted = GetThreadContext(handle_, &state) && filter(state.Pc, context);
#endif
    if (!accepted) {
      ResumeThread(handle_);
    }
    return accepted;
  }

 private:
  void AssertCallingThread() { REX_ASSERT(GetCurrentThreadId() == GetThreadId(handle_)); }
};

thread_local std::unique_ptr<Win32Thread> g_current_thread = nullptr;

struct ThreadStartData {
  rex::MoveOnlyFunction<void()> start_routine;
};
struct ThreadExitCount {
  bool armed = false;
  ~ThreadExitCount() {
    if (armed) {
      detail::RemoveThread();
    }
  }
};
thread_local ThreadExitCount g_thread_exit_count;

DWORD WINAPI ThreadStartRoutine(LPVOID parameter) {
  g_thread_exit_count.armed = true;
  PrepareThreadForCrash();
  g_current_thread = std::make_unique<Win32Thread>(::GetCurrentThread());

  std::unique_ptr<ThreadStartData> start_data(static_cast<ThreadStartData*>(parameter));
  i32 exit_code = 0;
  try {
    start_data->start_routine();
  } catch (const ThreadStop& stop) {
    exit_code = stop.exit_code;
  }
  return static_cast<DWORD>(exit_code);
}

std::unique_ptr<Thread> Thread::Create(CreationParameters params,
                                       rex::MoveOnlyFunction<void()> start_routine) {
  auto start_data = std::make_unique<ThreadStartData>(std::move(start_routine));
  ThreadStartData* const start = start_data.release();
  detail::AddThread();
  HANDLE handle = CreateThread(nullptr, params.stack_size, ThreadStartRoutine, start,
                               params.create_suspended ? CREATE_SUSPENDED : 0, nullptr);
  if (handle) {
    return std::make_unique<Win32Thread>(handle);
  }
  detail::RemoveThread();
  start_data.reset(start);
  REX_LOG_LAST_ERROR();
  return nullptr;
}

Thread* Thread::GetCallingThread() {
  if (g_current_thread) {
    return g_current_thread.get();
  }

  HANDLE handle = ::GetCurrentThread();
  if (handle == INVALID_HANDLE_VALUE) {
    return nullptr;
  }

  g_current_thread = std::make_unique<Win32Thread>(handle);
  return g_current_thread.get();
}

void Thread::Exit(int exit_code) {
  ExitThread(exit_code);
}

}  // namespace rex::platform
