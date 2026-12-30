#include "kernel/thread_registry.h"
#include "kernel/guest_stack.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>

#include <format>

#include <rex/kernel/types/thread.h>
#include <rex/kernel/xboxkrnl.h>
#include <rex/logging/log_category.h>
#include <rex/bit.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/kernel_thread.h>
#include "kernel/title_state.h"
#include "kernel/thread_wait.h"

namespace rex::kernel {

ThreadRef::~ThreadRef() {
  registry->MarkHandlesClosed(thread_id);
}

ThreadRegistry::ThreadRegistry(TitleRuntime& runtime, ObjectTable& table)
    : runtime_(runtime), table_(table) {}

ThreadRegistry::~ThreadRegistry() = default;

void ThreadRegistry::Dispose(std::unique_ptr<KernelThread> thread) {
  if (!thread) {
    return;
  }
  KernelThread* raw = thread.release();
  if (raw->pins.Retire()) {
    delete raw;
  }
}

Result<X_HANDLE> ThreadRegistry::CreateTaskThread(u32 start_address, u32 start_context) {
  return StartKernelThread(
      std::make_unique<KernelThread>(runtime_, 0, 0, start_address, start_context, 0, true));
}

ICallingThread* ThreadRegistry::GetCallingThread() {
  return KernelThread::GetCallingThread();
}

rex::platform::WaitResult ThreadRegistry::WaitHostObject(rex::platform::WaitHandle* handle,
                                                         std::chrono::milliseconds timeout) {
  return rex::kernel::WaitHostObject(handle, timeout);
}

X_STATUS ThreadRegistry::WaitGuestObject(X_HANDLE handle, u32 wait_reason, u32 processor_mode,
                                         u32 alertable, u64* opt_timeout) {
  ObjectPin object = table_.Get(handle);
  if (!object) {
    return X_STATUS_INVALID_HANDLE;
  }
  return WaitPinnedObject(runtime_, object, wait_reason, processor_mode, alertable, opt_timeout);
}

X_STATUS ThreadRegistry::WaitGuestObjects(std::span<const X_HANDLE> handles, u32 wait_type,
                                          u32 wait_reason, u32 processor_mode, u32 alertable,
                                          u64* opt_timeout) {
  REX_ASSERT(wait_type <= 1);
  std::optional<std::vector<ObjectPin>> objects = table_.GetEach(handles);
  if (!objects) {
    return X_STATUS_INVALID_PARAMETER;
  }
  const X_STATUS result = WaitPinnedObjects(runtime_, *objects, wait_type, wait_reason,
                                            processor_mode, alertable, opt_timeout);
  if (alertable && result == X_STATUS_USER_APC) {
    KernelThread::GetCallingThread()->DeliverAPCs();
  }
  return result;
}

rex::platform::WaitResult ThreadRegistry::WaitHostSockets(
    std::span<const rex::platform::SocketWait> sockets, std::chrono::milliseconds timeout) {
  return rex::kernel::WaitHostSockets(sockets, timeout);
}

void ThreadRegistry::SleepCurrentThread(std::chrono::microseconds duration) {
  KernelThread::SleepFor(duration);
}

Result<X_HANDLE> ThreadRegistry::StartKernelThread(std::unique_ptr<KernelThread> thread) {
  KernelThread* raw = thread.get();
  raw->thread_id_ = ++next_id_;
  raw->registry_ = this;
  const bool system_thread = !raw->IsGuestThread() || (raw->creation_params_.creation_flags & 2);
  // The console sizes the thread object as the thread block plus the TLS of the title process.
  const auto* title_process = raw->GetAddressSpace()->TranslateVirtual<const X_KPROCESS*>(
      StateOf(runtime_).GetTitleProcess());
  u32 object_size = sizeof(X_KTHREAD) + title_process->tls_slot_size;
  if (!(raw->creation_params_.creation_flags & 8)) {
    object_size += title_process->tls_data_size;
  }
  ObjectBlock block =
      AllocObjectBlock(raw->GetAddressSpace(), object_size,
                       StateOf(runtime_).GetObjectTypeAddress(ObjectType::kThread), nullptr,
                       ObjectBlockOptions{.attributes = system_thread ? 0x2000u : 0x1000u,
                                          .is_thread_object = true});
  if (!block.address) {
    return Err<X_HANDLE>(StatusError(X_STATUS_NO_MEMORY));
  }
  raw->SetGuestObject(block.address);
  block.owned = false;
  Result<X_HANDLE> handle =
      table_.Emplace<ThreadRef>(AddOptions{{}, block}, raw->GetThreadID(), this);
  if (!handle) {
    return handle;
  }
  raw->SetHandle(*handle);
  const X_STATUS status = raw->Create();
  if (XFAILED(status)) {
    raw->WriteExitState(status);
    CloseOwned(table_, *handle);
    return Err<X_HANDLE>(StatusError(status));
  }
  bool published = false;
  {
    std::unique_lock lock(mutex_);
    if (!raw->IsGuestThread() || !StateOf(runtime_).IsTerminatingTitle()) {
      threads_.emplace(raw->GetThreadID(), std::move(thread));
      published = true;
    }
  }
  if (!published) {
    raw->Abandon();
    raw->ReleaseReference();
    CloseOwned(table_, *handle);
    return Err<X_HANDLE>(StatusError(X_STATUS_PROCESS_IS_TERMINATING));
  }
  raw->Start();
  return handle;
}

ThreadPin ThreadRegistry::Find(u32 thread_id) {
  std::shared_lock lock(mutex_);
  auto it = threads_.find(thread_id);
  if (it == threads_.end()) {
    return {};
  }
  it->second->pins.Pin();
  return ThreadPin(it->second.get());
}

ThreadPin ThreadRegistry::FindByHandle(X_HANDLE handle) {
  auto ref = table_.Get<ThreadRef>(handle);
  if (!ref) {
    return {};
  }
  return Find(ref->thread_id);
}

std::vector<ThreadPin> ThreadRegistry::GetAll() {
  std::vector<ThreadPin> results;
  std::shared_lock lock(mutex_);
  results.reserve(threads_.size());
  for (auto& [id, thread] : threads_) {
    thread->pins.Pin();
    results.emplace_back(thread.get());
  }
  return results;
}

void ThreadRegistry::MarkExited(KernelThread& thread) {
  std::unique_ptr<KernelThread> retired;
  {
    std::unique_lock lock(mutex_);
    thread.exited_ = true;
    if (thread.handles_closed_) {
      auto it = threads_.find(thread.GetThreadID());
      retired = std::move(it->second);
      threads_.erase(it);
    }
  }
  Dispose(std::move(retired));
}

void ThreadRegistry::MarkHandlesClosed(u32 thread_id) {
  std::unique_ptr<KernelThread> retired;
  {
    std::unique_lock lock(mutex_);
    auto it = threads_.find(thread_id);
    if (it == threads_.end()) {
      return;
    }
    it->second->handles_closed_ = true;
    if (it->second->exited_) {
      retired = std::move(it->second);
      threads_.erase(it);
    }
  }
  Dispose(std::move(retired));
}

std::optional<u32> ThreadRegistry::AllocateTLS(PPCContext* context) {
  if (!context) {
    REXSYS_FAIL(std::nullopt, "AllocateTLS: null PPCContext");
  }

  auto globals = StateOf(runtime_).GetAddressSpace()->TranslateVirtual<KernelGuestGlobals*>(
      StateOf(runtime_).GetKernelGlobals());
  auto tls_lock = &globals->tls_lock;
  auto old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*StateOf(runtime_).GetAddressSpace(),
                                                        context, tls_lock);

