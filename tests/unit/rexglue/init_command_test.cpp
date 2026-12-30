/**
 * @file        tests/unit/rexglue/init_command_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "code_image.h"
#include "object_app.h"
#include "rex_test.h"
#include "temp_folder.h"
#include "codegen/tool_runtime.h"
#include "base/xex_builder.h"
#include "test_memory.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include <catch2/matchers/catch_matchers_string.hpp>
#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <rex/logging/logger.h>
#include "rexglue/cli_context.h"
#include "rexglue/log_categories.h"
#include "rexglue/command/init_command.h"
#include "rexglue/ui/ui.h"
#include "file_text.h"

namespace {

using rex::test::ReadText;
using rex::test::WriteText;

void Parse(CLI::App& app, std::vector<std::string> args) {
  std::ranges::reverse(args);
  app.parse(args);
}

rex::Result<void> RunInit(const std::filesystem::path& root, bool force,
                          const std::string& name = "demo",
                          const std::vector<std::string>& options = {}) {
  CLI::App app;
  app.require_subcommand(1);
  rexglue::cli::CLIContext ctx;
  ctx.overwrite_existing = force;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  std::vector<std::string> args = {"init", "--project-name", name, "--project-root", root.string()};
  args.insert(args.end(), options.begin(), options.end());
  Parse(app, args);
  rexglue::ui::Init({.tty = false, .color = false});
  rex::Result<void> result = pending();
  rexglue::ui::Shutdown();
  return result;
}

}  // namespace

REX_TEST_CASE("init module appends a module to an existing manifest", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_module_");
  const std::filesystem::path manifest = root.path / "demo_manifest.toml";
  WriteText(manifest,
            "[project]\nname = \"demo\"\n[entrypoint]\nfile_path = \"default.xex\"\n"
            "out_directory_path = \"generated\"\n");
  WriteText(root.path / "default.xex", "");
  WriteText(root.path / "game" / "a.xex", "");

  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  REQUIRE_NOTHROW(
      Parse(app, {"init", "module", "--project-root", root.path.string(), "--xex-path",
                  (root.path / "game" / "a.xex").string(), "--guest-path", "game/a.xex"}));
  REQUIRE(pending);
  rexglue::ui::Init({.tty = false, .color = false});
  const rex::Result<void> result = pending();
  rexglue::ui::Shutdown();
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const std::string text = ReadText(manifest);
  CHECK(text.find("[[modules]]") != std::string::npos);
  CHECK(text.find("a.xex") != std::string::npos);
}

REX_TEST_CASE("init subcommands find a project manifest from a subdirectory", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_discovery_");
  const auto manifest = root.path / "demo_manifest.toml";
  WriteText(manifest,
            "[project]\nname = \"demo\"\n[entrypoint]\nfile_path = \"assets/campaign.xex\"\n"
            "out_directory_path = \"generated\"\n");
  WriteText(root.path / "assets" / "plugin.xex", "");
  const auto subdirectory = root.path / "src";
  std::filesystem::create_directory(subdirectory);
  const auto original = std::filesystem::current_path();
  rex::ScopeGuard restore_directory([&] {
    std::error_code ec;
    std::filesystem::current_path(original, ec);
  });
  std::filesystem::current_path(subdirectory);

  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);

  SECTION("module stores the DLL path relative to the manifest") {
    Parse(app,
          {"init", "module", "--xex-path", "../assets/plugin.xex", "--guest-path", "plugin.xex"});
    REQUIRE(pending);
    rexglue::ui::Init({.tty = false, .color = false});
    const auto result = pending();
    rexglue::ui::Shutdown();
    REQUIRE(result);
    CHECK(ReadText(manifest).find("file_path = \"assets/plugin.xex\"") != std::string::npos);
  }

  SECTION("achievements resolves the entrypoint relative to the manifest") {
    Parse(app, {"init", "achievements", "--output-dir", "metadata"});
    REQUIRE(pending);
    const auto result = pending();
    REQUIRE_FALSE(result);
    auto expected = std::filesystem::current_path().parent_path() / "assets" / "campaign.xex";
    const std::string message = result.error().message;
    const std::string prefix = "XEX not found: ";
    REQUIRE(message.starts_with(prefix));
    CHECK(std::filesystem::path(message.substr(prefix.size())) == expected);
    CHECK(message.substr(prefix.size()) == expected.make_preferred().string());
    CHECK_FALSE(std::filesystem::exists(subdirectory / "metadata"));
  }
}

namespace {

constexpr const char* kEntrypointManifest =
    "[project]\nname = \"demo\"\n[entrypoint]\nfile_path = \"assets/campaign.xex\"\n"
    "out_directory_path = \"generated\"\n";

constexpr const char* kVariantManifest =
    "out_directory_path = \"generated\"\n[project]\nname = \"demo\"\n"
    "[variant.global.entrypoint]\nfile_path = \"global.xex\"\n"
    "[variant.asia.entrypoint]\nfile_path = \"asia.xex\"\n";

/** Writes a XEX the tool runtime loads, with no XDBF resource. */
void WriteLoadableXex(const std::filesystem::path& path) {
  const std::vector<u32> words = {0x4E800020};
  const std::vector<rex::test::PDataEntry> pdata = {
      {rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset, 1}};
  rex::test::XEXSpec spec;
  spec.load_address = rex::test::kCodeImageBase;
  spec.entry_point = rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset;
  spec.page_size_4kb = false;
  spec.image = rex::test::BuildCodeImage(words, pdata);
  const auto file = rex::test::BuildXEX(spec);
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

/** Runs init achievements from a folder with the given arguments, and restores the folder. */
rex::Result<void> RunAchievements(const std::filesystem::path& cwd, std::vector<std::string> args,
                                  rex::codegen::ToolApp* tools = nullptr) {
  const auto original = std::filesystem::current_path();
  rex::ScopeGuard restore_directory([&] {
    std::error_code ec;
    std::filesystem::current_path(original, ec);
  });
  std::filesystem::current_path(cwd);
  CLI::App app;
  app.require_subcommand(1);
  rexglue::cli::CLIContext ctx;
  ctx.tools = tools;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  args.insert(args.begin(), {"init", "achievements"});
  Parse(app, args);
  return pending();
}

}  // namespace

