/**
 * @file        filesystem/memory_layer.h
 * @brief       A mount source that holds its files in host memory
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "filesystem/layer.h"

namespace rex::filesystem {

class MemoryFile;
struct MemoryBudget;

/** Bytes a memory mount holds when the mount entry gives no size. */
inline constexpr u64 kMemoryCapacity = 0x80000000;

/** Allocation unit of a memory volume with no FATX header in its raw bytes. */
inline constexpr u32 kMemoryClusterSize = 0x4000;

struct MemoryLayerOptions {
  u64 capacity = kMemoryCapacity;        /**< Volume size in bytes, files and raw bytes. */
  u32 cluster_size = kMemoryClusterSize; /**< Allocation unit in bytes, a multiple of 0x200. */
  bool raw_root = false; /**< True to open the root as the raw bytes of a disk partition. */
};

/**
 * Holds a file tree in host memory. Names match ignoring case and keep the letter case they were
 * created with. A file with open streams keeps its bytes after Remove until the last stream closes.
 */
class MemoryLayer final : public Layer {
 public:
  explicit MemoryLayer(const MemoryLayerOptions& options);
  ~MemoryLayer() override;

  /**
   * Adds a file of zero bytes directly under the root. Call it before the mount is built.
   *
   * @param name The file name.
   * @param length The file size in bytes. No memory is committed for it.
   */
  void AddFile(std::string_view name, u64 length);

  [[nodiscard]] bool IsWritable() const override { return true; }

  [[nodiscard]] bool HasRawRoot() const override { return options_.raw_root; }

  /**
   * Returns the volume, named FATX. With raw_root and the bytes XTAF at raw offset 0, the unit is
   * the big endian sector count at raw offset 8 times 0x200.
   */
  [[nodiscard]] VolumeInfo GetVolume() const override;
  [[nodiscard]] Result<LayerEntry> GetEntry(std::string_view path) override;
  [[nodiscard]] Result<std::vector<LayerEntry>> List(std::string_view path) override;
  [[nodiscard]] Result<std::unique_ptr<NodeStream>> Open(std::string_view path,
                                                         Access access) override;
  [[nodiscard]] Result<LayerEntry> Create(std::string_view path,
                                          FileAttributes attributes) override;
  [[nodiscard]] Result<void> Remove(std::string_view path) override;
  [[nodiscard]] Result<void> Move(std::string_view from, std::string_view to,
                                  bool replace_existing) override;
  [[nodiscard]] Result<void> Truncate(std::string_view path) override;

 private:
  struct Entry {
    std::string name;                 /**< Last component, in the letter case of its creation. */
    std::shared_ptr<MemoryFile> file; /**< Null for a folder. */
  };

  [[nodiscard]] static std::string Key(std::string_view path);
  [[nodiscard]] LayerEntry MakeEntry(const Entry& entry) const;

  MemoryLayerOptions options_;
  std::shared_ptr<MemoryBudget> budget_;
  std::shared_ptr<MemoryFile> raw_;      /**< The raw partition bytes, null without raw_root. */
  mutable std::mutex mutex_;             /**< Guards entries_. */
  std::map<std::string, Entry> entries_; /**< Keyed by the lowercase path, no leading separator. */
};

}  // namespace rex::filesystem
