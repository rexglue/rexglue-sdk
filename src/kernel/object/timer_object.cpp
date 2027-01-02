/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/object/timer_object.h>
#include <rex/platform/sync.h>
#include <rex/platform/timer.h>

#include "kernel/dispatcher.h"
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

void Disarm(TimerObject& timer) {
  if (auto item = timer.expiry.lock()) {
    item->Disarm();
  }
  timer.expiry.reset();
}

bool QueueExpiry(TimerObject& timer, TitleRuntime& runtime, i64 due_time, u32 scaled_period,
                 std::function<void(void*)> callback) {
  using QueueClock = rex::platform::TimerQueueWaitItem::clock;
  rex::HundredNanoseconds wait =
      due_time < 0 ? rex::HundredNanoseconds(-due_time)
                   : rex::GuestSystemClock::FromFileTime(due_time) - rex::GuestSystemClock::now();
  if (wait <= rex::HundredNanoseconds::zero()) {
    callback(nullptr);
    if (!scaled_period) {
      return true;
    }
    wait = std::chrono::milliseconds(scaled_period);
  }
  const auto due = QueueClock::now() + std::chrono::duration_cast<QueueClock::duration>(wait);
  timer.expiry = scaled_period
                     ? rex::platform::QueueTimerRepeating(std::move(callback), nullptr, due,
                                                          std::chrono::milliseconds(scaled_period))
                     : rex::platform::QueueTimerOnce(std::move(callback), nullptr, due);
  if (!static_cast<Dispatcher&>(StateOf(runtime).GetDPCQueue()).TrackTimerExpiry(timer.expiry)) {
    Disarm(timer);
    return false;
  }
  return true;
}

/** Removes an expiry and every expiry that has ended from the timers a thread set. */
void RemoveExpiry(std::vector<std::weak_ptr<rex::platform::TimerQueueWaitItem>>& set_timers,
                  const std::weak_ptr<rex::platform::TimerQueueWaitItem>& expiry) {
  std::erase_if(set_timers, [&expiry](const auto& item) {
    return item.expired() || (!item.owner_before(expiry) && !expiry.owner_before(item));
  });
}

}  // namespace

struct TimerObject::CancelCount {
  std::mutex mutex;
  u64 count = 0;
};

TimerObject::TimerObject(u32 timer_type) : cancel_count_(std::make_shared<CancelCount>()) {
  switch (timer_type) {
    case 0:
      event = rex::platform::Event::CreateManualResetEvent(false);
      break;
    case 1:
      event = rex::platform::Event::CreateAutoResetEvent(false);
      break;
    default:
      REX_ASSERT_ALWAYS();
      break;
  }
  REX_ASSERT(event != nullptr);
}

TimerObject::~TimerObject() {
  Disarm(*this);
}

void TimerObject::CancelRoutine() {
  TitleRuntime* const runtime = std::exchange(routine_runtime_, nullptr);
  if (!runtime) {
    return;
  }
  {
    const std::lock_guard lock(cancel_count_->mutex);
    ++cancel_count_->count;
  }
  if (const ThreadPin thread = runtime->GetThreadRegistry().Find(callback_thread_id)) {
    thread->RemoveTimerAPCs(cancel_count_.get());
  }
}

X_STATUS TimerObject::Set(TitleRuntime& runtime, i64 due_time, u32 period_ms, u32 routine,
                          u32 routine_arg, bool resume) {
  const std::lock_guard lock(set_mutex);
  const std::weak_ptr<rex::platform::TimerQueueWaitItem> previous = expiry;
  Disarm(*this);
  CancelRoutine();
  callback_thread_id = KernelThread::GetCallingThread()->GetThreadID();
  callback_routine = routine;
  callback_routine_arg = routine_arg;
  rex::platform::Event* const host_event = event.get();
  host_event->Reset();
  const u32 scaled_period = Clock::ScaleGuestDurationMillis(period_ms);
  auto callback = [runtime = &runtime, host = host_event, thread_id = callback_thread_id, routine,
                   routine_arg, cancel_count = cancel_count_,
                   cancels = cancel_count_->count](void*) {
    host->Set();
    if (!routine) {
      return;
    }
    const u64 time = rex::Clock::GetGuestSystemTime();
    const u32 time_low = static_cast<u32>(time);
    const u32 time_high = static_cast<u32>(time >> 32);
    auto& dispatcher = static_cast<Dispatcher&>(StateOf(*runtime).GetDPCQueue());
    if (!dispatcher.IsRunning()) {
      REXSYS_WARN("timer completion routine {:08X} dropped, the dispatcher is stopped", routine);
      return;
    }
    auto queue_apc = [runtime, thread_id, routine, routine_arg, time_low, time_high, cancel_count,
                      cancels] {
      const ThreadPin thread = runtime->GetThreadRegistry().Find(thread_id);
      const std::lock_guard queue_lock(cancel_count->mutex);
      if (!thread || cancel_count->count != cancels) {
        return;
      }
      REXSYS_DEBUG("Timer enqueuing APC to {:08X}({:08X}, {:08X}, {:08X})", routine, routine_arg,
                   time_low, time_high);
      thread->EnqueueAPC(routine, routine_arg, time_low, time_high, cancel_count);
    };
    if (KernelThread::IsCallingThread()) {
      queue_apc();
    } else {
      dispatcher.Post(std::move(queue_apc));
    }
  };
  if (routine) {
    routine_runtime_ = &runtime;
  }
  if (!QueueExpiry(*this, runtime, due_time, scaled_period, std::move(callback))) {
    return X_STATUS_UNSUCCESSFUL;
  }
  auto& set_timers = KernelThread::GetCallingThread()->set_timers_;
  RemoveExpiry(set_timers, previous);
  set_timers.push_back(expiry);
  return resume ? X_STATUS_TIMER_RESUME_IGNORED : X_STATUS_SUCCESS;
}

X_STATUS TimerObject::SetDPC(TitleRuntime& runtime, u32 ktimer, i64 due_time, u32 period_ms,
                             u32 dpc) {
  const std::lock_guard lock(set_mutex);
  Disarm(*this);
  rex::platform::Event* const host_event = event.get();
  host_event->Reset();
  const u32 scaled_period = Clock::ScaleGuestDurationMillis(period_ms);
  auto callback = [runtime = &runtime, host = host_event, ktimer, dpc,
                   periodic = scaled_period != 0](void*) {
    auto* object = StateOf(*runtime).GetAddressSpace()->TranslateVirtual<X_KTIMER*>(ktimer);
    object->header.signal_state = 1;
    if (!periodic) {
      object->header.inserted = 0;
    }
    if (dpc) {
      const u64 time = rex::Clock::GetGuestSystemTime();
      auto& dispatcher = static_cast<Dispatcher&>(StateOf(*runtime).GetDPCQueue());
      dispatcher.Queue(dpc, static_cast<u32>(time), static_cast<u32>(time >> 32));
      dispatcher.PostDrain();
    }
    host->Set();
  };
  if (!QueueExpiry(*this, runtime, due_time, scaled_period, std::move(callback))) {
    return X_STATUS_UNSUCCESSFUL;
  }
  return X_STATUS_SUCCESS;
}

i32 TimerObject::Cancel() {
  const std::lock_guard lock(set_mutex);
  const std::weak_ptr<rex::platform::TimerQueueWaitItem> previous = expiry;
  Disarm(*this);
  if (KernelThread::IsCallingThread()) {
    RemoveExpiry(KernelThread::GetCallingThread()->set_timers_, previous);
  }
  CancelRoutine();
  return event->IsSignaled() ? 1 : 0;
}

}  // namespace rex::kernel
