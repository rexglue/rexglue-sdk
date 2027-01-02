/**
 * @file        filesystem/file_system_provider.h
 * @brief       A file tree that a project supplies as a mount source
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <rex/filesystem/file_stat.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::filesystem {

/** An open file of an IFileSystemProvider, read at offsets. */
class IFileReader : public NonCopyable {
 public:
  virtual ~IFileReader() = default;

  /**
   * Returns the length of the file. The filesystem reads it once, when the file is opened, and
   * reports it as the file size until the next open.
   *
   * @return The size in bytes.
   */
  [[nodiscard]] virtual u64 GetSize() const = 0;

  /**
   * Reads bytes at an offset.
   *
   * @param buffer Receives the bytes.
   * @param offset The first byte to read.
   * @return The count of bytes read, never more than the buffer size and less only at the end of
   *         the file, or an error built with BuildError.
   */
  [[nodiscard]] virtual Result<size_t> Read(std::span<u8> buffer, u64 offset) = 0;
};

/**
 * A read only file tree that a project serves as the game, as a VFS overlay or at any mount path.
 * The filesystem reads the whole tree through List when the mount is created, then opens files on
 * demand.
 *
 * A path is relative to the root of the tree, with backslash separators and no leading separator.
 * The root is the empty path. List and Open receive names exactly as List returned them.
 * GetFileInfo may receive a name in any letter case and matches it ignoring case.
 *
 * Every error is built with rex::filesystem::BuildError. Any other error reaches the title as an
 * I/O failure. The filesystem never writes through the provider, and its calls may arrive from any
 * thread.
 */
class IFileSystemProvider : public NonCopyable {
 public:
  virtual ~IFileSystemProvider() = default;

  /**
   * Returns the information of a file or folder.
   *
   * @param path The path relative to the root of the tree.
   * @return The name in the letter case of the tree, attributes with kDirectory for a folder, size
   *         and times, or kNotFound.
   */
  [[nodiscard]] virtual Result<FileInfo> GetFileInfo(std::string_view path) = 0;

  /**
   * Returns the children of a folder.
   *
   * @param path The folder path relative to the root of the tree.
   * @return One entry for each file or folder in it, or kNotFound. A name that is empty, is . or
   *         .., holds a separator or repeats an earlier name ignoring case is skipped with a
   *         warning.
   */
  [[nodiscard]] virtual Result<std::vector<FileInfo>> List(std::string_view path) = 0;

  /**
   * Opens a file for reads.
   *
   * @param path The file path relative to the root of the tree.
   * @return The reader, or kNotFound.
   */
  [[nodiscard]] virtual Result<std::unique_ptr<IFileReader>> Open(std::string_view path) = 0;
};

}  // namespace rex::filesystem
