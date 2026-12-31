/**
 * @file        tests/unit/rexglue/manifest_shaders_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "file_text.h"
#include "temp_folder.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <rex/string/text.h>

#include "shadergen/manifest_shaders.h"
#include "shadergen/shadergen_cache.h"
#include "shadergen/shadergen_shared.h"

namespace {

namespace fs = std::filesystem;
using rexglue::cli::ShaderBuildHooks;
using rexglue::cli::ShaderBuildJob;
using rexglue::cli::ShaderBuildReport;

/** A project folder, a fake build that counts its runs, and the settings of one manifest. */
struct Project {
  rex::test::TempFolder folder;
  rex::codegen::ShadersConfig config;
  std::string dxc_version = "1.9";
  std::string metal_version = "32023.921";
  int dxc_queries = 0;
  int metal_queries = 0;
  bool has_metal = true;
  bool has_xd3d_driver = false;
  std::string tool_version = "0.11.0-dev";
  rex::u32 cache_format = 2;
  rex::u32 translator_revision = 1;
  std::vector<fs::path> includes_to_report;
  bool fail = false;
  std::function<void()> during_build;
  int builds = 0;
  ShaderBuildJob last_job;

  Project() {
    fs::create_directories(folder.path / "assets");
    rex::test::WriteText(folder.path / "assets" / "a.bin", "shader a");
    rex::test::WriteText(folder.path / "assets" / "b.bin", "shader b");
    rex::test::WriteText(folder.path / "layout.toml", "");
    rex::test::WriteText(folder.path / "common.hlsli", "// first");
    config.input = "assets";
    config.layout = "layout.toml";
    config.include_directories = {"."};
    config.out_directory_path = "out";
    config.targets = {"dxil"};
  }

  ShaderBuildHooks Hooks() {
    ShaderBuildHooks hooks;
    hooks.has_metal = has_metal;
    hooks.get_dxc_version = [this](const fs::path&) -> rex::Result<std::string> {
      ++dxc_queries;
      return dxc_version;
    };
    hooks.get_metal_version = [this](const ShaderBuildJob&) -> rex::Result<std::string> {
      ++metal_queries;
      return metal_version;
    };
    hooks.build = [this](const ShaderBuildJob& job,
                         ShaderBuildReport& report) -> rex::Result<void> {
      ++builds;
      last_job = job;
      if (during_build) {
        during_build();
      }
      if (fail) {
        return rex::Err<void>(rex::ErrorCategory::kFormat, "a shader failed");
      }
      rex::test::WriteText(job.output / rexglue::cli::kShaderCacheFileName, "cache");
      rex::test::WriteText(job.output / rexglue::cli::kShaderCacheDXILFileName, "");
      rex::test::WriteText(job.output / rexglue::cli::kShaderCacheSPIRVFileName, "spirv");
      rex::test::WriteText(job.output / rexglue::cli::kShaderCacheMetalFileName, "metal");
      rex::test::WriteText(job.output / rexglue::cli::kSharedConstantsHeaderFileName, "header");
      report.dxc_version = dxc_version;
      report.includes.insert(includes_to_report.begin(), includes_to_report.end());
      return {};
    };
    return hooks;
  }

  rex::Result<rexglue::cli::ManifestShadersResult> Run(bool force = false) {
    return rexglue::cli::BuildManifestShaders(config, folder.path, tool_version, cache_format,
                                              translator_revision, Hooks(), force, has_xd3d_driver);
  }
};

bool Has(const std::vector<fs::path>& paths, const fs::path& path) {
  return std::find(paths.begin(), paths.end(), path) != paths.end();
}

}  // namespace

REX_TEST_CASE("The shaders build once and a second run with nothing changed skips it",
              "[rexglue][shadergen][manifest]") {
  Project project;
  auto first = project.Run();
  REQUIRE(first);
  CHECK(first->built);
  CHECK(project.builds == 1);
  CHECK(first->cache_source == project.folder.path / "out" / rexglue::cli::kShaderCacheFileName);

  auto second = project.Run();
  REQUIRE(second);
  CHECK_FALSE(second->built);
  CHECK(project.builds == 1);
  CHECK(second->inputs == first->inputs);
}

