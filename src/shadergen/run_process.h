/**
 * @file        shadergen/run_process.h
 * @brief       Runs an executable to its end and captures what it prints
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace rexglue::cli {

/** How a process ended. */
struct ProcessResult {
  /** False when the process could not be started, and `error` gives the reason. */
  bool started = false;
  /** The process was killed because it ran longer than the time allowed. */
  bool timed_out = false;
  /** The process was ended by a signal, or on Windows by an exception. */
  bool crashed = false;
  /** The exit status, or the signal number or exception code when the process crashed. */
  long status = 0;
  /** Everything the process wrote to its standard output and its standard error, in order. */
  std::string output;
  /** Why the process could not be started. */
  std::string error;
};

/**
 * Starts an executable, waits for it and captures its output. The process gets no standard input.
 *
 * The SDK has a helper that starts a process (`rex::platform::Relaunch`), but it detaches and
 * neither waits nor captures, so the tool has this one.
 *
 * @param executable The executable to start.
 * @param arguments The arguments after the executable, UTF-8.
 * @param timeout The longest the process may run before it is killed.
 * @return How the process ended.
 */
[[nodiscard]] ProcessResult RunProcess(const std::filesystem::path& executable,
                                       const std::vector<std::string>& arguments,
                                       std::chrono::milliseconds timeout);

/**
 * States why a finished process did not succeed, or returns an empty string.
 *
 * @param name What the messages call the process.
 */
[[nodiscard]] std::string DescribeFailure(std::string_view name, const ProcessResult& run,
                                          std::chrono::milliseconds timeout);

}  // namespace rexglue::cli
