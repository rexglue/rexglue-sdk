/**
 * @file        filesystem/file_system.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/filesystem/directory.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/mount.h>
#include <rex/memory/host.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::filesystem {

inline constexpr memory::Tag kFilesystemMemoryTag{7};

/** The mount table guest paths resolve through. The mount with the longest matching path owns a
 * path. */
class IFileSystem : public NonCopyable {
 public:
  virtual ~IFileSystem() = default;

  /**
   * Appends a mount.
   *
   * @return kMountExists for a taken path, kNotFound for a missing source, VFS overlay or VFS write
   *         overlay parent, kCorrupt for a bad container.
   */
  [[nodiscard]] virtual Result<void> Mount(const MountEntry& entry) = 0;

  /**
   * Removes the mount with exactly this path. Its open files must be closed first.
   *
   * @return kNoMount when no mount has the path.
   */
  [[nodiscard]] virtual Result<void> Unmount(std::string_view path) = 0;

  [[nodiscard]] virtual std::vector<MountEntry> GetMounts() const = 0;

  /**
   * Adds a link.
   *
   * @return kExists when the name is taken.
   */
  [[nodiscard]] virtual Result<void> AddSymbolicLink(std::string_view link,
                                                     std::string_view target) = 0;

  /**
   * Removes a link, case insensitive.
   *
   * @return kNotFound when no link has the name.
   */
  [[nodiscard]] virtual Result<void> RemoveSymbolicLink(std::string_view link) = 0;

  /**
   * Returns the target of the link with the longest name that is a prefix of path, case
   * insensitive, empty when no link matches.
   */
  [[nodiscard]] virtual std::optional<std::string> FindSymbolicLink(
      std::string_view path) const = 0;

  /**
   * Replaces the table with the standard game, update, Harddisk0 and cache partition mounts.
   *
   * A folder source is a host directory mount. A file source is read by its first bytes. An STFS
   * or SVOD package (CON, LIVE or PIRS) mounts as a package and a GDFX file mounts as a disc image.
   *
   * A folder game source takes writes in place when game_flags holds kWritable. A package or disc
   * image game source never changes. Its writes go to the VFS write overlay folder, or to the
   * scratch folder when no VFS write overlay is set. A file is copied there at its first write. A
   * deleted or renamed path of the game source is hidden for as long as the write folder lives.
   *
   * @param mounts The game and update sources, the VFS overlays and the game mount flags.
   * @return kNotFound when the game root is empty, missing or neither a folder nor a file, and the
   *         error of the mount when the file cannot be mounted (kCorrupt when it is not an STFS,
   *         SVOD or GDFX image). An update root that cannot be mounted logs a warning and adds no
   *         update mount.
   */
  [[nodiscard]] virtual Result<void> ConfigureStandardMounts(const StandardMounts& mounts) = 0;

  /**
   * Adds a VFS overlay to a mount while the title runs. The overlay becomes the first of the
   * overlays of the mount, so its files win over the other overlays and over the source. Open files
   * keep reading the layer they opened from.
   *
   * The folder or container is read when the overlay is added. A file that appears in it later is
   * not found until the overlay is removed and added again.
   *
   * @param mount_path The path of a mount, or a link that names a mount.
   * @param source The folder, package or disc image to lay over the mount.
   * @return kNoMount when no mount has the path, kNotFound for a missing source, kCorrupt for a bad
   *         container.
   */
  [[nodiscard]] virtual Result<void> AddVFSOverlay(std::string_view mount_path,
                                                   MountSource source) = 0;

  /**
   * Removes a VFS overlay from a mount while the title runs. Files that only the overlay held leave
   * the mount, and open files keep reading the layer they opened from. A file that a lower layer
   * also holds is served from that layer again.
   *
   * @param mount_path The path of a mount, or a link that names a mount.
   * @param source The overlay to remove, matched by its path. The first match from the top goes.
   * @return kNoMount when no mount has the path, kNotFound when no overlay of the mount matches.
   */
  [[nodiscard]] virtual Result<void> RemoveVFSOverlay(std::string_view mount_path,
                                                      const MountSource& source) = 0;

