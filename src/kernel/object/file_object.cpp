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

#include <rex/filesystem/directory.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/logging/log_category.h>
#include <rex/string/text.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/io_completion_object.h>
#include <rex/kernel/object/file_object.h>
#include <rex/platform/sync.h>
#include <rex/utility.h>

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include "kernel/overlapped.h"
#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

constexpr u64 kCurrentPositionOffset = ~u64{1};
constexpr u64 kEndOfFileOffset = ~u64{0};

bool IsReadOffset(u64 byte_offset) {
  return byte_offset == kCurrentPositionOffset || static_cast<i64>(byte_offset) >= 0;
}

BaseHeap* LookupBufferHeap(GuestAddressSpace& memory, u32 address, u32 length) {
  if (UINT32_MAX - address < length) {
    return nullptr;
  }
  BaseHeap* start = memory.LookupHeap(address);
  const BaseHeap* end = memory.LookupHeap(address + length - 1);
  if (!start || !end ||
      (start->GetHeapType() == HeapType::kGuestPhysical) !=
          (end->GetHeapType() == HeapType::kGuestPhysical) ||
      (start->GetHeapType() == HeapType::kGuestPhysical && start != end)) {
    return nullptr;
  }
  return start;
}

/** True when every page of a virtual range is committed and grants the required access. */
bool IsRangeCommitted(GuestAddressSpace& memory, u32 address, u32 length, bool into_buffer) {
  const u64 end = u64{address} + length;
  u64 page = address;
  while (page < end) {
    BaseHeap* heap = memory.LookupHeap(static_cast<u32>(page));
    u32 protect = 0;
    u32 state = 0;
    if (!heap || !heap->QueryProtect(static_cast<u32>(page), &protect, &state) ||
        (state & kMemoryAllocationCommit) == 0 || (protect & kMemoryProtectRead) == 0 ||
        (into_buffer && (protect & (kMemoryProtectWrite | kMemoryProtectWriteCombine)) == 0)) {
      return false;
    }
    page = (page / heap->GetPageSize() + 1) * heap->GetPageSize();
  }
  return true;
}

/** Locks the mount of an open file for the calling thread. Empty when the mount is gone. */
ScopeGuard LockMount(filesystem::IFileSystem& file_system, const filesystem::IFile& file) {
  const filesystem::FileInfo info = file.GetInfo();
  std::string mount = info.absolute_path.substr(0, info.absolute_path.size() - info.path.size());
  if (!file_system.LockMount(mount)) {
    return {};
  }
  return ScopeGuard([&file_system, mount = std::move(mount)] {
    if (auto unlocked = file_system.UnlockMount(mount); !unlocked) {
      REXSYS_DEBUG("the mount of a file was not unlocked, {}", unlocked.error().message);
    }
  });
}

}  // namespace

