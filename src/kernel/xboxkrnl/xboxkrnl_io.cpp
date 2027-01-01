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

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <vector>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/directory.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/stfs.h>
#include <rex/string/path.h>
#include <rex/string/text.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/memory.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include <rex/types.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/io_completion_object.h>
#include <rex/kernel/object/symbolic_link_object.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/types/status.h>
#include "kernel/argument_check.h"
#include "kernel/object_lookup.h"
#include "kernel/overlapped.h"
#include "kernel/path_check.h"
#include "kernel/stub_log.h"
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace rex::kernel::xboxkrnl {
using namespace rex::kernel;

struct CreateOptions {
  static const u32 kFileDirectoryFile = 0x00000001;
  static const u32 kFileSequentialOnly = 0x00000004;
  static const u32 kFileNoIntermediateBuffering = 0x00000008;
  static const u32 kFileSynchronousIOAlert = 0x00000010;
  static const u32 kFileSynchronousIONonAlert = 0x00000020;
  static const u32 kFileNonDirectoryFile = 0x00000040;
  static const u32 kFileRandomAccess = 0x00000800;
};

static u8 FileObjectFlags(u32 create_options) {
  u8 flags = 0;
  if (create_options &
      (CreateOptions::kFileSynchronousIOAlert | CreateOptions::kFileSynchronousIONonAlert)) {
    flags |= 0x01;
  }
  if (create_options & CreateOptions::kFileNoIntermediateBuffering) {
    flags |= 0x04;
  }
  if (create_options & CreateOptions::kFileSequentialOnly) {
    flags |= 0x08;
  }
  if (create_options & CreateOptions::kFileRandomAccess) {
    flags |= 0x40;
  }
  return flags;
}

static void InitializeFileObject(u32 address, u32 create_options, u32 related_file) {
  auto* file = kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<XFileObject*>(address);
  file->flags = FileObjectFlags(create_options);
  file->related_file = related_file;
  file->unk_24 = 0xFFFFFFFF;
  file->unk_28 = 1;
  file->unk_58 = 2;
  file->unk_list_30.flink_ptr = address + offsetof(XFileObject, unk_list_30);
  file->unk_list_30.blink_ptr = file->unk_list_30.flink_ptr;
  file->event.type = kDispatcherManualResetEvent;
  file->event.signal_state = 1;
  file->event.wait_list_flink =
      address + offsetof(XFileObject, event) + offsetof(X_DISPATCH_HEADER, wait_list_flink);
  file->event.wait_list_blink = file->event.wait_list_flink;
}

static bool IsErrorStatus(X_STATUS status) {
  return (status & 0xC0000000) == 0xC0000000;
}

/**
 * True when an asynchronous read or write that reached the file returns X_STATUS_PENDING, with its
 * result in the status block and its event set. The STFS driver queues every request, so on an
 * STFS device each status of the file operation is pending. Elsewhere only an unbuffered request
 * that succeeds is pending.
 *
 * @param file The file the request was made on.
 * @param result The status the file operation completed with.
 * @return True when the call returns X_STATUS_PENDING.
 */
static bool CompletesPending(const FileObject& file, X_STATUS result) {
  if (file.is_synchronous) {
    return false;
  }
  if (file.is_stfs) {
    return true;
  }
  return file.is_unbuffered && !IsErrorStatus(result);
}

/**
 * True when the handle was opened with one of the data access bits a read or a write needs.
 *
 * @param file The file the request was made on.
 * @param data The data access bits the request needs.
 * @return True when the access of the handle holds one of the bits in data.
 */
static bool GrantsAccess(const FileObject& file, filesystem::Access data) {
  return (file.file->GetAccess() & data) != filesystem::Access::kNone;
}

/** The byte offset that a request without one passes to the file. */
static constexpr u64 kCurrentPositionOffset = ~u64{1};

/**
 * True when the byte offset of a request is an invalid parameter. -2 requires a synchronous handle,
 * -1 requires a write, and no other negative value is valid.
 *
 * @param file The file the request was made on.
 * @param byte_offset_ptr The offset of the request, or null.
 * @param write True for a write.
 * @return True when the request fails before it reaches the file.
 */
static bool IsInvalidOffset(const FileObject& file, MappedU64 byte_offset_ptr, bool write) {
  if (!byte_offset_ptr) {
    return false;
  }
  const i64 byte_offset = static_cast<i64>(static_cast<u64>(*byte_offset_ptr));
  if (byte_offset == -2) {
    return !file.is_synchronous;
  }
  return byte_offset < 0 && (byte_offset != -1 || !write);
}

/**
 * True when a file is on a mount that the console serves through its STFS driver.
 *
 * @param file_system The file system that opened the file.
 * @param file The opened file.
 * @return True when the mount of the file holds MountFlags::kSTFS.
 */
static bool IsOnSTFSDevice(const filesystem::IFileSystem& file_system,
                           const filesystem::IFile& file) {
  const filesystem::FileInfo info = file.GetInfo();
  for (const filesystem::MountEntry& mount : file_system.GetMounts()) {
    if (rex::string::utf8_join_guest_paths(mount.path, info.path) == info.absolute_path) {
      return HasFlags(mount.flags, filesystem::MountFlags::kSTFS);
    }
  }
  return false;
}

static bool QueueCompletionAPC(u32 apc_routine, u32 apc_context, u32 io_status_block) {
  const u32 routine = apc_routine & ~3u;
  if (!routine) {
    return false;
  }
  KernelThread::GetCallingThread()->EnqueueAPC(routine, apc_context, io_status_block, 0);
  return true;
}

/** Queues the port packet of a completed request, none when an APC routine takes the completion. */
static void QueueCompletionPacket(FileObject& file, u32 apc_routine, u32 apc_context,
                                  X_STATUS status, u32 num_bytes) {
  IOCompletionPacket packet{};
  packet.apc_context = (apc_routine & ~3u) != 0 ? 0 : apc_context;
  packet.status = status;
  packet.num_bytes = num_bytes;
  NotifyIOCompletionPorts(GetCurrentRuntime().GetObjectTable(), file, packet);
}

u32 NtCreateFile_entry(MappedU32 handle_out, u32 desired_access,
                       GuestPtrT<X_OBJECT_ATTRIBUTES> object_attrs,
                       GuestPtrT<X_IO_STATUS_BLOCK> io_status_block,
                       [[maybe_unused]] MappedU64 allocation_size_ptr, u32 file_attributes,
                       u32 share_access, u32 creation_disposition, u32 create_options) {
  if (!object_attrs) {
    // object_attrs is not optional, though some titles pass null.
    return X_STATUS_INVALID_PARAMETER;
  }
  if (creation_disposition > std::to_underlying(filesystem::Disposition::kOverwriteIf)) {
    return X_STATUS_INVALID_PARAMETER;
  }
  REX_ASSERT(handle_out != nullptr);

  auto object_name = kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<X_ANSI_STRING*>(
      object_attrs->name_ptr);

  auto target_path = StripDosDevicePrefix(
      kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), object_name));
  REXKRNL_TRACE(
      "NtCreateFile "
      "path={} access={:#x} attrs={:#x} share={:#x} disp={:#x} options={:#x}",
      target_path, static_cast<u32>(desired_access), static_cast<u32>(file_attributes),
      static_cast<u32>(share_access), static_cast<u32>(creation_disposition),
      static_cast<u32>(create_options));

  if (!IsValidPath(target_path, PathUse::kExisting)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  Pinned<FileObject> root_file;
  // 0xFFFFFFFD is ObDosDevices.
  if (object_attrs->root_directory != 0xFFFFFFFD && object_attrs->root_directory != 0) {
    root_file =
        kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(object_attrs->root_directory);
    if (!root_file) {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  filesystem::OpenOptions options;
  options.disposition = static_cast<filesystem::Disposition>(creation_disposition);
  options.access = static_cast<filesystem::Access>(desired_access);
  options.require_directory = (create_options & CreateOptions::kFileDirectoryFile) != 0;
  options.require_file = (create_options & CreateOptions::kFileNonDirectoryFile) != 0;
  options.share = static_cast<filesystem::ShareAccess>(share_access);
  auto opened = root_file ? kernel::GetCurrentState().GetFileSystem()->OpenRelative(
                                *root_file->file, target_path, options)
                          : kernel::GetCurrentState().GetFileSystem()->Open(target_path, options);
  X_STATUS result = X_STATUS_SUCCESS;
  filesystem::OpenAction file_action = filesystem::OpenAction::kDoesNotExist;
  if (opened) {
    file_action = opened->action;
  } else {
    result = ToXStatus(opened.error());
    if (filesystem::CodeOf(opened.error()) == filesystem::FileSystemError::kExists) {
      file_action = filesystem::OpenAction::kExists;
    }
  }
  X_HANDLE handle = kXInvalidHandleValue;
  if (XSUCCEEDED(result)) {
    // desired_access must carry the SYNCHRONIZE flag when synchronous.
    bool synchronous = (create_options & CreateOptions::kFileSynchronousIOAlert) ||
                       (create_options & CreateOptions::kFileSynchronousIONonAlert);
    const bool unbuffered = (create_options & CreateOptions::kFileNoIntermediateBuffering) != 0;
    const bool stfs = IsOnSTFSDevice(*kernel::GetCurrentState().GetFileSystem(), *opened->file);
    auto added = kernel::GetCurrentRuntime().GetObjectTable().AddFile(std::move(opened->file),
                                                                      synchronous, unbuffered);
    if (added) {
      handle = *added;
      if (auto file = kernel::GetCurrentRuntime().GetObjectTable().Get(handle)) {
        InitializeFileObject(file.GetGuestAddress(), create_options,
                             root_file ? root_file.GetGuestAddress() : 0);
      }
      if (auto file = kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(handle)) {
        file->is_stfs = stfs;
      }
    }
    result = ToXStatus(added);
  }

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = static_cast<u32>(file_action);
  }

  *handle_out = handle;
  if (XFAILED(result)) {
    REXKRNL_WARN(
        "NtCreateFile failed "
        "path='{}' -> {:#x}",
        target_path, result);
  } else {
    REXKRNL_TRACE(
        "NtCreateFile -> "
        "{:#x} handle={:#x}",
        result, handle);
  }
  return result;
}

u32 NtOpenFile_entry(MappedU32 handle_out, u32 desired_access,
                     GuestPtrT<X_OBJECT_ATTRIBUTES> object_attrs,
                     GuestPtrT<X_IO_STATUS_BLOCK> io_status_block, u32 share_access,
                     u32 open_options) {
  return NtCreateFile_entry(handle_out, desired_access, object_attrs, io_status_block, nullptr, 0,
                            share_access, std::to_underlying(filesystem::Disposition::kOpen),
                            open_options);
}

/**
 * Reads from a file, at the current position when byte_offset_ptr is null. Bit 0 of the APC
 * routine is masked off.
 *
 * @param event_handle The event to signal on completion, or 0.
 * @param apc_routine_ptr The APC routine to queue on completion.
 * @param io_status_block Receives the status and the bytes read.
 * @param buffer Receives the data.
 * @param buffer_length The buffer size in bytes.
 * @param byte_offset_ptr The file offset, or null.
 * @return The status.
 */
u32 NtReadFile_entry(u32 file_handle, u32 event_handle, MappedVoid apc_routine_ptr,
                     MappedVoid apc_context, GuestPtrT<X_IO_STATUS_BLOCK> io_status_block,
                     MappedVoid buffer, u32 buffer_length, MappedU64 byte_offset_ptr) {
  const u64 byte_offset =
      byte_offset_ptr ? static_cast<u64>(*byte_offset_ptr) : kCurrentPositionOffset;
  const bool apc_requested = (static_cast<u32>(apc_routine_ptr) & ~1u) != 0;
  REXKRNL_TRACE(
      "NtReadFile "
      "handle={:#x} event={:#x} apc={:#x} apc_ctx={:#x} iosb={:#x} buf={:#x} len={:#x} offset={}",
      static_cast<u32>(file_handle), static_cast<u32>(event_handle),
      apc_routine_ptr.GetGuestAddress(), apc_context.GetGuestAddress(),
      io_status_block.GetGuestAddress(), buffer.GetGuestAddress(), static_cast<u32>(buffer_length),
      static_cast<i64>(byte_offset));
  X_STATUS result = X_STATUS_SUCCESS;
  bool apc_queued = false;
  bool pending = false;

  bool signal_event = false;
  auto ev = kernel::GetCurrentRuntime().GetObjectTable().Get<EventObject>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(file_handle);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (!GrantsAccess(*file, filesystem::Access::kReadData)) {
    result = X_STATUS_ACCESS_DENIED;
  } else if (IsInvalidOffset(*file, byte_offset_ptr, false)) {
    result = X_STATUS_INVALID_PARAMETER;
  }

  if (XSUCCEEDED(result)) {
    u32 bytes_read = 0;
    result = file->Read(kernel::GetCurrentRuntime(), buffer.GetGuestAddress(), buffer_length,
                        byte_offset, &bytes_read, 0);
    pending = CompletesPending(*file, result);

    if (!IsErrorStatus(result) || pending) {
      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = bytes_read;
      }

      QueueCompletionPacket(*file, static_cast<u32>(apc_routine_ptr), apc_context.GetGuestAddress(),
                            result, bytes_read);

      apc_queued =
          QueueCompletionAPC(static_cast<u32>(apc_routine_ptr), apc_context.GetGuestAddress(),
                             io_status_block.GetGuestAddress());

      // Signal the event only after the info is written.
      signal_event = true;
    }
    file->async_event->Set();
  }

  if (ev && signal_event) {
    ev->Set();
  }

  if (file) {
    REXKRNL_TRACE(
        "NtReadFile -> "
        "{:#x} (sync={}, iosb_status={:#x}, iosb_info={}, ev_signaled={}, apc_requested={}, "
        "apc_queued={})",
        result, file->is_synchronous,
        io_status_block ? static_cast<u32>(io_status_block->status) : 0xDEAD,
        io_status_block ? static_cast<u32>(io_status_block->information) : 0, ev && signal_event,
        apc_requested, apc_queued);
  } else {
    REXKRNL_TRACE(
        "NtReadFile -> "
        "{:#x} (apc_requested={}, apc_queued={})",
        result, apc_requested, apc_queued);
  }
  if (pending) {
    return X_STATUS_PENDING;
  }
  return result;
}

