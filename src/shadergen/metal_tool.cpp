/**
 * @file        shadergen/metal_tool.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "metal_tool.h"

#include <cctype>
#include <format>
#include <fstream>
#include <iterator>
#include <string_view>

#include <rex/string/text.h>

#include "codegen/file_io.h"
#include "dxc_tool.h"
#include "run_process.h"

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::codegen::PathToGenericUTF8;

#ifdef __APPLE__

constexpr const char* kXcrun = "/usr/bin/xcrun";
constexpr std::chrono::seconds kVersionTimeout{60};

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

/** Runs xcrun for a query and returns what it printed, or an error with the reason. */
rex::Result<std::string> Query(const std::string& sdk, const std::vector<std::string>& query) {
  std::vector<std::string> arguments = {"-sdk", sdk};
  arguments.insert(arguments.end(), query.begin(), query.end());
  std::string command = "xcrun";
  for (const std::string& argument : arguments) {
    command += ' ' + argument;
  }
  const ProcessResult run = RunProcess(kXcrun, arguments, kVersionTimeout);
  std::string reason;
  if (!run.started) {
    reason = run.error;
  } else if (run.timed_out) {
    reason = "it did not finish";
  } else if (run.crashed || run.status != 0) {
    reason = Trim(run.output);
  } else if (Trim(run.output).empty()) {
    reason = "it printed nothing";
  } else {
    return Trim(run.output);
  }
  return rex::Err<std::string>(
      rex::ErrorCategory::kNotFound,
      std::format("the Metal compiler was not found; `{}` failed: {}", command, reason));
}

#endif  // __APPLE__

/** States why a finished process did not succeed, or returns an empty string. */
std::string DescribeFailure(std::string_view name, const ProcessResult& run,
                            std::chrono::milliseconds timeout) {
  if (!run.started) {
    return run.error;
  }
  if (run.timed_out) {
    return std::format("{} did not finish within {} seconds and was stopped\n{}", name,
                       std::chrono::duration_cast<std::chrono::seconds>(timeout).count(),
                       run.output);
  }
  if (run.crashed) {
    return std::format("{} crashed with status {}\n{}", name, run.status, run.output);
  }
  if (run.status != 0) {
    return run.output.empty()
               ? std::format("{} exited with status {} and printed nothing", name, run.status)
               : run.output;
  }
  return {};
}

bool Succeeded(const ProcessResult& run) {
  return run.started && !run.timed_out && !run.crashed && run.status == 0;
}

/** Reports whether a path is inside a folder, comparing the paths as written. */
bool IsInside(const fs::path& path, const fs::path& folder) {
  const fs::path relative = path.lexically_normal().lexically_relative(folder.lexically_normal());
  return !relative.empty() && *relative.begin() != "..";
}

/** The folder of the toolchain that holds a compiler at usr/bin, or empty. */
fs::path GetToolchainFolder(const fs::path& compiler) {
  const fs::path bin = compiler.parent_path();
  if (bin.filename() != "bin" || bin.parent_path().filename() != "usr") {
    return {};
  }
  return bin.parent_path().parent_path();
}

/** The header of a precompiled file. Each line makes the compiler build one texture type. */
constexpr std::string_view kMetalTypesHeader =
    "#include <metal_stdlib>\n"
    "static_assert(sizeof(metal::texture2d<float>) != 0, \"\");\n"
    "static_assert(sizeof(metal::texture3d<float>) != 0, \"\");\n"
    "static_assert(sizeof(metal::texturecube<float>) != 0, \"\");\n"
    "static_assert(sizeof(metal::texture2d_array<float>) != 0, \"\");\n"
    "static_assert(sizeof(metal::texture2d<uint>) != 0, \"\");\n"
    "static_assert(sizeof(metal::texture3d<uint>) != 0, \"\");\n"
    "static_assert(sizeof(metal::texture2d_array<uint>) != 0, \"\");\n";

/** The header that PrecompileMetalTypes writes for a precompiled file. */
fs::path GetPrecompiledHeader(fs::path precompiled) {
  return precompiled.replace_extension(".h");
}

}  // namespace

const std::vector<std::string>& GetMetalFixedArguments() {
  static const std::vector<std::string> kArguments = {"-fmetal-math-mode=safe", "-ffp-contract=off",
                                                      "-fpreserve-invariance"};
  return kArguments;
}

