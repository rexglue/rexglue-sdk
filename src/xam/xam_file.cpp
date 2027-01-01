/**
 * @file        xam/xam_file.cpp
 * @brief       File routines served to the XAM import table and to the shim layer
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "xam/xam_state.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>

#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_system.h>
#include <rex/logging/log_category.h>
#include "xam/categories.h"
#include <rex/memory.h>
#include <rex/platform/file.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/types.h>
#include <rex/string/text.h>
#include <rex/string/path.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/event_object.h>
#include <rex/kernel/types/status.h>
#include "kernel/overlapped.h"
#include "xam/xam_bodies.h"

using rex::kernel::X_STATUS;

namespace rex::xam {

constexpr u32 kCreateNew = 1;
constexpr u32 kCreateAlways = 2;
constexpr u32 kOpenExisting = 3;
constexpr u32 kOpenAlways = 4;
constexpr u32 kTruncateExisting = 5;

constexpr u32 kFlagBackupSemantics = 0x02000000;
constexpr u32 kFlagDeleteOnClose = 0x04000000;
constexpr u32 kFlagOverlapped = 0x40000000;

constexpr u32 kDeleteAccess = 0x00010000;

constexpr u32 kFileEnd = 2;

constexpr u32 kErrorFileExists = 80;
constexpr u32 kErrorNegativeSeek = 131;

constexpr u64 kCurrentPositionOffset = ~u64{1};

/** Stores a time as a guest FILETIME, which is the high word then the low word. */
static void StoreFileTime(rex::BE<u32>* out, u64 time) {
  out[0] = static_cast<u32>(time >> 32);
  out[1] = static_cast<u32>(time & 0xFFFFFFFF);
}

static u64 LoadFileTime(const rex::BE<u32>* in) {
  return (static_cast<u64>(static_cast<u32>(in[0])) << 32) | static_cast<u32>(in[1]);
}

/** Sets the last error of the calling thread from an NT status, as RtlSetLastNTError does. */
static void SetLastNTError(X_STATUS status) {
  CurrentTitle().threads.GetCallingThread()->SetLastError(
      kernel::xboxkrnl::RtlNtStatusToDosError(status));
}

/** Returns the open file of a handle, or null with ERROR_INVALID_HANDLE as the last error. */
static auto GetOpenedFile(u32 handle) {
  auto file = CurrentTitle().objects.Get<rex::kernel::IOpenedFile>(handle);
  if (!file) {
    SetLastNTError(kernel::X_STATUS_INVALID_HANDLE);
  }
  return file;
}

/** True when an existing path is on a package that takes no writes. */
static bool IsOnReadOnlyPackage(std::string_view path) {
  const auto info = CurrentTitle().file_system.GetFileInfo(path);
  return info && std::ranges::any_of(CurrentTitle().file_system.GetMounts(),
                                     [&](const filesystem::MountEntry& mount) {
                                       return mount.type == filesystem::ProviderType::kSTFS &&
                                              mount.vfs_write_overlay.empty() &&
                                              rex::string::utf8_join_guest_paths(
                                                  mount.path, info->path) == info->absolute_path;
                                     });
}

static filesystem::Disposition MapDisposition(u32 win32_disp) {
  using FD = filesystem::Disposition;
  switch (win32_disp) {
    case kCreateNew:
      return FD::kCreate;
    case kCreateAlways:
      return FD::kOverwriteIf;
    case kOpenExisting:
      return FD::kOpen;
    case kOpenAlways:
      return FD::kOpenIf;
    case kTruncateExisting:
      return FD::kOverwrite;
    default:
      return FD::kOpen;
  }
}

