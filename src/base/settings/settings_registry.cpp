/**
 * @file        base/settings/settings_registry.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/console_command.h>
#include <rex/logging/log_category.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>

#include "base/settings/settings_internal.h"

namespace rex {

namespace {

std::string ToUpperEnv(std::string_view name) {
  std::string out = "REX_";
  for (char c : name) {
    out += (c == '.') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

Result<std::string> ConvertAliasValue(std::string_view name, std::string_view resolved,
                                      std::string_view text) {
  for (const RenamedSetting& renamed : GetRenamedSettings()) {
    if (renamed.old_name != name || renamed.new_name != resolved || !renamed.convert) {
      continue;
    }
    if (auto converted = renamed.convert(text)) {
      return *converted;
    }
    return Err<std::string>(ErrorCategory::kConfig,
                            std::format("{} does not accept '{}'", name, text));
  }
  return std::string(text);
}

}  // namespace

SettingsRegistry::SettingsRegistry() : state_(std::make_unique<State>()) {
  RegisterAliases(*this);
}

SettingsRegistry::~SettingsRegistry() = default;

SettingsRegistry& GetSettingsRegistry() {
  static SettingsRegistry* settings = new SettingsRegistry();
  return *settings;
}

Result<void> SettingsRegistry::Register(SettingOwner& owner) {
  using Layers = std::array<std::optional<std::string>, kSettingLayerCount>;
  std::vector<std::pair<SettingBase*, Layers>> replays;
  bool env_active = false;
  {
    std::lock_guard lock(state_->mutex);
    for (SettingBase* setting : owner.state_->settings) {
      if (auto alias = state_->aliases.find(setting->GetName()); alias != state_->aliases.end()) {
        return Err(
            ErrorCategory::kConfig,
            alias->second.empty()
                ? std::format("{} cannot be registered, it is a removed name", setting->GetName())
                : std::format("{} cannot be registered, it is an alias of {}", setting->GetName(),
                              alias->second));
      }
      if (auto it = state_->settings.find(setting->GetName()); it != state_->settings.end()) {
        return Err(ErrorCategory::kConfig,
                   std::format("{} is registered by '{}' and '{}'", setting->GetName(),
                               it->second->GetOwner().GetScope(), owner.GetScope()));
      }
    }
    for (ConsoleCommand* command : owner.state_->commands) {
      if (state_->commands.contains(command->GetName())) {
        return Err(ErrorCategory::kConfig,
                   std::format("{} is registered twice", command->GetName()));
      }
    }
    for (SettingBase* setting : owner.state_->settings) {
      state_->settings.emplace(setting->GetName(), setting);
      std::erase(state_->unregistered, setting);
    }
    for (ConsoleCommand* command : owner.state_->commands) {
      state_->commands.emplace(command->GetName(), command);
    }
    owner.state_->registered = true;
    owner.state_->unregistered = false;
    for (SettingBase* setting : owner.state_->settings) {
      Layers layers;
      if (auto waiting = state_->waiting.find(setting->GetName());
          waiting != state_->waiting.end()) {
        layers = std::move(waiting->second);
        state_->waiting.erase(waiting);
        state_->awaiting.erase(setting->GetName());
      }
      replays.emplace_back(setting, std::move(layers));
    }
    env_active = state_->env_active;
  }
  for (auto& [setting, layers] : replays) {
    for (size_t i = 0; i < kSettingLayerCount; ++i) {
      const auto& layer = layers[i];
      if (!layer)
        continue;
      if (setting->GetLayer() > static_cast<SettingLayer>(i))
        continue;
      if (auto r = setting->SetText(static_cast<SettingLayer>(i), *layer); !r) {
        state_->AddNotice(r.error().GetDescription());
      }
    }
    if (!env_active)
      continue;
    if (auto env = platform::GetEnvironmentValue(ToUpperEnv(setting->GetName()))) {
      if (setting->GetLayer() <= SettingLayer::kEnvironment) {
        if (auto r = setting->SetText(SettingLayer::kEnvironment, *env); !r) {
          state_->AddNotice(r.error().GetDescription());
        }
      }
    }
  }
  return Ok();
}

void SettingsRegistry::State::AddNotice(std::string text) {
  std::lock_guard lock(mutex);
  notices.push_back(std::move(text));
}

bool SettingsRegistry::State::EraseSetting(const SettingBase& setting) {
  const auto it = settings.find(setting.GetName());
  if (it == settings.end() || it->second != &setting) {
    return false;
  }
  settings.erase(it);
  return true;
}

bool SettingsRegistry::State::Lists(const SettingBase* setting) const {
  return std::ranges::find(unregistered, setting) != unregistered.end() ||
         std::ranges::any_of(settings,
                             [setting](const auto& entry) { return entry.second == setting; });
}

void SettingsRegistry::Detach(SettingBase& setting) {
  std::lock_guard lock(state_->mutex);
  state_->EraseSetting(setting);
  std::erase(state_->unregistered, &setting);
}

void SettingsRegistry::Detach(ConsoleCommand& command) {
  std::lock_guard lock(state_->mutex);
  state_->commands.erase(command.GetName());
}

void SettingsRegistry::ApplyEnvironment() {
  {
    std::lock_guard lock(state_->mutex);
    state_->env_active = true;
  }
  // Before the new names, which win over the old ones.
  for (const RenamedSetting& renamed : GetRenamedSettings()) {
    if (!renamed.old_name.contains('.')) {
      continue;
    }
    if (auto env = platform::GetEnvironmentValue(ToUpperEnv(renamed.old_name))) {
      if (auto r = SetText(SettingLayer::kEnvironment, renamed.old_name, *env); !r) {
        state_->AddNotice(r.error().GetDescription());
      }
    }
  }
  for (SettingBase* setting : Enumerate()) {
    if (auto env = platform::GetEnvironmentValue(ToUpperEnv(setting->GetName()))) {
      if (setting->GetLayer() > SettingLayer::kEnvironment)
        continue;
      if (auto r = setting->SetText(SettingLayer::kEnvironment, *env); !r) {
        state_->AddNotice(r.error().GetDescription());
      }
    }
  }
}

void SettingsRegistry::WaitForCommits() const {
  for (const SettingBase* setting : Enumerate()) {
    setting->WaitForCommit();
  }
}

void SettingsRegistry::Unregister(SettingOwner& owner) {
  std::lock_guard lock(state_->mutex);
  for (SettingBase* setting : owner.state_->settings) {
    if (const SettingEntry entry = setting->GetEntry();
        entry.layer != SettingLayer::kDefault && entry.layer != SettingLayer::kLock) {
      state_->waiting[setting->GetName()][static_cast<size_t>(entry.layer)] = entry.text;
    }
    if (state_->EraseSetting(*setting)) {
      state_->unregistered.push_back(setting);
    }
  }
  for (ConsoleCommand* command : owner.state_->commands) {
    state_->commands.erase(command->GetName());
  }
  if (owner.state_->registered) {
    owner.state_->unregistered = true;
  }
  owner.state_->registered = false;
}

Result<SettingBase*> SettingsRegistry::Find(std::string_view name) const {
  std::lock_guard lock(state_->mutex);
  if (auto it = state_->settings.find(name); it != state_->settings.end()) {
    return it->second;
  }
  if (auto alias = state_->aliases.find(name); alias != state_->aliases.end()) {
    if (alias->second.empty()) {
      return Err<SettingBase*>(ErrorCategory::kNotFound, std::format("{} was removed", name));
    }
    state_->notices.push_back(std::format("{} is now {}", name, alias->second));
    if (auto it = state_->settings.find(alias->second); it != state_->settings.end()) {
      return it->second;
    }
    return Err<SettingBase*>(ErrorCategory::kNotFound,
                             std::format("no setting named {}", alias->second));
  }
  return Err<SettingBase*>(ErrorCategory::kNotFound, std::format("no setting named {}", name));
}

std::vector<SettingBase*> SettingsRegistry::Enumerate(std::string_view scope) const {
  std::lock_guard lock(state_->mutex);
  std::vector<SettingBase*> out;
  const std::string prefix = scope.empty() ? std::string() : std::string(scope) + ".";
  for (auto& [name, setting] : state_->settings) {
    if (prefix.empty() || name.starts_with(prefix))
      out.push_back(setting);
  }
  return out;
}

std::vector<ConsoleCommand*> SettingsRegistry::EnumerateCommands(std::string_view scope) const {
  std::lock_guard lock(state_->mutex);
  std::vector<ConsoleCommand*> out;
  const std::string prefix = scope.empty() ? std::string() : std::string(scope) + ".";
  for (auto& [name, command] : state_->commands) {
    if (prefix.empty() || name.starts_with(prefix))
      out.push_back(command);
  }
  return out;
}

bool SettingsRegistry::ApplyOldLogFile(SettingLayer layer, std::string_view name,
                                       std::string_view text, Result<void>& result) {
  bool flag = false;
  if (name != "log.file" || detail::ParseSetting(text, flag)) {
    return false;
  }
  result = Ok();
  if (text.empty()) {
    return true;
  }
  state_->AddNotice(
      std::format("log.file {} is now log.file, app.log_root and log.file_name", text));
  const std::filesystem::path path = string::to_path(text);
  result = SetText(layer, "log.file", "true");
  if (result && path.has_parent_path()) {
    result = SetText(layer, "app.log_root", string::PathToUTF8(path.parent_path()));
  }
  if (result) {
    result = SetText(layer, "log.file_name", string::PathToUTF8(path.filename()));
  }
  return true;
}

Result<void> SettingsRegistry::SetText(SettingLayer layer, std::string_view name,
                                       std::string_view text) {
  if (Result<void> converted = Ok(); ApplyOldLogFile(layer, name, text, converted)) {
    return converted;
  }
  SettingBase* setting = nullptr;
  std::string value;
  {
    std::lock_guard lock(state_->mutex);
    std::string resolved(name);
    if (auto alias = state_->aliases.find(name);
        alias != state_->aliases.end() && !state_->settings.contains(name)) {
      if (alias->second.empty()) {
        state_->notices.push_back(std::format("{} was removed and is ignored", name));
        return Ok();
      }
      resolved = alias->second;
      state_->notices.push_back(std::format("{} is now {}", name, resolved));
    }
    auto converted = ConvertAliasValue(name, resolved, text);
    if (!converted) {
      return std::unexpected(converted.error());
    }
    value = std::move(*converted);
    auto it = state_->settings.find(resolved);
    if (it == state_->settings.end()) {
      state_->waiting[resolved][static_cast<size_t>(layer)] = value;
      state_->awaiting.insert(resolved);
      return Ok();
    }
    setting = it->second;
  }
  if (layer < setting->GetLayer()) {
    return Ok();
  }
  return setting->SetText(layer, value);
}

Result<void> SettingsRegistry::SetText(std::string_view name, std::string_view text) {
  if (Result<void> converted = Ok();
      ApplyOldLogFile(SettingLayer::kRuntime, name, text, converted)) {
    return converted;
  }
  std::string resolved(name);
  {
    std::lock_guard lock(state_->mutex);
    if (auto alias = state_->aliases.find(name);
        alias != state_->aliases.end() && !state_->settings.contains(name)) {
      if (alias->second.empty()) {
        state_->notices.push_back(std::format("{} was removed and is ignored", name));
        return Ok();
      }
      resolved = alias->second;
      state_->notices.push_back(std::format("{} is now {}", name, resolved));
    }
  }
  auto converted = ConvertAliasValue(name, resolved, text);
  if (!converted) {
    return std::unexpected(converted.error());
  }
  auto found = Find(resolved);
  if (!found) {
    return std::unexpected(found.error());
  }
  return (*found)->SetText(SettingLayer::kRuntime, *converted);
}

void SettingsRegistry::AddAlias(std::string_view old_name, std::string_view new_name) {
  std::lock_guard lock(state_->mutex);
  if (state_->settings.contains(old_name)) {
    state_->notices.push_back(
        std::format("{} is a registered setting, so it is not an alias of {}", old_name, new_name));
    return;
  }
  state_->aliases[std::string(old_name)] = std::string(new_name);
}

bool SettingsRegistry::IsAlias(std::string_view name) const {
  std::lock_guard lock(state_->mutex);
  return state_->aliases.contains(name);
}

void SettingsRegistry::EndSession() {
  std::vector<SettingBase*> ending = Enumerate();
  {
    std::lock_guard lock(state_->mutex);
    ending.insert(ending.end(), state_->unregistered.begin(), state_->unregistered.end());
  }
  for (SettingBase* setting : ending) {
    {
      // A change call of an earlier reset can destroy a later setting.
      std::lock_guard lock(state_->mutex);
      if (!state_->Lists(setting)) {
        continue;
      }
    }
    if (auto reset = setting->Commit(SettingLayer::kDefault, setting->RenderDefault(),
                                     SettingBase::CommitKind::kEnd);
        !reset) {
      REXSYS_ERROR("{}", reset.error().GetDescription());
    }
  }
  std::lock_guard lock(state_->mutex);
  state_->waiting.clear();
  state_->awaiting.clear();
  state_->notices.clear();
  state_->env_active = false;
  g_startup_frozen = false;
  g_launch_frozen = false;
}

std::vector<std::string> SettingsRegistry::TakeNotices() {
  std::lock_guard lock(state_->mutex);
  return std::exchange(state_->notices, {});
}

std::vector<UnknownSetting> SettingsRegistry::TakeUnknown() {
  std::lock_guard lock(state_->mutex);
  std::vector<UnknownSetting> out;
  for (const std::string& name : std::exchange(state_->awaiting, {})) {
    const auto waiting = state_->waiting.find(name);
    if (waiting == state_->waiting.end()) {
      continue;
    }
    for (size_t i = kSettingLayerCount; i > 0; --i) {
      if (waiting->second[i - 1]) {
        out.push_back({name, static_cast<SettingLayer>(i - 1)});
        break;
      }
    }
  }
  return out;
}

Result<void> SettingsRegistry::Reset(std::string_view name) {
  auto found = Find(name);
  if (!found) {
    return std::unexpected(found.error());
  }
  return (*found)->Reset();
}

Result<void> SettingsRegistry::RunCommand(std::string_view name, std::string_view args) {
  ConsoleCommand* command = nullptr;
  {
    std::lock_guard lock(state_->mutex);
    if (auto it = state_->commands.find(name); it != state_->commands.end())
      command = it->second;
  }
  if (!command) {
    return Err(ErrorCategory::kNotFound, std::format("no command named {}", name));
  }
  return command->Run(args);
}

std::vector<std::string> SettingsRegistry::GetSettingsPendingRestart() const {
  std::lock_guard lock(state_->mutex);
  std::vector<std::string> out;
  for (auto& [name, setting] : state_->settings) {
    if (setting->IsRestartPending())
      out.push_back(name);
  }
  return out;
}

}  // namespace rex
