/**
 * @file        filesystem/node.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/vfs/entry.h and file.h (Ben Vanik, 2020).
 */

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::filesystem {

class Layer;
class Node;
class Provider;
class WildcardMatcher;

/** The delete bit of an NT access mask. */
inline constexpr Access kDeleteAccess{0x00010000};

/**
 * Reports whether access allows reading.
 *
 * @return True when a generic read or read data bit is set.
 */
[[nodiscard]] bool CanRead(Access access);

/**
 * Reports whether access allows writing.
 *
 * @return True when a generic write, write data or append data bit is set.
 */
[[nodiscard]] bool CanWrite(Access access);

/**
 * Reports whether access allows a size change.
 *
 * @return True when a generic write or write data bit is set.
 */
[[nodiscard]] bool CanSetLength(Access access);

/**
 * Reports whether a name is one path component that a tree can hold.
 *
 * @return False for an empty name, a dot, a dot dot or a name with a separator or a colon.
 */
[[nodiscard]] bool IsSafeName(std::string_view name);

/**
 * Builds the error of a request on a node that is marked for deletion.
 *
 * @param path The path of the marked node.
 * @return A runtime error that carries the delete pending status.
 */
[[nodiscard]] rex::Error BuildDeletePendingError(std::string_view path);

/** Byte access of an open node, served by its layer. */
class NodeStream {
 public:
  virtual ~NodeStream() = default;

  /**
   * @param buffer Destination.
   * @return The bytes copied, or the error.
   */
  [[nodiscard]] virtual Result<size_t> Read(std::span<u8> buffer, u64 offset) = 0;

  /**
   * @param buffer Source bytes.
   * @return The bytes written, or kAccessDenied when the layer has no writes.
   */
  [[nodiscard]] virtual Result<size_t> Write(std::span<const u8> buffer, u64 offset);

  /**
   * @return kUnsupported when the layer has no size change.
   */
  [[nodiscard]] virtual Result<void> SetLength(u64 length);

  /**
   * Writes buffered data of the node to its device.
   *
   * @return Ok when the layer has nothing to write, or the error.
   */
  [[nodiscard]] virtual Result<void> Flush();

  /** Returns the whole node as read only bytes, or kUnsupported. */
  [[nodiscard]] virtual Result<std::span<const u8>> GetBytes();

  /** Returns the size the layer reports when the stream is opened, or empty when the node has it.
   */
  [[nodiscard]] virtual std::optional<u64> GetSize() const { return std::nullopt; }

  /** Sets the node whose size follows the writes of this stream. Null for none. */
  void SetNode(Node* node) { node_ = node; }

 protected:
  Node* node_ = nullptr;
};

/** A layer that holds the path of a node. */
struct Backing {
  u32 layer = 0;    /**< Index into the layers of the provider. */
  std::string path; /**< The path in that layer, in the letter case of the layer. */
};

/**
 * A file or directory of a mount. Every open handle on the path shares the node. Tree changes take
 * the provider mutex.
 */
class Node final : public NonCopyable {
  friend class Provider;

 public:
  /**
   * @param provider The provider that owns the node.
   * @param parent The parent, or null for the root.
   * @param path The path relative to the mount.
   * @param info The name, attributes, sizes and times.
   * @param backings The layers that hold the path, top first.
   */
  Node(Provider& provider, Node* parent, std::string path, const FileInfo& info,
       std::vector<Backing> backings);

  ~Node();

  [[nodiscard]] Provider& GetProvider() const { return *provider_; }

  /** Returns the parent directory, null for the root. */
  [[nodiscard]] Node* GetParent() const { return parent_; }

  /** Returns the last path component, empty for the root. */
  [[nodiscard]] const std::string& GetName() const { return info_.name; }

  /** Returns the path relative to the mount. */
  [[nodiscard]] const std::string& GetPath() const { return info_.path; }

  /** Returns the guest path including the mount path. */
  [[nodiscard]] const std::string& GetAbsolutePath() const { return info_.absolute_path; }

  [[nodiscard]] bool IsDirectory() const {
    return HasFlags(info_.attributes, FileAttributes::kDirectory);
  }

  /** Reports whether the mount of the node refuses writes. */
  [[nodiscard]] bool IsReadOnly() const;

  /**
   * Sets or withdraws a delete on close request.
   *
   * @return Ok when withdrawn. A request returns kDirectoryNotEmpty for a directory with a child,
   *         or kAccessDenied for a mount root or a read only mount.
   */
  [[nodiscard]] Result<void> SetDeleteOnClose(bool delete_on_close);

  /** True when a delete on close request is set. */
  [[nodiscard]] bool IsDeletePending() const;

  /** Returns the count of open files and walks on the node and its descendants. */
  [[nodiscard]] u32 GetOpenCount() const { return open_count_; }

  /** Counts one open file or walk on the node and its ancestors. */
  void AddOpen();

  /**
   * Removes one open file or walk from the count. At the last close the node is deleted when delete
   * on close is set, and a detached node is freed. A deletion that fails withdraws the request. The
   * node may be gone when this returns.
   */
  void ReleaseOpen();

  /**
   * Checks a new open against the open files of the node. An access that does not read, execute,
   * write or delete is not checked, and neither is the game mount, a read only mount or the raw
   * root of a disk partition.
   *
   * @param access The access bits of the new open.
   * @param share The accesses the new open lets the other handles have.
   * @return Ok, or kSharingViolation when an open file does not share what the new open does, or
   *         the new open does not share what an open file does.
   */
  [[nodiscard]] Result<void> CheckShare(Access access, ShareAccess share) const;

  /** Counts the access and the share access of one open file. */
  void AddShare(Access access, ShareAccess share);

  /** Removes what AddShare counted, with the same arguments. */
  void RemoveShare(Access access, ShareAccess share);

  [[nodiscard]] FileInfo GetInfo() const;

  /** Returns the layers that hold the node, top first. */
  [[nodiscard]] const std::vector<Backing>& GetBackings() const { return backings_; }

  /** Returns the count of changes to the top backing. */
  [[nodiscard]] u32 GetGeneration() const { return generation_; }

  /** Returns the children in insertion order. */
  [[nodiscard]] const std::vector<std::unique_ptr<Node>>& GetChildren() const { return children_; }

  /** Returns the child with a name, case insensitive, or null. */
  [[nodiscard]] Node* GetChild(std::string_view name);

  /**
   * Walks a relative path one component at a time.
   *
   * @param path Components split by a backslash, empty for this node.
   * @return The node, or null when a component is missing.
   */
  [[nodiscard]] Node* ResolvePath(std::string_view path);

  /**
   * Returns the next matching child added after the one with a sequence number, or null when none
   * is left.
   *
   * @param sequence The number to start after, 0 for the first child. Receives the number of the
   *                 last child passed.
   * @param position Receives the index after the last child passed.
   */
  [[nodiscard]] Node* IterateChildren(const WildcardMatcher& matcher, u64* sequence, u64* position);

  /** Adds a child the provider built. No layer change is made. */
  Node* AddChild(std::unique_ptr<Node> child);

  /**
   * Removes a child from the tree without a layer change, for a child whose backing is gone. A
   * child with open files moves to the detached list of the provider until its last close.
   */
  void RemoveChild(Node& child);

  /**
   * Creates a child in the write layer.
   *
   * @param attributes kDirectory for a directory, kNormal for a file.
   * @return The child, kAccessDenied on a read only mount or when the layer refuses, kExists, or
   * the delete pending error when this directory is marked for deletion.
   */
  [[nodiscard]] Result<Node*> CreateChild(std::string_view name, FileAttributes attributes);

  /**
   * Deletes a child from the write layer.
   *
   * @return kAccessDenied on a read only mount, when the child or a descendant is open, or when the
   *         layer refuses. kDirectoryNotEmpty for a directory with a child.
   */
  [[nodiscard]] Result<void> DeleteChild(Node& child);

  /**
   * Deletes this node from its parent.
   *
   * @return kAccessDenied for the root or when the parent refuses.
   */
  [[nodiscard]] Result<void> Delete();

  /**
   * Moves the node under another directory of the same mount, with its descendants and open count.
   *
   * @param new_parent A directory of the same provider.
   * @param name The new last path component.
   * @param replace_existing True to replace a closed file with that name.
   * @return kAccessDenied on a read only mount, for the root, for a folder with an open file below
   *         it, or for an open or directory target, kInvalidPath when new_parent is the node or
   *         below it, kExists, the delete pending error when new_parent is marked for deletion, or
   *         the layer error.
   */
  [[nodiscard]] Result<void> MoveTo(Node& new_parent, std::string_view name, bool replace_existing);

  /**
   * Cuts the file to zero bytes.
   *
   * @return kAccessDenied for a folder or on a read only mount, kUnsupported when the layer cannot
   *         truncate.
   */
  [[nodiscard]] Result<void> Truncate();

  /** Reads the size again from the top backing when its layer can change. */
  void Refresh();

  /**
   * Reports whether the layers lost a cached child. A backing that is gone leaves the child. A game
   * file whose overlay copy is gone on the host is served from the layer below.
   *
   * @return True when no backing of child is left.
   */
  [[nodiscard]] bool HasChildVanished(Node& child);

  /**
   * Opens the top backing. Write access is cleared when its layer is not writable. When writes go
   * to a layer that is not the base, the stream follows the node to the write layer once a write
   * copies the file there.
   *
   * @return The stream, or the layer error.
   */
  [[nodiscard]] Result<std::unique_ptr<NodeStream>> Open(Access access);

  /**
   * Opens the top backing without the wrapper that follows a copy into the write layer. Write
   * access is cleared when its layer is not writable.
   *
   * @param generation Receives the generation of the backing that was opened, may be null.
   * @return The stream, or the layer error.
   */
  [[nodiscard]] Result<std::unique_ptr<NodeStream>> OpenBacking(Access access, u32* generation);

  /**
   * Replaces the attribute bits. The layers keep no attributes.
   *
   * @return kAccessDenied on a read only mount.
   */
  [[nodiscard]] Result<void> SetAttributes(FileAttributes attributes);

  /**
   * Changes the times. An empty field keeps its time. The layers keep no times.
   *
   * @return kAccessDenied on a read only mount.
   */
  [[nodiscard]] Result<void> SetTimes(const FileTimes& times);

  /**
   * Sets the size and allocation size after a length change.
   *
   * @param size The new size in bytes.
   */
  void SetSize(u64 size);

  /**
   * Raises the size and allocation size after a write. A size at or below the size changes nothing.
   *
   * @param size The end of the write in bytes.
   */
  void GrowSize(u64 size);

 private:
  /** The open files that read, write or delete. Each array is in the order of the share bits. */
  struct ShareCounts {
    u32 open = 0;
    std::array<u32, 3> used{};   /**< Files that read, that write and that delete. */
    std::array<u32, 3> shared{}; /**< Files that share reads, writes and deletes. */
  };

  /** Adds step to each count of share_counts_ that an open with these arguments is part of. */
  void CountShare(Access access, ShareAccess share, u32 step);

  /** Returns the backing in a layer, or null. */
  [[nodiscard]] const Backing* FindBacking(u32 layer) const;

  /** Reports whether a child is left after the ones that the layers lost. */
  [[nodiscard]] bool HasChildren();

  /**
   * Returns the backing in the write layer. A folder without one is created there with its missing
   * parents.
   */
  [[nodiscard]] Result<Backing> EnsureWriteBacking();

  /** Puts a child behind the other children and gives it the next sequence number. */
  Node* AppendChild(std::unique_ptr<Node> child);

  FileInfo info_;                               /**< Name, paths, attributes, sizes and times. */
  std::vector<std::unique_ptr<Node>> children_; /**< Children in insertion order. */
  std::vector<Backing> backings_;  /**< Top first. Never empty for a node in the tree. */
  std::atomic<u32> generation_{0}; /**< Raised when the top backing changes. */
  Provider* provider_;
  Node* parent_;
  u32 open_count_ = 0;
  ShareCounts share_counts_;
  bool delete_on_close_ = false;
  u64 sequence_ = 0;      /**< Number of the node among the additions to its parent. */
  u64 last_sequence_ = 0; /**< Number of the child added last. */
};

}  // namespace rex::filesystem
