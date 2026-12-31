#include "codegen_command.h"
#include "../ui/progress.h"
#include "../ui/ui.h"
#include "project_scan.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <CLI/CLI.hpp>
#include <format>

#include "codegen/manifest.h"
#include "codegen/file_io.h"
#include "shadergen/dxc_tool.h"
#include "shadergen/hlsl_translator.h"
#include "shadergen/manifest_shaders.h"
#include "shadergen/metal_tool.h"
#include "shadergen/shadergen_cache.h"
#include "shadergen/shadergen_layout.h"
#include "shadergen_command.h"
#include "codegen/project_recompiler.h"
#include "codegen/tool_runtime.h"
#include <rex/logging/log_category.h>
#include "rexglue/log_categories.h"
#include <rex/version.h>

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::codegen::PathToGenericUTF8;

constexpr std::string_view kXD3DModuleName = "rexgpu-xd3d";
constexpr std::string_view kProgramModulesFileName = "program_modules.txt";

/** True when the list of program modules that the project build wrote contains the name. */
bool HasProgramModule(const fs::path& output_dir, std::string_view name) {
  std::ifstream file(output_dir / kProgramModulesFileName);
  std::string line;
  while (std::getline(file, line)) {
    if (line == name) {
      return true;
    }
  }
  return false;
}

void EmitManualReview(std::span<const SourceWarning> warnings, std::string_view header) {
  if (warnings.empty())
    return;
  std::vector<ui::ManualReviewRow> rows;
  rows.reserve(warnings.size());
  for (const auto& w : warnings) {
    rows.push_back(
        {std::format("{}:{}", PathToGenericUTF8(w.file), w.line_number), w.detail, w.hint});
  }
  ui::ManualReviewList(std::string(header), rows);
}

void ReportStaleIncludes(const fs::path& manifest_path,
                         const rex::codegen::ProjectRecompiler& recompiler) {
  std::unordered_set<std::string> written(recompiler.GetWrittenFiles().begin(),
                                          recompiler.GetWrittenFiles().end());
  std::unordered_set<std::string> removed;
  for (const auto& f : recompiler.GetDeletedFiles()) {
    if (!written.contains(f)) {
      removed.insert(f);
    }
  }
  if (removed.empty())
    return;

  auto matches = ScanStaleIncludes(manifest_path.parent_path() / "src", removed);
  EmitManualReview(matches,
                   std::format("{} source file(s) reference headers no longer emitted by codegen:",
                               matches.size()));
}

[[nodiscard]] Result<void> RecompileProject(const fs::path& manifest_path, const CLIContext& ctx,
                                            const std::vector<std::string>& targets,
                                            bool ignore_stamp, const rex::codegen::Limits& limits,
                                            const fs::path& depfile,
                                            const std::vector<fs::path>& extra_inputs, u32 threads,
                                            bool has_xd3d_driver) {
  auto manifest = rex::codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    return Err<void>(rex::ErrorCategory::kConfig, "Failed to load manifest");
  }
  std::string title = std::format("Recompiling {}", manifest->project_name);
  rex::codegen::ProjectRecompiler recompiler(std::move(*manifest));
  ui::ProgressView progress(title);
  rex::codegen::ProjectRecompilerOptions opts{
      .targets = targets,
      .force = ctx.generate_despite_errors,
      .reporter = &progress,
      .ignore_stamp = ignore_stamp,
      .limits = limits,
      .threads = threads,
      .depfile = depfile,
      .extra_inputs = extra_inputs,
      .sdk_version = REXGLUE_VERSION_STRING,
      .has_xd3d_driver = has_xd3d_driver,
      .tools = ctx.tools,
  };
  auto result = recompiler.Run(opts);
  if (!result)
    return result;

  ReportStaleIncludes(manifest_path, recompiler);
  REXGLUE_INFO("Codegen summary: {} written, {} unchanged, {} deleted, {} module(s) up to date",
               recompiler.GetWrittenFiles().size(), recompiler.GetUnchangedFiles().size(),
               recompiler.GetDeletedFiles().size(), recompiler.GetSkippedModules().size());
  return rex::Ok();
}