  /**
   * Takes the lock of a mount for the calling thread. The lock counts per thread like a critical
   * section. The file operations of the owning thread do not wait. The file operations of other
   * threads on the mount wait until the count returns to 0. The call waits while another thread
   * holds the lock, then until the file operations of other threads in flight on the mount end.
   *
   * @param mount_path The path of a mount, or a link that names a mount.
   * @return kNoMount for an unknown mount, or when the mount is removed during the wait.
   */
  [[nodiscard]] virtual Result<void> LockMount(std::string_view mount_path) = 0;

  /**
   * Releases one LockMount of the calling thread. A thread that holds no lock on the mount changes
   * nothing. Removing the mount releases the lock of every thread.
   *
   * @param mount_path The path of a mount, or a link that names a mount.
   * @return kNoMount for an unknown mount.
   */
  [[nodiscard]] virtual Result<void> UnlockMount(std::string_view mount_path) = 0;

  /** Removes every mount and every link. */
  virtual void Clear() = 0;

  /**
   * Opens or creates a file or directory.
   *
   * @param options Disposition, access, type and share access.
   * @return The file and the action, kPathNotFound when a folder of the path is missing or is a
   *         file, kNotFound when a disposition that needs the file finds none, kSharingViolation
   *         when the share access of an open handle or of this request refuses the other. The share
   *         access is not checked on the game mount or a mount with no writable source. A write
   *         request on a mount with no writable source gets read access.
   */
  [[nodiscard]] virtual Result<OpenResult> Open(std::string_view path,
                                                const OpenOptions& options) = 0;

  /**
   * Opens or creates a file or directory relative to an open directory.
   *
   * @param options Disposition, access, type and share access.
   * @return The file and the action, or the error.
   */
  [[nodiscard]] virtual Result<OpenResult> OpenRelative(IFile& root, std::string_view path,
                                                        const OpenOptions& options) = 0;

  /** Returns the information of a path without opening it, kNoMount, kPathNotFound or kNotFound. */
  [[nodiscard]] virtual Result<FileInfo> GetFileInfo(std::string_view path) = 0;

  /**
   * Starts a walk of the children of a directory.
   *
   * @param pattern The wildcard pattern, empty for every child.
   * @return The walk, kPathNotFound, kNotFound or kNotDirectory.
   */
  [[nodiscard]] virtual Result<std::unique_ptr<IDirectoryIterator>> List(
      std::string_view path, std::string_view pattern) = 0;

  /**
   * Creates a directory and every missing parent.
   *
   * @return Ok when the directory exists after the call, kAccessDenied on a read only mount.
   */
  [[nodiscard]] virtual Result<void> CreateDirectories(std::string_view path) = 0;

  /**
   * Removes a file or an empty directory.
   *
   * @return kPathNotFound, kNotFound, kDirectoryNotEmpty, kSharingViolation when an open handle
   *         does not share delete access, or kAccessDenied for an open file, a mount root or a
   *         read only mount.
   */
  [[nodiscard]] virtual Result<void> Remove(std::string_view path) = 0;

  /**
   * Moves a file or directory inside its mount.
   *
   * @param to The new guest path, resolved through links and mounts.
   * @param replace_existing True to replace a closed file at the new path.
   * @return kPathNotFound, kNotFound, kExists, kNotSameDevice, kInvalidPath, kAccessDenied,
   *         kSharingViolation when an open handle does not share delete access, or the provider
   *         error.
   */
  [[nodiscard]] virtual Result<void> Rename(std::string_view from, std::string_view to,
                                            bool replace_existing) = 0;

  /**
   * Moves an open file or directory inside its mount.
   *
   * @param to The new path. A bare name with no root stays in the folder of the file.
   * @param replace_existing True to replace a closed file at the new path.
   * @param root An open directory the new path is relative to, or null.
   * @return kPathNotFound, kNotFound, kExists, kNotSameDevice, kInvalidPath, kAccessDenied, or the
   *         provider error.
   */
  [[nodiscard]] virtual Result<void> Rename(IFile& file, std::string_view to, bool replace_existing,
                                            IFile* root = nullptr) = 0;

  /** Returns the volume of the mount that owns a path, or kNoMount. */
  [[nodiscard]] virtual Result<VolumeInfo> GetVolume(std::string_view path) = 0;
};

}  // namespace rex::filesystem
