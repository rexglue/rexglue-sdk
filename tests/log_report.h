/**
 * @file        tests/log_report.h
 * @brief       Keeps the SDK log lines of one test case and prints them when it fails
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <deque>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include <rex/logging/logger.h>

namespace rex::test {

/** Keeps the newest log lines in memory and prints them under a header on request. */
class LogReport final : public rex::log::ILogSink {
 public:
  static constexpr size_t kMaxLines = 2000;

  /** Starts receiving the lines of the process logger. */
  void Attach() { guard_ = REX_LOGGER().AddSink(*this); }

  /** Drops every kept line. */
  void Clear() {
    std::lock_guard lock(mutex_);
    lines_.clear();
  }

  /**
   * Prints the kept lines under a header that names the test, then drops them.
   *
   * @param out The stream that receives the report.
   * @param test_name The name of the test case.
   */
  void Print(std::ostream& out, std::string_view test_name) {
    std::deque<std::string> lines;
    {
      std::lock_guard lock(mutex_);
      lines.swap(lines_);
    }
    WriteReport(out, test_name, lines);
  }

  /**
   * Prints the kept lines like Print, without waiting for a thread that holds the buffer. Never
   * waits for the lock, for use when a test stops the run.
   *
   * @param out The stream that receives the report.
   * @param test_name The name of the test case.
   */
  void TryPrint(std::ostream& out, std::string_view test_name) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      out << "SDK log lines of the test case '" << test_name
          << "' are unavailable, a thread holds the log buffer\n";
      out.flush();
      return;
    }
    std::deque<std::string> lines;
    lines.swap(lines_);
    lock.unlock();
    WriteReport(out, test_name, lines);
  }

  /**
   * Ends a test case. Prints the kept lines when it failed and drops them.
   *
   * @param failed True when the test case failed.
   * @param out The stream that receives the report.
   * @param test_name The name of the test case.
   */
  void EndCase(bool failed, std::ostream& out, std::string_view test_name) {
    if (failed) {
      Print(out, test_name);
    } else {
      Clear();
    }
  }

  void Write(const rex::log::Message& message) override {
    std::string line;
    line += rex::log::GetLevelLetter(message.level);
    line += ' ';
    line += message.category;
    line += ' ';
    line += message.text;
    std::lock_guard lock(mutex_);
    lines_.push_back(std::move(line));
    if (lines_.size() > kMaxLines) {
      lines_.pop_front();
    }
  }

  void Flush() override {}

 private:
  static void WriteReport(std::ostream& out, std::string_view test_name,
                          const std::deque<std::string>& lines) {
    out << "SDK log lines of the test case '" << test_name << "' (" << lines.size() << ")\n";
    for (const std::string& line : lines) {
      out << line << '\n';
    }
    out.flush();
  }

  std::mutex mutex_;
  std::deque<std::string> lines_;
  rex::ScopeGuard guard_;
};

}  // namespace rex::test