struct ManifestSummary {
  std::string project_name;
  std::string sdk_version;
  std::string entrypoint_out_dir;
  std::size_t module_count = 0;
  std::optional<rex::codegen::ShadersConfig> shaders;
};

[[nodiscard]] rex::Result<ManifestSummary> LoadManifestSummary(const fs::path& manifest_path) {
  auto manifest = rex::codegen::ManifestConfig::Load(manifest_path);
  if (!manifest) {
    return Err<ManifestSummary>(rex::ErrorCategory::kConfig, "Failed to load manifest");
  }
  return rex::Ok(ManifestSummary{
      .project_name = manifest->project_name,
      .sdk_version = manifest->sdk_version.value_or(""),
      .entrypoint_out_dir = manifest->GetOutDirectory(),
      .module_count = manifest->modules.size(),
      .shaders = manifest->shaders,
  });
}

void EmitProjectHeader(const fs::path& manifest_path, const ManifestSummary& summary) {
  std::vector<ui::KeyValueRow> rows;
  rows.push_back({"Manifest", PathToGenericUTF8(manifest_path)});
  if (!summary.project_name.empty()) {
    rows.push_back({"Project", summary.project_name});
  }
  if (summary.module_count > 0) {
    rows.push_back({"Modules", std::format("{} DLL{}", summary.module_count,
                                           summary.module_count == 1 ? "" : "s")});
  }
  if (!summary.sdk_version.empty()) {
    rows.push_back({"SDK", std::format("{} (project last generated by {})", REXGLUE_VERSION_STRING,
                                       summary.sdk_version)});
  } else {
    rows.push_back({"SDK", REXGLUE_VERSION_STRING});
  }
  ui::KeyValueBlock("", rows);
}

struct CodegenOptions {
  std::string config_path;
  std::vector<std::string> targets;
  bool ignore_stamp = false;
  rex::codegen::Limits limits;
  std::string depfile;
  u32 threads = 0;
};

}  // namespace

Result<std::string> DiscoverManifestInCwd() {
  std::error_code ec;
  fs::path cwd = fs::current_path(ec);
  if (ec) {
    return Err<std::string>(rex::ErrorCategory::kIO,
                            std::format("Cannot read current directory: {}", ec.message()));
  }

  std::vector<fs::path> manifests;
  std::vector<fs::path> other_tomls;
  for (const auto& entry : fs::directory_iterator(cwd, ec)) {
    if (ec)
      break;
    if (!entry.is_regular_file())
      continue;
    if (entry.path().extension() != ".toml")
      continue;
    auto stem = rex::string::PathToUTF8(entry.path().stem());
    if (stem.size() >= 9 && std::string_view{stem}.substr(stem.size() - 9) == "_manifest") {
      manifests.push_back(entry.path());
    } else {
      other_tomls.push_back(entry.path());
    }
  }

  if (manifests.size() == 1)
    return rex::Ok(PathToGenericUTF8(manifests.front()));
  if (manifests.size() > 1) {
    return Err<std::string>(rex::ErrorCategory::kConfig,
                            std::format("Multiple *_manifest.toml files in {}. Pass one explicitly",
                                        PathToGenericUTF8(cwd)));
  }
  if (other_tomls.size() == 1)
    return rex::Ok(PathToGenericUTF8(other_tomls.front()));
  if (other_tomls.size() > 1) {
    return Err<std::string>(rex::ErrorCategory::kConfig,
                            std::format("Multiple .toml files in {}. Pass the manifest explicitly",
                                        PathToGenericUTF8(cwd)));
  }
  return Err<std::string>(rex::ErrorCategory::kConfig,
                          std::format("No manifest .toml found in {}", PathToGenericUTF8(cwd)));
}