REX_TEST_CASE("init module refuses a manifest with variants and leaves it unchanged",
              "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_module_variants_");
  const auto manifest = root.path / "demo_manifest.toml";
  WriteText(manifest, kVariantManifest);
  WriteText(root.path / "game" / "a.xex", "");
  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  Parse(app, {"init", "module", "--project-root", root.path.string(), "--xex-path",
              (root.path / "game" / "a.xex").string(), "--guest-path", "game/a.xex"});
  REQUIRE(pending);
  const auto result = pending();
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("A manifest with variants cannot have guest DLL modules") !=
        std::string::npos);
  CHECK(result.error().message.find("demo_manifest.toml") != std::string::npos);
  CHECK(ReadText(manifest) == kVariantManifest);
}

REX_TEST_CASE("init module names the manifest it cannot load", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_module_bad_");
  const auto manifest = root.path / "demo_manifest.toml";
  WriteText(manifest, "[project]\nname = \"demo\"\n");
  WriteText(root.path / "game" / "a.xex", "");
  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  Parse(app, {"init", "module", "--project-root", root.path.string(), "--xex-path",
              (root.path / "game" / "a.xex").string(), "--guest-path", "game/a.xex"});
  REQUIRE(pending);
  const auto result = pending();
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("Failed to load manifest: ") != std::string::npos);
  CHECK(result.error().message.find("demo_manifest.toml") != std::string::npos);
}

REX_TEST_CASE("init achievements reports a folder tree with no manifest", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_none_");
  std::filesystem::create_directories(root.path / "src");
  const auto result = RunAchievements(root.path / "src", {});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.starts_with("No project manifest found"));
}

REX_TEST_CASE("init achievements refuses two manifests in one folder", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_two_");
  WriteText(root.path / "a_manifest.toml", kEntrypointManifest);
  WriteText(root.path / "b_manifest.toml", kEntrypointManifest);
  const auto result = RunAchievements(root.path, {});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.starts_with("Multiple manifests found in "));
}

REX_TEST_CASE("init achievements prefers a manifest named for the project", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_named_");
  WriteText(root.path / "demo_manifest.toml", kEntrypointManifest);
  WriteText(root.path / "other.toml",
            "[project]\nname = \"other\"\n[entrypoint]\nfile_path = \"other.xex\"\n"
            "out_directory_path = \"generated\"\n");
  const auto result = RunAchievements(root.path, {});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("campaign.xex") != std::string::npos);
  CHECK(result.error().message.find("other.xex") == std::string::npos);
}

REX_TEST_CASE("init achievements refuses a manifest with variants and no XEX path",
              "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_variants_");
  WriteText(root.path / "demo_manifest.toml", kVariantManifest);
  const auto result = RunAchievements(root.path, {});
  REQUIRE_FALSE(result);
  CHECK(result.error().message.find("has variants") != std::string::npos);
  CHECK(result.error().message.find("Pass the XEX path") != std::string::npos);
  CHECK(result.error().message.find("demo_manifest.toml") != std::string::npos);
}

