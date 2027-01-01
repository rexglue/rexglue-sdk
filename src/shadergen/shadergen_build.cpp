/**
 * @file        shadergen/shadergen_build.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen_build.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <fstream>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>

#include <rex/hash.h>

#include "codegen/file_io.h"
#include "dxc_tool.h"
#include "hlsl_translator.h"
#include "metal_tool.h"
#include "shadergen_shared.h"

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::codegen::PathToGenericUTF8;
using rex::xenos::ShaderContainerType;

/** One compile of a shader for a target. */
struct Job {
  size_t shader = 0;
  ShaderTarget target = ShaderTarget::kDXIL;
  bool no_alpha_test = false;
};

}  // namespace

const char* GetShaderTargetName(ShaderTarget target) {
  switch (target) {
    case ShaderTarget::kDXIL:
      return "dxil";
    case ShaderTarget::kSPIRV:
      return "spirv";
    case ShaderTarget::kMetal:
      return "metal";
  }
  return "";
}

rex::Result<std::vector<ShaderTarget>> ParseShaderTargets(const std::vector<std::string>& names) {
  bool dxil = false;
  bool spirv = false;
  bool metal = false;
  for (const std::string& name : names) {
    if (name == "dxil") {
      dxil = true;
    } else if (name == "spirv") {
      spirv = true;
    } else if (name == "metal") {
      metal = true;
    } else {
      return rex::Err<std::vector<ShaderTarget>>(
          rex::ErrorCategory::kConfig,
          std::format("the target '{}' is not known; the allowed targets are dxil, spirv, metal",
                      name));
    }
  }
  if (names.empty()) {
    dxil = true;
    spirv = true;
  }
  std::vector<ShaderTarget> targets;
  if (dxil) {
    targets.push_back(ShaderTarget::kDXIL);
  }
  if (spirv) {
    targets.push_back(ShaderTarget::kSPIRV);
  }
  if (metal) {
    targets.push_back(ShaderTarget::kMetal);
  }
  return targets;
}

std::vector<std::string> MakeCompileArguments(const rex::xenos::ShaderBindingLayout& layout,
                                              ShaderTarget target, ShaderContainerType type,
                                              const std::vector<fs::path>& include_directories,
                                              bool is_geometry_shader) {
  const bool vertex = type == ShaderContainerType::kVertex;
  if (target == ShaderTarget::kMetal) {
    const rex::xenos::MetalCompileArguments& chosen = layout.metal_compile;
    const char* minimum = chosen.sdk == "iphoneos"          ? "-mios-version-min"
                          : chosen.sdk == "iphonesimulator" ? "-mios-simulator-version-min"
                                                            : "-mmacosx-version-min";
    std::vector<std::string> arguments = {std::format("-std={}", chosen.standard),
                                          std::format("{}={}", minimum, chosen.minimum_os)};
    const std::vector<std::string>& fixed = GetMetalFixedArguments();
    arguments.insert(arguments.end(), fixed.begin(), fixed.end());
    arguments.push_back("-x");
    arguments.push_back("metal");
    for (const fs::path& directory : include_directories) {
      arguments.push_back("-I");
      arguments.push_back(PathToGenericUTF8(directory));
    }
    arguments.insert(arguments.end(), chosen.arguments.begin(), chosen.arguments.end());
    const std::vector<std::string>& stage =
        vertex ? chosen.vertex_arguments : chosen.pixel_arguments;
    arguments.insert(arguments.end(), stage.begin(), stage.end());
    return arguments;
  }
  const std::string& profile = vertex ? layout.vertex_profile : layout.pixel_profile;
  std::vector<std::string> arguments = {"-E", "main", "-T",
                                        is_geometry_shader ? "gs_6_0" : profile};
  for (const fs::path& directory : include_directories) {
    arguments.push_back("-I");
    arguments.push_back(PathToGenericUTF8(directory));
  }
  if (target == ShaderTarget::kSPIRV) {
    arguments.push_back("-spirv");
  }
  const rex::xenos::CompileArguments& chosen =
      target == ShaderTarget::kDXIL ? layout.dxil : layout.spirv;
  arguments.insert(arguments.end(), chosen.arguments.begin(), chosen.arguments.end());
  if (!is_geometry_shader) {
    const std::vector<std::string>& stage =
        vertex ? chosen.vertex_arguments : chosen.pixel_arguments;
    arguments.insert(arguments.end(), stage.begin(), stage.end());
  }
  return arguments;
}

