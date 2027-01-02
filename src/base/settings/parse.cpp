/**
 * @file        base/settings/parse.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <format>

#include <rex/settings_registry.h>
#include <rex/string/text.h>

#include "base/platform/program_name.h"

namespace rex {

namespace {

// Setting text is UTF-8. On Windows, path::generic_string() and path(std::string) convert with
// the ANSI code page instead, which mangles or throws on characters outside it.
std::string GenericPathText(const std::filesystem::path& value) {
  std::string text = string::PathToUTF8(value);
  if constexpr (std::filesystem::path::preferred_separator != '/') {
    std::ranges::replace(text, static_cast<char>(std::filesystem::path::preferred_separator), '/');
  }
  return text;
}

template <typename T>
bool ParseNumber(std::string_view text, T& out) {
  T value{};
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc() || end != text.data() + text.size()) {
    return false;
  }
  out = value;
  return true;
}

}  // namespace

namespace detail {

bool ParseSetting(std::string_view text, bool& out) {
  if (text == "1" || string::utf8_equal_ignore_case(text, "true")) {
    out = true;
    return true;
  }
  if (text == "0" || string::utf8_equal_ignore_case(text, "false")) {
    out = false;
    return true;
  }
  return false;
}

bool ParseSetting(std::string_view text, i32& out) {
  return ParseNumber(text, out);
}

bool ParseSetting(std::string_view text, i64& out) {
  return ParseNumber(text, out);
}

bool ParseSetting(std::string_view text, u32& out) {
  return ParseNumber(text, out);
}

bool ParseSetting(std::string_view text, u64& out) {
  return ParseNumber(text, out);
}

bool ParseSetting(std::string_view text, f64& out) {
  const size_t first = !text.empty() && text.front() == '-' ? 1 : 0;
  if (first >= text.size() ||
      (!std::isdigit(static_cast<unsigned char>(text[first])) && text[first] != '.')) {
    return false;
  }
  if (text.find_first_of("xX") != std::string_view::npos) {
    return false;
  }
  const std::string copy(text);
  char* end = nullptr;
  const f64 value = std::strtod(copy.c_str(), &end);
  if (end != copy.c_str() + copy.size() || !std::isfinite(value)) {
    return false;
  }
  out = value;
  return true;
}

bool ParseSetting(std::string_view text, std::string& out) {
  out = std::string(text);
  return true;
}

bool ParseSetting(std::string_view text, std::filesystem::path& out) {
  out = string::to_path(text);
  return true;
}

std::string RenderSetting(bool value) {
  return value ? "true" : "false";
}

std::string RenderSetting(i32 value) {
  return std::to_string(value);
}

std::string RenderSetting(i64 value) {
  return std::to_string(value);
}

std::string RenderSetting(u32 value) {
  return std::to_string(value);
}

std::string RenderSetting(u64 value) {
  return std::to_string(value);
}

std::string RenderSetting(f64 value) {
  return std::format("{}", value);
}

std::string RenderSetting(const std::string& value) {
  return value;
}

std::string RenderSetting(const std::filesystem::path& value) {
  return GenericPathText(value);
}

std::filesystem::path ResolveSettingPath(const std::filesystem::path& value) {
  std::string text = GenericPathText(value);
  SettingsRegistry& settings = REX_SETTINGS();
  for (int pass = 0; pass < 8; ++pass) {
    const size_t open = text.find('{');
    if (open == std::string::npos)
      break;
    const size_t close = text.find('}', open);
    if (close == std::string::npos)
      break;
    const std::string name = text.substr(open + 1, close - open - 1);
    std::string replacement;
    if (auto found = settings.Find(name)) {
      replacement = (*found)->GetText();
    } else if (name == "app.root") {
      // A process without an App has no app.root setting.
      replacement = GenericPathText(platform::detail::GetProgramRoot());
    } else {
      break;
    }
    text.replace(open, close - open + 1, replacement);
  }
  return string::to_path(text);
}

}  // namespace detail

}  // namespace rex