  std::optional<u32> result;

  auto current_thread = KernelThread::GetCallingThread();
  if (!current_thread) {
    REXSYS_ERROR("AllocateTLS: no current thread");
    kernel::xboxkrnl::KeKfReleaseSpinLock(*StateOf(runtime_).GetAddressSpace(), context, tls_lock,
                                          old_irql);
    return std::nullopt;
  }

  auto process_ptr = StateOf(runtime_).GetAddressSpace()->TranslateVirtual<X_KPROCESS*>(
      static_cast<u32>(current_thread->GetGuestObject<X_KTHREAD>()->process));
  if (!process_ptr) {
    REXSYS_ERROR("AllocateTLS: failed to resolve current process");
    kernel::xboxkrnl::KeKfReleaseSpinLock(*StateOf(runtime_).GetAddressSpace(), context, tls_lock,
                                          old_irql);
    return std::nullopt;
  }

  for (u32 bitmap_index = 0; bitmap_index < 8; ++bitmap_index) {
    u32 bitmap_value = static_cast<u32>(process_ptr->tls_slot_bitmap[bitmap_index]);
    u32 leading_zeros = rex::lzcnt(bitmap_value);
    if (leading_zeros == 32) {
      continue;
    }

    u32 slot = bitmap_index * 32 + leading_zeros;
    if (slot >= 256) {
      continue;
    }

    u32 bit_index = 31 - leading_zeros;
    process_ptr->tls_slot_bitmap[bitmap_index] = bitmap_value & ~(1U << bit_index);
    result = slot;
    break;
  }

  kernel::xboxkrnl::KeKfReleaseSpinLock(*StateOf(runtime_).GetAddressSpace(), context, tls_lock,
                                        old_irql);
  return result;
}

