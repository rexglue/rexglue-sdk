/**
 * @file        settings_registry.h
 * @brief       The registry of every registered setting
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
#include <string_view>
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/setting.h>
#include <rex/utility.h>

namespace rex {

class ProcessSettingsControl;

/** A name with a value from a source and no registered setting. */
struct UnknownSetting {
  std::string name;   /**< The full name the source used, after the alias table. */
  SettingLayer layer; /**< The highest layer that holds a value for it. */
};

/** The registry of every registered owner's settings. Values for a later owner wait here. */
REX_DECLARE_INTERFACE(ISettingsRegistry, 3)
/**
 * Registers an owner and applies values waiting for its settings.
 *
 * @return Ok, or an error naming both owners when a full name is already registered.
 */
  [[nodiscard]] virtual Result<void> Register(SettingOwner& owner) = 0;

  /**
   * Removes an owner. Its current values wait here for the next owner of the same names. Its
   * settings keep their values until the session ends, which returns them to their defaults.
   */
  virtual void Unregister(SettingOwner& owner) = 0;

  /**
   * Finds a setting by full name.
   *
   * @return The setting, or kNotFound.
   */
  [[nodiscard]] virtual Result<SettingBase*> Find(std::string_view name) const = 0;

  /**
   * Lists registered settings, sorted by name.
   *
   * @param scope Only settings under this scope, every setting when empty.
   */
  virtual std::vector<SettingBase*> Enumerate(std::string_view scope = {}) const = 0;

  /**
   * Lists registered commands, sorted by name.
   *
   * @param scope Only commands under this scope, every command when empty.
   */
  virtual std::vector<ConsoleCommand*> EnumerateCommands(std::string_view scope = {}) const = 0;

  /**
   * Sets a setting from text at the runtime layer. An old name applies to its new setting.
   *
   * @return Ok, kNotFound, or the setting's refusal.
   */
  [[nodiscard]] virtual Result<void> SetText(std::string_view name, std::string_view text) = 0;

  /**
   * Sets a setting from text at a layer. A name nothing registered yet waits and applies when its
   * owner registers. A value a higher layer holds is kept, not an error.
   *
   * @param name The full name, or an old name from the alias table.
   * @return Ok, or the setting's refusal.
   */
  [[nodiscard]] virtual Result<void> SetText(SettingLayer layer, std::string_view name,
                                             std::string_view text) = 0;

  /**
   * Maps an old name to the setting that replaced it. Each use of an old name adds one notice. A
   * name that is a registered setting is not mapped, and the call adds a notice instead.
   *
   * @param new_name The new full name, empty when the old name was removed and its values are
   * ignored.
   */
  virtual void AddAlias(std::string_view old_name, std::string_view new_name) = 0;

  /**
   * Reports whether a name is an old name in the alias table, removed names included.
   *
   * @param name The name to look up.
   * @return True when SetText resolves the name through an alias.
   */
  [[nodiscard]] virtual bool IsAlias(std::string_view name) const = 0;

  /**
   * Returns a setting to its default. The result is Ok, kNotFound, or an error when it is frozen.
   */
  [[nodiscard]] virtual Result<void> Reset(std::string_view name) = 0;

  /**
   * Runs a command.
   *
   * @return What the command returned, or kNotFound.
   */
  [[nodiscard]] virtual Result<void> RunCommand(std::string_view name, std::string_view args) = 0;

  /** Lists the kRequiresRestart settings whose change waits for the next start. */
  virtual std::vector<std::string> GetSettingsPendingRestart() const = 0;

  /**
   * Merges the settings the player or the console set into a TOML file. A setting at the file or
   * runtime layer writes its entry, including a value equal to its default. A setting at the
   * default or title layer, and a setting marked kNoSave, removes its entry. A setting at the
   * environment, command line or lock layer leaves the entry as the file holds it, and so does a
   * key with no registered setting. An old name whose value has another scale is removed, and
   * its value moves to the new key when the file does not hold that key. A file that does not parse
   * is left untouched. A save waits briefly for another save to the same file, and writes the file
   * without its comments.
   *
   * @param file The config file. A missing file starts empty.
   * @return Ok, or an error when the file does not parse, a setting cannot be written or the file
   * cannot be written.
   */
  [[nodiscard]] virtual Result<void> Save(const std::filesystem::path& file) const = 0;

  /**
   * Reads a TOML file into a layer. Old names apply through the alias table. A refused value, an
   * array key and app.config_file are skipped with a notice and the rest applies.
   *
   * @param file The config file.
   * @param layer The layer the values apply at.
   * @return Ok, or an error when the file cannot be read or parsed.
   */
  [[nodiscard]] virtual Result<void> Load(const std::filesystem::path& file,
                                          SettingLayer layer = SettingLayer::kRuntime) = 0;
};

