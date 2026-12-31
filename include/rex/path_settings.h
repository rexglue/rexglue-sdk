/**
 * @file        path_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>

#include <rex/platform.h>
#include <rex/setting.h>

namespace rex {

/** The app.* paths that modules read, built on app.root and app.name. */
class REX_EXPORT_TYPE_INFO PathSettings final : public SettingOwner {
 public:
  REX_API PathSettings();

  REX_SETTING(std::filesystem::path, config_file, "{app.root}/{app.name}.toml", "Config file",
              kInitOnly, kNoSave);
  REX_SETTING(std::filesystem::path, user_root, "{app.root}/user",
              "Saves, content packages and profile data", kInitOnly);
  REX_SETTING(
      std::filesystem::path, cache_root, "{app.user_root}/cache",
      "Shader and pipeline caches and the game_writes folder. When empty, the SDK keeps neither",
      kInitOnly);
};

/** Returns the path settings. The first call registers them. */
REX_API PathSettings& GetPathSettings();

#define REX_PATHS() ::rex::GetPathSettings()

}  // namespace rex