u32 NtReadFileScatter_entry(u32 file_handle, u32 event_handle, MappedVoid apc_routine_ptr,
                            MappedVoid apc_context, GuestPtrT<X_IO_STATUS_BLOCK> io_status_block,
                            MappedU32 segment_array, u32 length, MappedU64 byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  bool pending = false;

  bool signal_event = false;
  auto ev = kernel::GetCurrentRuntime().GetObjectTable().Get<EventObject>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(file_handle);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (!GrantsAccess(*file, filesystem::Access::kReadData)) {
    result = X_STATUS_ACCESS_DENIED;
  } else if (IsInvalidOffset(*file, byte_offset_ptr, false)) {
    result = X_STATUS_INVALID_PARAMETER;
  }

  if (XSUCCEEDED(result)) {
    u32 bytes_read = 0;
    result = file->ReadScatter(
        kernel::GetCurrentRuntime(), segment_array.GetGuestAddress(), length,
        byte_offset_ptr ? static_cast<u64>(*byte_offset_ptr) : kCurrentPositionOffset, &bytes_read,
        0);
    pending = CompletesPending(*file, result);

    if (!IsErrorStatus(result) || pending) {
      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = bytes_read;
      }

      QueueCompletionPacket(*file, static_cast<u32>(apc_routine_ptr), apc_context.GetGuestAddress(),
                            result, bytes_read);

      QueueCompletionAPC(static_cast<u32>(apc_routine_ptr), apc_context.GetGuestAddress(),
                         io_status_block.GetGuestAddress());

      // Signal the event only after the info is written.
      signal_event = true;
    }
    file->async_event->Set();
  }

  if (ev && signal_event) {
    ev->Set();
  }

  if (pending) {
    return X_STATUS_PENDING;
  }

  return result;
}

