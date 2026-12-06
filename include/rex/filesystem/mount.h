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
#include <string>
#include <vector>

#include <rex/bit.h>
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
};

enum class MountFlags : u8 {
  kNone = 0,     /**< Read only. */
  kWritable = 1, /**< Writes, creation and deletion are allowed. */
};

/**
 * One source of files laid over a mount as a VFS overlay. A folder path is a host folder. A file
 * path is read by its first bytes and is an STFS or SVOD package or a GDFX disc image.
 */
struct MountSource {
  std::filesystem::path path;
};

/** The sources ConfigureStandardMounts mounts as the game and the title update. */
struct StandardMounts {
  /** A folder, an STFS or SVOD package file or a GDFX disc image file, mounted as game:. */
  std::filesystem::path game_root;
  /** Read only sources laid over the game source as VFS overlays, first wins. */
  std::vector<MountSource> vfs_overlays;
  /** The same kinds of source as game_root, mounted as update:. Empty for none. */
  std::filesystem::path update_root;
  /** kWritable lets a folder game root accept writes. A package or a disc image is read only. */
  MountFlags game_flags = MountFlags::kNone;
};

struct MountEntry {
  std::string path; /**< Guest mount path, such as \\Device\\Cdrom0. */
  ProviderType type = ProviderType::kHostDirectory;
  std::filesystem::path source; /**< Host folder or container file, empty for kNull. */
  MountFlags flags = MountFlags::kNone;
  std::vector<std::string> null_paths; /**< Paths the null provider answers. */
  /**
   * Read only sources laid over the source as VFS overlays, first wins. A path a VFS overlay holds
   * wins over the same path below it, and a folder listing holds every side.
   */
  std::vector<MountSource> vfs_overlays;
};

}  // namespace rex::filesystem

template <>
inline constexpr bool rex::is_flags_enum<rex::filesystem::MountFlags> = true;