REX_XAM_SHIM_FN(CreateFileA, u32, MappedString lpFileName, u32 dwDesiredAccess, u32 dwShareMode,
                [[maybe_unused]] MappedVoid lpSecurityAttributes, u32 dwCreationDisposition,
                u32 dwFlagsAndAttributes, [[maybe_unused]] u32 hTemplateFile) {
  const char* path = static_cast<const char*>(lpFileName);
  auto disposition = MapDisposition(dwCreationDisposition);

  filesystem::OpenOptions options;
  options.disposition = disposition;
  options.access = static_cast<filesystem::Access>(dwDesiredAccess);
  if ((dwFlagsAndAttributes & kFlagDeleteOnClose) != 0) {
    options.access |= static_cast<filesystem::Access>(kDeleteAccess);
  }
  options.require_file = (dwFlagsAndAttributes & kFlagBackupSemantics) == 0;
  options.share = static_cast<filesystem::ShareAccess>(dwShareMode);
  auto opened = CurrentTitle().file_system.Open(path, options);
  if (!opened) {
    const X_STATUS status = kernel::ToXStatus(opened.error());
    REXXAM_DEV("rexshim_CreateFileA: FAILED path='{}' status={:#x}", path, status);
    const bool creates = disposition == filesystem::Disposition::kCreate ||
                         disposition == filesystem::Disposition::kOverwriteIf;
    const bool taken = creates && (status == kernel::X_STATUS_OBJECT_NAME_COLLISION ||
                                   status == kernel::X_STATUS_FILE_IS_A_DIRECTORY);
    if (!taken) {
      SetLastNTError(status);
    } else if (IsOnReadOnlyPackage(path)) {
      SetLastNTError(kernel::X_STATUS_ACCESS_DENIED);
    } else {
      CurrentTitle().threads.GetCallingThread()->SetLastError(kErrorFileExists);
    }
    return kernel::kXInvalidHandleValue;
  }

  const bool synchronous = (dwFlagsAndAttributes & kFlagOverlapped) == 0;
  auto added = CurrentTitle().objects.AddFile(std::move(opened->file), synchronous, false);
  if (!added) {
    SetLastNTError(kernel::ToXStatus(added.error()));
    return kernel::kXInvalidHandleValue;
  }
  const kernel::X_HANDLE handle = *added;
  if ((dwFlagsAndAttributes & kFlagDeleteOnClose) != 0) {
    const auto file = CurrentTitle().objects.Get<rex::kernel::FileObject>(handle);
    const auto marked = file->file->SetDeleteOnClose(true);
    if (marked) {
      CurrentXAM().TakeFailedCopyTarget(file->file->GetInfo().absolute_path);
    }
    // Below the root of a mount, only a read only mount denies access.
    if (!marked &&
        (filesystem::CodeOf(marked.error()) != filesystem::FileSystemError::kAccessDenied ||
         file->file->GetInfo().path.empty())) {
      SetLastNTError(kernel::ToXStatus(marked.error()));
      kernel::CloseOwned(CurrentTitle().objects, handle);
      return kernel::kXInvalidHandleValue;
    }
  }
  if (disposition != filesystem::Disposition::kOpen &&
      disposition != filesystem::Disposition::kOverwrite) {
    CurrentTitle().threads.GetCallingThread()->SetLastError(
        opened->action == filesystem::OpenAction::kCreated ? kernel::X_ERROR_SUCCESS
                                                           : kernel::X_ERROR_ALREADY_EXISTS);
  }
  REXXAM_DEV("rexshim_CreateFileA: '{}' -> handle={:#x}", path, handle);
  return handle;
}

