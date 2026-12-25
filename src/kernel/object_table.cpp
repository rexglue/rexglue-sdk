/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "kernel/object_table.h"

#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>

#include <rex/assert.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/types/thread.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/mutant_object.h>
#include <rex/kernel/object/semaphore_object.h>
#include <rex/kernel/object/timer_object.h>
#include <rex/kernel/object/object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/object/xam_object.h>
#include <rex/kernel/object/object_block.h>
#include <rex/kernel/object/kernel_object.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

// Stamped into guest-owned X_DISPATCH_HEADER::wait_list_flink when ResolveObject lazily binds an
// inline guest header (as_type < 0, e.g. XACT reusing inline X_KEVENTs without KeInitializeEvent).
// If the guest reinitializes the header in place, wait_list_flink is overwritten and invalidates
// the stale cached host object without affecting objects registered via Emplace or KeInitialize*.
constexpr u32 kGuestHeaderSentinel = 0x584F424Au;

bool TypeMatchesHeader(ObjectType type, u32 header_type) {
  switch (type) {
    case ObjectType::kEvent:
      return header_type == kDispatcherManualResetEvent || header_type == kDispatcherAutoResetEvent;
    case ObjectType::kSemaphore:
      return header_type == kDispatcherSemaphore;
    case ObjectType::kMutant:
      return header_type == kDispatcherMutant;
    case ObjectType::kTimer:
      return header_type == kDispatcherManualResetTimer || header_type == kDispatcherAutoResetTimer;
    default:
      return true;
  }
}

std::unique_ptr<KernelObject> MakeGuestObject(u32 address, i32 as_type, X_DISPATCH_HEADER* header,
                                              void* native_ptr) {
  switch (as_type) {
    case 0:
    case 1:
      return MakeObject<EventObject>(*header);
    case kDispatcherMutant: {
      const auto* mutant = reinterpret_cast<const X_KMUTANT*>(native_ptr);
      const bool owned_here = static_cast<i32>(static_cast<u32>(header->signal_state)) <= 0 &&
                              KernelThread::IsInThread() &&
                              KernelThread::GetCallingThread()->GetGuestObject() ==
                                  static_cast<u32>(mutant->owner_thread);
      return MakeObject<MutantObject>(owned_here, address);
    }
    case 5: {
      auto object = MakeObject<SemaphoreObject>(*reinterpret_cast<X_KSEMAPHORE*>(native_ptr));
      REX_ASSERT(std::get<SemaphoreObject>(object->data).semaphore);
      return object;
    }
    case kDispatcherManualResetTimer:
    case kDispatcherAutoResetTimer:
      return MakeObject<TimerObject>(static_cast<u32>(as_type - 8));
    default:
      REXSYS_WARN("Guest object at {:08X} has the unsupported type {}", address, as_type);
      return nullptr;
  }
}

void PublishHostState(ObjectData& live, ObjectData& fresh) {
  if (auto* event = std::get_if<EventObject>(&live)) {
    auto& other = std::get<EventObject>(fresh);
    event->manual_reset.store(other.manual_reset.load());
    event->event.Replace(other.event.Take());
  } else if (auto* semaphore = std::get_if<SemaphoreObject>(&live)) {
    auto& other = std::get<SemaphoreObject>(fresh);
    semaphore->maximum_count = other.maximum_count;
    semaphore->semaphore.Replace(other.semaphore.Take());
  } else if (auto* mutant = std::get_if<MutantObject>(&live)) {
    auto& other = std::get<MutantObject>(fresh);
    mutant->Adopt(other);
  } else if (auto* timer = std::get_if<TimerObject>(&live)) {
    auto& other = std::get<TimerObject>(fresh);
    timer->timer.Replace(other.timer.Take());
  }
}