REX_TEST_CASE("init achievements writes to metadata in the manifest folder by default",
              "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_out_manifest_");
  rex::test::TempFolder tool_root("rexglue_init_out_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("init_test", tool_root.path);
  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::ScopeGuard remove_categories([&] { logger.RemoveCategories(rexglue::kLogCategories); });
  WriteText(root.path / "demo_manifest.toml", kEntrypointManifest);
  WriteLoadableXex(root.path / "assets" / "campaign.xex");
  const auto result = RunAchievements(root.path, {}, &tools);
  REQUIRE_FALSE(result);
  CHECK(result.error().message.starts_with("No XDBF resource found"));
  CHECK(std::filesystem::is_directory(root.path / "metadata"));
  CHECK_FALSE(std::filesystem::exists(root.path / "assets" / "metadata"));
}

REX_TEST_CASE("init achievements writes to metadata beside a XEX path by default",
              "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_out_xex_");
  rex::test::TempFolder tool_root("rexglue_init_out_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("init_test", tool_root.path);
  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::ScopeGuard remove_categories([&] { logger.RemoveCategories(rexglue::kLogCategories); });
  WriteText(root.path / "demo_manifest.toml", kEntrypointManifest);
  WriteLoadableXex(root.path / "other" / "game.xex");
  const auto result =
      RunAchievements(root.path, {(root.path / "other" / "game.xex").string()}, &tools);
  REQUIRE_FALSE(result);
  CHECK(result.error().message.starts_with("No XDBF resource found"));
  CHECK(std::filesystem::is_directory(root.path / "other" / "metadata"));
  CHECK_FALSE(std::filesystem::exists(root.path / "metadata"));
}

REX_TEST_CASE("init achievements writes to the --output-dir folder", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_out_dir_");
  rex::test::TempFolder tool_root("rexglue_init_out_tool_");
  rex::test::ObjectApp<rex::codegen::ToolApp> tools("init_test", tool_root.path);
  rex::test::ReleaseTestMemory();
  rex::Logger& logger = REX_LOGGER();
  REQUIRE(logger.debugger.Set(false));
  REQUIRE(logger.AddCategories(rexglue::kLogCategories));
  rex::ScopeGuard remove_categories([&] { logger.RemoveCategories(rexglue::kLogCategories); });
  WriteText(root.path / "demo_manifest.toml", kEntrypointManifest);
  WriteLoadableXex(root.path / "assets" / "campaign.xex");
  const auto result = RunAchievements(root.path, {"--output-dir", "elsewhere"}, &tools);
  REQUIRE_FALSE(result);
  CHECK(std::filesystem::is_directory(root.path / "elsewhere"));
  CHECK_FALSE(std::filesystem::exists(root.path / "metadata"));
}

REX_TEST_CASE("init keeps the case of the host file paths in the manifest", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_case_");
  WriteText(root.path / "Game" / "Default.XEX", "");
  WriteText(root.path / "Game" / "Mods" / "Plugin.DLL", "");

  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  REQUIRE_NOTHROW(
      Parse(app, {"init", "--project-name", "demo", "--project-root", root.path.string(),
                  "--xex-path", (root.path / "Game" / "Default.XEX").string(), "--scan-dll"}));
  REQUIRE(pending);
  rexglue::ui::Init({.tty = false, .color = false});
  const rex::Result<void> result = pending();
  rexglue::ui::Shutdown();
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const std::string text = ReadText(root.path / "demo_manifest.toml");
  CHECK(text.find("Game/Default.XEX") != std::string::npos);
  CHECK(text.find("Game/Mods/Plugin.DLL") != std::string::npos);
  CHECK(text.find("generated/default") != std::string::npos);
  CHECK(text.find("generated/plugin") != std::string::npos);
}

REX_TEST_CASE("init without a project name reports it as required", "[rexglue][init]") {
  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  CHECK_THROWS_WITH(Parse(app, {"init", "--xex-path", "default.xex"}),
                    Catch::Matchers::ContainsSubstring("--project-name is required"));
}

REX_TEST_CASE("init writes the host hooks source once", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_hooks_");
  REQUIRE(RunInit(root.path, false));
  const std::filesystem::path hooks = root.path / "src" / "demo_hooks.cpp";
  REQUIRE(std::filesystem::exists(hooks));
  CHECK(ReadText(hooks).find("demo_funcs.h") != std::string::npos);
  WriteText(hooks, "edited");
  REQUIRE(RunInit(root.path, true));
  CHECK(ReadText(hooks) == "edited");
}

