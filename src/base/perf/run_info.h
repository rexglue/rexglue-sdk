/**
 * @file        base/perf/run_info.h
 * @brief       Text of the run info file written beside the counters CSV
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <rex/setting.h>

namespace rex::platform::detail {

/** The text a placeholder writes for a value that could name a path, a host or a user. */
inline constexpr std::string_view kRedactedSettingText = "<set>";

/**
 * Returns the text of a setting value for the run info. Paths and free text are redacted.
 *
 * @param type The setting type.
 * @param has_allowed_values True when the setting accepts only listed values.
 * @param text The value as text.
 * @return The text, or <set> for a path or a string without allowed values.
 */
inline std::string RedactSettingText(SettingType type, bool has_allowed_values,
                                     std::string_view text) {
  if (type == SettingType::kPath || (type == SettingType::kString && !has_allowed_values)) {
    return std::string(kRedactedSettingText);
  }
  return std::string(text);
}

/** Appends one CSV field, quoted when it holds a comma, a quote, a line break or outer spaces. */
inline void AppendRunInfoField(std::string& out, std::string_view field) {
  const bool quote = field.find_first_of(",\"\r\n") != std::string_view::npos ||
                     (!field.empty() && (field.front() == ' ' || field.back() == ' '));
  if (!quote) {
    out += field;
    return;
  }
  out += '"';
  for (const char c : field) {
    if (c == '"') {
      out += '"';
    }
    out += c;
  }
  out += '"';
}

/**
 * Formats the run info as a two column CSV with a key,value header.
 *
 * @param rows The keys and values, in file order.
 * @return The file text, each row ending with a line feed.
 */
inline std::string FormatRunInfo(std::span<const std::pair<std::string, std::string>> rows) {
  std::string out = "key,value\n";
  for (const auto& [key, value] : rows) {
    AppendRunInfoField(out, key);
    out += ',';
    AppendRunInfoField(out, value);
    out += '\n';
  }
  return out;
}

}  // namespace rex::platform::detail
