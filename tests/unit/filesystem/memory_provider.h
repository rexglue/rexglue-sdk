/**
 * @file        tests/unit/filesystem/memory_provider.h
 * @brief       An IFileSystemProvider that serves a small tree from memory
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_system_provider.h>

namespace rex::filesystem::test {

/** Serves files that tests add, with names that match ignoring case. */
class MemoryProvider final : public IFileSystemProvider {
 public:
  static constexpr u64 kStamp = 0x01D0000000000000ull;

  /**
   * Adds a file and the folders above it.
   *
   * @param path The path with backslash separators.
   * @param bytes The file contents.
   */
  void AddFile(const std::string& path, std::string bytes) {
    std::lock_guard lock(mutex_);
    const auto contents = std::make_shared<const std::string>(std::move(bytes));
    for (size_t start = 0; start < path.size();) {
      size_t end = path.find('\\', start);
      const bool last = end == std::string::npos;
      if (last) {
        end = path.size();
      }
      const std::string built = path.substr(0, end);
      Entry& entry = entries_[Key(built)];
      entry.path = built;
      entry.name = path.substr(start, end - start);
      if (last) {
        entry.bytes = contents;
      } else {
        entry.directory = true;
      }
      start = end + 1;
    }
  }

  /** Replaces the bytes of a file that exists. Readers opened later see the new size. */
  void SetBytes(const std::string& path, std::string bytes) {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(Key(path));
    if (it != entries_.end()) {
      it->second.bytes = std::make_shared<const std::string>(std::move(bytes));
    }
  }

  /** Makes Open return an error. An empty value makes it succeed again. */
  void FailOpen(std::optional<rex::Error> error) {
    std::lock_guard lock(mutex_);
    open_error_ = std::move(error);
  }

  /** Makes every Read of the readers opened later return an error. */
  void FailReads(std::optional<rex::Error> error) {
    std::lock_guard lock(mutex_);
    read_error_ = std::move(error);
  }

  /** Makes the readers opened later return no bytes past a count while GetSize stays whole. */
  void StopReadsAfter(std::optional<size_t> count) {
    std::lock_guard lock(mutex_);
    stop_after_ = count;
  }

  /** Makes the readers opened later report one byte more than the buffer holds. */
  void OverreadBuffers(bool overread) {
    std::lock_guard lock(mutex_);
    overread_ = overread;
  }

  /** Returns the paths that Open received, in order. */
  [[nodiscard]] std::vector<std::string> GetOpenedPaths() {
    std::lock_guard lock(mutex_);
    return opened_paths_;
  }

  [[nodiscard]] Result<FileInfo> GetFileInfo(std::string_view path) override {
    std::lock_guard lock(mutex_);
    ++stats;
    if (path.empty()) {
      FileInfo root;
      root.attributes = FileAttributes::kDirectory;
      return root;
    }
    const auto it = entries_.find(Key(path));
    if (it == entries_.end()) {
      return Err<FileInfo>(
          BuildError(FileSystemError::kNotFound, "the memory provider has no such path"));
    }
    return Describe(it->second);
  }

  [[nodiscard]] Result<std::vector<FileInfo>> List(std::string_view path) override {
    std::lock_guard lock(mutex_);
    std::vector<FileInfo> result;
    const std::string prefix = path.empty() ? std::string() : Key(path) + "\\";
    if (!path.empty()) {
      const auto folder = entries_.find(Key(path));
      if (folder == entries_.end() || !folder->second.directory) {
        return Err<std::vector<FileInfo>>(
            BuildError(FileSystemError::kNotFound, "the memory provider has no such folder"));
      }
    }
    for (const auto& [key, entry] : entries_) {
      if (key.size() > prefix.size() && key.starts_with(prefix) &&
          key.find('\\', prefix.size()) == std::string::npos) {
        result.push_back(Describe(entry));
      }
    }
    for (const std::string& name : extra_names_) {
      FileInfo info;
      info.name = name;
      info.attributes = FileAttributes::kNormal;
      result.push_back(info);
    }
    return result;
  }

  /** Makes List of the root return an entry with a name, whatever the name is. */
  void AddListedName(const std::string& name) {
    std::lock_guard lock(mutex_);
    extra_names_.push_back(name);
  }

  [[nodiscard]] Result<std::unique_ptr<IFileReader>> Open(std::string_view path) override {
    std::lock_guard lock(mutex_);
    opened_paths_.emplace_back(path);
    if (open_error_) {
      return Err<std::unique_ptr<IFileReader>>(*open_error_);
    }
    const auto it = entries_.find(Key(path));
    if (it == entries_.end() || it->second.directory) {
      return Err<std::unique_ptr<IFileReader>>(
          BuildError(FileSystemError::kNotFound, "the memory provider has no such file"));
    }
    ++opens;
    return std::unique_ptr<IFileReader>(
        std::make_unique<Reader>(it->second.bytes, read_error_, stop_after_, overread_));
  }

  std::atomic<int> opens{0};
  std::atomic<int> stats{0};

 private:
  struct Entry {
    std::string name;
    std::string path;
    bool directory = false;
    std::shared_ptr<const std::string> bytes;
  };

  class Reader final : public IFileReader {
   public:
    Reader(std::shared_ptr<const std::string> bytes, std::optional<rex::Error> error,
           std::optional<size_t> stop_after, bool overread)
        : bytes_(std::move(bytes)),
          error_(std::move(error)),
          stop_after_(stop_after),
          overread_(overread) {}

    [[nodiscard]] u64 GetSize() const override { return bytes_->size(); }

    [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
      if (error_) {
        return Err<size_t>(*error_);
      }
      if (overread_) {
        return buffer.size() + 1;
      }
      u64 limit = bytes_->size();
      if (stop_after_) {
        limit = std::min<u64>(limit, *stop_after_);
      }
      if (offset >= limit) {
        return size_t{0};
      }
      const size_t count = std::min<size_t>(buffer.size(), limit - offset);
      std::memcpy(buffer.data(), bytes_->data() + offset, count);
      return count;
    }

   private:
    std::shared_ptr<const std::string> bytes_;
    std::optional<rex::Error> error_;
    std::optional<size_t> stop_after_;
    bool overread_;
  };

  static std::string Key(std::string_view path) {
    std::string key(path);
    std::ranges::transform(key, key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return key;
  }

  static FileInfo Describe(const Entry& entry) {
    FileInfo info;
    info.name = entry.name;
    info.attributes = entry.directory ? FileAttributes::kDirectory : FileAttributes::kNormal;
    info.size = entry.bytes ? entry.bytes->size() : 0;
    info.create_time = kStamp;
    info.access_time = kStamp;
    info.write_time = kStamp;
    return info;
  }

  std::mutex mutex_;
  std::map<std::string, Entry> entries_;
  std::vector<std::string> extra_names_;
  std::vector<std::string> opened_paths_;
  std::optional<rex::Error> open_error_;
  std::optional<rex::Error> read_error_;
  std::optional<size_t> stop_after_;
  bool overread_ = false;
};

}  // namespace rex::filesystem::test