rex::Result<MetalTool> FindMetal(const std::string& sdk) {
#ifdef __APPLE__
  MetalTool tool;
  tool.sdk = sdk;
  auto compiler = Query(sdk, {"--find", "metal"});
  if (!compiler) {
    return rex::Err<MetalTool>(compiler.error());
  }
  tool.compiler = rex::string::to_path(*compiler);
  auto linker = Query(sdk, {"--find", "metallib"});
  if (!linker) {
    return rex::Err<MetalTool>(linker.error());
  }
  tool.linker = rex::string::to_path(*linker);
  auto sdk_path = Query(sdk, {"--show-sdk-path"});
  if (!sdk_path) {
    return rex::Err<MetalTool>(sdk_path.error());
  }
  tool.sdk_path = rex::string::to_path(*sdk_path);
  auto version = Query(sdk, {"metal", "--version"});
  if (!version) {
    return rex::Err<MetalTool>(version.error());
  }
  tool.version = version->substr(0, version->find('\n'));
  tool.version += " (";
  for (const std::string& argument : GetMetalFixedArguments()) {
    tool.version += (tool.version.back() == '(' ? "" : " ") + argument;
  }
  tool.version += ')';
  return tool;
#else
  (void)sdk;
  return rex::Err<MetalTool>(
      rex::ErrorCategory::kNotFound,
      "the metal target needs Apple's Metal compiler, which runs on macOS only; build this target "
      "on a Mac with Xcode");
#endif
}

bool PrecompileMetalTypes(const MetalTool& tool, const std::vector<std::string>& arguments,
                          const fs::path& output, std::chrono::milliseconds timeout) {
  const fs::path header = GetPrecompiledHeader(output);
  {
    std::ofstream file(header, std::ios::binary);
    file << kMetalTypesHeader;
    if (!file) {
      return false;
    }
  }
  std::vector<std::string> compile = {"-isysroot", PathToGenericUTF8(tool.sdk_path)};
  compile.insert(compile.end(), arguments.begin(), arguments.end());
  for (const std::string& argument :
       {std::string("-x"), std::string("metal-header"), PathToGenericUTF8(header),
        std::string("-o"), PathToGenericUTF8(output)}) {
    compile.push_back(argument);
  }
  std::error_code error;
  return Succeeded(RunProcess(tool.compiler, compile, timeout)) &&
         fs::is_regular_file(output, error);
}

MetalOutput RunMetal(const MetalTool& tool, const MetalRequest& request,
                     std::chrono::milliseconds timeout) {
  MetalOutput output;
  const auto compile_with = [&](const fs::path& precompiled) {
    // The SDK folder, which xcrun gives the compiler in SDKROOT.
    std::vector<std::string> compile = {"-isysroot", PathToGenericUTF8(tool.sdk_path)};
    compile.insert(compile.end(), request.arguments.begin(), request.arguments.end());
    if (!precompiled.empty()) {
      compile.push_back("-include-pch");
      compile.push_back(PathToGenericUTF8(precompiled));
    }
    compile.push_back(
        std::format("-ffile-prefix-map={}=.", PathToGenericUTF8(request.source.parent_path())));
    for (const std::string& argument :
         {std::string("-c"), PathToGenericUTF8(request.source), std::string("-o"),
          PathToGenericUTF8(request.object), std::string("-MMD"), std::string("-MF"),
          PathToGenericUTF8(request.dependencies)}) {
      compile.push_back(argument);
    }
    return RunProcess(tool.compiler, compile, timeout);
  };
  ProcessResult compiled = compile_with(request.precompiled);
  if (!request.precompiled.empty() && !Succeeded(compiled)) {
    compiled = compile_with({});
  }
  output.diagnostics = DescribeFailure("the Metal compiler", compiled, timeout);
  if (!output.diagnostics.empty()) {
    return output;
  }

  const ProcessResult linked = RunProcess(
      tool.linker, {PathToGenericUTF8(request.object), "-o", PathToGenericUTF8(request.library)},
      timeout);
  output.diagnostics = DescribeFailure("metallib", linked, timeout);
  if (!output.diagnostics.empty()) {
    return output;
  }
  std::ifstream library(request.library, std::ios::binary);
  output.library.assign(std::istreambuf_iterator<char>(library), std::istreambuf_iterator<char>());
  if (output.library.empty()) {
    output.diagnostics =
        std::format("metallib exited with status 0 but wrote no library\n{}", linked.output);
    return output;
  }

  std::ifstream dependencies(request.dependencies, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(dependencies)),
                         std::istreambuf_iterator<char>());
  const fs::path toolchain = GetToolchainFolder(tool.compiler);
  const fs::path precompiled_header =
      request.precompiled.empty() ? fs::path() : GetPrecompiledHeader(request.precompiled);
  for (fs::path& include : ParseDependencies(text)) {
    if (include == request.source || include == precompiled_header ||
        (!toolchain.empty() && IsInside(include, toolchain))) {
      continue;
    }
    output.includes.push_back(std::move(include));
  }
  output.diagnostics = compiled.output + linked.output;
  output.ok = true;
  return output;
}

}  // namespace rexglue::cli