REX_TEST_CASE("init splits the host code into an object library", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_split_");
  REQUIRE(RunInit(root.path, false));
  const std::string text = ReadText(root.path / "CMakeLists.txt");
  CHECK(text.find("add_library(demo_common OBJECT") != std::string::npos);
  CHECK(text.find("src/demo_hooks.cpp") != std::string::npos);
  CHECK(text.find("add_executable(demo WIN32 src/main.cpp)") != std::string::npos);
  CHECK(text.find("add_executable(demo src/main.cpp)") != std::string::npos);
  CHECK(text.find("rexglue_setup_host_library(demo_common)") != std::string::npos);
  CHECK(text.find("target_link_libraries(demo PRIVATE demo_common)") != std::string::npos);
}

REX_TEST_CASE("init sets up the library folder it is given", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_library_folder_");
  REQUIRE(RunInit(root.path, false));
  CHECK(ReadText(root.path / "CMakeLists.txt")
            .find("rexglue_setup_target(\n  demo\n  REQUIRED_MODULES\n") != std::string::npos);
  REQUIRE(RunInit(root.path, true, "demo", {"--library-folder", "lib"}));
  CHECK(ReadText(root.path / "CMakeLists.txt")
            .find("rexglue_setup_target(\n  demo\n  LIBRARY_FOLDER lib\n  REQUIRED_MODULES\n") !=
        std::string::npos);
}

REX_TEST_CASE("init rejects a library folder the build would refuse", "[rexglue][init]") {
  for (const char* folder : {"../lib", "bin/lib", "_lib", "my lib", "lib.x", "Demo"}) {
    rex::test::TempFolder root("rexglue_init_bad_library_folder_");
    const auto result = RunInit(root.path, false, "demo", {"--library-folder", folder});
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("--library-folder") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(root.path / "CMakeLists.txt"));
  }
}

REX_TEST_CASE("init lists the modules of the program", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_modules_");
  REQUIRE(RunInit(root.path, false));
  CHECK(ReadText(root.path / "CMakeLists.txt")
            .find("  REQUIRED_MODULES\n"
                  "    rex::filesystem\n"
                  "    rex::xam\n"
                  "    rex::xbdm\n"
                  "    rex::kernel\n"
                  "    rex::hid\n"
                  "    rex::apu\n"
                  "    rex::ui\n"
                  "    rex::gpu\n"
                  "  SUPPORTED_DRIVERS rex::gpu-xenos-d3d12 rex::gpu-xenos-vulkan rex::apu-sdl3 "
                  "rex::hid-sdl3\n"
                  "                    rex::ui-sdl3\n"
                  "  ON_DEMAND_MODULES rex::gpu-xenos-null\n"
                  ")\n") != std::string::npos);
}

REX_TEST_CASE("init writes a main that uses the title app", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_main_");
  REQUIRE(RunInit(root.path, false));
  const std::string text = ReadText(root.path / "src" / "main.cpp");
  CHECK(text.find("#include <rex/app/title_app.h>") != std::string::npos);
  CHECK(text.find("class DemoApp : public rex::app::TitleApp") != std::string::npos);
  CHECK(text.find("TitleApp(\"demo\", GetRecompiledModule())") != std::string::npos);
  CHECK(text.find("REX_TITLE_APP(DemoApp)") != std::string::npos);
  CHECK(text.find("rex::ui::TitleApp") == std::string::npos);
  CHECK(text.find("OnCreateWindow") == std::string::npos);
}

REX_TEST_CASE("init writes one multi config preset per platform", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_presets_");
  REQUIRE(RunInit(root.path, false));
  const auto presets = nlohmann::json::parse(ReadText(root.path / "CMakePresets.json"));
  std::set<std::string> configure;
  for (const auto& preset : presets.at("configurePresets")) {
    if (!preset.contains("inherits")) {
      CHECK(preset.value("generator", "") == "Ninja Multi-Config");
    }
    const auto vars = preset.value("cacheVariables", nlohmann::json::object());
    CHECK_FALSE(vars.contains("CMAKE_BUILD_TYPE"));
    CHECK_FALSE(vars.contains("REXGLUE_RECOMP_OPTIMIZATION"));
    if (!preset.value("hidden", false)) {
      configure.insert(preset.at("name").get<std::string>());
    }
  }
  CHECK(configure == std::set<std::string>{"win-amd64", "win-arm64", "linux-amd64", "linux-arm64",
                                           "mac-amd64", "mac-arm64"});
  size_t builds = 0;
  for (const auto& preset : presets.at("buildPresets")) {
    ++builds;
    const std::string configuration = preset.at("configuration");
    CHECK(configure.contains(preset.at("configurePreset").get<std::string>()));
    CHECK(preset.at("name").get<std::string>() ==
          preset.at("configurePreset").get<std::string>() + "-" + [&] {
            std::string lower = configuration;
            std::ranges::transform(lower, lower.begin(),
                                   [](unsigned char c) { return std::tolower(c); });
            return lower;
          }());
  }
  CHECK(builds == 18);
}