u32 NtWriteFile_entry(u32 file_handle, u32 event_handle, u32 apc_routine, MappedVoid apc_context,
                      GuestPtrT<X_IO_STATUS_BLOCK> io_status_block, MappedVoid buffer,
                      u32 buffer_length, MappedU64 byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  bool pending = false;

  bool signal_event = false;
  auto ev = kernel::GetCurrentRuntime().GetObjectTable().Get<EventObject>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(file_handle);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (!GrantsAccess(*file,
                           filesystem::Access::kWriteData | filesystem::Access::kAppendData)) {
    result = X_STATUS_ACCESS_DENIED;
  } else if (IsInvalidOffset(*file, byte_offset_ptr, true)) {
    result = X_STATUS_INVALID_PARAMETER;
  }

  if (XSUCCEEDED(result)) {
    u32 bytes_written = 0;
    result =
        file->Write(kernel::GetCurrentRuntime(), buffer.GetGuestAddress(), buffer_length,
                    byte_offset_ptr ? static_cast<u64>(*byte_offset_ptr) : kCurrentPositionOffset,
                    &bytes_written, 0);
    pending = CompletesPending(*file, result);

    if (!IsErrorStatus(result) || pending) {
      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = bytes_written;
      }

      QueueCompletionPacket(*file, apc_routine, apc_context.GetGuestAddress(), result,
                            bytes_written);

      QueueCompletionAPC(apc_routine, apc_context.GetGuestAddress(),
                         io_status_block.GetGuestAddress());

      // Signal the event only after the info is written.
      signal_event = true;
    }
    file->async_event->Set();
  }

  if (ev && signal_event) {
    ev->Set();
  }

  if (pending) {
    return X_STATUS_PENDING;
  }

  return result;
}

u32 NtCreateIoCompletion_entry(MappedU32 handle_out, [[maybe_unused]] u32 desired_access,
                               [[maybe_unused]] MappedVoid object_attrs,
                               u32 num_concurrent_threads) {
  X_HANDLE handle = 0;
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  ObjectBlock block = table.AllocateObjectBlock(kIOCompletionObjectSize, ObjectType::kIOCompletion,
                                                ObjectBlockHeap::kSystem);
  if (!block.address) {
    return X_STATUS_NO_MEMORY;
  }
  auto* queue =
      kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<XKQueue*>(block.address);
  queue->header.type = kDispatcherQueue;
  queue->header.signal_state = 0;
  queue->header.wait_list_flink = block.address + offsetof(X_DISPATCH_HEADER, wait_list_flink);
  queue->header.wait_list_blink = queue->header.wait_list_flink;
  queue->entry_list_head.flink_ptr = block.address + offsetof(XKQueue, entry_list_head);
  queue->entry_list_head.blink_ptr = queue->entry_list_head.flink_ptr;
  queue->thread_list_head.flink_ptr = block.address + offsetof(XKQueue, thread_list_head);
  queue->thread_list_head.blink_ptr = queue->thread_list_head.flink_ptr;
  queue->current_count = 0;
  queue->maximum_count = num_concurrent_threads ? num_concurrent_threads : 1;
  auto added = table.Emplace<IOCompletionObject>(AddOptions{{}, block});
  if (added) {
    handle = *added;
  }
  X_STATUS status = ToXStatus(added);
  if (XSUCCEEDED(status) && handle_out) {
    *handle_out = handle;
  }

  return status;
}

u32 NtSetIoCompletion_entry(u32 handle, u32 key_context, u32 apc_context, u32 completion_status,
                            u32 num_bytes) {
  REX_KERNEL_LOOKUP(port, IOCompletionObject, handle);

  IOCompletionPacket packet;
  packet.key = key_context;
  packet.apc_context = apc_context;
  packet.num_bytes = num_bytes;
  packet.status = completion_status;

  port->Queue(packet);
  return X_STATUS_SUCCESS;
}

