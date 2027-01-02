#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <limits>
#include <sstream>
#include <thread>

#include <toml++/toml.hpp>

#include <rex/hash.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>

#include "base/platform/host_file_sync.h"
#include "base/settings/settings_internal.h"

namespace rex {

namespace {

constexpr std::string_view kConfigFileSetting = "app.config_file";

std::vector<std::string_view> SplitName(std::string_view name) {
  std::vector<std::string_view> parts;
  size_t start = 0;
  while (start <= name.size()) {
    const size_t dot = name.find('.', start);
    parts.push_back(name.substr(start, dot == std::string_view::npos ? dot : dot - start));
    if (dot == std::string_view::npos) {
      break;
    }
    start = dot + 1;
  }
  return parts;
}

bool IsRenamedFullName(std::string_view name) {
  return name.contains('.') &&
         std::ranges::contains(GetRenamedSettings(), name, &RenamedSetting::old_name);
}

Result<toml::table*> TableFor(toml::table& root, std::string_view name) {
  const std::vector<std::string_view> parts = SplitName(name);
  toml::table* table = &root;
  std::string joined;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    joined += joined.empty() ? std::string(parts[i]) : "." + std::string(parts[i]);
    const std::string part(parts[i]);
    toml::node* child = table->get(part);
    if (!child) {
      table->insert_or_assign(part, toml::table());
      child = table->get(part);
    }
    table = child->as_table();
    if (!table) {
      return Err<toml::table*>(ErrorCategory::kConfig,
                               std::format("cannot save {}, {} is a value", name, joined));
    }
  }
  return table;
}

void RemoveEntry(toml::table& root, std::string_view name) {
  const std::vector<std::string_view> parts = SplitName(name);
  std::vector<std::pair<toml::table*, std::string>> path;
  toml::table* table = &root;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    path.emplace_back(table, std::string(parts[i]));
    table = table->get_as<toml::table>(parts[i]);
    if (!table) {
      return;
    }
  }
  if (!table->erase(parts.back())) {
    return;
  }
  for (size_t i = path.size(); i > 0; --i) {
    toml::table* child = path[i - 1].first->get_as<toml::table>(path[i - 1].second);
    if (!child || !child->empty()) {
      break;
    }
    path[i - 1].first->erase(path[i - 1].second);
  }
}

template <typename T>
bool ParseNumber(const std::string& text, T& out) {
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
  return ec == std::errc() && end == text.data() + text.size();
}

Result<void> InsertValue(toml::table& table, const SettingBase& setting, const std::string& text) {
  const std::string key(SplitName(setting.GetName()).back());
  const auto invalid = [&] {
    return Err(ErrorCategory::kConfig,
               std::format("cannot save {}, '{}' is not a number", setting.GetName(), text));
  };
  switch (setting.GetType()) {
    case SettingType::kBool:
      table.insert_or_assign(key, text == "true");
      break;
    case SettingType::kI32:
    case SettingType::kI64: {
      i64 value = 0;
      if (!ParseNumber(text, value)) {
        return invalid();
      }
      table.insert_or_assign(key, static_cast<int64_t>(value));
      break;
    }
    case SettingType::kU32:
    case SettingType::kU64: {
      u64 value = 0;
      if (!ParseNumber(text, value)) {
        return invalid();
      }
      if (value > static_cast<u64>(std::numeric_limits<int64_t>::max())) {
        table.insert_or_assign(key, text);
      } else {
        table.insert_or_assign(key, static_cast<int64_t>(value));
      }
      break;
    }
    case SettingType::kF64: {
      f64 value = 0;
      if (!detail::ParseSetting(text, value)) {
        return invalid();
      }
      table.insert_or_assign(key, value);
      break;
    }
    default:
      table.insert_or_assign(key, text);
      break;
  }
  return Ok();
}

std::string DescribeParseError(const std::filesystem::path& file, const toml::parse_error& error) {
  return std::format("{}: {} (line {}, column {})", string::PathToUTF8(file),
                     std::string(error.description()), error.source().begin.line,
                     error.source().begin.column);
}

Result<toml::table> ParseExisting(const std::filesystem::path& file) {
  std::error_code ec;
  if (!std::filesystem::exists(file, ec)) {
    return toml::table();
  }
  auto bytes = platform::ReadHostFile(file);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  const std::string text(bytes->begin(), bytes->end());
  try {
    return toml::parse(text, string::PathToUTF8(file));
  } catch (const toml::parse_error& error) {
    return Err<toml::table>(ErrorCategory::kConfig, DescribeParseError(file, error));
  }
}

