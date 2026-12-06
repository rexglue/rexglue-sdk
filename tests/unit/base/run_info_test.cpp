/**
 * @file        tests/unit/base/run_info_test.cpp
 * @brief       Run info file written beside the counters CSV
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/platform/perf.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "base/perf/run_info.h"

using rex::SettingType;
using rex::platform::detail::FormatRunInfo;
using rex::platform::detail::RedactSettingText;

namespace {

class RunInfoOwner final : public rex::SettingOwner {
 public:
  RunInfoOwner() : SettingOwner("test_run_info") {}

  REX_SETTING(bool, flag, false, "A bool");
  REX_SETTING(std::string, text, "", "Free text");
  REX_SETTING(std::filesystem::path, folder, "", "A folder");
};

/** Registers the owner, then resets and unregisters it when the test ends. */
struct RegisteredOwner {
  RegisteredOwner() { REQUIRE(REX_SETTINGS().Register(owner)); }
  ~RegisteredOwner() {
    try {
      for (rex::SettingBase* setting : owner.GetOwnedSettings()) {
        CHECK(setting->Reset());
      }
    } catch (const std::exception& error) {
      std::fprintf(stderr, "run info settings reset failed, %s\n", error.what());
    }
    REX_SETTINGS().Unregister(owner);
  }

  RunInfoOwner owner;
};

/** Closes the counters CSV when a test ends, so its folder can be removed. */
struct CSVCloser {
  ~CSVCloser() { rex::platform::SetCSVLogPath({}); }
};

using InfoRows = std::vector<std::pair<std::string, std::string>>;

/** Parses a two column CSV with RFC 4180 quoting, in file order. */
InfoRows ParseRunInfo(const std::string& text) {
  InfoRows rows;
  std::vector<std::string> fields(1);
  bool quoted = false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (quoted) {
      if (c == '"' && i + 1 < text.size() && text[i + 1] == '"') {
        fields.back() += '"';
        ++i;
      } else if (c == '"') {
        quoted = false;
      } else {
        fields.back() += c;
      }
    } else if (c == '"') {
      quoted = true;
    } else if (c == ',') {
      fields.emplace_back();
    } else if (c == '\n') {
      if (fields.size() == 2) {
        rows.emplace_back(fields[0], fields[1]);
      }
      fields.assign(1, {});
    } else {
      fields.back() += c;
    }
  }
  return rows;
}

std::vector<std::string> Keys(const InfoRows& rows) {
  std::vector<std::string> keys;
  for (const auto& [key, value] : rows) {
    keys.push_back(key);
  }
  return keys;
}

/** Returns the value of a key, or nothing when the key has no row or more than one. */
std::optional<std::string> FindValue(const InfoRows& rows, std::string_view key) {
  std::optional<std::string> found;
  for (const auto& [row_key, value] : rows) {
    if (row_key == key) {
      if (found) {
        return std::nullopt;
      }
      found = value;
    }
  }
  return found;
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

}  // namespace

REX_TEST_CASE("Run info quotes commas, quotes and line breaks and keeps key order",
              "[base][perf]") {
  const std::vector<std::pair<std::string, std::string>> rows = {
      {"zeta", "plain"},       {"alpha", "a,b"},       {"quote", "say \"hi\""},
      {"lines", "one\r\ntwo"}, {"spaces", " padded "}, {"empty", ""},
  };
  CHECK(FormatRunInfo(rows) ==
        "key,value\n"
        "zeta,plain\n"
        "alpha,\"a,b\"\n"
        "quote,\"say \"\"hi\"\"\"\n"
        "lines,\"one\r\ntwo\"\n"
        "spaces,\" padded \"\n"
        "empty,\n");
  CHECK(FormatRunInfo({}) == "key,value\n");
}

REX_TEST_CASE("Run info writes path and free text settings as set and allowed values as text",
              "[base][perf]") {
  CHECK(RedactSettingText(SettingType::kPath, false, "C:/Users/someone/run") == "<set>");
  CHECK(RedactSettingText(SettingType::kPath, true, "a") == "<set>");
  CHECK(RedactSettingText(SettingType::kString, false, "someone") == "<set>");
  CHECK(RedactSettingText(SettingType::kString, true, "mailbox") == "mailbox");
  CHECK(RedactSettingText(SettingType::kBool, false, "true") == "true");
  CHECK(RedactSettingText(SettingType::kF64, false, "1.5") == "1.5");
}

REX_TEST_CASE("The run info file lists a setting registered after the CSV opened", "[base][perf]") {
  rex::test::TempFolder folder("rex_run_info_");
  const std::filesystem::path csv = folder.path / "counters.csv";
  CSVCloser closer;
  rex::platform::SetRunInfo("test_run_info_stale", "1");
  rex::platform::SetCSVLogPath(csv);
  RegisteredOwner registered;
  RunInfoOwner& owner = registered.owner;
  REQUIRE(owner.flag.SetText(rex::SettingLayer::kRuntime, "true"));
  REQUIRE(owner.text.SetText(rex::SettingLayer::kRuntime, "someone"));
  REQUIRE(owner.folder.SetText(rex::SettingLayer::kRuntime, "C:/Users/someone/run"));
  rex::platform::SetRunInfo("test_run_info_key", "first");
  rex::platform::ResetFrameCounters();
  rex::platform::WriteCSVFrame();

  const std::filesystem::path info = folder.path / "counters.csv.info";
  REQUIRE(std::filesystem::exists(info));
  const std::string first_text = ReadFile(info);
  CHECK(first_text.starts_with("key,value\nschema,1\nbuild,"));
  CHECK(FindValue(ParseRunInfo(first_text), "setting.test_run_info.flag") == "true");

  REQUIRE(owner.text.SetText(rex::SettingLayer::kRuntime, "changed"));
  REQUIRE(owner.flag.Reset());
  rex::platform::SetRunInfo("test_run_info_late", "1");
  rex::platform::SetRunInfo("test_run_info_key", "a,b\"c\nd");
  rex::platform::SetCSVLogPath({});

  const std::string text = ReadFile(info);
  const InfoRows rows = ParseRunInfo(text);
  const std::vector<std::string> keys = Keys(rows);
  REQUIRE(keys.size() >= 9);
  CHECK(std::vector(keys.begin(), keys.begin() + 7) ==
        std::vector<std::string>{"key", "schema", "build", "start_utc", "gauges",
                                 "test_run_info_key", "test_run_info_late"});
  const std::vector<std::string> settings(keys.begin() + 7, keys.end());
  CHECK(std::ranges::all_of(settings,
                            [](const std::string& key) { return key.starts_with("setting."); }));
  CHECK(std::ranges::is_sorted(settings));
  CHECK(FindValue(rows, "setting.test_run_info.text") == "<set>");
  CHECK(FindValue(rows, "setting.test_run_info.folder") == "<set>");
  CHECK_FALSE(std::ranges::contains(keys, "setting.test_run_info.flag"));
  CHECK(FindValue(rows, "test_run_info_key") == "a,b\"c\nd");
  CHECK(FindValue(rows, "test_run_info_late") == "1");
  CHECK_FALSE(std::ranges::contains(keys, "test_run_info_stale"));
  CHECK(text.find("someone") == std::string::npos);
  CHECK(text.find(":/") == std::string::npos);
}
