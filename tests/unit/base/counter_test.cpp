/**
 * @file        tests/unit/base/counter_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <rex/platform/perf.h>
#include <rex/types.h>

#include "base/core_settings.h"

using rex::platform::CounterID;
using rex::platform::CounterType;
using rex::platform::FindCounter;
using rex::platform::RegisterCounter;

namespace {

/** Closes the counters CSV when a test ends, so its folder can be removed. */
struct CSVCloser {
  ~CSVCloser() { rex::platform::SetCSVLogPath({}); }
};

std::vector<std::string> ReadLines(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::vector<std::string> lines;
  for (std::string line; std::getline(file, line);) {
    lines.push_back(line);
  }
  return lines;
}

std::vector<std::string> SplitFields(const std::string& line) {
  std::vector<std::string> fields(1);
  for (const char c : line) {
    if (c == ',') {
      fields.emplace_back();
    } else {
      fields.back() += c;
    }
  }
  return fields;
}

/**
 * Registers the counters the other tests of this file add, so they still find a slot when the
 * full table test runs first.
 */
void RegisterSharedTestCounters() {
  REQUIRE(RegisterCounter("test_counter_same"));
  REQUIRE(RegisterCounter("test_counter_accumulator"));
  REQUIRE(RegisterCounter("test_counter_gauge", CounterType::kGauge));
}

void WriteFrames(int count) {
  for (int i = 0; i < count; ++i) {
    rex::platform::ResetFrameCounters();
    rex::platform::WriteCSVFrame();
  }
}

}  // namespace

REX_TEST_CASE("The frame counters are registered first", "[base][perf]") {
  CHECK(FindCounter("frame_time_us") == CounterID::kFrameTimeUs);
  CHECK(FindCounter("fps") == CounterID::kFps);
  CHECK(std::strcmp(rex::platform::GetCounterName(CounterID::kFps), "fps") == 0);
}

REX_TEST_CASE("Registering a name again returns the same counter", "[base][perf]") {
  const auto first = RegisterCounter("test_counter_same");
  const auto second = RegisterCounter("test_counter_same", CounterType::kGauge);
  REQUIRE(first);
  REQUIRE(second);
  CHECK(*first == *second);
  CHECK(FindCounter("test_counter_same") == *first);
}

REX_TEST_CASE("An unknown name finds no counter", "[base][perf]") {
  CHECK_FALSE(FindCounter("test_counter_never_registered").has_value());
  CHECK(std::strcmp(rex::platform::GetCounterName(static_cast<CounterID>(255)), "unknown") == 0);
}

REX_TEST_CASE("A frame snapshot zeroes accumulators and keeps gauges", "[base][perf]") {
  const auto accumulator_result = RegisterCounter("test_counter_accumulator");
  const auto gauge_result = RegisterCounter("test_counter_gauge", CounterType::kGauge);
  REQUIRE(accumulator_result);
  REQUIRE(gauge_result);
  const CounterID accumulator = *accumulator_result;
  const CounterID gauge = *gauge_result;
  rex::platform::SetCounter(accumulator, 5);
  rex::platform::IncrementCounter(accumulator, 2);
  rex::platform::SetCounter(gauge, 9);
  rex::platform::ResetFrameCounters();
  CHECK(rex::platform::GetSnapshotCounter(accumulator) == 7);
  CHECK(rex::platform::GetSnapshotCounter(gauge) == 9);
  CHECK(rex::platform::GetCounter(accumulator) == 0);
  CHECK(rex::platform::GetCounter(gauge) == 9);
}

REX_TEST_CASE("A full counter table refuses a new name and still finds the others",
              "[base][perf]") {
  RegisterSharedTestCounters();
  static std::deque<std::string> names;
  size_t registered = 0;
  for (; registered < rex::platform::kMaxCounters; ++registered) {
    names.push_back("test_counter_fill_" + std::to_string(registered));
    if (!RegisterCounter(names.back().c_str())) {
      break;
    }
  }
  REQUIRE(registered < rex::platform::kMaxCounters);
  names.push_back("test_counter_overflow");
  const auto refused = RegisterCounter(names.back().c_str());
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message.find("test_counter_overflow") != std::string::npos);
  CHECK_FALSE(FindCounter("test_counter_overflow").has_value());
  CHECK(FindCounter("frame_time_us") == CounterID::kFrameTimeUs);
  const auto again = RegisterCounter(names.front().c_str());
  CHECK(again);
}