namespace {

/** The longest one run of a compiler may take. */
constexpr std::chrono::minutes kCompileTimeout{10};

/** A folder for the files of one build, removed with its content when the build ends. */
class WorkFolder {
 public:
  explicit WorkFolder(const fs::path& parent) {
    static std::atomic<unsigned> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = fs::absolute(parent) / std::format("shadergen.{:x}.{}",
                                               static_cast<unsigned long long>(stamp),
                                               counter.fetch_add(1));
    std::error_code error;
    fs::create_directories(path_, error);
    created_ = !error && fs::is_directory(path_, error);
  }

  ~WorkFolder() {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  WorkFolder(const WorkFolder&) = delete;
  WorkFolder& operator=(const WorkFolder&) = delete;

  [[nodiscard]] bool IsCreated() const { return created_; }
  [[nodiscard]] const fs::path& GetPath() const { return path_; }

 private:
  fs::path path_;
  bool created_ = false;
};

bool WriteFile(const fs::path& path, std::string_view text) {
  std::ofstream out(path, std::ios::binary);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return static_cast<bool>(out);
}

}  // namespace

bool IsInside(const fs::path& path, const fs::path& folder) {
  const fs::path relative = path.lexically_normal().lexically_relative(folder.lexically_normal());
  return !relative.empty() && *relative.begin() != "..";
}

rex::Result<bool> ShaderInputs::Add(rex::u64 hash, const std::string& file,
                                    const std::string& text) {
  const rex::u64 text_hash = rex::HashXXH3(
      std::span<const rex::u8>(reinterpret_cast<const rex::u8*>(text.data()), text.size()));
  const auto [at, inserted] = entries_.try_emplace(hash, Entry{file, text.size(), text_hash});
  if (inserted) {
    return true;
  }
  if (at->second.text_size != text.size() || at->second.text_hash != text_hash) {
    return rex::Err<bool>(
        rex::ErrorCategory::kFormat,
        std::format("the files {} and {} have the hash {:016x} and different content",
                    at->second.file, file, hash));
  }
  return false;
}

rex::Result<void> CompileShaders(const BuildInput& input, BuildOutput& output) {
  const auto builds = [&input](ShaderTarget target) {
    return std::find(input.targets.begin(), input.targets.end(), target) != input.targets.end();
  };
  // A tool is searched for only when a target needs it.
  std::optional<DxcTool> dxc;
  output.dxc_version.clear();
  output.dxc_path.clear();
  if (builds(ShaderTarget::kDXIL) || builds(ShaderTarget::kSPIRV)) {
    auto found = FindDxc(input.dxc_directory);
    if (!found) {
      return rex::Err<void>(found.error());
    }
    dxc = std::move(*found);
    output.dxc_version = dxc->version;
    output.dxc_path = dxc->executable;
  }
  std::optional<MetalTool> metal;
  output.metal_version.clear();
  output.metal_path.clear();
  if (builds(ShaderTarget::kMetal)) {
    auto found = FindMetal(input.layout.metal_compile.sdk);
    if (!found) {
      return rex::Err<void>(found.error());
    }
    metal = std::move(*found);
    output.metal_version = metal->version;
    output.metal_path = metal->compiler;
  }

  std::vector<Job> jobs;
  for (size_t i = 0; i < input.shaders.size(); ++i) {
    for (ShaderTarget target : input.targets) {
      if (target == ShaderTarget::kMetal && input.shaders[i].is_geometry_shader) {
        continue;
      }
      jobs.push_back({i, target, false});
      if (input.shaders[i].alpha_test_variants) {
        jobs.push_back({i, target, true});
      }
    }
  }

  std::error_code error;
  fs::create_directories(input.work_directory, error);
  const WorkFolder work(input.work_directory);
  if (!work.IsCreated()) {
    return rex::Err<void>(rex::ErrorCategory::kIO, std::format("the folder {} cannot be created",
                                                               PathToGenericUTF8(work.GetPath())));
  }
  // The shaders are in one folder and the reference header in another, which comes last in the
  // include search. A file of an include directory wins over the header of the tool, and the
  // compiler does not find the header next to the shader first.
  const fs::path source_folder = work.GetPath() / "source";
  const fs::path header_folder = work.GetPath() / "header";
  const fs::path object_folder = work.GetPath() / "object";
  const fs::path precompiled_folder = work.GetPath() / "precompiled";
  for (const fs::path& folder : {source_folder, header_folder, object_folder, precompiled_folder}) {
    fs::create_directories(folder, error);
  }

  // The tool always serves the files of the reference header under their own names. A file of that
  // name in an include directory wins.
  for (const rex::xenos::ReferenceShaderFile& file : rex::xenos::GetReferenceShaderFiles()) {
    if (!WriteFile(header_folder / std::string(file.name), file.text)) {
      return rex::Err<void>(
          rex::ErrorCategory::kIO,
          std::format("the header cannot be written to {}", PathToGenericUTF8(header_folder)));
    }
  }
  auto shared = RenderSharedConstantsShader(input.layout);
  if (!shared) {
    return rex::Err<void>(shared.error());
  }
  if (!WriteFile(header_folder / std::string(rex::xenos::kSharedConstantsShaderName), *shared)) {
    return rex::Err<void>(rex::ErrorCategory::kIO, std::format("the header cannot be written to {}",
                                                               PathToGenericUTF8(header_folder)));
  }
  for (const BuildShader& shader : input.shaders) {
    const fs::path file = source_folder / (shader.name + ".hlsl");
    if (!WriteFile(file, shader.text)) {
      return rex::Err<void>(rex::ErrorCategory::kIO,
                            std::format("the shader {} cannot be written to {}", shader.name,
                                        PathToGenericUTF8(file)));
    }
  }

  struct Slot {
    bool ok = false;
    std::vector<rex::u8> object;
    std::string message;
    std::vector<fs::path> includes;
  };
  std::vector<Slot> slots(jobs.size());
  std::atomic<size_t> next{0};

  // The precompiled Metal types of each list of arguments, empty where the compiler made none.
  std::mutex precompiled_mutex;
  std::map<std::vector<std::string>, fs::path> precompiled_files;
  const auto get_precompiled = [&](const std::vector<std::string>& arguments) {
    const std::lock_guard<std::mutex> lock(precompiled_mutex);
    const auto [at, inserted] = precompiled_files.try_emplace(arguments);
    if (inserted) {
      const fs::path file =
          precompiled_folder / std::format("types.{}.pch", precompiled_files.size());
      if (PrecompileMetalTypes(*metal, arguments, file, kCompileTimeout)) {
        at->second = file;
      }
    }
    return at->second;
  };

  // The files of an object are removed by the thread that read them, not with the work folder.
  const auto remove_files = [](std::initializer_list<fs::path> files) {
    for (const fs::path& file : files) {
      std::error_code ignored;
      fs::remove(file, ignored);
    }
  };

  const auto work_loop = [&] {
    for (;;) {
      const size_t index = next.fetch_add(1);
      if (index >= jobs.size()) {
        return;
      }
      const Job& job = jobs[index];
      const BuildShader& shader = input.shaders[job.shader];
      const fs::path source = source_folder / (shader.name + ".hlsl");
      std::vector<std::string> arguments =
          MakeCompileArguments(input.layout, job.target, shader.type, input.include_directories,
                               shader.is_geometry_shader);
      arguments.push_back("-I");
      arguments.push_back(PathToGenericUTF8(header_folder));
      if (job.no_alpha_test) {
        arguments.push_back("-D");
        arguments.emplace_back(rex::gpu::HLSLShaderTranslator::kNoAlphaTestDefine);
      }
      const std::string stem = std::format("{}.{}{}", shader.name, GetShaderTargetName(job.target),
                                           job.no_alpha_test ? ".no_alpha_test" : "");
      DxcOutput result;
      const char* tool_name = "dxc";
      if (job.target == ShaderTarget::kMetal) {
        tool_name = "the Metal compiler";
        MetalRequest request;
        request.source = source;
        request.precompiled = get_precompiled(arguments);
        request.arguments = std::move(arguments);
        request.object = object_folder / (stem + ".air");
        request.library = object_folder / (stem + ".metallib");
        request.dependencies = object_folder / (stem + ".d");
        MetalOutput compiled = RunMetal(*metal, request, kCompileTimeout);
        remove_files({request.object, request.library, request.dependencies});
        result.ok = compiled.ok;
        result.object = std::move(compiled.library);
        result.diagnostics = std::move(compiled.diagnostics);
        result.includes = std::move(compiled.includes);
      } else {
        DxcRequest request;
        request.source = source;
        request.arguments = std::move(arguments);
        request.object = object_folder / (stem + ".obj");
        request.dependencies = object_folder / (stem + ".d");
        result = RunDxc(*dxc, request, kCompileTimeout);
        remove_files({request.object, request.dependencies});
      }
      Slot& slot = slots[index];
      slot.ok = result.ok;
      slot.object = std::move(result.object);
      for (const fs::path& include : result.includes) {
        const fs::path absolute = fs::absolute(include);
        if (!IsInside(absolute, work.GetPath())) {
          slot.includes.push_back(absolute.lexically_normal());
        }
      }
      if (!result.ok) {
        slot.message =
            std::format("{} {}{}: {}", shader.name, GetShaderTargetName(job.target),
                        job.no_alpha_test ? " without the alpha test" : "",
                        result.diagnostics.empty()
                            ? std::format("{} reported a failure without a message", tool_name)
                            : result.diagnostics);
        while (!slot.message.empty() &&
               (slot.message.back() == '\n' || slot.message.back() == '\r')) {
          slot.message.pop_back();
        }
      }
    }
  };

  const size_t thread_count = std::max<size_t>(
      1, std::min<size_t>(std::thread::hardware_concurrency(), std::max<size_t>(jobs.size(), 1)));
  std::vector<std::thread> threads;
  for (size_t i = 1; i < thread_count; ++i) {
    threads.emplace_back(work_loop);
  }
  work_loop();
  for (std::thread& thread : threads) {
    thread.join();
  }

  output.includes.clear();
  for (const Slot& slot : slots) {
    output.includes.insert(slot.includes.begin(), slot.includes.end());
  }
  output.shaders.clear();
  output.failures.clear();
  std::vector<bool> failed(input.shaders.size(), false);
  for (size_t i = 0; i < jobs.size(); ++i) {
    if (!slots[i].ok) {
      failed[jobs[i].shader] = true;
      output.failures.push_back(std::move(slots[i].message));
    }
  }
  std::vector<size_t> order(input.shaders.size());
  for (size_t i = 0; i < order.size(); ++i) {
    order[i] = i;
  }
  std::sort(order.begin(), order.end(),
            [&](size_t a, size_t b) { return input.shaders[a].hash < input.shaders[b].hash; });
  for (size_t shader_index : order) {
    if (failed[shader_index]) {
      continue;
    }
    CompiledShader compiled;
    compiled.hash = input.shaders[shader_index].hash;
    compiled.type = input.shaders[shader_index].type;
    compiled.vertex_buffer_inputs = input.shaders[shader_index].vertex_buffer_inputs;
    compiled.is_geometry_shader = input.shaders[shader_index].is_geometry_shader;
    compiled.fetch_constant_textures = input.shaders[shader_index].fetch_constant_textures;
    compiled.cube_textures = input.shaders[shader_index].cube_textures;
    for (size_t i = 0; i < jobs.size(); ++i) {
      if (jobs[i].shader != shader_index) {
        continue;
      }
      std::vector<rex::u8>* object = nullptr;
      switch (jobs[i].target) {
        case ShaderTarget::kDXIL:
          object = jobs[i].no_alpha_test ? &compiled.dxil_no_alpha_test : &compiled.dxil;
          break;
        case ShaderTarget::kSPIRV:
          object = jobs[i].no_alpha_test ? &compiled.spirv_no_alpha_test : &compiled.spirv;
          break;
        case ShaderTarget::kMetal:
          object = jobs[i].no_alpha_test ? &compiled.metal_no_alpha_test : &compiled.metal;
          break;
      }
      *object = std::move(slots[i].object);
    }
    output.shaders.push_back(std::move(compiled));
  }
  std::sort(output.failures.begin(), output.failures.end());
  return {};
}

}  // namespace rexglue::cli
