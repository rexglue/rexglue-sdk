/**
 * @file        filesystem/provider.h
 * @brief       The backing of a mount
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/vfs/device.h (Ben Vanik, 2020).
 */

#pragma once

#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/mount.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "filesystem/layer.h"
#include "filesystem/node.h"

namespace rex::filesystem {

/**
 * The backing of a mount. Holds the layers, the node tree over them and the mutex its changes take.
 * Open files and walks share ownership, so an unmount frees the tree at the last close.
 */
class Provider final : public NonCopyable, public std::enable_shared_from_this<Provider> {
  struct Key {};

 public:
  /** The index that names no layer. */
  static constexpr u32 kNoLayer = ~u32{0};

  /**
   * Holds the mount of an entry. Only Create can make the key.
   *
   * @param key The private construction key.
   * @param entry The mount description.
   */
  Provider(Key key, MountEntry entry);

  ~Provider();

  /**
   * Builds the layers of a mount entry and reads the node tree over them. A missing host folder is
   * created on a writable mount.
   *
   * @param entry The mount description.
   * @param scratch_root The host folder that takes the writes of a read only source, empty for
   *        none.
   * @return The provider, kNotFound for a missing source, kCorrupt for a container that fails
   *         validation.
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> Create(
      const MountEntry& entry, const std::filesystem::path& scratch_root);

  /**
   * Builds a mount over one layer that the caller made.
   *
   * @param entry The mount entry. Its type and source are not read.
   * @param base The layer. It takes the writes when it is writable and flags holds kWritable.
   * @return The provider, or the error of the build.
   */
  [[nodiscard]] static Result<std::unique_ptr<Provider>> CreateWithLayer(
      const MountEntry& entry, std::unique_ptr<Layer> base);

  [[nodiscard]] const MountEntry& GetEntry() const { return entry_; }

  [[nodiscard]] const std::string& GetMountPath() const { return entry_.path; }

  /** Reports whether the mount has no layer that takes writes. */
  [[nodiscard]] bool IsReadOnly() const { return write_layer_ == kNoLayer; }

  /** True when the root of the mount holds the raw bytes of a disk partition. */
  [[nodiscard]] bool HasRawRoot() const { return layers_.back()->HasRawRoot(); }

  /** Lets every open of the mount pass the share check, as the file system of a disc does. */
  void DisableShareCheck() { checks_share_ = false; }

  /** True when an open is checked against the share access of the open files. */
  [[nodiscard]] bool ChecksShare() const { return checks_share_; }

  /** Returns the volume information titles see. */
  [[nodiscard]] VolumeInfo GetVolume() const;

  /**
   * Returns the node at a path relative to the mount, or null. A path the tree lacks is looked up
   * in the layers that can change, case insensitive.
   *
   * @param path The relative path, empty for the root.
   */
  [[nodiscard]] Node* Resolve(std::string_view path);

  [[nodiscard]] Node& GetRoot() const { return *root_; }

  /** Returns the layer at an index. */
  [[nodiscard]] Layer& GetLayer(u32 index) const { return *layers_[index]; }

  /**
   * Lays a VFS overlay over the layers below it. It becomes the first overlay. Open files keep
   * their streams.
   *
   * @return Ok, kNotFound for a missing source or kCorrupt for a bad container.
   */
  [[nodiscard]] Result<void> AddVFSOverlay(MountSource source);

  /**
   * Removes the first VFS overlay whose path equals the one of source.
   *
   * @return Ok, or kNotFound when no overlay matches.
   */
  [[nodiscard]] Result<void> RemoveVFSOverlay(const MountSource& source);

  /** Reports whether writes go to a layer that is not the base, so a file copies up at its first
   * write. */
  [[nodiscard]] bool HasWriteOverlay() const {
    return write_layer_ != kNoLayer && write_layer_ + 1 != layers_.size();
  }