REX_TEST_CASE("init writes no generated CMake file and sets the project up from the package",
              "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_once_");
  REQUIRE(RunInit(root.path, false));
  CHECK_FALSE(std::filesystem::exists(root.path / "generated" / "rexglue.cmake"));
  const std::string text = ReadText(root.path / "CMakeLists.txt");
  CHECK(text.find("generated/rexglue.cmake") == std::string::npos);
  CHECK(text.find("find_package(rexglue ") != std::string::npos);
  CHECK(text.find(" REQUIRED CONFIG)") != std::string::npos);
  CHECK(text.find("REXSDK_VERSION") == std::string::npos);
  CHECK(text.find("QUIET") == std::string::npos);
  CHECK(text.find("rexglue_project(demo OUTPUT_DIR generated/default)") != std::string::npos);
}

REX_TEST_CASE("init records the default entrypoint before the game files exist",
              "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_scaffold_");
  const auto project = root.path / "demo";
  REQUIRE(RunInit(project, false));
  const std::string manifest = ReadText(project / "demo_manifest.toml");
  CHECK(manifest.find("game_root = \"assets\"") != std::string::npos);
  CHECK(manifest.find("file_path = \"assets/default.xex\"") != std::string::npos);
  CHECK(manifest.find("out_directory_path = \"generated/default\"") != std::string::npos);
  CHECK_FALSE(std::filesystem::exists(project / "assets" / "default.xex"));
}

REX_TEST_CASE("init keeps the underscores of the project name", "[rexglue][init][case]") {
  rex::test::TempFolder root("rexglue_init_name_");
  REQUIRE(RunInit(root.path, false, "my_game_2"));
  CHECK(std::filesystem::exists(root.path / "src" / "my_game_2_hooks.cpp"));
  const std::string text = ReadText(root.path / "CMakeLists.txt");
  CHECK(text.find("project(my_game_2 ") != std::string::npos);
  CHECK(text.find("add_library(my_game_2_common OBJECT") != std::string::npos);
  CHECK(text.find("rexglue_project(my_game_2 OUTPUT_DIR generated/default)") != std::string::npos);
}

REX_TEST_CASE("init rejects a project name the manifest loader would refuse",
              "[rexglue][init][case]") {
  for (const char* name : {"my-game", "my game", "9lives", "_game"}) {
    rex::test::TempFolder root("rexglue_init_bad_name_");
    const auto result = RunInit(root.path, false, name);
    CHECK_FALSE(result);
    CHECK_FALSE(std::filesystem::exists(root.path / "CMakeLists.txt"));
  }
}

REX_TEST_CASE("init names the character it rejects in the project name", "[rexglue][init][case]") {
  rex::test::TempFolder root("rexglue_init_bad_char_");
  const auto result = RunInit(root.path, false, "my-game");
  REQUIRE_FALSE(result);
  const std::string text = result.error().GetDescription();
  CHECK(text.find("'-'") != std::string::npos);
  CHECK(text.find("letters, digits and underscore") != std::string::npos);
}

REX_TEST_CASE("init --scan-dll names the default game root when none is given", "[rexglue][init]") {
  rex::test::TempFolder root("rexglue_init_scan_default_");
  CLI::App app;
  app.require_subcommand(1);
  const rexglue::cli::CLIContext ctx;
  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterInit(app, ctx, pending);
  Parse(app,
        {"init", "--project-name", "demo", "--project-root", root.path.string(), "--scan-dll"});
  REQUIRE(pending);
  rexglue::ui::Init({.tty = false, .color = false});
  const rex::Result<void> result = pending();
  rexglue::ui::Shutdown();
  REQUIRE_FALSE(result);
  const std::string text = result.error().message;
  CHECK(text.find("The default game root is not a directory") != std::string::npos);
  CHECK(text.find("--game-root") == std::string::npos);
}