static u32 ReadOrWriteFile(u32 hFile, MappedVoid lpBuffer, u32 length, MappedU32 transferred_ptr,
                           MappedVoid lpOverlapped, bool write) {
  if (transferred_ptr) {
    *transferred_ptr = 0;
  }

  auto* overlapped = lpOverlapped ? lpOverlapped.AsArray<u32>() : nullptr;
  u64 offset = kCurrentPositionOffset;
  u32 event_handle = 0;
  u32 port_context = 0;
  if (overlapped) {
    offset =
        (static_cast<u64>(static_cast<u32>(overlapped[3])) << 32) | static_cast<u32>(overlapped[2]);
    event_handle = overlapped[4];
    if ((event_handle & 1) == 0) {
      port_context = lpOverlapped.GetGuestAddress();
    }
  }

  auto file = CurrentTitle().objects.Get<rex::kernel::FileObject>(hFile);
  auto event = CurrentTitle().objects.Get<rex::kernel::EventObject>(event_handle);
  u32 transferred = 0;
  X_STATUS status = kernel::X_STATUS_INVALID_HANDLE;
  kernel::IOCompletionPacket packet{};
  bool transfer_ended = false;
  if (file && (!event_handle || event)) {
    if (event) {
      event->Reset();
    }
    if (overlapped && offset == kCurrentPositionOffset && !file->is_synchronous) {
      status = kernel::X_STATUS_INVALID_PARAMETER;
    } else {
      status = write ? file->Write(lpBuffer.GetGuestAddress(), length, offset, &transferred, 0)
                     : file->Read(lpBuffer.GetGuestAddress(), length, offset, &transferred, 0);
      if (status != kernel::X_STATUS_INVALID_PARAMETER) {
        transfer_ended = true;
        packet.apc_context = port_context;
      }
    }
  }

  if (status == kernel::X_STATUS_END_OF_FILE && (!overlapped || file->is_synchronous)) {
    status = kernel::X_STATUS_SUCCESS;
    packet.apc_context = 0;
  }

  if (transferred_ptr) {
    *transferred_ptr = transferred;
  }
  if (overlapped) {
    overlapped[1] = transferred;
    overlapped[0] = status;
    if (file) {
      packet.status = status;
      packet.num_bytes = transferred;
      kernel::NotifyIOCompletionPorts(CurrentTitle().objects, *file, packet);
    }
  }
  if (transfer_ended) {
    file->async_event->Set();
  }
  if (event && kernel::XSUCCEEDED(status)) {
    event->Set();
  }
  if (!kernel::XSUCCEEDED(status) || status == kernel::X_STATUS_PENDING) {
    SetLastNTError(status);
    return 0;
  }
  return 1;
}

REX_XAM_SHIM_FN(ReadFile, u32, u32 hFile, MappedVoid lpBuffer, u32 nNumberOfBytesToRead,
                MappedU32 lpNumberOfBytesRead, MappedVoid lpOverlapped) {
  return ReadOrWriteFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped,
                         false);
}

REX_XAM_SHIM_FN(WriteFile, u32, u32 hFile, MappedVoid lpBuffer, u32 nNumberOfBytesToWrite,
                MappedU32 lpNumberOfBytesWritten, MappedVoid lpOverlapped) {
  return ReadOrWriteFile(hFile, lpBuffer, nNumberOfBytesToWrite, lpNumberOfBytesWritten,
                         lpOverlapped, true);
}

REX_XAM_SHIM_FN(SetFilePointer, u32, u32 hFile, u32 lDistanceToMove, MappedU32 lpDistanceToMoveHigh,
                u32 dwMoveMethod) {
  auto file = GetOpenedFile(hFile);
  if (!file)
    return kernel::kXInvalidHandleValue;

  i64 distance = static_cast<i32>(lDistanceToMove);
  if (lpDistanceToMoveHigh) {
    distance = static_cast<i64>((static_cast<u64>(static_cast<u32>(*lpDistanceToMoveHigh)) << 32) |
                                lDistanceToMove);
  }

  if (dwMoveMethod > kFileEnd) {
    SetLastNTError(kernel::X_STATUS_INVALID_PARAMETER);
    return kernel::kXInvalidHandleValue;
  }
  const u64 new_pos = file->Seek(distance, static_cast<rex::kernel::SeekOrigin>(dwMoveMethod));
  if (new_pos == ~u64{0}) {
    CurrentTitle().threads.GetCallingThread()->SetLastError(kErrorNegativeSeek);
    return kernel::kXInvalidHandleValue;
  }
  if (lpDistanceToMoveHigh)
    *lpDistanceToMoveHigh = static_cast<u32>(new_pos >> 32);
  SetLastNTError(kernel::X_STATUS_SUCCESS);
  return static_cast<u32>(new_pos & 0xFFFFFFFF);
}

REX_XAM_SHIM_FN(GetFileSize, u32, u32 hFile, MappedU32 lpFileSizeHigh) {
  auto file = GetOpenedFile(hFile);
  if (!file)
    return kernel::kXInvalidHandleValue;

  u64 size = file->GetSize();
  if (lpFileSizeHigh)
    *lpFileSizeHigh = static_cast<u32>(size >> 32);
  SetLastNTError(kernel::X_STATUS_SUCCESS);
  return static_cast<u32>(size & 0xFFFFFFFF);
}