REX_TEST_CASE(
    "The counters CSV writes its header at the first frame with every counter registered by then",
    "[base][perf]") {
  rex::test::TempFolder folder("rex_counters_csv_");
  const std::filesystem::path csv = folder.path / "run" / "counters.csv";
  CSVCloser closer;
  rex::platform::SetCSVLogPath(csv);
  REQUIRE(std::filesystem::exists(csv));
  const bool late = RegisterCounter("test_counter_csv_late").has_value();
  if (!late) {
    WARN("the counter table is full, so the late counter is not checked");
  }
  WriteFrames(2);
  rex::platform::SetCSVLogPath({});

  const std::vector<std::string> lines = ReadLines(csv);
  REQUIRE(lines.size() == 3);
  CHECK(lines[0].starts_with("frame_index,frame_time_us,fps"));
  const std::vector<std::string> header = SplitFields(lines[0]);
  CHECK(SplitFields(lines[1]).size() == header.size());
  CHECK(SplitFields(lines[2]).size() == header.size());
  CHECK(SplitFields(lines[1])[0] == "0");
  CHECK(SplitFields(lines[2])[0] == "1");
  if (late) {
    CHECK(std::ranges::find(header, "test_counter_csv_late") != header.end());
  }
}

REX_TEST_CASE("An empty counters CSV path writes nothing and a reopen starts at frame 0",
              "[base][perf]") {
  rex::test::TempFolder folder("rex_counters_csv_");
  CSVCloser closer;
  rex::platform::SetCSVLogPath({});
  WriteFrames(1);

  const std::filesystem::path unused = folder.path / "unused.csv";
  rex::platform::SetCSVLogPath(unused);
  rex::platform::SetCSVLogPath({});
  CHECK(std::filesystem::file_size(unused) == 0);

  const std::filesystem::path first = folder.path / "first.csv";
  const std::filesystem::path second = folder.path / "second.csv";
  rex::platform::SetCSVLogPath(first);
  WriteFrames(3);
  rex::platform::SetCSVLogPath(second);
  WriteFrames(1);
  rex::platform::SetCSVLogPath({});
  WriteFrames(1);

  const std::vector<std::string> first_lines = ReadLines(first);
  REQUIRE(first_lines.size() == 4);
  CHECK(SplitFields(first_lines[3])[0] == "2");
  const std::vector<std::string> second_lines = ReadLines(second);
  REQUIRE(second_lines.size() == 2);
  CHECK(second_lines[0].starts_with("frame_index,"));
  CHECK(SplitFields(second_lines[1])[0] == "0");
}

REX_TEST_CASE("The counters CSV ends at the frame that meets the run limit", "[base][perf]") {
  struct LimitReset {
    ~LimitReset() {
      try {
        CHECK(rex::GetPerfSettings().exit_after_frames.Reset());
      } catch (const std::exception& error) {
        std::fprintf(stderr, "run limit setting reset failed, %s\n", error.what());
      }
      rex::platform::detail::ResetRunLimit();
    }
  } limit_reset;
  REQUIRE(rex::GetPerfSettings().exit_after_frames.SetText(rex::SettingLayer::kRuntime, "3"));
  rex::platform::detail::ResetRunLimit();

  rex::test::TempFolder folder("rex_counters_csv_");
  const std::filesystem::path csv = folder.path / "limit.csv";
  CSVCloser closer;
  rex::platform::SetCSVLogPath(csv);
  for (rex::u64 i = 0; i < 6; ++i) {
    WriteFrames(1);
    rex::platform::detail::OnRunFrameEndAt(i * 16'000'000);
  }
  rex::platform::CloseCSV();

  const std::vector<std::string> lines = ReadLines(csv);
  REQUIRE(lines.size() == 4);
  CHECK(lines[0].starts_with("frame_index,"));
  CHECK(SplitFields(lines[3])[0] == "2");
}