REX_TEST_CASE("The job holds the paths of the manifest and the inputs are listed for the depfile",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.includes_to_report = {project.folder.path / "common.hlsli"};
  auto result = project.Run();
  REQUIRE(result);
  CHECK(project.last_job.input == project.folder.path / "assets");
  CHECK(project.last_job.output == project.folder.path / "out");
  CHECK(project.last_job.layout == project.folder.path / "layout.toml");
  CHECK(project.last_job.include_directories == std::vector<fs::path>{project.folder.path / "."});
  CHECK(project.last_job.targets == std::vector<std::string>{"dxil"});

  CHECK(result->inputs.size() == 5);
  CHECK(Has(result->inputs, project.folder.path / "assets"));
  CHECK(Has(result->inputs, project.folder.path / "assets" / "a.bin"));
  CHECK(Has(result->inputs, project.folder.path / "assets" / "b.bin"));
  CHECK(Has(result->inputs, project.folder.path / "layout.toml"));
  CHECK(Has(result->inputs, project.folder.path / "common.hlsli"));
}

REX_TEST_CASE("A file named outside the code page of the host is hashed and stamped",
              "[rexglue][shadergen][manifest]") {
  Project project;
  const fs::path shader = project.folder.path / "assets" / rex::string::to_path("\xE6\x97\xA5.bin");
  const fs::path header = project.folder.path / rex::string::to_path("\xE6\x9C\xAC.hlsli");
  rex::test::WriteText(shader, "shader c");
  rex::test::WriteText(header, "// first");
  project.includes_to_report = {header};
  REQUIRE(project.Run());

  auto second = project.Run();
  REQUIRE(second);
  CHECK_FALSE(second->built);
  CHECK(Has(second->inputs, shader));
  CHECK(Has(second->inputs, header));
}

REX_TEST_CASE("Every folder under the shader input is listed for the depfile",
              "[rexglue][shadergen][manifest]") {
  Project project;
  rex::test::WriteText(project.folder.path / "assets" / "deep" / "c.bin", "shader c");
  auto result = project.Run();
  REQUIRE(result);
  CHECK(Has(result->inputs, project.folder.path / "assets"));
  CHECK(Has(result->inputs, project.folder.path / "assets" / "deep"));
  CHECK(Has(result->inputs, project.folder.path / "assets" / "deep" / "c.bin"));
}

REX_TEST_CASE("A changed shader, layout or included file builds again",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.includes_to_report = {project.folder.path / "common.hlsli"};
  REQUIRE(project.Run());
  REQUIRE(project.builds == 1);

  rex::test::WriteText(project.folder.path / "assets" / "b.bin", "shader b changed");
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
  REQUIRE(project.Run());
  CHECK(project.builds == 2);

  rex::test::WriteText(project.folder.path / "layout.toml", "alpha_test = false\n");
  REQUIRE(project.Run());
  CHECK(project.builds == 3);

  rex::test::WriteText(project.folder.path / "common.hlsli", "// second");
  REQUIRE(project.Run());
  CHECK(project.builds == 4);
  REQUIRE(project.Run());
  CHECK(project.builds == 4);
}

REX_TEST_CASE("A new shader file, a new target or a new include folder builds again",
              "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());

  rex::test::WriteText(project.folder.path / "assets" / "c.bin", "shader c");
  REQUIRE(project.Run());
  CHECK(project.builds == 2);

  project.config.targets = {"dxil", "spirv"};
  REQUIRE(project.Run());
  CHECK(project.builds == 3);

  project.config.include_directories = {".", "more"};
  REQUIRE(project.Run());
  CHECK(project.builds == 4);
  REQUIRE(project.Run());
  CHECK(project.builds == 4);
}

REX_TEST_CASE("A change of the XD3D driver builds again and reaches the job",
              "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  CHECK_FALSE(project.last_job.has_xd3d_driver);

  project.has_xd3d_driver = true;
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
  CHECK(project.last_job.has_xd3d_driver);
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
}

REX_TEST_CASE("A new tool version or DXC version builds again", "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());

  project.dxc_version = "1.10";
  REQUIRE(project.Run());
  CHECK(project.builds == 2);

  project.tool_version = "0.12.0-dev";
  REQUIRE(project.Run());
  CHECK(project.builds == 3);
  REQUIRE(project.Run());
  CHECK(project.builds == 3);
}

REX_TEST_CASE("The Metal target builds once, skips an unchanged run and builds a changed layout",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.config.targets = {"metal"};
  auto first = project.Run();
  REQUIRE(first);
  CHECK(first->built);
  CHECK(project.last_job.targets == std::vector<std::string>{"metal"});
  auto second = project.Run();
  REQUIRE(second);
  CHECK_FALSE(second->built);
  CHECK(project.builds == 1);
  CHECK(second->inputs == first->inputs);

  rex::test::WriteText(project.folder.path / "layout.toml",
                       "[compile.metal]\nminimum_os = \"14.0\"\n");
  auto third = project.Run();
  REQUIRE(third);
  CHECK(third->built);
  CHECK(project.builds == 2);
  REQUIRE(project.Run());
  CHECK(project.builds == 2);

  // A build for Metal alone does not ask for dxc.
  CHECK(project.dxc_queries == 0);
  CHECK(project.metal_queries == 4);
}