REX_XAM_SHIM_FN(GetFileSizeEx, u32, u32 hFile, MappedVoid lpFileSize) {
  auto file = GetOpenedFile(hFile);
  if (!file)
    return 0;

  u64 size = file->GetSize();
  if (lpFileSize) {
    auto* out = lpFileSize.AsArray<u32>();
    out[0] = static_cast<u32>(size >> 32);
    out[1] = static_cast<u32>(size & 0xFFFFFFFF);
  }
  return 1;
}

REX_XAM_SHIM_FN(SetEndOfFile, u32, u32 hFile) {
  auto file = GetOpenedFile(hFile);
  if (!file)
    return 0;
  X_STATUS status = file->SetLengthToPosition();
  if (!kernel::XSUCCEEDED(status)) {
    SetLastNTError(status);
    return 0;
  }
  return 1;
}

REX_XAM_SHIM_FN(FlushFileBuffers, u32, u32 hFile) {
  auto file = CurrentTitle().objects.Get<rex::kernel::FileObject>(hFile);
  if (!file) {
    SetLastNTError(kernel::X_STATUS_INVALID_HANDLE);
    return 0;
  }
  if (auto flushed = file->file->Flush(); !flushed) {
    SetLastNTError(kernel::ToXStatus(flushed.error()));
    return 0;
  }
  return 1;
}

REX_XAM_SHIM_FN(DeleteFileA, u32, MappedString lpFileName) {
  const char* path = static_cast<const char*>(lpFileName);
  if (auto info = CurrentTitle().file_system.GetFileInfo(path);
      info && HasFlags(info->attributes, rex::filesystem::FileAttributes::kDirectory)) {
    SetLastNTError(kernel::X_STATUS_ACCESS_DENIED);
    return 0;
  }
  if (auto removed = CurrentTitle().file_system.Remove(path); !removed) {
    REXXAM_DEV("rexshim_DeleteFileA: FAILED '{}'", path);
    SetLastNTError(kernel::ToXStatus(removed.error()));
    return 0;
  }
  return 1;
}

REX_XAM_SHIM_FN(CloseHandle, u32, u32 hObject) {
  u32 h = hObject;
  if (h == kernel::kXInvalidHandleValue || h == 0) {
    SetLastNTError(kernel::X_STATUS_INVALID_HANDLE);
    return 0;
  }
  if (auto closed = CurrentTitle().objects.Close(h); !closed) {
    REXXAM_WARN("rexshim_CloseHandle: unknown handle {:#x}", h);
    SetLastNTError(kernel::ToXStatus(closed.error()));
    return 0;
  }
  return 1;
}

/** Fills a WIN32_FIND_DATA of 0x140 bytes. */
static void FillFindData(MappedVoid lpFindFileData, const filesystem::FileInfo& entry) {
  auto* buf = lpFindFileData.As<u8*>();
  std::memset(buf, 0, 0x140);

  auto* fields = lpFindFileData.AsArray<u32>();
  fields[0] = std::to_underlying(entry.attributes);
  StoreFileTime(&fields[1], entry.create_time);
  StoreFileTime(&fields[3], entry.access_time);
  StoreFileTime(&fields[5], entry.write_time);
  fields[7] = static_cast<u32>(entry.size >> 32);
  fields[8] = static_cast<u32>(entry.size & 0xFFFFFFFF);

  const auto& name = entry.name;
  rex::string::CopyTruncating(reinterpret_cast<char*>(buf + 0x2C), name, 260);
}