u32 NtRemoveIoCompletion_entry(u32 handle, MappedU32 key_context, MappedU32 apc_context,
                               GuestPtrT<X_IO_STATUS_BLOCK> io_status_block, MappedU64 timeout) {
  X_STATUS status = X_STATUS_SUCCESS;

  REX_KERNEL_LOOKUP(port, IOCompletionObject, handle);

  // A relative timeout is negative, so it needs all 64 bits.
  u64 timeout_ticks =
      timeout ? static_cast<u64>(*timeout) : static_cast<u64>(std::numeric_limits<i64>::min());
  IOCompletionPacket packet;
  if (port->Wait(timeout_ticks, &packet)) {
    if (key_context) {
      *key_context = packet.key;
    }
    if (apc_context) {
      *apc_context = packet.apc_context;
    }

    if (io_status_block) {
      io_status_block->status = packet.status;
      io_status_block->information = packet.num_bytes;
    }
  } else {
    status = X_STATUS_TIMEOUT;
  }

  return status;
}

static Result<filesystem::FileInfo> GetFileInfoRelative(filesystem::IFile& root,
                                                        std::string_view path) {
  filesystem::OpenOptions options;
  options.access = filesystem::Access::kNone;
  REX_TRY(filesystem::OpenResult opened,
          kernel::GetCurrentState().GetFileSystem()->OpenRelative(root, path, options));
  return opened.file->GetInfo();
}

u32 NtQueryFullAttributesFile_entry(GuestPtrT<X_OBJECT_ATTRIBUTES> object_attrs,
                                    GuestPtrT<X_FILE_NETWORK_OPEN_INFORMATION> file_info) {
  auto object_name = kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<X_ANSI_STRING*>(
      object_attrs->name_ptr);
  auto path_str =
      kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), object_name);
  REXKRNL_TRACE(
      "NtQueryFullAttributesFile "
      "path={}",
      path_str);

  Pinned<FileObject> root_file;
  // 0xFFFFFFFD is ObDosDevices.
  if (object_attrs->root_directory != 0xFFFFFFFD && object_attrs->root_directory != 0) {
    root_file =
        kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(object_attrs->root_directory);
    if (!root_file) {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto target_path = StripDosDevicePrefix(
      kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), object_name));

  if (!IsValidPath(target_path, PathUse::kExisting)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  auto entry = root_file ? GetFileInfoRelative(*root_file->file, target_path)
                         : kernel::GetCurrentState().GetFileSystem()->GetFileInfo(target_path);
  if (entry) {
    file_info->creation_time = entry->create_time;
    file_info->last_access_time = entry->access_time;
    file_info->last_write_time = entry->write_time;
    file_info->change_time = entry->write_time;
    file_info->allocation_size = entry->allocation_size;
    file_info->end_of_file = entry->size;
    file_info->attributes = std::to_underlying(entry->attributes);

    REXKRNL_TRACE(
        "NtQueryFullAttributesFile -> "
        "0x0 size={}",
        entry->size);
    return X_STATUS_SUCCESS;
  }

  const X_STATUS status = ToXStatus(entry.error());
  REXKRNL_TRACE("NtQueryFullAttributesFile -> {:#x}", status);
  return status;
}

u32 NtDeleteFile_entry(GuestPtrT<X_OBJECT_ATTRIBUTES> object_attrs) {
  if (!object_attrs) {
    return X_STATUS_INVALID_PARAMETER;
  }
  auto object_name = kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<X_ANSI_STRING*>(
      object_attrs->name_ptr);
  auto target_path = StripDosDevicePrefix(
      kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), object_name));
  REXKRNL_TRACE("NtDeleteFile path={}", target_path);

  if (!IsValidPath(target_path, PathUse::kExisting)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  Pinned<FileObject> root_file;
  if (object_attrs->root_directory != 0xFFFFFFFD && object_attrs->root_directory != 0) {
    root_file =
        kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(object_attrs->root_directory);
    if (!root_file) {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto* file_system = kernel::GetCurrentState().GetFileSystem();
  filesystem::OpenOptions options;
  options.access = filesystem::Access::kNone;
  auto opened = root_file ? file_system->OpenRelative(*root_file->file, target_path, options)
                          : file_system->Open(target_path, options);
  if (!opened) {
    return ToXStatus(opened.error());
  }
  const filesystem::FileInfo info = opened->file->GetInfo();
  opened->file.reset();

  auto removed = file_system->Remove(info.absolute_path);
  return removed ? X_STATUS_SUCCESS : ToXStatus(removed.error());
}

u32 NtQueryDirectoryFile_entry(u32 file_handle, u32 event_handle, u32 apc_routine,
                               MappedVoid apc_context, GuestPtrT<X_IO_STATUS_BLOCK> io_status_block,
                               GuestPtrT<X_FILE_DIRECTORY_INFORMATION> file_info_ptr, u32 length,
                               GuestPtrT<X_ANSI_STRING> file_name, u32 restart_scan) {
  if (length < 72) {
    return X_STATUS_INFO_LENGTH_MISMATCH;
  }

  X_STATUS result = X_STATUS_UNSUCCESSFUL;
  u32 info = 0;
  bool completed = false;

  auto file = kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(file_handle);
  auto name = kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), file_name);

  if (!IsValidPath(name, PathUse::kPattern)) {
    return X_STATUS_INVALID_PARAMETER;
  }

  if (file) {
    result = file->QueryDirectory(kernel::GetCurrentRuntime(), file_info_ptr, length, name,
                                  restart_scan != 0);
    completed = XSUCCEEDED(result) || result == X_STATUS_BUFFER_OVERFLOW;
    if (completed) {
      constexpr u32 kNameOffset = offsetof(X_FILE_DIRECTORY_INFORMATION, file_name);
      info = kNameOffset + (result == X_STATUS_BUFFER_OVERFLOW
                                ? (length - kNameOffset) & ~3u
                                : static_cast<u32>(file_info_ptr->file_name_length));
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = info;
  }

  if (completed) {
    if (auto ev = kernel::GetCurrentRuntime().GetObjectTable().Get<EventObject>(event_handle)) {
      ev->Set();
    }
    QueueCompletionAPC(apc_routine, apc_context.GetGuestAddress(),
                       io_status_block.GetGuestAddress());
  }

  return result;
}

u32 NtFlushBuffersFile_entry(u32 file_handle, GuestPtrT<X_IO_STATUS_BLOCK> io_status_block) {
  X_STATUS result = X_STATUS_INVALID_HANDLE;
  if (auto file = kernel::GetCurrentRuntime().GetObjectTable().Get<FileObject>(file_handle)) {
    auto flushed = file->file->Flush();
    result = flushed ? X_STATUS_SUCCESS : ToXStatus(flushed.error());
  }

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = 0;
  }

  return result;
}

