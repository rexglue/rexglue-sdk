/**
 * @file        kernel/title_paths.h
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

#include <rex/platform.h>
#include <rex/setting.h>

namespace rex::kernel {

class REX_EXPORT_TYPE_INFO TitlePaths final : public SettingOwner {
 public:
  REX_SETTING(std::filesystem::path, game_root, "",
              "Game folder, package or disc image, mounted as game:. A folder is read only unless "
              "game_writable is set",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, game_vfs_overlay, "",
              "Host folder, package or disc image laid over game: as a VFS overlay. Its files win "
              "over the game source, empty for none",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, game_vfs_write_overlay, "",
              "Host folder that keeps the writes to a package or disc image game:. When empty, the "
              "writes go to a scratch folder that is emptied at exit",
              kLockedInGame);
  REX_SETTING(bool, game_writable, false,
              "Let a folder game: take writes in place instead of being read only", kLockedInGame);
  REX_SETTING(std::filesystem::path, update_root, "",
              "Folder, package or disc image mounted as update:, empty for none", kLockedInGame);
  REX_SETTING(std::filesystem::path, metadata_root, "",
              "Achievement icons and other title metadata. When empty, the runtime searches near "
              "title.game_root",
              kLockedInGame);
  REX_SETTING(
      std::string, entry, "default.xex",
      "Executable under game: that TitleRuntime::Load loads. When empty, Load loads no executable",
      kLockedInGame);
  REX_SETTING(std::string, imports, "",
              "Files under game: the executable may import from, separated by |", kLockedInGame);

  REX_KERNEL_API TitlePaths();
};

}  // namespace rex::kernel