X_STATUS FileObject::ReadInternal(TitleRuntime& runtime, u32 buffer_address, u32 buffer_length,
                                  u64 byte_offset, u32* out_bytes_read, u32 apc_context,
                                  bool notify_completion) {
  if (!IsReadOffset(byte_offset)) {
    if (out_bytes_read) {
      *out_bytes_read = 0;
    }
    return X_STATUS_INVALID_PARAMETER;
  }
  auto* memory = StateOf(runtime).GetAddressSpace();
  const bool at_position = byte_offset == kCurrentPositionOffset;
  if (at_position) {
    byte_offset = position_;
  }

  size_t bytes_read = 0;
  X_STATUS result = X_STATUS_SUCCESS;
  if (buffer_length) {
    BaseHeap* buffer_heap = LookupBufferHeap(*memory, buffer_address, buffer_length);
    PhysicalHeap* buffer_physical_heap =
        buffer_heap && buffer_heap->GetHeapType() == HeapType::kGuestPhysical
            ? static_cast<PhysicalHeap*>(buffer_heap)
            : nullptr;
    if (!buffer_heap ||
        (buffer_physical_heap && buffer_physical_heap->QueryRangeAccess(
                                     buffer_address, buffer_address + buffer_length - 1) !=
                                     memory::PageAccess::kReadWrite) ||
        (!buffer_physical_heap &&
         !IsRangeCommitted(*memory, buffer_address, buffer_length, true))) {
      result = X_STATUS_ACCESS_VIOLATION;
    } else {
      auto read = file->Read(
          std::span<u8>(buffer_physical_heap
                            ? memory->TranslatePhysical(
                                  buffer_physical_heap->GetPhysicalAddress(buffer_address))
                            : memory->TranslateVirtual(buffer_address),
                        buffer_length),
          byte_offset);
      if (read) {
        bytes_read = *read;
      } else {
        result = ToXStatus(read.error());
      }
      if (XSUCCEEDED(result)) {
        if (buffer_physical_heap) {
          buffer_physical_heap->TriggerCallbacks(buffer_address, buffer_length, true, true);
        }

        if (is_synchronous || at_position) {
          position_ = byte_offset + bytes_read;
        }
      }
    }
  }

  if (out_bytes_read) {
    *out_bytes_read = static_cast<u32>(bytes_read);
  }

  if (notify_completion) {
    IOCompletionPacket notify;
    notify.apc_context = apc_context;
    notify.num_bytes = static_cast<u32>(bytes_read);
    notify.status = result;

    NotifyIOCompletionPorts(runtime.GetObjectTable(), *this, notify);

    async_event->Set();
  }

  return result;
}

FileObject::FileObject(std::unique_ptr<filesystem::IFile> file_in, bool synchronous,
                       bool unbuffered)
    : file(std::move(file_in)), is_synchronous(synchronous), is_unbuffered(unbuffered) {
  async_event = rex::platform::Event::CreateAutoResetEvent(false);
  REX_ASSERT(async_event != nullptr);
}

FileObject::~FileObject() {
  if (port_table == nullptr) {
    return;
  }
  for (const auto& port : completion_ports) {
    CloseOwned(*port_table, port.second);
  }
}

X_STATUS FileObject::QueryDirectory(TitleRuntime&, X_FILE_DIRECTORY_INFORMATION* out_info,
                                    size_t length, std::string_view file_name, bool restart) {
  std::lock_guard<std::mutex> lock(file_lock);
  REX_ASSERT(out_info != nullptr);

  std::optional<filesystem::FileInfo> entry;

  if (!file_name.empty()) {
    REX_ASSERT(rex::string::utf8_find_any_of(file_name, "\\") == std::string_view::npos);
    SetFindPattern(file_name);
    entry = FindNext();
    if (!entry) {
      return X_STATUS_NO_SUCH_FILE;
    }
  } else {
    const bool started = !find;
    if (started) {
      SetFindPattern({});
    } else if (restart) {
      find->Restart();
    }
    entry = FindNext();
    if (!entry) {
      return started ? X_STATUS_NO_SUCH_FILE : X_STATUS_NO_MORE_FILES;
    }
  }

  out_info->next_entry_offset = 0;
  out_info->file_index = static_cast<u32>(find->GetPosition());
  out_info->creation_time = entry->create_time;
  out_info->last_access_time = entry->access_time;
  out_info->last_write_time = entry->write_time;
  out_info->change_time = entry->write_time;
  out_info->end_of_file = entry->size;
  out_info->allocation_size = entry->allocation_size;
  out_info->attributes = std::to_underlying(entry->attributes);
  const std::string& entry_name = entry->name;
  out_info->file_name_length = static_cast<u32>(entry_name.size());
  const size_t name_room = length - offsetof(X_FILE_DIRECTORY_INFORMATION, file_name);
  const bool fits = entry_name.size() <= name_room;
  std::memcpy(out_info->file_name, entry_name.data(),
              fits ? entry_name.size() : name_room & ~size_t{3});

  return fits ? X_STATUS_SUCCESS : X_STATUS_BUFFER_OVERFLOW;
}

