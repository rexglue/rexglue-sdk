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

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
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
        (void)setting->Reset();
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

/** Parses a two column CSV with RFC 4180 quoting. */
std::map<std::string, std::string> ParseRunInfo(const std::string& text) {
  std::map<std::string, std::string> rows;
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
        rows[fields[0]] = fields[1];
      }
      fields.assign(1, {});
    } else {
      fields.back() += c;
    }
  }
  return rows;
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
  rex::platform::SetRunInfo("test_run_info_key", "a,b\"c\nd");
  rex::platform::ResetFrameCounters();
  rex::platform::WriteCSVFrame();

  const std::filesystem::path info = folder.path / "counters.csv.info";
  REQUIRE(std::filesystem::exists(info));
  CHECK(ReadFile(info).starts_with("key,value\nschema,1\nbuild,"));

  REQUIRE(owner.text.SetText(rex::SettingLayer::kRuntime, "changed"));
  rex::platform::SetRunInfo("test_run_info_late", "1");
  rex::platform::SetCSVLogPath({});

  const std::string text = ReadFile(info);
  const std::map<std::string, std::string> rows = ParseRunInfo(text);
  CHECK(rows.contains("start_utc"));
  CHECK(rows.contains("gauges"));
  CHECK(rows.at("setting.test_run_info.flag") == "true");
  CHECK(rows.at("setting.test_run_info.text") == "<set>");
  CHECK(rows.at("setting.test_run_info.folder") == "<set>");
  CHECK(rows.at("test_run_info_key") == "a,b\"c\nd");
  CHECK(rows.at("test_run_info_late") == "1");
  CHECK_FALSE(rows.contains("test_run_info_stale"));
  CHECK(text.find("someone") == std::string::npos);
  CHECK(text.find(":/") == std::string::npos);
}