void ThreadRegistry::FreeTLS(PPCContext* context, u32 slot) {
  if (!context) {
    REXSYS_ERROR("FreeTLS: null PPCContext");
    return;
  }
  if (slot >= 256) {
    REXSYS_WARN("FreeTLS: invalid TLS slot {}", slot);
    return;
  }

  auto current_thread = KernelThread::GetCallingThread();
  if (!current_thread) {
    REXSYS_ERROR("FreeTLS: no current thread");
    return;
  }

  auto current_kthread = current_thread->GetGuestObject<X_KTHREAD>();
  if (!current_kthread) {
    REXSYS_ERROR("FreeTLS: failed to resolve current KTHREAD");
    return;
  }

  auto process_ptr = StateOf(runtime_).GetAddressSpace()->TranslateVirtual<X_KPROCESS*>(
      static_cast<u32>(current_kthread->process));
  if (!process_ptr) {
    REXSYS_ERROR("FreeTLS: failed to resolve current process");
    return;
  }

  auto globals = StateOf(runtime_).GetAddressSpace()->TranslateVirtual<KernelGuestGlobals*>(
      StateOf(runtime_).GetKernelGlobals());
  auto tls_lock = &globals->tls_lock;
  auto old_irql = kernel::xboxkrnl::KeKfAcquireSpinLock(*StateOf(runtime_).GetAddressSpace(),
                                                        context, tls_lock);

  u32 bitmap_index = slot / 32;
  u32 bit_mask = 1U << (31 - (slot % 32));
  u32 bitmap_value = static_cast<u32>(process_ptr->tls_slot_bitmap[bitmap_index]);

  if (bitmap_value & bit_mask) {
    REXSYS_WARN("FreeTLS: slot {} already free", slot);
    kernel::xboxkrnl::KeKfReleaseSpinLock(*StateOf(runtime_).GetAddressSpace(), context, tls_lock,
                                          old_irql);
    return;
  }

  const std::vector<ThreadPin> threads = GetAll();
  u32 current_process_ptr = static_cast<u32>(current_kthread->process);

  for (const ThreadPin& thread : threads) {
    if (!thread || !thread->IsGuestThread()) {
      continue;
    }
    auto thread_kthread = thread->GetGuestObject<X_KTHREAD>();
    if (thread_kthread && static_cast<u32>(thread_kthread->process) == current_process_ptr) {
      thread->SetTLSValue(slot, 0);
    }
  }

  process_ptr->tls_slot_bitmap[bitmap_index] = bitmap_value | bit_mask;

  kernel::xboxkrnl::KeKfReleaseSpinLock(*StateOf(runtime_).GetAddressSpace(), context, tls_lock,
                                        old_irql);
}

std::optional<GuestFiber> ThreadRegistry::FindFiber(u32 address) {
  std::lock_guard lock(fiber_mutex_);
  auto it = fiber_map_.find(address);
  return it != fiber_map_.end() ? std::optional<GuestFiber>(it->second) : std::nullopt;
}

void ThreadRegistry::RegisterFiber(u32 address, const GuestFiber& info) {
  std::lock_guard lock(fiber_mutex_);
  fiber_map_[address] = info;
}

void ThreadRegistry::UnregisterFiber(u32 address) {
  std::lock_guard lock(fiber_mutex_);
  fiber_map_.erase(address);
}

const char* ThreadRegistry::GetOrCreateFiberName(u32 address, const char* thread_name) {
  std::lock_guard lock(fiber_name_pool_mutex_);
  auto it = fiber_name_pool_.find(address);
  if (it != fiber_name_pool_.end()) {
    return it->second.get();
  }
  auto name = std::format("Fiber {:08X} ({})", address, thread_name);
  auto buf = std::make_unique<char[]>(name.size() + 1);
  std::memcpy(buf.get(), name.c_str(), name.size() + 1);
  const char* ptr = buf.get();
  fiber_name_pool_.emplace(address, std::move(buf));
  return ptr;
}

void ThreadRegistry::WaitForHosts(std::chrono::milliseconds interval) {
  host_fence_->WaitIdle(KernelThread::IsCallingThread() ? 1 : 0, interval, [interval](u32 running) {
    REXSYS_WARN("{} host threads still run after {} ms, teardown waits for them", running,
                interval.count());
  });
}

void ThreadRegistry::DestroyFibers() {
  decltype(fiber_map_) fibers;
  {
    std::lock_guard lock(fiber_mutex_);
    fibers.swap(fiber_map_);
  }
  for (auto& [guest_addr, info] : fibers) {
    if (info.host_fiber && !info.is_thread_fiber) {
      info.host_fiber->Destroy();
    }
    if (!info.is_thread_fiber) {
      FreeGuestStack(*StateOf(runtime_).GetAddressSpace(), info.guest_stack_bottom);
    }
    if (info.guest_context_addr) {
      StateOf(runtime_).GetAddressSpace()->Free(info.guest_context_addr);
    }
  }
}

void ThreadRegistry::RegisterThreadNotify(u32 notification) {
  std::lock_guard lock(notify_mutex_);
  if (std::ranges::find(thread_notifications_, notification) == thread_notifications_.end()) {
    thread_notifications_.push_back(notification);
  }
}

void ThreadRegistry::UnregisterThreadNotify(u32 notification) {
  std::lock_guard lock(notify_mutex_);
  std::erase(thread_notifications_, notification);
}

std::vector<u32> ThreadRegistry::GetThreadNotifications() {
  std::lock_guard lock(notify_mutex_);
  return thread_notifications_;
}

}  // namespace rex::kernel