REX_XAM_SHIM_FN(FindFirstFileA, u32, MappedString lpFileName, MappedVoid lpFindFileData) {
  const char* path = static_cast<const char*>(lpFileName);
  if (std::string_view(path).ends_with('\\')) {
    SetLastNTError(kernel::X_STATUS_INVALID_PARAMETER);
    return kernel::kXInvalidHandleValue;
  }
  auto dir = rex::string::utf8_find_base_guest_path(path);
  auto pattern = rex::string::utf8_find_name_from_guest_path(path);

  filesystem::OpenOptions options;
  options.disposition = filesystem::Disposition::kOpen;
  options.access = filesystem::Access::kNone;
  options.require_directory = true;
  auto opened = CurrentTitle().file_system.Open(dir, options);
  if (!opened) {
    REXXAM_DEBUG("rexshim_FindFirstFileA: dir not found '{}'", dir);
    SetLastNTError(kernel::ToXStatus(opened.error()));
    return kernel::kXInvalidHandleValue;
  }
  if (!HasFlags(opened->file->GetInfo().attributes, filesystem::FileAttributes::kDirectory)) {
    SetLastNTError(kernel::X_STATUS_NOT_A_DIRECTORY);
    return kernel::kXInvalidHandleValue;
  }

  auto added = CurrentTitle().objects.AddFile(std::move(opened->file), true, false);
  if (!added) {
    SetLastNTError(kernel::ToXStatus(added.error()));
    return kernel::kXInvalidHandleValue;
  }
  const kernel::X_HANDLE handle = *added;
  auto xfile = CurrentTitle().objects.Get<rex::kernel::IOpenedFile>(handle);
  xfile->SetFindPattern(pattern);

  auto entry = xfile->FindNext();
  if (!entry) {
    REXXAM_DEBUG("rexshim_FindFirstFileA: no matches for '{}' in '{}'", pattern, dir);
    kernel::CloseOwned(CurrentTitle().objects, handle);
    SetLastNTError(kernel::X_STATUS_NO_SUCH_FILE);
    return kernel::kXInvalidHandleValue;
  }

  FillFindData(lpFindFileData, *entry);
  REXXAM_TRACE("rexshim_FindFirstFileA: '{}' first match='{}' handle={:#x}", path, entry->name,
               handle);
  return handle;
}

REX_XAM_SHIM_FN(FindNextFileA, u32, u32 hFindFile, MappedVoid lpFindFileData) {
  auto file = GetOpenedFile(hFindFile);
  if (!file)
    return 0;

  auto entry = file->FindNext();
  if (!entry) {
    SetLastNTError(kernel::X_STATUS_NO_MORE_FILES);
    return 0;
  }

  FillFindData(lpFindFileData, *entry);
  return 1;
}

REX_XAM_SHIM_FN(CreateDirectoryA, u32, MappedString lpPathName,
                [[maybe_unused]] MappedVoid lpSecurityAttributes) {
  const char* path = static_cast<const char*>(lpPathName);
  filesystem::OpenOptions options;
  options.disposition = filesystem::Disposition::kCreate;
  options.access = filesystem::Access::kNone;
  options.require_directory = true;
  auto created = CurrentTitle().file_system.Open(path, options);
  if (!created) {
    SetLastNTError(kernel::ToXStatus(created.error()));
    return 0;
  }
  return 1;
}

REX_XAM_SHIM_FN(GetFileAttributesA, u32, MappedString lpFileName) {
  const char* path = static_cast<const char*>(lpFileName);
  auto entry = CurrentTitle().file_system.GetFileInfo(path);
  if (!entry) {
    REXXAM_DEBUG("rexshim_GetFileAttributesA: not found '{}'", path);
    SetLastNTError(kernel::ToXStatus(entry.error()));
    // INVALID_FILE_ATTRIBUTES
    return kernel::kXInvalidHandleValue;
  }
  REXXAM_TRACE("rexshim_GetFileAttributesA: '{}' -> attrs={:#x}", path,
               std::to_underlying(entry->attributes));
  return std::to_underlying(entry->attributes);
}

REX_XAM_SHIM_FN(GetFileAttributesExA, u32, MappedString lpFileName,
                [[maybe_unused]] u32 fInfoLevelId, MappedVoid lpFileInformation) {
  const char* path = static_cast<const char*>(lpFileName);
  auto entry = CurrentTitle().file_system.GetFileInfo(path);
  if (!entry) {
    REXXAM_DEBUG("rexshim_GetFileAttributesExA: not found '{}'", path);
    SetLastNTError(kernel::ToXStatus(entry.error()));
    return 0;
  }

  // WIN32_FILE_ATTRIBUTE_DATA for GetFileExInfoStandard (0).
  auto* buf = lpFileInformation.AsArray<u32>();
  buf[0] = std::to_underlying(entry->attributes);
  StoreFileTime(&buf[1], entry->create_time);
  StoreFileTime(&buf[3], entry->access_time);
  StoreFileTime(&buf[5], entry->write_time);
  buf[7] = static_cast<u32>(entry->size >> 32);
  buf[8] = static_cast<u32>(entry->size & 0xFFFFFFFF);
  return 1;
}