Result<void> CodegenFromConfig(const std::string& config_path, const CLIContext& ctx,
                               const std::vector<std::string>& targets, bool ignore_stamp,
                               const rex::codegen::Limits& limits, const fs::path& depfile,
                               u32 threads) {
  REXGLUE_TRACE("Generating code with config: {}", config_path);

  fs::path manifest_path = rex::string::to_path(config_path);
  if (!rex::codegen::ManifestConfig::IsManifest(manifest_path)) {
    return Err<void>(
        rex::ErrorCategory::kConfig,
        std::format("{} has no [project] section and is not a manifest. Pre-manifest single-file "
                    "configs are no longer converted automatically. See docs for the layout.",
                    config_path));
  }

  auto loaded = LoadManifestSummary(manifest_path);
  if (!loaded)
    return Err<void>(loaded.error());
  auto summary = std::move(*loaded);

  const std::string current_version = REXGLUE_VERSION_FLOOR;
  EmitProjectHeader(manifest_path, summary);

  // The shaders build first, so the files they depend on reach the depfile of this run.
  const fs::path manifest_dir = manifest_path.parent_path();
  const bool has_xd3d_driver =
      HasProgramModule(manifest_dir / summary.entrypoint_out_dir, kXD3DModuleName);
  std::vector<fs::path> shader_inputs;
  std::optional<fs::path> cache_source;
  if (summary.shaders) {
    ShaderBuildHooks hooks;
    hooks.get_dxc_version = [](const fs::path& directory) -> Result<std::string> {
      auto tool = FindDxc(directory);
      if (!tool) {
        return Err<std::string>(tool.error());
      }
      // Two builds of one dxc version differ in size or time, and the stamp must tell them apart.
      std::error_code error;
      const auto size = fs::file_size(tool->executable, error);
      const auto time = fs::last_write_time(tool->executable, error).time_since_epoch().count();
      return std::format("{} ({}, {} bytes, {})", tool->version,
                         PathToGenericUTF8(tool->executable), size, time);
    };
    hooks.get_metal_version = [](const ShaderBuildJob& job) -> Result<std::string> {
      std::string sdk = rex::xenos::ShaderBindingLayout().metal_compile.sdk;
      if (!job.layout.empty()) {
        auto layout = LoadShaderBindingLayout(job.layout, job.has_xd3d_driver);
        if (!layout) {
          return Err<std::string>(layout.error());
        }
        sdk = layout->metal_compile.sdk;
      }
      auto tool = FindMetal(sdk);
      if (!tool) {
        return Err<std::string>(tool.error());
      }
      std::error_code error;
      const auto size = fs::file_size(tool->compiler, error);
      const auto time = fs::last_write_time(tool->compiler, error).time_since_epoch().count();
      return std::format("{} ({}, {} bytes, {})", tool->version, PathToGenericUTF8(tool->compiler),
                         size, time);
    };
    hooks.build = [tools = ctx.tools](const ShaderBuildJob& job,
                                      ShaderBuildReport& report) -> Result<void> {
      REX_TRY_VOID(tools->Start());
      return BuildShaderCache(job, report);
    };
    auto shaders =
        BuildManifestShaders(*summary.shaders, manifest_dir, REXGLUE_VERSION_STRING,
                             rex::xenos::kShaderCacheFormat, rex::gpu::kHLSLTranslatorRevision,
                             hooks, ignore_stamp || ctx.generate_despite_errors, has_xd3d_driver);
    if (!shaders) {
      return Err<void>(shaders.error());
    }
    shader_inputs = std::move(shaders->inputs);
    if (!shaders->built) {
      REXGLUE_INFO("Shader cache up to date: {}", PathToGenericUTF8(shaders->cache_source));
    }
    cache_source = shaders->cache_source.lexically_normal().lexically_relative(
        (manifest_dir / summary.entrypoint_out_dir).lexically_normal());
  }

  if (auto run_result = RecompileProject(manifest_path, ctx, targets, ignore_stamp, limits, depfile,
                                         shader_inputs, threads, has_xd3d_driver);
      !run_result) {
    return run_result;
  }

  const fs::path shaders_cmake = manifest_dir / summary.entrypoint_out_dir / kShadersCMakeFileName;
  if (rex::codegen::WriteIfChanged(shaders_cmake, RenderShadersCMake(cache_source)) ==
      rex::codegen::WriteOutcome::kFailed) {
    return Err<void>(rex::ErrorCategory::kIO,
                     std::format("Failed to write {}", PathToGenericUTF8(shaders_cmake)));
  }

  if (!rex::codegen::ManifestConfig::WriteSDKVersionStamp(manifest_path, current_version)) {
    REXGLUE_WARN("Failed to stamp manifest sdk_version");
  }
  return rex::Ok();
}