REX_TEST_CASE("The version of a compiler builds again only for the targets that run it",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.config.targets = {"metal"};
  REQUIRE(project.Run());
  project.dxc_version = "1.10";
  REQUIRE(project.Run());
  CHECK(project.builds == 1);
  project.metal_version = "32024.1";
  REQUIRE(project.Run());
  CHECK(project.builds == 2);

  project.config.targets = {"dxil"};
  REQUIRE(project.Run());
  CHECK(project.builds == 3);
  CHECK(project.metal_queries == 3);
  project.metal_version = "32025.1";
  REQUIRE(project.Run());
  CHECK(project.builds == 3);
  CHECK(project.metal_queries == 3);

  project.config.targets = {"dxil", "metal"};
  REQUIRE(project.Run());
  CHECK(project.builds == 4);
  project.dxc_version = "1.11";
  REQUIRE(project.Run());
  CHECK(project.builds == 5);
  project.metal_version = "32026.1";
  REQUIRE(project.Run());
  CHECK(project.builds == 6);
  REQUIRE(project.Run());
  CHECK(project.builds == 6);
}

REX_TEST_CASE("A system without the Metal compiler builds the other targets of a manifest",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.has_metal = false;
  project.config.targets = {"dxil", "metal"};
  auto first = project.Run();
  REQUIRE(first);
  CHECK(first->built);
  CHECK(project.last_job.skip_metal);
  CHECK(project.last_job.targets == std::vector<std::string>{"dxil", "metal"});
  CHECK(project.metal_queries == 0);
  project.metal_version = "32024.1";
  auto second = project.Run();
  REQUIRE(second);
  CHECK_FALSE(second->built);

  // The stamp is the one of the manifest without the target.
  project.config.targets = {"dxil"};
  auto third = project.Run();
  REQUIRE(third);
  CHECK_FALSE(third->built);
  CHECK(project.builds == 1);

  project.config.targets = {"metal"};
  auto fourth = project.Run();
  REQUIRE(fourth);
  CHECK(fourth->built);
  CHECK(project.last_job.skip_metal);
  CHECK(project.dxc_queries == 3);
  CHECK(project.metal_queries == 0);
}

REX_TEST_CASE("A failed query for the Metal compiler is the error of the step",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.config.targets = {"metal"};
  ShaderBuildHooks hooks = project.Hooks();
  hooks.get_metal_version = [](const ShaderBuildJob&) -> rex::Result<std::string> {
    return rex::Err<std::string>(rex::ErrorCategory::kNotFound, "no Metal compiler");
  };
  auto result = rexglue::cli::BuildManifestShaders(project.config, project.folder.path,
                                                   project.tool_version, project.cache_format,
                                                   project.translator_revision, hooks, false);
  REQUIRE_FALSE(result);
  CHECK(result.error().message == "no Metal compiler");
  CHECK(project.builds == 0);
}

REX_TEST_CASE("A target the tool does not know is an error before the build",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.config.targets = {"msl"};
  auto result = project.Run();
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("dxil, spirv, metal") != std::string::npos);
  CHECK(project.builds == 0);
}

REX_TEST_CASE("A new cache format builds again", "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  CHECK(project.builds == 1);

  project.cache_format = 3;
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
}

REX_TEST_CASE("A new translator revision builds again", "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  CHECK(project.builds == 1);

  project.translator_revision = 2;
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
  REQUIRE(project.Run());
  CHECK(project.builds == 2);
}

REX_TEST_CASE("A forced run builds even when nothing changed", "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  auto forced = project.Run(true);
  REQUIRE(forced);
  CHECK(forced->built);
  CHECK(project.builds == 2);
}

REX_TEST_CASE("A missing cache file builds again", "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  fs::remove(project.folder.path / "out" / rexglue::cli::kShaderCacheFileName);
  auto again = project.Run();
  REQUIRE(again);
  CHECK(again->built);
  CHECK(project.builds == 2);
}