REX_XAM_SHIM_FN(SetFilePointerEx, u32, u32 hFile, u64 distance, MappedU64 lpNewFilePointer,
                u32 dwMoveMethod) {
  auto file = GetOpenedFile(hFile);
  if (!file)
    return 0;

  if (dwMoveMethod > kFileEnd) {
    SetLastNTError(kernel::X_STATUS_INVALID_PARAMETER);
    return 0;
  }
  const u64 new_pos =
      file->Seek(static_cast<i64>(distance), static_cast<rex::kernel::SeekOrigin>(dwMoveMethod));
  if (new_pos == ~u64{0}) {
    CurrentTitle().threads.GetCallingThread()->SetLastError(kErrorNegativeSeek);
    return 0;
  }

  if (lpNewFilePointer) {
    *lpNewFilePointer = new_pos;
  }
  return 1;
}

REX_XAM_SHIM_FN(SetFileTime, u32, u32 hFile, MappedVoid lpCreationTime, MappedVoid lpLastAccessTime,
                MappedVoid lpLastWriteTime) {
  auto file = CurrentTitle().objects.Get<rex::kernel::FileObject>(hFile);
  if (!file) {
    SetLastNTError(kernel::X_STATUS_INVALID_HANDLE);
    return 0;
  }
  const auto load = [](MappedVoid guest_time) -> std::optional<u64> {
    const u64 value = guest_time ? LoadFileTime(guest_time.AsArray<u32>()) : 0;
    return value != 0 && value != ~u64{0} ? std::optional<u64>(value) : std::nullopt;
  };
  const filesystem::FileTimes times{.create = load(lpCreationTime),
                                    .access = load(lpLastAccessTime),
                                    .write = load(lpLastWriteTime)};
  if (auto applied = file->file->SetTimes(times);
      !applied &&
      filesystem::CodeOf(applied.error()) != filesystem::FileSystemError::kAccessDenied) {
    SetLastNTError(kernel::ToXStatus(applied.error()));
    return 0;
  }
  return 1;
}

REX_XAM_SHIM_FN(CompareFileTime, u32, MappedVoid lpFileTime1, MappedVoid lpFileTime2) {
  auto* ft1 = lpFileTime1.AsArray<u32>();
  auto* ft2 = lpFileTime2.AsArray<u32>();
  const u64 t1 = LoadFileTime(ft1);
  const u64 t2 = LoadFileTime(ft2);
  if (t1 < t2)
    return static_cast<u32>(-1);
  if (t1 > t2)
    return 1u;
  return 0u;
}

/** Returns the host path of a mount relative path below a host folder. */
static std::filesystem::path JoinHostPath(std::filesystem::path folder, std::string_view path) {
  for (const std::string_view part : rex::string::utf8_split_path(path)) {
    folder = platform::ResolveEntryCase(folder, part);
  }
  return folder;
}

/**
 * Returns the host path of a file in the host folders its mount entry lists, empty when none of
 * them has it.
 *
 * @param for_write True for the path in the folder that takes the writes, which is a host folder
 *        source or a VFS write overlay. False for the path that reads come from, which can also be
 *        in a folder VFS overlay.
 */
static std::filesystem::path GetHostPath(const filesystem::FileInfo& info, bool for_write) {
  for (const filesystem::MountEntry& mount : CurrentTitle().file_system.GetMounts()) {
    if (rex::string::utf8_join_guest_paths(mount.path, info.path) != info.absolute_path) {
      continue;
    }
    const bool host_folder = mount.type == filesystem::ProviderType::kHostDirectory;
    std::filesystem::path write_path;
    if (host_folder) {
      write_path = JoinHostPath(mount.source, info.path);
    } else if (!mount.vfs_write_overlay.empty() &&
               (mount.type == filesystem::ProviderType::kSTFS ||
                mount.type == filesystem::ProviderType::kDiscImage ||
                mount.type == filesystem::ProviderType::kProvider)) {
      write_path = JoinHostPath(mount.vfs_write_overlay, info.path);
    }
    std::error_code error;
    if (for_write || (!host_folder && std::filesystem::exists(write_path, error))) {
      return write_path;
    }
    const bool can_be_overlaid = !HasFlags(mount.flags, filesystem::MountFlags::kWritable) ||
                                 HasFlags(info.attributes, filesystem::FileAttributes::kReadOnly);
    if (can_be_overlaid) {
      for (const filesystem::MountSource& overlay : mount.vfs_overlays) {
        if (overlay.provider) {
          continue;
        }
        std::filesystem::path path = JoinHostPath(overlay.path, info.path);
        if (std::filesystem::exists(path, error)) {
          return path;
        }
      }
    }
    return host_folder ? write_path : std::filesystem::path();
  }
  return {};
}

