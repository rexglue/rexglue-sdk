/**
 * @file        shadergen/manifest_shaders.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "manifest_shaders.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <sstream>

#include <rex/string/text.h>

#include "codegen/output_stamp.h"
#include "codegen/file_io.h"
#include "shadergen_cache.h"
#include "shadergen_shared.h"

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::codegen::PathToGenericUTF8;

/** What the last build stored. */
struct Stamp {
  std::string fingerprint;
  std::vector<fs::path> includes;
};

std::optional<Stamp> LoadStamp(const fs::path& path) {
  std::ifstream in(path);
  if (!in) {
    return std::nullopt;
  }
  Stamp stamp;
  if (!std::getline(in, stamp.fingerprint) || stamp.fingerprint.empty()) {
    return std::nullopt;
  }
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty()) {
      stamp.includes.push_back(rex::string::to_path(line));
    }
  }
  return stamp;
}

bool SaveStamp(const fs::path& path, const Stamp& stamp) {
  std::ofstream out(path, std::ios::binary);
  out << stamp.fingerprint << '\n';
  for (const fs::path& include : stamp.includes) {
    out << PathToGenericUTF8(include) << '\n';
  }
  return static_cast<bool>(out);
}

std::vector<fs::path> ListShaderFiles(const fs::path& input) {
  std::vector<fs::path> files;
  if (fs::is_directory(input)) {
    for (const auto& entry : fs::recursive_directory_iterator(input)) {
      if (entry.is_regular_file()) {
        files.push_back(entry.path());
      }
    }
  } else {
    files.push_back(input);
  }
  std::sort(files.begin(), files.end());
  return files;
}

/** The input folder and every folder under it. A file added to one changes its timestamp. */
std::vector<fs::path> ListShaderFolders(const fs::path& input) {
  std::vector<fs::path> folders;
  if (fs::is_directory(input)) {
    folders.push_back(input);
    for (const auto& entry : fs::recursive_directory_iterator(input)) {
      if (entry.is_directory()) {
        folders.push_back(entry.path());
      }
    }
  }
  return folders;
}

std::vector<fs::path> SortedUnique(std::vector<fs::path> paths) {
  std::sort(paths.begin(), paths.end());
  paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
  return paths;
}

std::string Join(const std::vector<std::string>& values) {
  std::string text;
  for (const std::string& value : values) {
    text += value;
    text += '\n';
  }
  return text;
}

}  // namespace