REX_TEST_CASE("A missing object file builds again", "[rexglue][shadergen][manifest]") {
  for (const char* name :
       {rexglue::cli::kShaderCacheDXILFileName, rexglue::cli::kShaderCacheSPIRVFileName,
        rexglue::cli::kShaderCacheMetalFileName}) {
    CAPTURE(name);
    Project project;
    REQUIRE(project.Run());
    fs::remove(project.folder.path / "out" / name);
    auto again = project.Run();
    REQUIRE(again);
    CHECK(again->built);
    CHECK(project.builds == 2);
  }
}

REX_TEST_CASE("A missing shared constants header builds again", "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  fs::remove(project.folder.path / "out" / rexglue::cli::kSharedConstantsHeaderFileName);
  auto again = project.Run();
  REQUIRE(again);
  CHECK(again->built);
  CHECK(project.builds == 2);
}

REX_TEST_CASE("A failed build is reported and the next run builds again",
              "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  rex::test::WriteText(project.folder.path / "assets" / "a.bin", "shader a changed");

  project.fail = true;
  auto failed = project.Run();
  REQUIRE_FALSE(failed);
  CHECK(failed.error().message == "a shader failed");
  CHECK(project.builds == 2);

  project.fail = false;
  auto fixed = project.Run();
  REQUIRE(fixed);
  CHECK(fixed->built);
  CHECK(project.builds == 3);
}

REX_TEST_CASE("The stamp of the last build is gone while a build runs",
              "[rexglue][shadergen][manifest]") {
  Project project;
  REQUIRE(project.Run());
  const fs::path stamp = project.folder.path / "out" / rexglue::cli::kShaderCacheStampFileName;
  REQUIRE(fs::exists(stamp));

  bool was_there = true;
  project.during_build = [&] { was_there = fs::exists(stamp); };
  REQUIRE(project.Run(true));
  CHECK_FALSE(was_there);
  CHECK(fs::exists(stamp));
}

REX_TEST_CASE("A shader file or layout that changes during a build leaves no stamp",
              "[rexglue][shadergen][manifest]") {
  for (const char* name : {"assets/a.bin", "layout.toml"}) {
    CAPTURE(name);
    Project project;
    project.during_build = [&] { rex::test::WriteText(project.folder.path / name, "# edited"); };
    auto first = project.Run();
    REQUIRE(first);
    CHECK(first->built);
    CHECK_FALSE(fs::exists(project.folder.path / "out" / rexglue::cli::kShaderCacheStampFileName));

    project.during_build = nullptr;
    auto second = project.Run();
    REQUIRE(second);
    CHECK(second->built);
    CHECK(project.builds == 2);
    REQUIRE(project.Run());
    CHECK(project.builds == 2);
  }
}

REX_TEST_CASE("A missing input or layout is an error that names the path",
              "[rexglue][shadergen][manifest]") {
  Project project;
  project.config.input = "absent";
  auto no_input = project.Run();
  REQUIRE_FALSE(no_input);
  CHECK(no_input.error().message.find("absent") != std::string::npos);

  project.config.input = "assets";
  project.config.layout = "absent.toml";
  auto no_layout = project.Run();
  REQUIRE_FALSE(no_layout);
  CHECK(no_layout.error().message.find("absent.toml") != std::string::npos);
  CHECK(project.builds == 0);
}

REX_TEST_CASE("The CMake file names the cache source, the files beside it or nothing",
              "[rexglue][shadergen][manifest]") {
  const std::string with = rexglue::cli::RenderShadersCMake(fs::path("shaders/shader_cache.cpp"));
  CHECK(with.find("set(REXGLUE_SHADER_CACHE_SOURCE \"${CMAKE_CURRENT_LIST_DIR}/shaders/"
                  "shader_cache.cpp\")") != std::string::npos);
  CHECK(with.find("set(_rexglue_shader_cache_files\n"
                  "    \"${CMAKE_CURRENT_LIST_DIR}/shaders/shader_cache_dxil.bin\"\n"
                  "    \"${CMAKE_CURRENT_LIST_DIR}/shaders/shader_cache_spirv.bin\"\n"
                  "    \"${CMAKE_CURRENT_LIST_DIR}/shaders/shader_cache_metal.bin\"\n"
                  "    \"${CMAKE_CURRENT_LIST_DIR}/shaders/shared_constants.h\"\n)") !=
        std::string::npos);
  const std::string without = rexglue::cli::RenderShadersCMake(std::nullopt);
  CHECK(without.find("set(REXGLUE_SHADER_CACHE_SOURCE)") != std::string::npos);
  CHECK(without.find("set(_rexglue_shader_cache_files)") != std::string::npos);
  CHECK(without.find("shader_cache.cpp") == std::string::npos);
}