Result<platform::InstanceLock> LockConfigFile(const std::filesystem::path& file) {
  std::error_code ec;
  std::filesystem::path absolute = std::filesystem::absolute(file, ec);
  if (ec) {
    absolute = file;
  }
  const std::string name =
      std::format("settings-{}", HashBytes(string::PathToUTF8(absolute.lexically_normal())));
  constexpr u32 kAttempts = 100;
  for (u32 attempt = 1;; ++attempt) {
    auto lock = platform::InstanceLock::Acquire(name);
    if (lock || attempt == kAttempts) {
      return lock;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

void CollectLeaves(const toml::table& table, const std::string& prefix,
                   const std::filesystem::path& file,
                   std::vector<std::pair<std::string, std::string>>& out,
                   std::vector<std::string>& notices) {
  for (auto&& [key, node] : table) {
    std::string name =
        prefix.empty() ? std::string(key.str()) : prefix + "." + std::string(key.str());
    if (auto* child = node.as_table()) {
      CollectLeaves(*child, name, file, out, notices);
    } else if (node.is_array()) {
      notices.push_back(std::format("{}: key '{}' is an array, so it is ignored",
                                    string::PathToUTF8(file), name));
    } else if (node.is_date() || node.is_time() || node.is_date_time()) {
      notices.push_back(std::format("{}: key '{}' is a date or time, so it is ignored",
                                    string::PathToUTF8(file), name));
    } else if (auto* b = node.as_boolean()) {
      out.emplace_back(name, b->get() ? "true" : "false");
    } else if (auto* i = node.as_integer()) {
      out.emplace_back(name, std::to_string(i->get()));
    } else if (auto* f = node.as_floating_point()) {
      out.emplace_back(name, detail::RenderSetting(f->get()));
    } else if (auto* s = node.as_string()) {
      out.emplace_back(name, s->get());
    }
  }
}

}  // namespace

Result<void> SettingsRegistry::Save(const std::filesystem::path& file) const {
  auto lock = LockConfigFile(file);
  if (!lock) {
    return std::unexpected(lock.error());
  }
  auto parsed = ParseExisting(file);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  toml::table root = std::move(*parsed);
  {
    std::lock_guard registry_lock(state_->mutex);
    std::vector<std::pair<std::string, std::string>> leaves;
    std::vector<std::string> unused_notices;
    CollectLeaves(root, {}, file, leaves, unused_notices);
    const auto has_leaf = [&leaves](const std::string& name) {
      return std::ranges::find(leaves, name, &std::pair<std::string, std::string>::first) !=
             leaves.end();
    };
    std::ranges::stable_partition(leaves,
                                  [](const auto& leaf) { return !IsRenamedFullName(leaf.first); });
    for (const auto& [old_name, old_text] : leaves) {
      const auto alias = state_->aliases.find(old_name);
      if (alias == state_->aliases.end() || state_->settings.contains(old_name)) {
        continue;
      }
      const std::string& new_name = alias->second;
      const auto target = state_->settings.find(new_name);
      if (target == state_->settings.end()) {
        continue;
      }
      if (!has_leaf(new_name)) {
        auto table = TableFor(root, new_name);
        if (!table) {
          return std::unexpected(table.error());
        }
        const auto renamed =
            std::ranges::find_if(GetRenamedSettings(), [&](const RenamedSetting& candidate) {
              return candidate.old_name == old_name && candidate.new_name == new_name &&
                     candidate.convert;
            });
        if (renamed == GetRenamedSettings().end()) {
          (*table)->insert_or_assign(std::string(SplitName(new_name).back()),
                                     root.at_path(old_name));
        } else if (const auto converted = renamed->convert(old_text)) {
          REX_TRY_VOID(InsertValue(**table, *target->second, *converted));
        }
      }
      RemoveEntry(root, old_name);
    }
    for (auto& [name, setting] : state_->settings) {
      const SettingEntry entry = setting->GetEntry();
      if (setting->GetConstraints().no_save) {
        RemoveEntry(root, name);
        continue;
      }
      switch (entry.layer) {
        case SettingLayer::kFile:
        case SettingLayer::kRuntime: {
          auto table = TableFor(root, name);
          if (!table) {
            return std::unexpected(table.error());
          }
          REX_TRY_VOID(InsertValue(**table, *setting, entry.text));
          break;
        }
        case SettingLayer::kDefault:
        case SettingLayer::kTitle:
          RemoveEntry(root, name);
          break;
        default:
          break;
      }
    }
  }
  std::ostringstream text;
  text << root << "\n";
  return platform::detail::WriteHostFileToDisk(file, text.str());
}

Result<void> SettingsRegistry::Load(const std::filesystem::path& file, SettingLayer layer) {
  toml::table parsed;
  try {
    // toml++ reads a narrow file name as UTF-8 (it widens it on Windows).
    parsed = toml::parse_file(string::PathToUTF8(file));
  } catch (const toml::parse_error& error) {
    return Err(ErrorCategory::kConfig, DescribeParseError(file, error));
  }
  std::vector<std::pair<std::string, std::string>> leaves;
  std::vector<std::string> notices;
  CollectLeaves(parsed, {}, file, leaves, notices);
  for (std::string& notice : notices) {
    state_->AddNotice(std::move(notice));
  }
  const SettingsBatch batch;
  const auto resolve_alias = [this](const std::string& name) {
    std::lock_guard lock(state_->mutex);
    const auto alias = state_->aliases.find(name);
    return alias != state_->aliases.end() && !state_->settings.contains(name) ? alias->second
                                                                              : name;
  };
  // The last value of a setting wins, which is the one under its newest name.
  const auto new_names = std::ranges::stable_partition(
      leaves, [&](const auto& leaf) { return resolve_alias(leaf.first) != leaf.first; });
  std::ranges::stable_partition(leaves.begin(), new_names.begin(),
                                [](const auto& leaf) { return !IsRenamedFullName(leaf.first); });
  for (auto& [name, text] : leaves) {
    if (resolve_alias(name) == kConfigFileSetting) {
      state_->AddNotice(std::format("{}: {} cannot be set from the config file, so it is ignored",
                                    string::PathToUTF8(file), kConfigFileSetting));
      continue;
    }
    if (auto r = SetText(layer, name, text); !r) {
      state_->AddNotice(std::format("{}: {}, so it is ignored", string::PathToUTF8(file),
                                    r.error().GetDescription()));
    }
  }
  return Ok();
}

}  // namespace rex