rex::Result<ManifestShadersResult> BuildManifestShaders(const rex::codegen::ShadersConfig& config,
                                                        const fs::path& manifest_dir,
                                                        const std::string& tool_version,
                                                        rex::u32 cache_format,
                                                        rex::u32 translator_revision,
                                                        const ShaderBuildHooks& hooks, bool force) {
  ShaderBuildJob job;
  job.input = manifest_dir / rex::string::to_path(config.input);
  job.output = manifest_dir / rex::string::to_path(config.out_directory_path);
  if (!config.layout.empty()) {
    job.layout = manifest_dir / rex::string::to_path(config.layout);
  }
  for (const std::string& directory : config.include_directories) {
    job.include_directories.push_back(manifest_dir / rex::string::to_path(directory));
  }
  job.targets = config.targets;
  if (!config.dxc_directory.empty()) {
    job.dxc_directory = manifest_dir / rex::string::to_path(config.dxc_directory);
  }

  std::error_code error;
  if (!fs::exists(job.input, error)) {
    return rex::Err<ManifestShadersResult>(
        rex::ErrorCategory::kConfig,
        std::format("[shaders].input '{}' does not exist", PathToGenericUTF8(job.input)));
  }
  if (!config.layout.empty() && !fs::is_regular_file(job.layout, error)) {
    return rex::Err<ManifestShadersResult>(
        rex::ErrorCategory::kConfig,
        std::format("[shaders].layout '{}' is not a file", PathToGenericUTF8(job.layout)));
  }

  const auto targets = ParseShaderTargets(job.targets);
  if (!targets) {
    return rex::Err<ManifestShadersResult>(targets.error());
  }
  auto targets_of_system = *targets;
  std::vector<std::string> target_names = job.targets;
  if (!hooks.has_metal && std::erase(targets_of_system, ShaderTarget::kMetal) != 0) {
    job.skip_metal = true;
    std::erase(target_names, "metal");
  }
  const auto builds = [&targets_of_system](ShaderTarget target) {
    return std::find(targets_of_system.begin(), targets_of_system.end(), target) !=
           targets_of_system.end();
  };
  // The version of a compiler is part of the stamp only when a target runs it.
  std::string dxc_version;
  if (builds(ShaderTarget::kDXIL) || builds(ShaderTarget::kSPIRV)) {
    auto version = hooks.get_dxc_version(job.dxc_directory);
    if (!version) {
      return rex::Err<ManifestShadersResult>(version.error());
    }
    dxc_version = std::move(*version);
  }
  std::string metal_version;
  if (builds(ShaderTarget::kMetal)) {
    auto version = hooks.get_metal_version(job);
    if (!version) {
      return rex::Err<ManifestShadersResult>(version.error());
    }
    metal_version = "metal " + *version;
  }

  std::vector<std::string> flags = {tool_version,
                                    std::format("cache format {}", cache_format),
                                    std::format("translator revision {}", translator_revision),
                                    dxc_version,
                                    metal_version,
                                    Join(target_names)};
  for (const fs::path& directory : job.include_directories) {
    flags.push_back(PathToGenericUTF8(directory));
  }

  std::vector<fs::path> inputs = ListShaderFiles(job.input);
  if (!job.layout.empty()) {
    inputs.push_back(job.layout);
  }
  const size_t fixed_inputs = inputs.size();

  const fs::path cache_path = job.output / kShaderCacheFileName;
  const fs::path stamp_path = job.output / kShaderCacheStampFileName;

  const auto fingerprint_of = [&](const std::vector<fs::path>& includes) {
    std::vector<fs::path> all = inputs;
    all.resize(fixed_inputs);
    all.insert(all.end(), includes.begin(), includes.end());
    all = SortedUnique(std::move(all));
    return rex::codegen::ComputeInputFingerprint(all, tool_version, flags);
  };

  ManifestShadersResult result;
  result.cache_source = cache_path;

  const std::optional<Stamp> previous = LoadStamp(stamp_path);
  if (!force && previous && previous->fingerprint == fingerprint_of(previous->includes) &&
      fs::exists(cache_path, error) && fs::exists(job.output / kShaderCacheDXILFileName, error) &&
      fs::exists(job.output / kShaderCacheSPIRVFileName, error) &&
      fs::exists(job.output / kShaderCacheMetalFileName, error) &&
      fs::exists(job.output / kSharedConstantsHeaderFileName, error)) {
    result.built = false;
    result.inputs = SortedUnique([&] {
      std::vector<fs::path> all = inputs;
      all.insert(all.end(), previous->includes.begin(), previous->includes.end());
      const std::vector<fs::path> folders = ListShaderFolders(job.input);
      all.insert(all.end(), folders.begin(), folders.end());
      return all;
    }());
    return result;
  }

  fs::create_directories(job.output, error);
  if (error) {
    return rex::Err<ManifestShadersResult>(
        rex::ErrorCategory::kIO,
        std::format("the folder {} cannot be created", PathToGenericUTF8(job.output)));
  }
  // A build that stops part way leaves files that an old stamp can match.
  fs::remove(stamp_path, error);
  if (error) {
    return rex::Err<ManifestShadersResult>(
        rex::ErrorCategory::kIO,
        std::format("the stamp {} cannot be removed", PathToGenericUTF8(stamp_path)));
  }
  const std::string before_build = fingerprint_of({});
  ShaderBuildReport report;
  if (auto built = hooks.build(job, report); !built) {
    return rex::Err<ManifestShadersResult>(built.error());
  }

  Stamp stamp;
  stamp.includes.assign(report.includes.begin(), report.includes.end());
  stamp.fingerprint = fingerprint_of(stamp.includes);
  // The cache can hold the old content of an input that changed, so it gets no stamp.
  if (fingerprint_of({}) == before_build && !SaveStamp(stamp_path, stamp)) {
    return rex::Err<ManifestShadersResult>(
        rex::ErrorCategory::kIO,
        std::format("the stamp cannot be written to {}", PathToGenericUTF8(stamp_path)));
  }

  result.built = true;
  inputs.insert(inputs.end(), stamp.includes.begin(), stamp.includes.end());
  const std::vector<fs::path> folders = ListShaderFolders(job.input);
  inputs.insert(inputs.end(), folders.begin(), folders.end());
  result.inputs = SortedUnique(std::move(inputs));
  return result;
}

std::string RenderShadersCMake(const std::optional<fs::path>& cache_source) {
  std::string text =
      "# Auto-generated by rexglue codegen - DO NOT EDIT\n"
      "#\n"
      "# The source that holds the shader cache of the [shaders] manifest section, or nothing.\n\n"
      "# cmake-format: off\n";
  if (cache_source) {
    const fs::path folder = cache_source->parent_path();
    text += std::format("set(REXGLUE_SHADER_CACHE_SOURCE \"${{CMAKE_CURRENT_LIST_DIR}}/{}\")\n",
                        PathToGenericUTF8(*cache_source));
    text += "set(_rexglue_shader_cache_files";
    for (const char* name : {kShaderCacheDXILFileName, kShaderCacheSPIRVFileName,
                             kShaderCacheMetalFileName, kSharedConstantsHeaderFileName}) {
      text +=
          std::format("\n    \"${{CMAKE_CURRENT_LIST_DIR}}/{}\"", PathToGenericUTF8(folder / name));
    }
    text += "\n)\n";
  } else {
    text += "set(REXGLUE_SHADER_CACHE_SOURCE)\nset(_rexglue_shader_cache_files)\n";
  }
  text += "# cmake-format: on\n";
  return text;
}

}  // namespace rexglue::cli