REX_XAM_SHIM_FN(CopyFileA, u32, MappedString lpExistingFileName, MappedString lpNewFileName,
                u32 bFailIfExists) {
  const char* src = static_cast<const char*>(lpExistingFileName);
  const char* dst = static_cast<const char*>(lpNewFileName);

  filesystem::OpenOptions source_options;
  source_options.disposition = filesystem::Disposition::kOpen;
  source_options.access = filesystem::Access::kReadData;
  source_options.require_file = true;
  auto src_file = CurrentTitle().file_system.Open(src, source_options);
  if (!src_file) {
    REXXAM_DEBUG("rexshim_CopyFileA: failed to open source '{}'", src);
    SetLastNTError(kernel::ToXStatus(src_file.error()));
    return 0;
  }

  if (!bFailIfExists) {
    const auto existing = CurrentTitle().file_system.GetFileInfo(dst);
    if (existing) {
      const filesystem::FileInfo source = src_file->file->GetInfo();
      const std::filesystem::path read_path = GetHostPath(source, false);
      std::error_code error;
      if (source.absolute_path == existing->absolute_path ||
          std::filesystem::equivalent(read_path, GetHostPath(*existing, false), error) ||
          std::filesystem::equivalent(read_path, GetHostPath(*existing, true), error)) {
        REXXAM_DEBUG("rexshim_CopyFileA: '{}' and '{}' are one file", src, dst);
        SetLastNTError(kernel::X_STATUS_SHARING_VIOLATION);
        return 0;
      }
    }
  }

  filesystem::OpenOptions destination_options;
  destination_options.disposition =
      bFailIfExists ? filesystem::Disposition::kCreate : filesystem::Disposition::kOverwriteIf;
  destination_options.access = filesystem::Access::kWriteData;
  destination_options.require_file = true;
  auto dst_file = CurrentTitle().file_system.Open(dst, destination_options);
  if (!dst_file) {
    REXXAM_DEBUG("rexshim_CopyFileA: failed to open dest '{}'", dst);
    SetLastNTError(kernel::ToXStatus(dst_file.error()));
    return 0;
  }

  constexpr size_t kBufSize = 65536;
  auto buf = std::make_unique<u8[]>(kBufSize);
  u64 offset = 0;
  bool ok = true;
  for (;;) {
    auto bytes_read = src_file->file->Read(std::span<u8>(buf.get(), kBufSize), offset);
    if (!bytes_read &&
        filesystem::CodeOf(bytes_read.error()) != filesystem::FileSystemError::kEndOfFile) {
      SetLastNTError(kernel::ToXStatus(bytes_read.error()));
      ok = false;
      break;
    }
    if (!bytes_read || *bytes_read == 0)
      break;

    auto bytes_written = dst_file->file->Write(std::span<const u8>(buf.get(), *bytes_read), offset);
    if (!bytes_written || *bytes_written != *bytes_read) {
      SetLastNTError(bytes_written ? kernel::X_STATUS_DISK_FULL
                                   : kernel::ToXStatus(bytes_written.error()));
      ok = false;
      break;
    }
    offset += *bytes_read;
  }

  XAMState& xam = CurrentXAM();
  const std::string target = dst_file->file->GetInfo().absolute_path;
  if (!ok || xam.TakeFailedCopyTarget(target)) {
    if (auto marked = dst_file->file->SetDeleteOnClose(!ok); !marked) {
      REXXAM_WARN("rexshim_CopyFileA: cannot set delete on close of '{}' to {}, {}", dst, !ok,
                  marked.error().message);
    } else if (!ok) {
      xam.AddFailedCopyTarget(target);
    }
  }

  REXXAM_TRACE("rexshim_CopyFileA: '{}' -> '{}' {}", src, dst, ok ? "OK" : "FAILED");
  return ok ? 1u : 0u;
}

