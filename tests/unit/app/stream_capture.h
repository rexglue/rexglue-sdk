/**
 * @file        tests/unit/app/stream_capture.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#if !defined(_WIN32)

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include <unistd.h>

namespace rex::test {

/** Sends stdout and stderr to files in a folder until Stop. */
class StreamCapture {
 public:
  /**
   * @param folder The folder that receives out.txt and err.txt.
   */
  explicit StreamCapture(const std::filesystem::path& folder)
      : out_path_(folder / "out.txt"), err_path_(folder / "err.txt") {
    std::fflush(stdout);
    std::fflush(stderr);
    saved_out_ = dup(STDOUT_FILENO);
    saved_err_ = dup(STDERR_FILENO);
    started_ = saved_out_ >= 0 && saved_err_ >= 0 &&
               std::freopen(out_path_.c_str(), "w", stdout) != nullptr &&
               std::freopen(err_path_.c_str(), "w", stderr) != nullptr;
  }

  ~StreamCapture() { Stop(); }

  StreamCapture(const StreamCapture&) = delete;
  StreamCapture& operator=(const StreamCapture&) = delete;

  /** True when both streams go to the files. */
  bool IsStarted() const { return started_; }

  /** Restores stdout and stderr. Does nothing when called again. */
  void Stop() {
    if (saved_out_ < 0 && saved_err_ < 0) {
      return;
    }
    std::fflush(stdout);
    std::fflush(stderr);
    if (saved_out_ >= 0) {
      dup2(saved_out_, STDOUT_FILENO);
      close(saved_out_);
    }
    if (saved_err_ >= 0) {
      dup2(saved_err_, STDERR_FILENO);
      close(saved_err_);
    }
    saved_out_ = -1;
    saved_err_ = -1;
    clearerr(stdout);
    clearerr(stderr);
  }

  /** Returns what reached stdout. */
  std::string Out() const { return Read(out_path_); }

  /** Returns what reached stderr. */
  std::string Err() const { return Read(err_path_); }

 private:
  static std::string Read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }

  std::filesystem::path out_path_;
  std::filesystem::path err_path_;
  int saved_out_ = -1;
  int saved_err_ = -1;
  bool started_ = false;
};

/** Returns how many times part occurs in text. */
inline size_t CountOf(std::string_view text, std::string_view part) {
  size_t count = 0;
  for (size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + 1)) {
    ++count;
  }
  return count;
}

}  // namespace rex::test

#endif