void RegisterCodegen(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending) {
  auto args = std::make_shared<CodegenOptions>();
  auto* sub = parent.add_subcommand("codegen", "Analyze and generate C++ code")->fallthrough();
  sub->add_option("config", args->config_path,
                  "Path to manifest TOML (auto-discovered in cwd if omitted)")
      ->type_name("PATH");
  sub->add_option("--target", args->targets,
                  "DLL target to build, repeatable. The entrypoint is always included.")
      ->type_name("NAME")
      ->take_all();
  sub->add_flag("--ignore-stamp", args->ignore_stamp,
                "Regenerate even when inputs match the recorded stamp");
  sub->add_option("--depfile", args->depfile,
                  "Write the inputs of the run to this make style dependency file")
      ->type_name("PATH");
  sub->add_option("--threads", args->threads,
                  "Threads that generate code, 0 for the hardware thread count")
      ->check(CLI::Range(0u, 1024u));
  sub->add_option("--max-file-size-bytes", args->limits.max_file_size_bytes,
                  "Largest generated source file in bytes")
      ->check(CLI::Range(65536u, 67108864u));
  sub->add_option("--max-discovery-iterations", args->limits.max_discovery_iterations,
                  "Discovery passes")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--max-vtable-iterations", args->limits.max_vtable_iterations,
                  "Vtable resolution passes")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--max-resolve-iterations", args->limits.max_resolve_iterations,
                  "Merge resolution passes")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--max-eh-states", args->limits.max_eh_states,
                  "C++ exception states per function")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--max-eh-try-blocks", args->limits.max_eh_try_blocks,
                  "C++ try blocks per function")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--max-eh-ip-map-entries", args->limits.max_eh_ip_map_entries,
                  "C++ IP map entries per function")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--max-seh-scope-entries", args->limits.max_seh_scope_entries,
                  "SEH scope entries per function")
      ->check(CLI::Range(1u, 100000u));
  sub->add_option("--backward-scan-limit", args->limits.backward_scan_limit,
                  "Instructions scanned back for a jump table base")
      ->check(CLI::Range(1u, 10000u));
  sub->add_option(
         "--max-jump-table-entries", args->limits.max_jump_table_entries,
         "Largest number of entries read from a jump table with no range check on its index")
      ->check(CLI::Range(1u, 100000u));

  sub->callback([args, &ctx, &pending]() {
    pending = [args, &ctx]() -> Result<void> {
      // The arguments of main are in the code page of the host.
      std::string path = PathToGenericUTF8(fs::path(args->config_path));
      if (path.empty()) {
        auto discovered = DiscoverManifestInCwd();
        if (!discovered)
          return Err<void>(discovered.error());
        path = *discovered;
      }
      return CodegenFromConfig(path, ctx, args->targets, args->ignore_stamp, args->limits,
                               args->depfile, args->threads);
    };
  });
}

}  // namespace rexglue::cli