u32 GetDiskFreeSpaceExA_entry(MappedString lpDirectoryName, MappedU64 lpFreeBytesAvailableToCaller,
                              MappedU64 lpTotalNumberOfBytes, MappedU64 lpTotalNumberOfFreeBytes) {
  const char* path = static_cast<const char*>(lpDirectoryName);
  auto* fs = (&CurrentTitle().file_system);
  auto info = fs->GetFileInfo(path);
  auto volume = fs->GetVolume(path);
  if (!info || !volume) {
    REXXAM_DEBUG("rexshim_GetDiskFreeSpaceExA: path not found '{}'", path);
    SetLastNTError(kernel::ToXStatus(info ? volume.error() : info.error()));
    return 0;
  }

  u64 bytes_per_allocation_unit =
      static_cast<u64>(volume->sectors_per_allocation_unit) * volume->bytes_per_sector;
  u64 total_bytes = static_cast<u64>(volume->total_allocation_units) * bytes_per_allocation_unit;
  u64 free_bytes = static_cast<u64>(volume->available_allocation_units) * bytes_per_allocation_unit;

  if (lpFreeBytesAvailableToCaller) {
    *lpFreeBytesAvailableToCaller = free_bytes;
  }
  if (lpTotalNumberOfBytes) {
    *lpTotalNumberOfBytes = total_bytes;
  }
  if (lpTotalNumberOfFreeBytes) {
    *lpTotalNumberOfFreeBytes = free_bytes;
  }

  REXXAM_TRACE("rexshim_GetDiskFreeSpaceExA: '{}' total={}MB free={}MB", path, total_bytes >> 20,
               free_bytes >> 20);
  return 1;
}

}  // namespace rex::xam

REX_XAM_BODY(__imp__CreateFileA, rex::xam::CreateFileA_shim)
REX_XAM_BODY(__imp__ReadFile, rex::xam::ReadFile_shim)
REX_XAM_BODY(__imp__WriteFile, rex::xam::WriteFile_shim)
REX_XAM_BODY(__imp__SetFilePointer, rex::xam::SetFilePointer_shim)
REX_XAM_BODY(__imp__GetFileSize, rex::xam::GetFileSize_shim)
REX_XAM_BODY(__imp__GetFileSizeEx, rex::xam::GetFileSizeEx_shim)
REX_XAM_BODY(__imp__SetEndOfFile, rex::xam::SetEndOfFile_shim)
REX_XAM_BODY(__imp__FlushFileBuffers, rex::xam::FlushFileBuffers_shim)
REX_XAM_BODY(__imp__DeleteFileA, rex::xam::DeleteFileA_shim)
REX_XAM_BODY(__imp__CloseHandle, rex::xam::CloseHandle_shim)
REX_XAM_BODY(__imp__FindFirstFileA, rex::xam::FindFirstFileA_shim)
REX_XAM_BODY(__imp__FindNextFileA, rex::xam::FindNextFileA_shim)
REX_XAM_BODY(__imp__CreateDirectoryA, rex::xam::CreateDirectoryA_shim)
REX_XAM_BODY(__imp__GetFileAttributesA, rex::xam::GetFileAttributesA_shim)
REX_XAM_BODY(__imp__GetFileAttributesExA, rex::xam::GetFileAttributesExA_shim)
REX_XAM_BODY(__imp__SetFilePointerEx, rex::xam::SetFilePointerEx_shim)
REX_XAM_BODY(__imp__SetFileTime, rex::xam::SetFileTime_shim)
REX_XAM_BODY(__imp__CompareFileTime, rex::xam::CompareFileTime_shim)
REX_XAM_BODY(__imp__CopyFileA, rex::xam::CopyFileA_shim)
REX_XAM_BODY(__imp__GetDiskFreeSpaceExA, rex::xam::GetDiskFreeSpaceExA_entry)