void RebuildHostState(KernelObject& object, u32 address, i32 as_type, X_DISPATCH_HEADER* header,
                      void* native_ptr) {
  if (!TypeMatchesHeader(object.GetType(), header->type)) {
    return;
  }
  std::unique_ptr<KernelObject> fresh = MakeGuestObject(address, as_type, header, native_ptr);
  if (!fresh || fresh->GetType() != object.GetType()) {
    return;
  }
  PublishHostState(object.data, fresh->data);
}

}  // namespace

KernelObject::~KernelObject() {
  if (owns_guest_block && memory != nullptr) {
    FreeObjectBlock(memory, guest_ptr, workspace);
  }
}

ObjectTable::ObjectTable(GuestAddressSpace* memory) : memory_(memory) {}

ObjectTable::~ObjectTable() {
  log::NoThrow(log::system, [this] { Reset(); });
}

void ObjectTable::Reset() {
  std::vector<KernelObject*> retired;
  {
    std::unique_lock lock(mutex_);
    std::lock_guard name_lock(name_mutex_);
    for (auto& [raw, owned] : objects_) {
      retired.push_back(owned.release());
    }
    objects_.clear();
    names_.clear();
    block_objects_.clear();
    slots_.clear();
    last_free_slot_ = 0;
  }
  for (KernelObject* object : retired) {
    Retire(object);
  }
}

void ObjectTable::Retire(KernelObject* object) {
  if (object->pins.Retire()) {
    delete object;
  }
}

X_HANDLE ObjectTable::Translate(X_HANDLE handle) const {
  if (handle == 0xFFFFFFFF) {
    return 0;
  }
  if (handle == 0xFFFFFFFE) {
    return KernelThread::IsInThread() ? KernelThread::GetCurrentThreadHandle() : 0;
  }
  return handle;
}

ObjectTable::Slot* ObjectTable::FindSlot(X_HANDLE handle) {
  if (handle < kHandleBase) {
    return nullptr;
  }
  const u32 index = GetHandleSlot(handle);
  if (index == 0 || index >= slots_.size()) {
    return nullptr;
  }
  Slot* slot = &slots_[index];
  return slot->object != nullptr ? slot : nullptr;
}

u32 ObjectTable::AllocSlot() {
  const u32 capacity = static_cast<u32>(slots_.size());
  u32 slot = last_free_slot_;
  for (u32 scanned = 0; scanned < capacity; ++scanned) {
    if (slot != 0 && slots_[slot].object == nullptr) {
      last_free_slot_ = slot;
      return slot;
    }
    slot = (slot + 1) % capacity;
  }
  const u32 new_capacity = std::max(16 * 1024u, capacity * 2);
  slots_.resize(new_capacity);
  last_free_slot_ = std::max(capacity, 1u);
  return last_free_slot_;
}

X_HANDLE ObjectTable::AddSlot(KernelObject* object) {
  const u32 index = AllocSlot();
  const X_HANDLE handle = kHandleBase + (index << 2);
  slots_[index] = Slot{object};
  object->handles.push_back(handle);
  return handle;
}

KernelObject* ObjectTable::Register(std::unique_ptr<KernelObject> object,
                                    const AddOptions& options) {
  object->destroy = [](KernelObject* retired) noexcept { delete retired; };
  object->memory = memory_;
  object->guest_ptr = options.block.address;
  object->owns_guest_block = options.block.owned;
  object->workspace = options.block.workspace;
  KernelObject* raw = object.get();
  if (options.block.address) {
    block_objects_.insert_or_assign(options.block.address, raw);
  }
  objects_.emplace(raw, std::move(object));
  return raw;
}

Result<X_HANDLE> ObjectTable::Add(std::unique_ptr<KernelObject> object, const AddOptions& options) {
  std::unique_lock lock(mutex_);
  KernelObject* raw = Register(std::move(object), options);
  const X_HANDLE handle = AddSlot(raw);
  if (!options.name.empty() && AddName(options.name, handle)) {
    raw->name = std::string(options.name);
  }
  return handle;
}