X_STATUS FileObject::Read(TitleRuntime& runtime, u32 buffer_address, u32 buffer_length,
                          u64 byte_offset, u32* out_bytes_read, u32 apc_context,
                          bool notify_completion) {
  std::lock_guard<std::mutex> lock(file_lock);
  return ReadInternal(runtime, buffer_address, buffer_length, byte_offset, out_bytes_read,
                      apc_context, notify_completion);
}

X_STATUS FileObject::ReadScatter(TitleRuntime& runtime, u32 segments_address, u32 length,
                                 u64 byte_offset, u32* out_bytes_read, u32 apc_context) {
  std::lock_guard<std::mutex> lock(file_lock);
  if (!IsReadOffset(byte_offset)) {
    if (out_bytes_read) {
      *out_bytes_read = 0;
    }
    return X_STATUS_INVALID_PARAMETER;
  }
  X_STATUS result = X_STATUS_SUCCESS;

  be_u32* segments = reinterpret_cast<be_u32*>(
      StateOf(runtime).GetAddressSpace()->TranslateVirtual(segments_address));

  u32 page_size = kPageSize4KiB;

  u32 read_total = 0;
  u32 read_remain = length;
  while (read_remain) {
    u32 read_length = read_remain;
    u32 read_buffer = *segments;
    if (read_length > page_size) {
      read_length = page_size;
      segments++;
    }

    u32 bytes_read = 0;
    result =
        ReadInternal(runtime, read_buffer, read_length,
                     byte_offset == kCurrentPositionOffset ? byte_offset : byte_offset + read_total,
                     &bytes_read, apc_context, false);

    if (result == X_STATUS_END_OF_FILE && read_total != 0) {
      result = X_STATUS_SUCCESS;
      break;
    }
    if (result != X_STATUS_SUCCESS) {
      break;
    }

    read_total += bytes_read;
    read_remain -= read_length;
  }

  if (out_bytes_read) {
    *out_bytes_read = read_total;
  }

  IOCompletionPacket notify;
  notify.apc_context = apc_context;
  notify.num_bytes = read_total;
  notify.status = result;

  NotifyIOCompletionPorts(runtime.GetObjectTable(), *this, notify);

  async_event->Set();

  return result;
}

X_STATUS FileObject::Write(TitleRuntime& runtime, u32 buffer_address, u32 buffer_length,
                           u64 byte_offset, u32* out_bytes_written, u32 apc_context) {
  std::lock_guard<std::mutex> lock(file_lock);
  if (!IsReadOffset(byte_offset) && byte_offset != kEndOfFileOffset) {
    if (out_bytes_written) {
      *out_bytes_written = 0;
    }
    return X_STATUS_INVALID_PARAMETER;
  }
  const filesystem::Access access = file->GetAccess();
  const bool append_only = HasFlags(access, filesystem::Access::kAppendData) &&
                           !HasFlags(access, filesystem::Access::kWriteData);
  const bool at_position = byte_offset == kCurrentPositionOffset;
  // No other handle may move the end of the file between the size and the write.
  ScopeGuard mount_lock;
  if (append_only || byte_offset == kEndOfFileOffset) {
    mount_lock = LockMount(*StateOf(runtime).GetFileSystem(), *file);
    file->Refresh();
    byte_offset = file->GetInfo().size;
  } else if (at_position) {
    byte_offset = position_;
  }

  size_t bytes_written = 0;
  X_STATUS result = X_STATUS_SUCCESS;
  auto* memory = StateOf(runtime).GetAddressSpace();
  BaseHeap* buffer_heap =
      buffer_length ? LookupBufferHeap(*memory, buffer_address, buffer_length) : nullptr;
  if (buffer_length &&
      (!buffer_heap ||
       (buffer_heap->GetHeapType() == HeapType::kGuestPhysical
            ? buffer_heap->QueryRangeAccess(buffer_address, buffer_address + buffer_length - 1) ==
                  memory::PageAccess::kNoAccess
            : !IsRangeCommitted(*memory, buffer_address, buffer_length, false)))) {
    result = X_STATUS_ACCESS_VIOLATION;
  } else {
    auto written = file->Write(
        std::span<const u8>(memory->TranslateVirtual(buffer_address), buffer_length), byte_offset);
    if (written) {
      bytes_written = *written;
    } else {
      result = ToXStatus(written.error());
    }
  }
  mount_lock.Reset();
  if (XSUCCEEDED(result) && (is_synchronous || at_position)) {
    position_ = byte_offset + bytes_written;
  }

  IOCompletionPacket notify;
  notify.apc_context = apc_context;
  notify.num_bytes = static_cast<u32>(bytes_written);
  notify.status = result;

  NotifyIOCompletionPorts(runtime.GetObjectTable(), *this, notify);

  if (out_bytes_written) {
    *out_bytes_written = static_cast<u32>(bytes_written);
  }

  async_event->Set();
  return result;
}

