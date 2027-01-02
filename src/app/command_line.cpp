#include "app/command_line.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <rex/logging/log_category.h>
#include <rex/platform/process.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

namespace rex::app::detail {

namespace {

struct Flag {
  std::string_view name;
  std::string_view setting;
};

constexpr std::array<Flag, 9> kFlags = {{
    {"modules", ""},
    {"game_data_root", "title.game_root"},
    {"user_data_root", "app.user_root"},
    {"game_vfs_overlay", "title.game_vfs_overlay"},
    {"game_vfs_write_overlay", "title.game_vfs_write_overlay"},
    {"update_data_root", "title.update_root"},
    {"cache_root", "app.cache_root"},
    {"metadata_root", "title.metadata_root"},
    {"config_file", "app.config_file"},
}};

bool IsNamePart(std::string_view part) {
  if (part.empty() || !std::islower(static_cast<unsigned char>(part.front()))) {
    return false;
  }
  return std::ranges::all_of(part, [](char c) {
    return std::islower(static_cast<unsigned char>(c)) ||
           std::isdigit(static_cast<unsigned char>(c)) || c == '_';
  });
}

bool IsSettingName(std::string_view name) {
  if (name.find('.') == std::string_view::npos) {
    return false;
  }
  for (size_t begin = 0; begin <= name.size();) {
    const size_t end = std::min(name.find('.', begin), name.size());
    if (!IsNamePart(name.substr(begin, end - begin))) {
      return false;
    }
    begin = end + 1;
  }
  return true;
}

std::string EnvironmentName(std::string_view name) {
  std::string out = "REX_";
  for (char c : name) {
    out += (c == '.') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

}  // namespace

void ApplyEarlySettings(const CLIArgList& args) {
  const std::vector<SettingBase*> registered = REX_SETTINGS().Enumerate();
  for (SettingBase* setting : registered) {
    if (auto env = platform::GetEnvironmentValue(EnvironmentName(setting->GetName()))) {
      std::ignore = setting->SetText(SettingLayer::kDefault, *env);
    }
  }
  for (const CLIOption& option : args.GetOptions()) {
    std::string_view name = option.name;
    const bool negated = name.starts_with("no-");
    if (negated) {
      name.remove_prefix(3);
    }
    const auto found = std::ranges::find_if(
        registered, [name](const SettingBase* setting) { return setting->GetName() == name; });
    if (found == registered.end()) {
      continue;
    }
    if (negated) {
      if ((*found)->GetType() == SettingType::kBool) {
        std::ignore = (*found)->SetText(SettingLayer::kDefault, "false");
      }
    } else {
      std::ignore = (*found)->SetText(SettingLayer::kDefault, option.value.value_or("true"));
    }
  }
}

void ParseCommandLine(const CLIArgList& args, std::span<const CLIAction> actions,
                      std::vector<CLIActionMatch>* hits) {
  SettingsRegistry& settings = REX_SETTINGS();
  const auto set = [&](std::string_view name, std::string_view text) {
    if (auto result = settings.SetText(SettingLayer::kCommandLine, name, text); !result) {
      REXLOG_WARN("{}, so it is ignored", result.error().GetDescription());
    }
  };
  for (const CLIOption& option : args.GetOptions()) {
    if (auto action = std::ranges::find(actions, option.name, &CLIAction::name);
        action != actions.end()) {
      if (hits) {
        hits->push_back({*action, option});
      }
      continue;
    }
    const std::string text =
        option.value ? std::format("--{}={}", option.name, *option.value) : "--" + option.name;
    if (auto flag = std::ranges::find(kFlags, option.name, &Flag::name); flag != kFlags.end()) {
      if (!option.value) {
        REXLOG_WARN("unknown option '{}', so it is ignored", text);
      } else if (flag->setting.empty()) {
        REXLOG_WARN("--{} sets no setting, drivers are chosen by driver settings", flag->name);
      } else {
        set(flag->setting, *option.value);
      }
      continue;
    }
    std::string_view name = option.name;
    const bool negated = name.starts_with("no-");
    if (negated) {
      name.remove_prefix(3);
    }
    if (!IsSettingName(name) && !(IsNamePart(name) && settings.IsAlias(name))) {
      REXLOG_WARN("unknown option '{}', so it is ignored", text);
      continue;
    }
    if (negated) {
      if (auto found = settings.Find(name); found && (*found)->GetType() != SettingType::kBool) {
        REXLOG_WARN("--no-{} needs a bool setting, {} is not one, so it is ignored", name, name);
        continue;
      }
      set(name, "false");
    } else {
      set(name, option.value.value_or("true"));
    }
  }
}

Result<void> ValidateCLIActions(std::span<const CLIAction> actions) {
  for (size_t i = 0; i < actions.size(); ++i) {
    const std::string_view name = actions[i].name;
    if (!rex::detail::IsActionName(name)) {
      return Err(ErrorCategory::kConfig,
                 std::format("action '{}' is not a valid action name", name));
    }
    if (std::ranges::find(kFlags, name, &Flag::name) != kFlags.end()) {
      return Err(ErrorCategory::kConfig,
                 std::format("action '{}' shares its name with a command line flag", name));
    }
    const auto rest = actions.subspan(i + 1);
    if (std::ranges::find(rest, name, &CLIAction::name) != rest.end()) {
      return Err(ErrorCategory::kConfig, std::format("action '{}' is declared twice", name));
    }
  }
  return Ok();
}

}  // namespace rex::app::detail