u32 ObjectTable::GetTypeAddress(ObjectType type) const {
  return owner_ != nullptr ? StateOf(*owner_).GetObjectTypeAddress(type) : 0;
}

ObjectBlock ObjectTable::AllocateObjectBlock(u32 size, ObjectType type, ObjectBlockHeap heap) {
  return AllocObjectBlock(memory_, size, GetTypeAddress(type),
                          heap == ObjectBlockHeap::kWorkspace ? workspace_ : nullptr);
}

Result<X_HANDLE> ObjectTable::AddEvent(bool manual_reset, bool initial_state) {
  return CreateObject<EventObject>(0, sizeof(X_KEVENT), manual_reset, initial_state);
}

Result<X_HANDLE> ObjectTable::AddXAMObject(std::unique_ptr<IXAMObject> body,
                                           const AddOptions& options) {
  return Add(std::make_unique<KernelObject>(std::in_place_type<XAMObject>, std::move(body)),
             options);
}

Result<X_HANDLE> ObjectTable::AddFile(std::unique_ptr<filesystem::IFile> file, bool synchronous,
                                      bool unbuffered) {
  ObjectBlock block =
      AllocateObjectBlock(kFileObjectSize, ObjectType::kFile, ObjectBlockHeap::kSystem);
  if (!block.address) {
    return Err<X_HANDLE>(StatusError(X_STATUS_NO_MEMORY));
  }
  *memory_->TranslateVirtual<be_u16*>(block.address) = kFileObjectTypeId;
  std::unique_ptr<KernelObject> object =
      MakeObject<FileObject>(std::move(file), synchronous, unbuffered);
  std::get<FileObject>(object->data).owner = owner_;
  return Add(std::move(object), AddOptions{{}, block});
}

Result<X_HANDLE> ObjectTable::AddWithBlock(std::unique_ptr<KernelObject> object, u32 attributes_ptr,
                                           u32 block_size) {
  const std::string name = NameFromAttributes(memory_, attributes_ptr);
  ObjectBlock block;
  if (block_size) {
    const size_t separator = name.rfind('\\');
    const u32 name_length = static_cast<u32>(
        separator == std::string::npos ? name.size() : name.size() - separator - 1);
    block = AllocObjectBlock(memory_, block_size, GetTypeAddress(object->GetType()), nullptr,
                             ObjectBlockOptions{.name_length = name_length});
    if (!block.address) {
      return Err<X_HANDLE>(StatusError(X_STATUS_NO_MEMORY));
    }
  }
  Result<X_HANDLE> handle = Add(std::move(object), AddOptions{name, block});
  if (!handle && block.address) {
    FreeObjectBlock(memory_, block.address);
  }
  return handle;
}

Result<X_HANDLE> ObjectTable::Duplicate(X_HANDLE handle) {
  handle = Translate(handle);
  std::unique_lock lock(mutex_);
  Slot* source = FindSlot(handle);
  if (!source) {
    return Err<X_HANDLE>(StatusError(X_STATUS_INVALID_HANDLE));
  }
  return AddSlot(source->object);
}

Result<X_HANDLE> ObjectTable::Open(const ObjectPin& object) {
  std::unique_lock lock(mutex_);
  KernelObject* raw = &object.GetKernelObject();
  if (!objects_.contains(raw)) {
    return Err<X_HANDLE>(StatusError(X_STATUS_INVALID_HANDLE));
  }
  return AddSlot(raw);
}

KernelObject* ObjectTable::Settle(KernelObject* object) {
  if (!object->handles.empty() || object->pointer_refs > 0 || object->header_hold) {
    return nullptr;
  }
  if (auto block = block_objects_.find(object->guest_ptr);
      block != block_objects_.end() && block->second == object) {
    block_objects_.erase(block);
  }
  auto owned = objects_.find(object);
  KernelObject* released = owned->second.release();
  objects_.erase(owned);
  return released;
}

