/**
 * @file        filesystem/file_system.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/vfs/virtual_file_system.h (Ben Vanik, 2013).
 */

#pragma once

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/mount.h>
#include <rex/filesystem/directory.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>

#include "filesystem/provider.h"

namespace rex::filesystem {

class FileSystem final : public IFileSystem {
 public:
  [[nodiscard]] Result<void> Mount(const MountEntry& entry) override;
  [[nodiscard]] Result<void> Unmount(std::string_view path) override;
  [[nodiscard]] std::vector<MountEntry> GetMounts() const override;
  [[nodiscard]] Result<void> AddSymbolicLink(std::string_view link,
                                             std::string_view target) override;
  [[nodiscard]] Result<void> RemoveSymbolicLink(std::string_view link) override;
  [[nodiscard]] std::optional<std::string> FindSymbolicLink(std::string_view path) const override;
  [[nodiscard]] Result<void> ConfigureStandardMounts(const StandardMounts& mounts) override;
  [[nodiscard]] Result<void> AddVFSOverlay(std::string_view mount_path,
                                           MountSource source) override;
  [[nodiscard]] Result<void> RemoveVFSOverlay(std::string_view mount_path,
                                              const MountSource& source) override;
  [[nodiscard]] Result<void> LockMount(std::string_view mount_path) override;
  [[nodiscard]] Result<void> UnlockMount(std::string_view mount_path) override;
  void Clear() override;
  [[nodiscard]] Result<OpenResult> Open(std::string_view path, const OpenOptions& options) override;
  [[nodiscard]] Result<OpenResult> OpenRelative(IFile& root, std::string_view path,
                                                const OpenOptions& options) override;
  [[nodiscard]] Result<FileInfo> GetFileInfo(std::string_view path) override;
  [[nodiscard]] Result<std::unique_ptr<IDirectoryIterator>> List(std::string_view path,
                                                                 std::string_view pattern) override;
  [[nodiscard]] Result<void> CreateDirectories(std::string_view path) override;
  [[nodiscard]] Result<void> Remove(std::string_view path) override;
  [[nodiscard]] Result<void> Rename(std::string_view from, std::string_view to,
                                    bool replace_existing) override;
  [[nodiscard]] Result<void> Rename(IFile& file, std::string_view to, bool replace_existing,
                                    IFile* root = nullptr) override;
  [[nodiscard]] Result<VolumeInfo> GetVolume(std::string_view path) override;

 private:
  [[nodiscard]] Result<void> Move(Node& node, std::string_view to, bool replace_existing,
                                  Node* root);
  struct Resolved {
    Provider* provider = nullptr;
    std::string relative;
  };

  /** A file operation in flight on the mount that owns a path. */
  struct Operation {
    std::shared_ptr<Provider> provider; /**< Null when no mount covers the path. */
    std::shared_lock<Provider> lock;
  };

  [[nodiscard]] Result<Resolved> ResolveMount(std::string_view path, bool log_missing = true) const;
  [[nodiscard]] Result<Provider*> FindMount(std::string_view mount_path) const;
  [[nodiscard]] Result<void> MountWithScratch(const MountEntry& entry,
                                              const std::filesystem::path& scratch_root);
  [[nodiscard]] Result<void> MountLayer(const MountEntry& entry, std::unique_ptr<Layer> layer);

  /**
   * Starts a file operation on the mount that owns a path. Waits outside the table mutex while
   * another thread holds the mount lock.
   */
  [[nodiscard]] Operation StartOperation(std::string_view path) const;

  /**
   * Reports whether the mount of an operation is still in the table. Call it under the table mutex.
   *
   * @return kNoMount when the mount was removed during the wait.
   */
  [[nodiscard]] Result<void> CheckMounted(const Operation& operation, std::string_view path) const;
  [[nodiscard]] Result<Node*> ResolveNode(std::string_view path) const;
  [[nodiscard]] std::unique_lock<std::recursive_mutex> LockTree(std::string_view path) const;
  [[nodiscard]] Result<Node*> CreatePath(Node* root, std::string_view path,
                                         FileAttributes attributes);
  [[nodiscard]] Result<OpenResult> OpenFrom(Node* root, std::string_view path,
                                            const OpenOptions& options, bool retried = false);

  mutable std::recursive_mutex mutex_;
  std::vector<std::shared_ptr<Provider>> providers_;
  std::vector<std::pair<std::string, std::string>> links_;
};

}  // namespace rex::filesystem
