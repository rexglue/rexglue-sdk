/**
 * @file        tests/unit/base/logger_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <chrono>
#include <random>
#include <regex>
#include <sstream>
#include <thread>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>

#include "base/app_harness.h"
#include "log_report.h"

REXLOG_CATEGORY(logtest, "Logger test category")
REXLOG_TABLE(kLogTestTable, logtest)

namespace {

using rex::Logger;
using rex::test::HarnessApp;

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

std::vector<std::string> Texts(const rex::log::LogCaptureSink& sink) {
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  std::vector<std::string> out;
  out.reserve(entries.size());
  for (const auto& entry : entries) {
    out.push_back(entry.text);
  }
  return out;
}

class LineSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override { lines.emplace_back(message.text); }
  void Flush() override {}
  std::vector<std::string> lines;
};

std::vector<std::filesystem::path> LogFiles(const std::filesystem::path& folder) {
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(folder / "logs", ec)) {
    files.push_back(entry.path());
  }
  std::ranges::sort(files);
  return files;
}

void ResetLogger() {
  HarnessApp app;
  REQUIRE(app.Start());
  app.Finish();
}

#if !defined(_WIN32)
size_t CountInStreams(const std::string& needle, const std::filesystem::path& folder) {
  size_t count = 0;
  for (const char* name : {"out.txt", "err.txt"}) {
    const std::string text = ReadFile(folder / name);
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) {
      ++count;
    }
  }
  return count;
}
#endif

}  // namespace

REX_TEST_CASE("line before any app reaches the file", "[base][logger]") {
  ResetLogger();
  REXLOG_INFO("line written before anything opened the file");
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_INFO("line written after the file opened");
  app.Finish();
  const auto files = LogFiles(app.folder);
  REQUIRE(files.size() == 1);
  REQUIRE(files[0].filename().string().starts_with("harness_"));
  const std::string text = ReadFile(files[0]);
  REQUIRE(text.find("line written before anything opened the file") != std::string::npos);
  REQUIRE(text.find("line written after the file opened") != std::string::npos);
}

REX_TEST_CASE("dropping the guard removes the sink", "[base][logger]") {
  ResetLogger();
  HarnessApp app;
  REQUIRE(app.Start());
  rex::log::LogCaptureSink sink;
  {
    auto sink_guard = REX_LOGGER().AddSink(sink);
    REXLOG_INFO("while subscribed");
  }
  REXLOG_INFO("after the guard");
  app.Finish();
  const auto texts = Texts(sink);
  CHECK(std::ranges::contains(texts, std::string("while subscribed")));
  CHECK_FALSE(std::ranges::contains(texts, std::string("after the guard")));
}

REX_TEST_CASE("lines of many threads reach a sink in the order of their sequence",
              "[base][logger]") {
  constexpr int kThreads = 8;
  constexpr int kLines = 200;
  ResetLogger();
  HarnessApp app;
  REQUIRE(app.Start());
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 start = sink.GetLatestSequence();
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
      threads.emplace_back([] {
        for (int line = 0; line < kLines; ++line) {
          REXLOG_INFO("line {}", line);
        }
      });
    }
  }
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(start, messages);
  sink_guard.Reset();
  app.Finish();
  CHECK(messages.size() >= size_t{kThreads} * kLines);
  CHECK(std::ranges::adjacent_find(messages, std::greater_equal{},
                                   &rex::log::CapturedMessage::sequence) == messages.end());
}

REX_TEST_CASE("a failed test case prints its log lines and a passed one prints none",
              "[base][logger]") {
  rex::test::LogReport report;
  report.Attach();
  report.Clear();
  std::ostringstream out;
  REXLOG_INFO("line of the passing case");
  report.EndCase(false, out, "passing case");
  CHECK(out.str().empty());
  REXLOG_INFO("line of the failing case");
  report.EndCase(true, out, "failing case");
  CHECK(out.str().find("'failing case'") != std::string::npos);
  CHECK(out.str().find("I core line of the failing case\n") != std::string::npos);
  CHECK(out.str().find("line of the passing case") == std::string::npos);
  for (size_t index = 0; index < rex::test::LogReport::kMaxLines + 5; ++index) {
    REXLOG_INFO("bulk line {}", index);
  }
  std::ostringstream bulk;
  report.EndCase(true, bulk, "bulk case");
  CHECK(bulk.str().find("(2000)") != std::string::npos);
  CHECK(bulk.str().find("bulk line 4\n") == std::string::npos);
  CHECK(bulk.str().find("bulk line 2004\n") != std::string::npos);
  REXLOG_INFO("line for the signal safe print");
  std::ostringstream fatal;
  report.TryPrint(fatal, "fatal case");
  CHECK(fatal.str().find("line for the signal safe print") != std::string::npos);
}

REX_TEST_CASE("late sink gets the last 4096 lines", "[base][logger]") {
  ResetLogger();
  HarnessApp app;
  REQUIRE(app.Start());
  for (int i = 0; i < 5000; ++i) {
    REXLOG_INFO("bulk {}", i);
  }
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REXLOG_INFO("line after the sink joined");
  sink_guard.Reset();
  app.Finish();
  const auto texts = Texts(sink);
  REQUIRE(texts.size() == rex::log::LogCaptureSink::kCapacity);
  REQUIRE(texts.front() == "bulk 905");
  REQUIRE(texts[4094] == "bulk 4999");
  REQUIRE(texts.back() == "line after the sink joined");
}

REX_TEST_CASE("file off releases kept lines", "[base][logger]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().file.Set(false));
  REXLOG_INFO("line that nothing keeps");
  HarnessApp app;
  REQUIRE(app.Start());
  REQUIRE(LogFiles(app.folder).empty());
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REXLOG_INFO("line after the sink joined");
  sink_guard.Reset();
  app.Finish();
  const auto texts = Texts(sink);
  REQUIRE(texts.size() == 1);
  REQUIRE(texts[0] == "line after the sink joined");
}

REX_TEST_CASE("category level follows its setting", "[base][logger]") {
  ResetLogger();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger.AddSink(sink);
  REXLOG_CAT_INFO(::rex::log::logtest, "info before the level");
  REQUIRE(REX_SETTINGS().SetText("log.categories.logtest", "error"));
  REXLOG_CAT_INFO(::rex::log::logtest, "info after the level");
  REXLOG_CAT_ERROR(::rex::log::logtest, "error after the level");
  REQUIRE(REX_SETTINGS().SetText("log.categories.logtest", ""));
  REXLOG_CAT_INFO(::rex::log::logtest, "info after the reset");
  sink_guard.Reset();
  logger.RemoveCategories(rex::log::kLogTestTable);

  const auto texts = Texts(sink);
  REQUIRE(std::ranges::find(texts, "info before the level") != texts.end());
  REQUIRE(std::ranges::find(texts, "info after the level") == texts.end());
  REQUIRE(std::ranges::find(texts, "error after the level") != texts.end());
  REQUIRE(std::ranges::find(texts, "info after the reset") != texts.end());
  REQUIRE_FALSE(REX_SETTINGS().Find("log.categories.logtest"));
  ResetLogger();
}

REX_TEST_CASE("log.level sets the level of categories without their own", "[base][logger]") {
  ResetLogger();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger.AddSink(sink);
  REQUIRE(logger.level.Set("warn"));
  REXLOG_CAT_INFO(::rex::log::logtest, "dropped by the default level");
  REXLOG_CAT_WARN(::rex::log::logtest, "kept by the default level");
  sink_guard.Reset();
  logger.RemoveCategories(rex::log::kLogTestTable);
  const auto texts = Texts(sink);
  REQUIRE(std::ranges::find(texts, "dropped by the default level") == texts.end());
  REQUIRE(std::ranges::find(texts, "kept by the default level") != texts.end());
  ResetLogger();
}

void WriteFirstThree(int index) {
  REXLOG_CAT_FIRST(::rex::log::logtest, ::rex::log::Level::kInfo, 3, "run {}", index);
}

void WriteFirstTwo(int index) {
  REXLOG_CAT_FIRST(::rex::log::logtest, ::rex::log::Level::kInfo, 2, "run {}", index);
}

REX_TEST_CASE("a first N site writes N lines and counts runs the level hides", "[base][logger]") {
  ResetLogger();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger.AddSink(sink);
  for (int i = 0; i < 10; ++i) {
    WriteFirstThree(i);
  }
  REQUIRE(REX_SETTINGS().SetText("log.categories.logtest", "error"));
  for (int i = 0; i < 3; ++i) {
    WriteFirstTwo(i);
  }
  REQUIRE(REX_SETTINGS().SetText("log.categories.logtest", ""));
  for (int i = 3; i < 6; ++i) {
    WriteFirstTwo(i);
  }
  sink_guard.Reset();
  logger.RemoveCategories(rex::log::kLogTestTable);
  REQUIRE(Texts(sink) == std::vector<std::string>{"run 0", "run 1", "run 2"});
  ResetLogger();
}

REX_TEST_CASE("a category added twice is refused", "[base][logger]") {
  ResetLogger();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  REQUIRE_FALSE(logger.AddCategories(rex::log::kLogTestTable));
  logger.RemoveCategories(rex::log::kLogTestTable);
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  logger.RemoveCategories(rex::log::kLogTestTable);
}

REX_TEST_CASE("an absolute file_name picks the log file", "[base][logger]") {
  ResetLogger();
  rex::test::TempFolder folder("rex_logger_");
  const auto named = folder.path / "explicit.log";
  REQUIRE(REX_LOGGER().file_name.Set(named.string()));
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_INFO("line for the explicit file");
  app.Finish();
  REQUIRE(LogFiles(app.folder).empty());
  REQUIRE(ReadFile(named).find("line for the explicit file") != std::string::npos);
}

REX_TEST_CASE("max_old_log_bytes prunes older runs", "[base][logger]") {
  ResetLogger();
  rex::test::TempFolder folder("rex_logger_");
  {
    HarnessApp first(folder.path);
    REQUIRE(first.Start());
    REXLOG_INFO("line for the first run");
    first.Finish();
  }
  REQUIRE(LogFiles(folder.path).size() == 1);
  const auto first_file = LogFiles(folder.path)[0];
  REQUIRE(first_file.filename() == "harness_001.log");
  {
    HarnessApp second(folder.path);
    REQUIRE(second.Start({"--log.max_old_log_bytes=1"}));
    second.Finish();
  }
  const auto files = LogFiles(folder.path);
  REQUIRE(files.size() == 1);
  REQUIRE(files[0].filename() == "harness_002.log");
}

REX_TEST_CASE("the buffer before the file keeps 65536 lines and counts the rest",
              "[base][logger]") {
  ResetLogger();
  for (int i = 0; i < 70000; ++i) {
    REXLOG_INFO("cap {}", i);
  }
  LineSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  sink_guard.Reset();
  REQUIRE(sink.lines.size() == 65537);
  REQUIRE(sink.lines[0].starts_with("4464 earlier lines were discarded"));
  REQUIRE(sink.lines[1] == "cap 4464");
  REQUIRE(sink.lines.back() == "cap 69999");
  ResetLogger();
}

#if !defined(_WIN32)
REX_TEST_CASE("one line per sink on Linux", "[base][logger]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().console.SetText(rex::SettingLayer::kRuntime, "true"));
  rex::test::TempFolder folder("rex_logger_");
  HarnessApp app;
  REQUIRE(app.Start());
  std::fflush(stdout);
  std::fflush(stderr);
  const int saved_out = dup(STDOUT_FILENO);
  const int saved_err = dup(STDERR_FILENO);
  REQUIRE(saved_out >= 0);
  REQUIRE(saved_err >= 0);
  std::FILE* out = std::freopen((folder.path / "out.txt").c_str(), "w", stdout);
  std::FILE* err = std::freopen((folder.path / "err.txt").c_str(), "w", stderr);
  REQUIRE(out != nullptr);
  REQUIRE(err != nullptr);
  REXLOG_INFO("line that must appear once");
  REX_LOGGER().Flush();
  std::fflush(stdout);
  std::fflush(stderr);
  dup2(saved_out, STDOUT_FILENO);
  dup2(saved_err, STDERR_FILENO);
  close(saved_out);
  close(saved_err);
  clearerr(stdout);
  clearerr(stderr);
  app.Finish();
  REQUIRE(CountInStreams("line that must appear once", folder.path) == 1);
}
#endif

REX_TEST_CASE("the default pattern writes the timestamp, level letter, category and thread",
              "[base][logger]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().level.Set("trace"));
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_TRACE("pattern line");
  REXLOG_DEV("pattern line");
  REXLOG_DEBUG("pattern line");
  REXLOG_INFO("pattern line");
  REXLOG_WARN("pattern line");
  REXLOG_ERROR("pattern line");
  REXLOG_CRITICAL("pattern line");
  app.Finish();
  const auto files = LogFiles(app.folder);
  REQUIRE(files.size() == 1);
  const std::string text = ReadFile(files[0]);
  const std::regex line(
      "(\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}:\\d{2}\\.\\d{3}) ([TVDIWEC]) core       t\\d{5,} "
      "pattern line\n");
  std::string letters;
  for (std::sregex_iterator it(text.begin(), text.end(), line), end; it != end; ++it) {
    letters += (*it)[2].str();
  }
  CHECK(letters == "TVDIWEC");
}

REX_TEST_CASE("a custom pattern changes the file line", "[base][logger]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().pattern.Set("%Q|%n|%v"));
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_INFO("custom pattern line");
  app.Finish();
  const auto files = LogFiles(app.folder);
  REQUIRE(files.size() == 1);
  CHECK(ReadFile(files[0]).find("\nI|core|custom pattern line\n") != std::string::npos);
}

REX_TEST_CASE("the %w flag writes the frame number the guest swaps advance", "[base]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().pattern.Set("%w|%v"));
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_INFO("before the swap");
  rex::log::AdvanceFrameNumber();
  REXLOG_INFO("after the swap");
  app.Finish();
  const auto files = LogFiles(app.folder);
  REQUIRE(files.size() == 1);
  const std::string text = ReadFile(files[0]);
  std::smatch before;
  REQUIRE(std::regex_search(text, before, std::regex("\nf(\\d{6,})\\|before the swap\n")));
  const int first = std::stoi(before[1].str());
  CHECK(text.find(std::format("\nf{:06d}|after the swap\n", first + 1)) != std::string::npos);
}

REX_TEST_CASE("a pattern with an unknown flag logs an error and uses the default",
              "[base][logger]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().pattern.Set("%k %v"));
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_INFO("line under the fallback");
  app.Finish();
  const auto files = LogFiles(app.folder);
  REQUIRE(files.size() == 1);
  const std::string text = ReadFile(files[0]);
  CHECK(text.find("log.pattern '%k %v' is not used") != std::string::npos);
  CHECK(std::regex_search(text, std::regex(" I core       t\\d{5,} line under the fallback\n")));
}

REX_TEST_CASE("a positive flush_interval writes the file without a flush call", "[base][logger]") {
  ResetLogger();
  REQUIRE(REX_LOGGER().flush_interval.Set(1));
  HarnessApp app;
  REQUIRE(app.Start());
  REXLOG_INFO("line the periodic flush writes");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool found = false;
  while (!found && std::chrono::steady_clock::now() < deadline) {
    const auto files = LogFiles(app.folder);
    found = !files.empty() &&
            ReadFile(files[0]).find("line the periodic flush writes") != std::string::npos;
    if (!found) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  CHECK(found);
  app.Finish();
}

REX_TEST_CASE("IsEnabled matches the level of the category at every level and setting",
              "[base][logger]") {
  ResetLogger();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  const rex::log::LogCategory& category = rex::log::logtest;
  const auto expected = [](rex::log::Level setting, rex::log::Level level) {
    return level != rex::log::Level::kOff && level >= setting;
  };
  for (const std::string_view setting : {"trace", "dev", "info", "warn", "error", "off", ""}) {
    REQUIRE(REX_SETTINGS().SetText("log.categories.logtest", setting));
    const std::string text = setting.empty() ? logger.level.GetText() : std::string(setting);
    const auto resolved = rex::log::ParseLevel(text);
    REQUIRE(resolved);
    for (size_t index = 0; index < rex::log::kLevelNames.size(); ++index) {
      const auto level = static_cast<rex::log::Level>(index);
      CHECK(category.IsEnabled(level) == expected(*resolved, level));
    }
  }
  logger.RemoveCategories(rex::log::kLogTestTable);
  ResetLogger();
}

REX_TEST_CASE("IsEnabled resolves a category that has not written yet", "[base][logger]") {
  ResetLogger();
  const rex::log::LogCategory fresh("logfresh", "A category nothing registered");
  REQUIRE(fresh.IsEnabled(rex::log::Level::kError));
  REQUIRE_FALSE(fresh.IsEnabled(rex::log::Level::kTrace));
  CHECK(fresh.IsEnabled(rex::log::Level::kError));
  CHECK_FALSE(fresh.IsEnabled(rex::log::Level::kOff));
  ResetLogger();
}

REX_TEST_CASE("log level check cost", "[base][logger][benchmark]") {
  ResetLogger();
  Logger& logger = REX_LOGGER();
  REQUIRE(logger.AddCategories(rex::log::kLogTestTable));
  REQUIRE(REX_SETTINGS().SetText("log.categories.logtest", "info"));
  BENCHMARK("baseline: an empty body") {
    return 0;
  };
  BENCHMARK("a disabled REXLOG_CAT_TRACE") {
    REXLOG_CAT_TRACE(::rex::log::logtest, "trace {}", 1);
    return 0;
  };
  BENCHMARK("IsEnabled, disabled level") {
    return rex::log::logtest.IsEnabled(rex::log::Level::kTrace);
  };
  logger.RemoveCategories(rex::log::kLogTestTable);
  ResetLogger();
}