KernelObject* ObjectTable::Detach(KernelObject* object, X_HANDLE handle) {
  slots_[GetHandleSlot(handle)] = Slot{};
  std::erase(object->handles, handle);
  if (!object->name.empty()) {
    std::lock_guard name_lock(name_mutex_);
    auto it = names_.find(string::StringKeyIgnoreCase(object->name));
    if (it != names_.end() && it->second == handle) {
      if (!object->handles.empty()) {
        it->second = object->handles.front();
      } else {
        names_.erase(it);
      }
    }
  }
  return Settle(object);
}

Result<void> ObjectTable::Close(X_HANDLE handle) {
  handle = Translate(handle);
  if (!handle) {
    return Err(StatusError(X_STATUS_INVALID_HANDLE));
  }
  KernelObject* retired = nullptr;
  {
    std::unique_lock lock(mutex_);
    Slot* slot = FindSlot(handle);
    if (!slot) {
      return Err(StatusError(X_STATUS_INVALID_HANDLE));
    }
    retired = Detach(slot->object, handle);
  }
  if (retired) {
    Retire(retired);
  }
  return Ok();
}

Result<void> ObjectTable::Reference(const ObjectPin& object) {
  std::unique_lock lock(mutex_);
  KernelObject* raw = &object.GetKernelObject();
  if (!objects_.contains(raw)) {
    return Err(StatusError(X_STATUS_INVALID_HANDLE));
  }
  ++raw->pointer_refs;
  return Ok();
}

Result<void> ObjectTable::Dereference(const ObjectPin& object) {
  KernelObject* retired = nullptr;
  {
    std::unique_lock lock(mutex_);
    KernelObject* raw = &object.GetKernelObject();
    if (!objects_.contains(raw)) {
      return Err(StatusError(X_STATUS_INVALID_HANDLE));
    }
    if (raw->pointer_refs == 0) {
      return Err(StatusError(X_STATUS_INVALID_PARAMETER));
    }
    --raw->pointer_refs;
    retired = Settle(raw);
  }
  if (retired) {
    Retire(retired);
  }
  return Ok();
}

ObjectPin ObjectTable::GetByAddress(u32 address) {
  std::shared_lock lock(mutex_);
  auto block = block_objects_.find(address);
  if (block == block_objects_.end()) {
    return {};
  }
  block->second->pins.Pin();
  return ObjectPin(block->second, 0);
}

ObjectPin ObjectTable::Get(X_HANDLE handle) {
  handle = Translate(handle);
  if (!handle) {
    return {};
  }
  std::shared_lock lock(mutex_);
  Slot* slot = FindSlot(handle);
  if (!slot) {
    return {};
  }
  slot->object->pins.Pin();
  return ObjectPin(slot->object, handle);
}

std::vector<ObjectPin> ObjectTable::GetAll() {
  std::vector<ObjectPin> results;
  std::shared_lock lock(mutex_);
  results.reserve(objects_.size());
  for (auto& [raw, owned] : objects_) {
    raw->pins.Pin();
    results.emplace_back(raw, raw->handles.empty() ? 0 : raw->handles.front());
  }
  return results;
}

Result<void> ObjectTable::AddName(std::string_view name, X_HANDLE handle) {
  std::lock_guard lock(name_mutex_);
  if (names_.count(string::StringKeyIgnoreCase(name))) {
    return Err(StatusError(X_STATUS_OBJECT_NAME_COLLISION));
  }
  names_.insert({string::StringKeyIgnoreCase::Create(name), handle});
  return Ok();
}

Result<X_HANDLE> ObjectTable::OpenByName(std::string_view name) {
  std::unique_lock lock(mutex_);
  X_HANDLE handle = kXInvalidHandleValue;
  {
    std::lock_guard name_lock(name_mutex_);
    auto it = names_.find(string::StringKeyIgnoreCase(name));
    if (it != names_.end()) {
      handle = it->second;
    }
  }
  Slot* slot = handle == kXInvalidHandleValue ? nullptr : FindSlot(handle);
  if (!slot) {
    return Err<X_HANDLE>(StatusError(X_STATUS_OBJECT_NAME_NOT_FOUND));
  }
  return AddSlot(slot->object);
}

