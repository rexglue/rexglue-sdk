/**
 * @file        filesystem/mount.h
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
#include <string>
#include <vector>

#include <rex/bit.h>
#include <rex/filesystem/file_system_provider.h>
#include <rex/types.h>

namespace rex::filesystem {

using rex::HasFlags;
using rex::operator|;
using rex::operator&;
using rex::operator^;
using rex::operator~;
using rex::operator|=;
using rex::operator&=;
using rex::operator^=;

enum class ProviderType : u8 {
  kHostDirectory,
  kSTFS,      /**< An STFS or SVOD package file, detected from the header. */
  kDiscImage, /**< A GDFX disc image. */
  kNull,      /**< Answers a fixed list of paths with empty files. */
  kProvider,  /**< Serves the tree of an IFileSystemProvider that a project supplies. */
  kMemory,    /**< Holds its files in host memory. They are gone when the mount is removed. */
};

enum class MountFlags : u8 {
  kNone = 0,     /**< Read only. */
  kWritable = 1, /**< A host folder, null or memory source accepts writes, creation and deletion. */
  /**
   * The console serves the mount through its STFS driver, as for a content package. Mounting a
   * package sets it for STFS and clears it for SVOD and GDFX.
   */
  kSTFS = 2,
};

/**
 * One source of files laid over a mount as a VFS overlay. A folder path is a host folder. A file
 * path is read by its first bytes and is an STFS or SVOD package or a GDFX disc image. A provider,
 * when set, is the source and path is not read.
 */
struct MountSource {
  std::filesystem::path path;
  std::shared_ptr<IFileSystemProvider> provider;
};

/** The sources ConfigureStandardMounts mounts as the game and the title update. */
struct StandardMounts {
  /** A folder, an STFS or SVOD package file or a GDFX disc image file, mounted as game:. */
  std::filesystem::path game_root;
  /** A file tree that a project supplies as the game. When set, game_root is not read. */
  std::shared_ptr<IFileSystemProvider> provider;
  /** Read only sources laid over the game source as VFS overlays, first wins. */
  std::vector<MountSource> vfs_overlays;
  /**
   * A host folder that keeps the writes to a package, disc image or provider game source. Empty
   * sends them to scratch_root.
   */
  std::filesystem::path vfs_write_overlay;
  /**
   * A host folder that takes the writes to a package, disc image or provider game source when
   * vfs_write_overlay is empty. It is emptied when the mount is made and when the mount is
   * destroyed. Empty with an empty vfs_write_overlay leaves such a game source read only.
   */
  std::filesystem::path scratch_root;
  /** The same kinds of source as game_root, mounted as update:. Empty for none. */
  std::filesystem::path update_root;
  /** kWritable lets a folder game root accept writes in place. */
  MountFlags game_flags = MountFlags::kNone;
};

struct MountEntry {
  std::string path; /**< Guest mount path, such as \\Device\\Cdrom0. */
  ProviderType type = ProviderType::kHostDirectory;
  std::filesystem::path
      source; /**< Host folder or container file, empty for kNull, kProvider and kMemory. */
  MountFlags flags = MountFlags::kNone;
  std::vector<std::string> null_paths;           /**< Paths the null provider answers. */
  std::shared_ptr<IFileSystemProvider> provider; /**< The tree served by kProvider. */
  /**
   * Read only sources laid over the source as VFS overlays, first wins. A path a VFS overlay holds
   * wins over the same path below it, and a folder listing holds every side.
   */
  std::vector<MountSource> vfs_overlays;
  /**
   * A host folder that takes the writes of a package, disc image or provider source, created when
   * missing.
   * Its files win over the VFS overlays. Empty leaves such a source read only. A host folder source
   * ignores it and takes its writes in place when flags holds kWritable.
   */
  std::filesystem::path vfs_write_overlay;
};

}  // namespace rex::filesystem

template <>
inline constexpr bool rex::is_flags_enum<rex::filesystem::MountFlags> = true;
