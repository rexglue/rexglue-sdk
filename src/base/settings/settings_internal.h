/**
 * @file        base/settings/settings_internal.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/console_command.h>
#include <rex/platform/lock_order.h>
#include <rex/utility.h>

namespace rex {

inline constexpr size_t kSettingLayerCount = 7;

void RegisterAliases(SettingsRegistry& settings);

/** An old name whose environment variable applies too, or whose value is converted. */
struct RenamedSetting {
  std::string_view old_name;
  std::string_view new_name;
  /**
   * Returns the value for the new name, empty for a value that the old name refuses. Null when both
   * names take the same values.
   */
  std::optional<std::string> (*convert)(std::string_view text) = nullptr;
};

std::span<const RenamedSetting> GetRenamedSettings();

/**
 * Refuses a write from inside a log sink. A debug build reports it as a lock order violation.
 *
 * @param name The setting the write is for.
 * @return Ok, or an error naming it.
 */
[[nodiscard]] Result<void> CheckSettingWrite(std::string_view name);

extern std::atomic<bool> g_startup_frozen;
extern std::atomic<bool> g_launch_frozen;

struct SettingOwner::State {
  std::string scope;
  std::vector<SettingBase*> settings;
  std::vector<ConsoleCommand*> commands;
  bool registered = false;
  /** Unregistered, and the registry lists its settings until it registers again. */
  bool unregistered = false;
};

struct SettingBase::State {
  SettingOwner* owner = nullptr;
  std::string name;
  std::string help;
  SettingType type = SettingType::kBool;
  SettingConstraints constraints;
  std::atomic<SettingLayer> layer{SettingLayer::kDefault};
  std::atomic<bool> restart_pending{false};
  std::atomic<u64> generation{1};
  using WatchList = std::vector<std::shared_ptr<detail::SettingWatch>>;
  /**
   * Unranked. It takes no other lock and calls no other code, and it is never held while a value
   * lock is taken. The value lock of the setting takes it when OnChange links a watch.
   */
  std::mutex watches_mutex;
  /**
   * The watches in registration order, or null when there are none. Copied on write, so a write
   * reads the list by taking the pointer and never copies it while it is unchanged.
   */
  std::shared_ptr<const WatchList> watches;
};

struct ConsoleCommand::State {
  SettingOwner* owner = nullptr;
  std::string name;
  std::string help;
  MoveOnlyFunction<Result<void>(std::string_view)> run;
};

struct SettingsRegistry::State {
  /** Adds a notice under the map lock, which the caller does not hold. */
  void AddNotice(std::string text);

  /**
   * Removes the entry of a setting from the map, never the entry of another setting with the same
   * name. The caller holds the map lock.
   *
   * @return True when the map held the setting.
   */
  bool EraseSetting(const SettingBase& setting);

  /**
   * Reports whether the map or the unregistered list holds a setting. The caller holds the lock.
   */
  bool Lists(const SettingBase* setting) const;

  mutable platform::RankedMutex mutex{platform::lock_rank::kSettingsRegistry};
  std::map<std::string, SettingBase*, std::less<>> settings;
  std::map<std::string, ConsoleCommand*, std::less<>> commands;
  std::map<std::string, std::string, std::less<>> aliases;
  std::map<std::string, std::array<std::optional<std::string>, kSettingLayerCount>, std::less<>>
      waiting;
  /**
   * The settings of unregistered owners, in the order they were unregistered, so the session end
   * returns them to their defaults too. A setting leaves when its owner registers again or when it
   * is destroyed.
   */
  std::vector<SettingBase*> unregistered;
  std::vector<std::string> notices;
  std::set<std::string, std::less<>> awaiting;
  bool env_active = false;
};

}  // namespace rex