/** The process settings registry, reached through GetSettingsRegistry() and, for modules,
 * ISettingsRegistry. */
class REX_EXPORT_TYPE_INFO SettingsRegistry final : public ISettingsRegistry {
 public:
  [[nodiscard]] REX_API Result<void> Register(SettingOwner& owner) override;

  REX_API void Unregister(SettingOwner& owner) override;

  [[nodiscard]] REX_API Result<SettingBase*> Find(std::string_view name) const override;

  REX_API std::vector<SettingBase*> Enumerate(std::string_view scope = {}) const override;

  REX_API std::vector<ConsoleCommand*> EnumerateCommands(
      std::string_view scope = {}) const override;

  [[nodiscard]] REX_API Result<void> SetText(std::string_view name, std::string_view text) override;

  [[nodiscard]] REX_API Result<void> SetText(SettingLayer layer, std::string_view name,
                                             std::string_view text) override;

  REX_API void AddAlias(std::string_view old_name, std::string_view new_name) override;

  [[nodiscard]] REX_API bool IsAlias(std::string_view name) const override;

  [[nodiscard]] REX_API Result<void> Reset(std::string_view name) override;

  [[nodiscard]] REX_API Result<void> RunCommand(std::string_view name,
                                                std::string_view args) override;

  REX_API std::vector<std::string> GetSettingsPendingRestart() const override;

  [[nodiscard]] REX_API Result<void> Save(const std::filesystem::path& file) const override;

  [[nodiscard]] REX_API Result<void> Load(const std::filesystem::path& file,
                                          SettingLayer layer = SettingLayer::kRuntime) override;

 private:
  friend REX_API SettingsRegistry& GetSettingsRegistry();
  friend class ProcessSettingsControl;

  /**
   * Returns every setting to its default, those of unregistered owners that still live included,
   * unlocks it and forgets waiting values.
   */
  void EndSession();

  /**
   * Applies the REX_<SCOPE>_<NAME> environment variables at the environment layer, those of old
   * names whose value has another scale included.
   */
  void ApplyEnvironment();

  /** Returns once every commit in progress on another thread has stored. */
  void WaitForCommits() const;

  /**
   * Returns the messages the registry produced, such as an old name used, and clears them, oldest
   * first.
   */
  std::vector<std::string> TakeNotices();

  /**
   * Returns the names a source set that no owner has registered, each once, sorted, with the
   * highest layer of each.
   */
  std::vector<UnknownSetting> TakeUnknown();

  SettingsRegistry();
  ~SettingsRegistry();
  friend class SettingBase;
  friend class ConsoleCommand;
  void Detach(SettingBase& setting);
  void Detach(ConsoleCommand& command);
  bool ApplyOldLogFile(SettingLayer layer, std::string_view name, std::string_view text,
                       Result<void>& result);

  struct State;
  std::unique_ptr<State> state_;
};

REX_API SettingsRegistry& GetSettingsRegistry();

#define REX_SETTINGS() ::rex::GetSettingsRegistry()

}  // namespace rex