  /**
   * Copies a file into the write layer. Does nothing when the write layer holds it. The copy runs
   * under its own lock, so a handle that is not a writer keeps reading while it runs.
   *
   * @param node A file of this provider.
   * @return Ok, kAccessDenied on a read only mount, or kIO when the copy fails. A failed copy
   *         leaves no file in the write layer.
   */
  [[nodiscard]] Result<void> CopyUp(Node& node);

  /**
   * Copies every file of a node and its descendants that the write layer does not hold.
   *
   * @return The count of bytes copied, or the error of the first copy that failed.
   */
  [[nodiscard]] Result<u64> CopyUpTree(Node& node);

  /** Returns the index of the layer that takes writes, or kNoLayer. */
  [[nodiscard]] u32 GetWriteLayer() const { return write_layer_; }

  /**
   * Hides a path of every layer but the write layer for as long as the mount lives.
   *
   * @param path The path relative to the mount.
   */
  void AddWhiteout(std::string_view path);

  /**
   * Reports whether a whiteout hides a path or a folder above it.
   *
   * @param path The path relative to the mount.
   */
  [[nodiscard]] bool IsWhiteout(std::string_view path) const;

  /** Returns the mutex tree changes take. */
  [[nodiscard]] std::recursive_mutex& GetMutex() const { return mutex_; }

  /**
   * Keeps a node that left the tree while files are open on it.
   *
   * @param node The node, with open files.
   */
  void Detach(std::unique_ptr<Node> node);

  /** Frees the detached nodes with no open file left. */
  void ReleaseDetached();

  /**
   * Starts a file operation. Waits while another thread holds the mount lock. After ReleaseLocks it
   * never waits.
   */
  void lock_shared();

  /** Ends a file operation that lock_shared started. */
  void unlock_shared();

  /**
   * Takes the mount lock for the calling thread. The lock counts per thread. Waits while another
   * thread holds it, then waits until the operations of other threads in flight end.
   *
   * @return False when ReleaseLocks ran before or during the wait.
   */
  [[nodiscard]] bool LockExclusive();

  /**
   * Releases one LockExclusive of the calling thread.
   *
   * @return False when the calling thread holds no lock.
   */
  bool UnlockExclusive();

  /** Releases the mount lock of every thread and wakes every waiting thread. */
  void ReleaseLocks();

 private:
  using HostIDs = std::vector<std::pair<u64, u64>>;

  [[nodiscard]] Result<void> Build();
  [[nodiscard]] Result<void> BuildChildren(Node& folder, HostIDs& ancestors, u32 depth,
                                           u32 only_layer = kNoLayer);
  void Retire(Node& node, u32 removed);
  void SaveWhiteouts();
  [[nodiscard]] Result<void> CopyUpNode(Node& node, bool may_wait);
  [[nodiscard]] Result<void> AddWriteFolder(const std::filesystem::path& folder, bool scratch);
  [[nodiscard]] Node* LookupMissing(Node& folder, std::string_view name);

  MountEntry entry_;
  mutable std::recursive_mutex mutex_;
  std::vector<std::unique_ptr<Layer>> layers_; /**< Top first. */
  u32 write_layer_ = kNoLayer;
  u32 first_overlay_ = 0;                     /**< Index of the first VFS overlay in layers_. */
  std::unordered_set<std::string> whiteouts_; /**< Lowercase relative paths. */
  std::mutex copy_mutex_;
  std::filesystem::path write_root_; /**< Host folder of a separate write layer, else empty. */
  bool discard_writes_ = false;      /**< True when write_root_ is a scratch folder. */
  bool checks_share_ = true;
  bool persist_whiteouts_ = false; /**< True when whiteouts_ live in write_root_. */
  std::unique_ptr<Node> root_;
  std::vector<std::unique_ptr<Node>> detached_;
  std::mutex lock_mutex_; /**< Guards lock_owner_, lock_depth_, operations_ and locks_released_. */
  std::condition_variable lock_changed_;
  std::thread::id lock_owner_;
  u32 lock_depth_ = 0; /**< LockExclusive calls of lock_owner_ not yet released. */
  u32 operations_ = 0; /**< File operations in flight. */
  bool locks_released_ = false;
};

}  // namespace rex::filesystem