X_STATUS FileObject::SetLength(u64 length) {
  std::lock_guard<std::mutex> lock(file_lock);
  auto status = file->SetLength(length);
  return status ? X_STATUS_SUCCESS : ToXStatus(status.error(), X_STATUS_NOT_IMPLEMENTED);
}

X_STATUS FileObject::SetAllocation(u64 size) {
  std::lock_guard<std::mutex> lock(file_lock);
  file->Refresh();
  if (size >= file->GetInfo().size) {
    return X_STATUS_SUCCESS;
  }
  auto status = file->SetLength(size);
  return status ? X_STATUS_SUCCESS : ToXStatus(status.error(), X_STATUS_NOT_IMPLEMENTED);
}

X_STATUS FileObject::Rename(filesystem::IFileSystem& file_system, std::string_view path,
                            bool replace_existing, FileObject* root) {
  std::lock_guard<std::mutex> lock(file_lock);
  auto status =
      file_system.Rename(*file, path, replace_existing, root ? root->file.get() : nullptr);
  return status ? X_STATUS_SUCCESS : ToXStatus(status.error(), X_STATUS_NOT_SUPPORTED);
}

u64 FileObject::Seek(i64 distance, SeekOrigin origin) {
  std::lock_guard<std::mutex> lock(file_lock);
  u64 base = 0;
  switch (origin) {
    case SeekOrigin::kBegin:
      break;
    case SeekOrigin::kCurrent:
      base = position_;
      break;
    case SeekOrigin::kEnd:
      base = file->GetInfo().size;
      break;
  }
  if (distance < 0 && 0 - static_cast<u64>(distance) > base) {
    return ~u64{0};
  }
  position_ = base + static_cast<u64>(distance);
  return position_;
}

X_STATUS FileObject::SetLengthToPosition() {
  std::lock_guard<std::mutex> lock(file_lock);
  auto status = file->SetLength(position_);
  return status ? X_STATUS_SUCCESS : ToXStatus(status.error(), X_STATUS_NOT_IMPLEMENTED);
}

u64 FileObject::GetSize() {
  return file->GetInfo().size;
}

std::string FileObject::GetAbsolutePath() {
  return file->GetInfo().absolute_path;
}

u64 FileObject::GetPosition() {
  std::lock_guard<std::mutex> lock(file_lock);
  return position_;
}

void FileObject::SetPosition(u64 value) {
  std::lock_guard<std::mutex> lock(file_lock);
  position_ = value;
}

void FileObject::SetFindPattern(std::string_view pattern) {
  auto listing = file->List(pattern);
  find = listing ? std::move(*listing) : nullptr;
}

std::optional<filesystem::FileInfo> FileObject::FindNext() {
  if (!find) {
    return std::nullopt;
  }
  return find->Next();
}

void FileObject::RegisterIOCompletionPort(TitleRuntime& runtime, u32 key, X_HANDLE port) {
  IObjectTable* table = &runtime.GetObjectTable();
  Result<X_HANDLE> owned = table->Duplicate(port);
  if (!owned) {
    return;
  }

  std::lock_guard<std::mutex> lock(completion_port_lock);
  port_table = table;
  completion_ports.emplace_back(key, *owned);
}

}  // namespace rex::kernel