void ObjectTable::ForgetAddress(u32 address) {
  ObjectPin object = GetByAddress(address);
  if (!object) {
    return;
  }
  if (auto* timer = std::get_if<TimerObject>(&object.GetData())) {
    (void)timer->Cancel();
  }
  KernelObject* retired = nullptr;
  {
    std::unique_lock lock(mutex_);
    KernelObject* raw = &object.GetKernelObject();
    if (!objects_.contains(raw)) {
      return;
    }
    if (raw->owns_guest_block) {
      raw->reinit_requests.fetch_add(1, std::memory_order_release);
      return;
    }
    if (!raw->header_hold) {
      return;
    }
    raw->header_hold = false;
    retired = Settle(raw);
  }
  if (retired) {
    Retire(retired);
  }
}

ObjectPin ObjectTable::ResolveObject(u32 address, i32 as_type) {
  REX_ASSERT(memory_ != nullptr);
  if (address == 0) {
    return {};
  }
  void* native_ptr = memory_->TranslateVirtual(address);
  auto* header = reinterpret_cast<X_DISPATCH_HEADER*>(native_ptr);
  {
    std::shared_lock table_lock(mutex_);
    if (auto block = block_objects_.find(address); block != block_objects_.end()) {
      KernelObject* object = block->second;
      const bool current =
          object->owns_guest_block
              ? object->reinit_requests.load(std::memory_order_acquire) ==
                    object->reinit_done.load(std::memory_order_acquire)
              : (TypeMatchesHeader(object->GetType(), header->type) &&
                 (!object->header_sentinel || header->wait_list_flink == kGuestHeaderSentinel));
      if (current) {
        object->pins.Pin();
        return ObjectPin(object, 0);
      }
    }
  }
  std::lock_guard lock(identity_mutex_);
  const bool stamp_sentinel = as_type < 0;
  if (as_type == -1) {
    as_type = header->type;
  }
  bool stale = false;
  KernelObject* hit = nullptr;
  {
    std::shared_lock table_lock(mutex_);
    if (auto block = block_objects_.find(address); block != block_objects_.end()) {
      if (block->second->owns_guest_block ||
          (TypeMatchesHeader(block->second->GetType(), header->type) &&
           (!block->second->header_sentinel || header->wait_list_flink == kGuestHeaderSentinel))) {
        block->second->pins.Pin();
        hit = block->second;
      } else {
        stale = true;
      }
    }
  }
  if (hit) {
    if (hit->owns_guest_block) {
      // reinit_done is stored after the rebuild, so a lookup that skips the identity lock cannot
      // use the object while its host state is replaced.
      const u32 requested = hit->reinit_requests.load(std::memory_order_acquire);
      if (requested != hit->reinit_done.load(std::memory_order_acquire)) {
        RebuildHostState(*hit, address, as_type, header, native_ptr);
        hit->reinit_done.store(requested, std::memory_order_release);
      }
    }
    return ObjectPin(hit, 0);
  }
  if (stale) {
    ForgetAddress(address);
  }
  std::unique_ptr<KernelObject> object = MakeGuestObject(address, as_type, header, native_ptr);
  if (!object) {
    return {};
  }
  if (stamp_sentinel) {
    header->wait_list_flink = kGuestHeaderSentinel;
  }
  std::unique_lock table_lock(mutex_);
  KernelObject* raw = Register(std::move(object), AddOptions{{}, ObjectBlock{address}});
  raw->header_hold = true;
  raw->header_sentinel = stamp_sentinel;
  raw->pins.Pin();
  return ObjectPin(raw, 0);
}

}  // namespace rex::kernel