u32 NtOpenSymbolicLinkObject_entry(MappedU32 handle_out,
                                   GuestPtrT<X_OBJECT_ATTRIBUTES> object_attrs) {
  REX_KERNEL_REQUIRE_NONNULL(object_attrs);
  REX_ASSERT(handle_out != nullptr);

  auto object_name = kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<X_ANSI_STRING*>(
      object_attrs->name_ptr);

  auto target_path = StripDosDevicePrefix(
      kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), object_name));

  if (!IsValidPath(target_path, PathUse::kExisting)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  std::optional<std::string> link_path =
      kernel::GetCurrentState().GetFileSystem()->FindSymbolicLink(target_path);
  if (!link_path) {
    return X_STATUS_OBJECT_NAME_NOT_FOUND;
  }

  X_HANDLE handle = kXInvalidHandleValue;
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  ObjectBlock block =
      table.AllocateObjectBlock(kSymbolicLinkObjectSize + static_cast<u32>(link_path->size()),
                                ObjectType::kSymbolicLink, ObjectBlockHeap::kSystem);
  if (!block.address) {
    return X_STATUS_NO_MEMORY;
  }
  auto added = table.Emplace<SymbolicLinkObject>(AddOptions{{}, block}, target_path, *link_path);
  if (added) {
    handle = *added;
  }
  X_STATUS status = ToXStatus(added);
  if (XFAILED(status)) {
    return status;
  }

  *handle_out = handle;

  return X_STATUS_SUCCESS;
}

u32 NtQuerySymbolicLinkObject_entry(u32 handle, GuestPtrT<X_ANSI_STRING> target,
                                    MappedU32 return_length_ptr) {
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  if (!table.Get(handle)) {
    return X_STATUS_INVALID_HANDLE;
  }
  auto symlink = table.Get<SymbolicLinkObject>(handle);
  if (!symlink) {
    return X_STATUS_OBJECT_TYPE_MISMATCH;
  }
  auto length = std::min(static_cast<size_t>(target->maximum_length), symlink->target.size());
  if (length > 0) {
    auto target_buf =
        kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual(target->pointer);
    std::memcpy(target_buf, symlink->target.c_str(), length);
  }
  target->length = static_cast<u16>(length);
  if (return_length_ptr) {
    *return_length_ptr = static_cast<u32>(symlink->target.size());
  }
  return length < symlink->target.size() ? X_STATUS_BUFFER_TOO_SMALL : X_STATUS_SUCCESS;
}

u32 FscGetCacheElementCount_entry([[maybe_unused]] u32 r3) {
  return 0;
}

/**
 * Ignores the element count, which is commonly 256.
 *
 * @param unk_0 Unused.
 * @param unk_1 Unused.
 * @return X_STATUS_SUCCESS.
 */
u32 FscSetCacheElementCount_entry([[maybe_unused]] u32 unk_0, [[maybe_unused]] u32 unk_1) {
  return X_STATUS_SUCCESS;
}

struct X_DISK_CACHE_GEOMETRY {
  be_u32 sector_count;
  be_u32 sector_size;
};
REX_STATIC_ASSERT_SIZE(X_DISK_CACHE_GEOMETRY, 8);

struct X_DISK_CACHE_PARTITION {
  be_u64 start_offset;
  be_u64 length;
};
REX_STATIC_ASSERT_SIZE(X_DISK_CACHE_PARTITION, 0x10);

/** Parameter block of StfsCreateDevice. */
struct X_STFS_CREATE_PARAMETERS {
  X_ANSI_STRING device_name;                   /**< The device path to create. */
  be_u64 block_size;                           /**< 0x1000. */
  be_u64 volume_size;                          /**< Bytes of the backing partition. */
  be_u32 backing_file;                         /**< Handle of the raw partition. */
  filesystem::STFSVolumeDescriptor descriptor; /**< All zero for a new volume. */
  be_u32 cache_buffer;                         /**< Guest address of the block cache. */
  be_u32 unk_44;
  be_u32 device_object; /**< Receives the device object. */
  be_u32 unk_4c;
  u8 cache_page_count;
  u8 unk_51;
  u8 unk_52;
  u8 pad_53[5];
};
REX_STATIC_ASSERT_SIZE(X_STFS_CREATE_PARAMETERS, 0x58);
static_assert(offsetof(X_STFS_CREATE_PARAMETERS, backing_file) == 0x18);
static_assert(offsetof(X_STFS_CREATE_PARAMETERS, descriptor) == 0x1C);
static_assert(offsetof(X_STFS_CREATE_PARAMETERS, cache_buffer) == 0x40);
static_assert(offsetof(X_STFS_CREATE_PARAMETERS, device_object) == 0x48);
static_assert(offsetof(X_STFS_CREATE_PARAMETERS, cache_page_count) == 0x50);

// NOLINTNEXTLINE(performance-enum-size): cast from the raw guest code, a u8 base truncates it
enum class STFSControlCode : u32 {
  kLock = 0,
  kUnlock = 1,
  kFlush = 2,
  kBuildDescriptor = 3,
  kCommit = 4,
  kReserved5 = 5,
};

constexpr u32 kSTFSDescriptorBlockSize = 0x1000;
constexpr size_t kSTFSSerialSize = sizeof(be_u64);

/**
 * Returns the disk geometry and the partition size of the volume a file handle is on. Every other
 * control code is unsupported.
 *
 * @param handle The file handle.
 * @param event_handle The event to signal on completion, or 0.
 * @param apc_routine The APC routine to queue on completion.
 * @param io_status_block Guest address of the status block, or 0.
 * @param input_buffer Unused.
 * @param input_buffer_len Unused.
 * @param output_buffer Receives the geometry or partition data.
 * @param output_buffer_len The output buffer size in bytes.
 * @return The status.
 */
