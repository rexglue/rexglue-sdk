/**
 * @file        shadergen/dxc_tool.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "dxc_tool.h"

#include <cctype>
#include <format>
#include <fstream>
#include <iterator>

#include <rex/platform/process.h>
#include <rex/string/text.h>

#include "codegen/file_io.h"
#include "run_process.h"

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::codegen::PathToGenericUTF8;

#ifdef _WIN32
constexpr const char* kExecutableName = "dxc.exe";
constexpr const char* kSdkFolder = "Bin";
constexpr char kPathSeparator = ';';
#else
constexpr const char* kExecutableName = "dxc";
constexpr const char* kSdkFolder = "bin";
constexpr char kPathSeparator = ':';
#endif

constexpr std::chrono::seconds kVersionTimeout{30};

std::string Trim(std::string text) {
  const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!text.empty() && is_space(static_cast<unsigned char>(text.back()))) {
    text.pop_back();
  }
  size_t first = 0;
  while (first < text.size() && is_space(static_cast<unsigned char>(text[first]))) {
    ++first;
  }
  return text.substr(first);
}

}  // namespace

rex::Result<DxcTool> FindDxc(const fs::path& directory) {
  struct Place {
    std::string description;
    fs::path file;
  };
  std::vector<Place> places;
  if (!directory.empty()) {
    places.push_back({std::format("the directory given ({})", PathToGenericUTF8(directory)),
                      directory / kExecutableName});
  }
  if (const auto sdk = rex::platform::GetEnvironmentValue("VULKAN_SDK"); sdk && !sdk->empty()) {
    places.push_back({std::format("VULKAN_SDK ({})", *sdk),
                      rex::string::to_path(*sdk) / kSdkFolder / kExecutableName});
  } else {
    places.push_back({"VULKAN_SDK (not set)", fs::path()});
  }
  if (const auto path = rex::platform::GetEnvironmentValue("PATH"); path && !path->empty()) {
    size_t start = 0;
    while (start <= path->size()) {
      const size_t end = path->find(kPathSeparator, start);
      const std::string folder =
          path->substr(start, end == std::string::npos ? std::string::npos : end - start);
      if (!folder.empty()) {
        places.push_back(
            {std::format("the path ({})", folder), rex::string::to_path(folder) / kExecutableName});
      }
      if (end == std::string::npos) {
        break;
      }
      start = end + 1;
    }
  } else {
    places.push_back({"the path (not set)", fs::path()});
  }

  std::string searched;
  for (const Place& place : places) {
    if (place.file.empty()) {
      searched += std::format("  {}: skipped\n", place.description);
      continue;
    }
    std::error_code error;
    if (!fs::is_regular_file(place.file, error)) {
      searched +=
          std::format("  {}: {} is not there\n", place.description, PathToGenericUTF8(place.file));
      continue;
    }
    const ProcessResult run = RunProcess(place.file, {"--version"}, kVersionTimeout);
    if (!run.started) {
      searched += std::format("  {}: {}\n", place.description, run.error);
      continue;
    }
    if (run.timed_out || run.crashed || run.status != 0) {
      searched += std::format("  {}: {} did not report its version\n", place.description,
                              PathToGenericUTF8(place.file));
      continue;
    }
    DxcTool tool;
    tool.executable = place.file;
    tool.version = Trim(run.output);
    return tool;
  }
  return rex::Err<DxcTool>(
      rex::ErrorCategory::kNotFound,
      std::format("the dxc executable was not found; the places searched, in order:\n{}",
                  searched));
}

std::vector<fs::path> ParseDependencies(std::string_view text) {
  // The first colon followed by white space ends the target, which keeps the colon of a
  // Windows volume letter out of it.
  size_t at = 0;
  for (; at < text.size(); ++at) {
    if (text[at] == ':' &&
        (at + 1 == text.size() || std::isspace(static_cast<unsigned char>(text[at + 1])))) {
      ++at;
      break;
    }
  }
  std::vector<fs::path> files;
  std::string current;
  const auto flush = [&] {
    if (!current.empty()) {
      files.push_back(rex::string::to_path(current));
      current.clear();
    }
  };
  for (; at < text.size(); ++at) {
    const char c = text[at];
    if (c == '\\' && at + 1 < text.size()) {
      const char next = text[at + 1];
      if (next == ' ') {
        current += ' ';
        ++at;
        continue;
      }
      if (next == '\n' || (next == '\r' && at + 2 < text.size() && text[at + 2] == '\n')) {
        at += next == '\r' ? 2 : 1;
        flush();
        continue;
      }
    }
    if (std::isspace(static_cast<unsigned char>(c))) {
      flush();
    } else {
      current += c;
    }
  }
  flush();
  return files;
}

namespace {

/** States why a finished process did not succeed, or returns an empty string. */
std::string DescribeFailure(const ProcessResult& run, std::chrono::milliseconds timeout) {
  if (!run.started) {
    return run.error;
  }
  if (run.timed_out) {
    return std::format("dxc did not finish within {} seconds and was stopped\n{}",
                       std::chrono::duration_cast<std::chrono::seconds>(timeout).count(),
                       run.output);
  }
  if (run.crashed) {
    return std::format("dxc crashed with status {}\n{}", run.status, run.output);
  }
  if (run.status != 0) {
    return run.output.empty()
               ? std::format("dxc exited with status {} and printed nothing", run.status)
               : run.output;
  }
  return {};
}

}  // namespace

DxcOutput RunDxc(const DxcTool& tool, const DxcRequest& request,
                 std::chrono::milliseconds timeout) {
  DxcOutput output;
  std::vector<std::string> arguments;
  arguments.push_back(PathToGenericUTF8(request.source));
  arguments.insert(arguments.end(), request.arguments.begin(), request.arguments.end());

  // dxc writes only the dependency file when -MF is given, so the object and the included files
  // come from two runs of the same command line.
  std::vector<std::string> compile = arguments;
  compile.push_back("-Fo");
  compile.push_back(PathToGenericUTF8(request.object));
  const ProcessResult compiled = RunProcess(tool.executable, compile, timeout);
  output.diagnostics = DescribeFailure(compiled, timeout);
  if (!output.diagnostics.empty()) {
    return output;
  }
  std::ifstream object(request.object, std::ios::binary);
  output.object.assign(std::istreambuf_iterator<char>(object), std::istreambuf_iterator<char>());
  if (output.object.empty()) {
    output.diagnostics =
        std::format("dxc exited with status 0 but wrote no object\n{}", compiled.output);
    return output;
  }

  std::vector<std::string> depend = arguments;
  depend.push_back("-MF");
  depend.push_back(PathToGenericUTF8(request.dependencies));
  const ProcessResult listed = RunProcess(tool.executable, depend, timeout);
  output.diagnostics = DescribeFailure(listed, timeout);
  if (!output.diagnostics.empty()) {
    return output;
  }
  std::ifstream dependencies(request.dependencies, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(dependencies)),
                         std::istreambuf_iterator<char>());
  output.includes = ParseDependencies(text);
  output.diagnostics = compiled.output;
  output.ok = true;
  return output;
}

}  // namespace rexglue::cli