u32 NtDeviceIoControlFile_entry(u32 handle, u32 event_handle, u32 apc_routine, u32 apc_context,
                                u32 io_status_block, u32 io_control_code,
                                [[maybe_unused]] MappedVoid input_buffer,
                                [[maybe_unused]] u32 input_buffer_len, MappedVoid output_buffer,
                                u32 output_buffer_len) {
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  if (!table.Get(handle)) {
    return X_STATUS_INVALID_HANDLE;
  }
  const auto file = table.Get<FileObject>(handle);
  if (!file) {
    return X_STATUS_OBJECT_TYPE_MISMATCH;
  }

  const filesystem::VolumeInfo volume = file->file->GetVolume();
  const u32 bytes_per_sector = volume.bytes_per_sector;
  const u64 volume_bytes =
      u64{volume.total_allocation_units} * volume.sectors_per_allocation_unit * bytes_per_sector;

  constexpr u32 kXIOCTLDiskGetDriveGeometry = 0x70000;
  constexpr u32 kXIOCTLDiskGetPartitionInfo = 0x74004;

  u32 information = 0;
  if (io_control_code == kXIOCTLDiskGetDriveGeometry) {
    if (output_buffer_len < 0x8) {
      REX_ASSERT_ALWAYS();
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    auto* geometry = output_buffer.As<X_DISK_CACHE_GEOMETRY*>();
    geometry->sector_count = bytes_per_sector
                                 ? static_cast<u32>(std::min<u64>(volume_bytes / bytes_per_sector,
                                                                  std::numeric_limits<u32>::max()))
                                 : 0;
    geometry->sector_size = bytes_per_sector;
    information = sizeof(X_DISK_CACHE_GEOMETRY);
  } else if (io_control_code == kXIOCTLDiskGetPartitionInfo) {
    if (output_buffer_len < 0x10) {
      REX_ASSERT_ALWAYS();
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    auto* partition = output_buffer.As<X_DISK_CACHE_PARTITION*>();
    partition->start_offset = 0;
    partition->length = volume_bytes;
    information = sizeof(X_DISK_CACHE_PARTITION);
  } else {
    REX_KERNEL_STUB("NtDeviceIoControlFile(0x{:X})", static_cast<u32>(io_control_code));
    REX_ASSERT_ALWAYS();
    return X_STATUS_INVALID_PARAMETER;
  }

  if (io_status_block) {
    auto* status_block =
        kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<X_IO_STATUS_BLOCK*>(
            io_status_block);
    status_block->status = X_STATUS_SUCCESS;
    status_block->information = information;
  }
  if (auto ev = kernel::GetCurrentRuntime().GetObjectTable().Get<EventObject>(event_handle)) {
    ev->Set();
  }
  QueueCompletionAPC(apc_routine, apc_context, io_status_block);
  return X_STATUS_SUCCESS;
}

/**
 * Allocates a device structure for the XMountUtilityDrive XAM task, with a 0x1000 byte buffer
 * pointed to at offset 0x18.
 *
 * @param device_struct Unused.
 * @param r4 Unused.
 * @param r5 Unused.
 * @param r6 Unused.
 * @param r7 Unused.
 * @param out_struct Receives the guest address of the device structure.
 * @return X_STATUS_SUCCESS, or X_STATUS_NO_MEMORY.
 */
u32 IoCreateDevice_entry([[maybe_unused]] u32 device_struct, [[maybe_unused]] u32 r4,
                         [[maybe_unused]] u32 r5, [[maybe_unused]] u32 r6, [[maybe_unused]] u32 r7,
                         MappedU32 out_struct) {
  auto out_guest = kernel::GetCurrentState().GetAddressSpace()->Alloc(0x24);
  if (!out_guest) {
    return X_STATUS_NO_MEMORY;
  }
  auto out_guest2 = kernel::GetCurrentState().GetAddressSpace()->Alloc(0x1000);
  if (!out_guest2) {
    kernel::GetCurrentState().GetAddressSpace()->Free(out_guest);
    return X_STATUS_NO_MEMORY;
  }

  auto out = kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<u8*>(out_guest);
  memset(out, 0, 0x24);
  memory::store<be_u32>(out + 0x18, out_guest2);
  kernel::GetCurrentState().AddIODevice(out_guest);

  *out_struct = out_guest;
  return X_STATUS_SUCCESS;
}

/**
 * Frees a device that IoCreateDevice made, with its buffer. Any other address stays allocated,
 * such as a device of StfsCreateDevice.
 *
 * @param device The guest address of the device structure.
 */
void IoDeleteDevice_entry(u32 device) {
  if (!kernel::GetCurrentState().RemoveIODevice(device)) {
    return;
  }
  auto* memory = kernel::GetCurrentState().GetAddressSpace();
  const u32 buffer = *memory->TranslateVirtual<be_u32*>(device + 0x18);
  memory->Free(buffer);
  memory->Free(device);
}

/** Checks the file handle. The mounts hold no cached copy of a volume to write back. */
u32 IoDismountVolumeByFileHandle_entry(u32 handle) {
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  if (!table.Get(handle)) {
    return X_STATUS_INVALID_HANDLE;
  }
  if (!table.Get<FileObject>(handle)) {
    return X_STATUS_OBJECT_TYPE_MISMATCH;
  }
  return X_STATUS_SUCCESS;
}

u32 IoDismountVolumeByName_entry([[maybe_unused]] GuestPtrT<X_ANSI_STRING> name) {
  REX_KERNEL_STUB("IoDismountVolumeByName");
  return X_STATUS_SUCCESS;
}

u32 IoSynchronousDeviceIoControlRequest_entry(u32 ioctl, [[maybe_unused]] MappedVoid device_object,
                                              [[maybe_unused]] MappedVoid input_buffer,
                                              [[maybe_unused]] u32 input_length,
                                              [[maybe_unused]] MappedVoid output_buffer,
                                              [[maybe_unused]] u32 output_length,
                                              [[maybe_unused]] MappedU32 returned_length,
                                              [[maybe_unused]] u32 unk) {
  REX_KERNEL_STUB("IoSynchronousDeviceIoControlRequest({:#x})", static_cast<u32>(ioctl));
  return X_STATUS_SUCCESS;
}

/**
 * Creates an STFS device over a cache partition. The device name is a memory mount flagged kSTFS,
 * separate from the files of the partition, and no STFS structure is written to the raw bytes. A
 * later create for the same partition under another name links that name to the device mount.
 *
 * @param parameters The parameter block, an X_STFS_CREATE_PARAMETERS.
 * @param length The size of the parameter block in bytes.
 * \return The status. A descriptor that this runtime did not issue fails, and the caller formats
 *         by calling again with a zero descriptor.
 */
u32 StfsCreateDevice_entry(MappedVoid parameters, u32 length, [[maybe_unused]] MappedU32 unused) {
  if (!parameters || !parameters.GetGuestAddress() || length != sizeof(X_STFS_CREATE_PARAMETERS)) {
    return X_STATUS_INVALID_PARAMETER;
  }
  auto* block = parameters.As<X_STFS_CREATE_PARAMETERS*>();
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  filesystem::IFileSystem* file_system = kernel::GetCurrentState().GetFileSystem();
  STFSDeviceRegistry& devices = kernel::GetCurrentState().GetSTFSDevices();

  std::string volume_path;
  {
    const auto backing = table.Get<FileObject>(block->backing_file);
    if (!backing) {
      return X_STATUS_INVALID_HANDLE;
    }
    const filesystem::FileInfo info = backing->file->GetInfo();
    const std::vector<filesystem::MountEntry> mounts = file_system->GetMounts();
    const bool memory_volume =
        info.path.empty() && std::ranges::any_of(mounts, [&](const filesystem::MountEntry& mount) {
          return mount.type == filesystem::ProviderType::kMemory &&
                 rex::string::utf8_equal_ignore_case(mount.path, info.absolute_path);
        });
    if (!memory_volume) {
      return X_STATUS_INVALID_PARAMETER;
    }
    volume_path = info.absolute_path;
  }

  if (auto locked = file_system->LockMount(volume_path); !locked) {
    return ToXStatus(locked.error());
  }
  const ScopeGuard unlock([file_system, &volume_path] {
    if (auto unlocked = file_system->UnlockMount(volume_path); !unlocked) {
      REXKRNL_DEBUG("StfsCreateDevice: the lock of '{}' was not released, {}", volume_path,
                    unlocked.error().message);
    }
  });

  const filesystem::STFSVolumeDescriptor& descriptor = block->descriptor;
  const auto* descriptor_bytes = reinterpret_cast<const u8*>(&descriptor);
  const bool zero = std::all_of(descriptor_bytes, descriptor_bytes + sizeof(descriptor),
                                [](u8 value) { return value == 0; });
  if (!zero) {
    be_u64 serial;
    std::memcpy(&serial, descriptor.top_hash_table_hash, kSTFSSerialSize);
    const u64 issued = serial;
    if (!descriptor.IsValid() || issued == 0 || issued != devices.GetSerial(volume_path)) {
      return X_STATUS_UNSUCCESSFUL;
    }
  }

  const std::string name = rex::string::utf8_canonicalize_guest_path(
      kernel::TranslateAnsiPath(kernel::GetCurrentState().GetAddressSpace(), &block->device_name));
  if (name.empty()) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }
  std::string device_path = devices.GetDevicePath(volume_path);
  if (!rex::string::utf8_equal_ignore_case(name, device_path)) {
    if (auto unlinked = file_system->RemoveSymbolicLink(name);
        !unlinked &&
        filesystem::CodeOf(unlinked.error()) != filesystem::FileSystemError::kNotFound) {
      REXKRNL_DEBUG("StfsCreateDevice: '{}' was not unlinked, {}", name, unlinked.error().message);
    }
    if (device_path.empty()) {
      auto mounted =
          file_system->Mount({name,
                              filesystem::ProviderType::kMemory,
                              {},
                              filesystem::MountFlags::kWritable | filesystem::MountFlags::kSTFS,
                              {},
                              {},
                              {},
                              {}});
      if (!mounted) {
        return filesystem::CodeOf(mounted.error()) == filesystem::FileSystemError::kMountExists
                   ? X_STATUS_OBJECT_NAME_COLLISION
                   : ToXStatus(mounted.error());
      }
      device_path = name;
      devices.SetDevicePath(volume_path, device_path);
    } else if (auto linked = file_system->AddSymbolicLink(name, device_path); !linked) {
      return ToXStatus(linked.error());
    }
  }

  if (zero) {
    std::vector<std::string> folders{device_path};
    std::vector<std::string> entries;
    for (size_t i = 0; i < folders.size(); ++i) {
      auto listed = file_system->List(folders[i], "");
      if (!listed) {
        return ToXStatus(listed.error());
      }
      while (auto child = (*listed)->Next()) {
        entries.push_back(rex::string::utf8_join_guest_paths(folders[i], child->name));
        if (HasFlags(child->attributes, filesystem::FileAttributes::kDirectory)) {
          folders.push_back(entries.back());
        }
      }
    }
    for (const std::string& entry : entries | std::views::reverse) {
      if (auto removed = file_system->Remove(entry); !removed) {
        return ToXStatus(removed.error());
      }
    }
    devices.RenewSerial(volume_path);
  }

  filesystem::OpenOptions device_options;
  device_options.access = filesystem::Access::kNone;
  auto opened = file_system->Open(device_path, device_options);
  if (!opened) {
    return ToXStatus(opened.error());
  }
  auto added = table.AddFile(std::move(opened->file), true, false);
  if (!added) {
    return ToXStatus(added);
  }
  const X_HANDLE handle = *added;
  u32 address = 0;
  {
    const ObjectPin pin = table.Get(handle);
    if (!pin) {
      CloseOwned(table, handle);
      return X_STATUS_INVALID_HANDLE;
    }
    address = pin.GetGuestAddress();
    InitializeFileObject(address, 0, 0);
    if (auto referenced = table.Reference(pin); !referenced) {
      CloseOwned(table, handle);
      return ToXStatus(referenced);
    }
  }
  CloseOwned(table, handle);

  block->device_object = address;
  devices.SetDevice(volume_path, address);
  return X_STATUS_SUCCESS;
}

/**
 * Controls an STFS device that StfsCreateDevice returned.
 *
 * @param device_object The guest address of the device object.
 * @param code The control code.
 * @param buffer Receives the volume descriptor for code 3.
 * \return 0 for codes 0 to 5, X_STATUS_INVALID_DEVICE_REQUEST above 5, X_STATUS_INVALID_PARAMETER
 *         for an address that is no such device.
 */
u32 StfsControlDevice_entry(MappedVoid device_object, u32 code, MappedVoid buffer,
                            [[maybe_unused]] u32 unused_length,
                            [[maybe_unused]] MappedVoid unused_output,
                            [[maybe_unused]] u32 unused_output_length) {
  auto& table = kernel::GetCurrentRuntime().GetObjectTable();
  STFSDeviceRegistry& devices = kernel::GetCurrentState().GetSTFSDevices();
  const u32 address = device_object.GetGuestAddress();
  const Pinned<FileObject> device(table.GetByAddress(address));
  if (!device) {
    return X_STATUS_INVALID_PARAMETER;
  }
  const std::optional<std::string> volume_path = devices.FindVolume(address);
  if (!volume_path) {
    return X_STATUS_INVALID_PARAMETER;
  }
  filesystem::IFileSystem* file_system = kernel::GetCurrentState().GetFileSystem();
  const std::string device_path = devices.GetDevicePath(*volume_path);

  switch (static_cast<STFSControlCode>(code)) {
    case STFSControlCode::kLock: {
      if (auto locked = file_system->LockMount(device_path); !locked) {
        return ToXStatus(locked.error());
      }
      devices.AddLock(device_path);
      return X_STATUS_SUCCESS;
    }
    case STFSControlCode::kUnlock: {
      if (devices.RemoveLock(device_path)) {
        if (auto unlocked = file_system->UnlockMount(device_path); !unlocked) {
          return ToXStatus(unlocked.error());
        }
      }
      return X_STATUS_SUCCESS;
    }
    case STFSControlCode::kBuildDescriptor: {
      if (!buffer || !buffer.GetGuestAddress()) {
        return X_STATUS_INVALID_PARAMETER;
      }
      const filesystem::VolumeInfo volume = device->file->GetVolume();
      const u64 unit = u64{volume.sectors_per_allocation_unit} * volume.bytes_per_sector;
      const u64 used_units =
          volume.total_allocation_units -
          std::min(volume.available_allocation_units, volume.total_allocation_units);
      auto* descriptor = buffer.As<filesystem::STFSVolumeDescriptor*>();
      std::memset(descriptor, 0, sizeof(*descriptor));
      descriptor->descriptor_length = sizeof(filesystem::STFSVolumeDescriptor);
      descriptor->version = 0;
      descriptor->flags.as_byte = 0;
      descriptor->file_table_block_count = 0;
      descriptor->SetFileTableBlockNumber(0);
      const be_u64 serial = devices.GetSerial(*volume_path);
      std::memcpy(descriptor->top_hash_table_hash, &serial, kSTFSSerialSize);
      descriptor->total_block_count = static_cast<u32>(std::min<u64>(
          used_units * unit / kSTFSDescriptorBlockSize, std::numeric_limits<u32>::max()));
      descriptor->free_block_count = 0;
      return X_STATUS_SUCCESS;
    }
    case STFSControlCode::kFlush:
    case STFSControlCode::kCommit:
    case STFSControlCode::kReserved5:
      return X_STATUS_SUCCESS;
  }
  return X_STATUS_INVALID_DEVICE_REQUEST;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__NtCreateFile, rex::kernel::xboxkrnl::NtCreateFile_entry)
REX_EXPORT(__imp__NtOpenFile, rex::kernel::xboxkrnl::NtOpenFile_entry)
REX_EXPORT(__imp__NtReadFile, rex::kernel::xboxkrnl::NtReadFile_entry)
REX_EXPORT(__imp__NtReadFileScatter, rex::kernel::xboxkrnl::NtReadFileScatter_entry)
REX_EXPORT(__imp__NtWriteFile, rex::kernel::xboxkrnl::NtWriteFile_entry)
REX_EXPORT(__imp__NtDeleteFile, rex::kernel::xboxkrnl::NtDeleteFile_entry)
REX_EXPORT(__imp__NtCreateIoCompletion, rex::kernel::xboxkrnl::NtCreateIoCompletion_entry)
REX_EXPORT(__imp__NtSetIoCompletion, rex::kernel::xboxkrnl::NtSetIoCompletion_entry)
REX_EXPORT(__imp__NtRemoveIoCompletion, rex::kernel::xboxkrnl::NtRemoveIoCompletion_entry)
REX_EXPORT(__imp__NtQueryFullAttributesFile, rex::kernel::xboxkrnl::NtQueryFullAttributesFile_entry)
REX_EXPORT(__imp__NtQueryDirectoryFile, rex::kernel::xboxkrnl::NtQueryDirectoryFile_entry)
REX_EXPORT(__imp__NtFlushBuffersFile, rex::kernel::xboxkrnl::NtFlushBuffersFile_entry)
REX_EXPORT(__imp__NtOpenSymbolicLinkObject, rex::kernel::xboxkrnl::NtOpenSymbolicLinkObject_entry)
REX_EXPORT(__imp__NtQuerySymbolicLinkObject, rex::kernel::xboxkrnl::NtQuerySymbolicLinkObject_entry)
REX_EXPORT(__imp__FscGetCacheElementCount, rex::kernel::xboxkrnl::FscGetCacheElementCount_entry)
REX_EXPORT(__imp__FscSetCacheElementCount, rex::kernel::xboxkrnl::FscSetCacheElementCount_entry)
REX_EXPORT(__imp__NtDeviceIoControlFile, rex::kernel::xboxkrnl::NtDeviceIoControlFile_entry)
REX_EXPORT(__imp__IoCreateDevice, rex::kernel::xboxkrnl::IoCreateDevice_entry)
REX_EXPORT(__imp__IoDeleteDevice, rex::kernel::xboxkrnl::IoDeleteDevice_entry)
REX_EXPORT(__imp__IoDismountVolumeByFileHandle,
           rex::kernel::xboxkrnl::IoDismountVolumeByFileHandle_entry)
REX_EXPORT(__imp__IoDismountVolumeByName, rex::kernel::xboxkrnl::IoDismountVolumeByName_entry)
REX_EXPORT(__imp__IoSynchronousDeviceIoControlRequest,
           rex::kernel::xboxkrnl::IoSynchronousDeviceIoControlRequest_entry)
REX_EXPORT(__imp__StfsCreateDevice, rex::kernel::xboxkrnl::StfsCreateDevice_entry)
REX_EXPORT(__imp__StfsControlDevice, rex::kernel::xboxkrnl::StfsControlDevice_entry)

REX_EXPORT_STUB(__imp__IoAcquireDeviceObjectLock);
REX_EXPORT_STUB(__imp__IoAllocateIrp);
REX_EXPORT_STUB(__imp__IoBuildAsynchronousFsdRequest);
REX_EXPORT_STUB(__imp__IoBuildDeviceIoControlRequest);
REX_EXPORT_STUB(__imp__IoBuildSynchronousFsdRequest);
REX_EXPORT_STUB(__imp__IoCallDriver);
REX_EXPORT_STUB(__imp__IoCheckShareAccess);
REX_EXPORT_STUB(__imp__IoCompleteRequest);
REX_EXPORT_STUB(__imp__IoCreateFile);
REX_EXPORT_STUB(__imp__IoDismountVolume);
REX_EXPORT_STUB(__imp__IoFreeIrp);
REX_EXPORT_STUB(__imp__IoInitializeIrp);
REX_EXPORT_STUB(__imp__IoInvalidDeviceRequest);
REX_EXPORT_STUB(__imp__IoQueueThreadIrp);
REX_EXPORT_STUB(__imp__IoReleaseDeviceObjectLock);
REX_EXPORT_STUB(__imp__IoRemoveShareAccess);
REX_EXPORT_STUB(__imp__IoSetIoCompletion);
REX_EXPORT_STUB(__imp__IoSetShareAccess);
REX_EXPORT_STUB(__imp__IoStartNextPacket);
REX_EXPORT_STUB(__imp__IoStartNextPacketByKey);
REX_EXPORT_STUB(__imp__IoStartPacket);
REX_EXPORT_STUB(__imp__IoSynchronousFsdRequest);
REX_EXPORT_STUB(__imp__NtSetSystemTime);
REX_EXPORT_STUB(__imp__NtWriteFileGather);
REX_EXPORT_STUB(__imp__IoAcquireCancelSpinLock);
REX_EXPORT_STUB(__imp__IoReleaseCancelSpinLock);
REX_EXPORT_STUB(__imp__NtCancelIoFile);
REX_EXPORT_STUB(__imp__NtCancelIoFileEx);
REX_EXPORT_STUB(__imp__SvodCreateDevice);

REX_EXPORT_STUB(__imp__SataCdRomRecordReset);
