/**
 * @file        tests/unit/codegen/manifest_test.cpp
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

#include <format>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "codegen/manifest.h"
#include "codegen/template_registry.h"

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kProject =
    "[project]\nname = \"demo\"\n[entrypoint]\nfile_path = \"default.xex\"\n\n";

nlohmann::json ModuleEntry() {
  return {{"guest_path", "game/a.xex"},
          {"file_path", "game/a.xex"},
          {"out_directory_path", "generated/a"}};
}

std::vector<rex::codegen::BinaryConfig> ModulesOf(
    const std::optional<rex::codegen::ManifestConfig>& manifest) {
  return manifest ? manifest->modules : std::vector<rex::codegen::BinaryConfig>{};
}

void Touch(const fs::path& path) {
  std::ofstream file(path);
}

fs::path WriteProject(const rex::test::TempFolder& folder, std::string_view modules) {
  Touch(folder.path / "default.xex");
  fs::create_directories(folder.path / "game");
  Touch(folder.path / "game" / "a.xex");
  const auto path = folder.path / "demo_manifest.toml";
  std::ofstream(path) << kProject << modules;
  return path;
}

fs::path WriteManifest(const rex::test::TempFolder& folder, std::string_view module_key) {
  return WriteProject(folder, std::string("[[modules]]\nfile_path = \"game/a.xex\"\n") +
                                  std::string(module_key) + " = \"game/a.xex\"\n");
}

}  // namespace

REX_TEST_CASE("A manifest module reads its guest path", "[codegen]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(WriteManifest(folder, "guest_path"));
  REQUIRE(manifest);
  const auto modules = ModulesOf(manifest);
  REQUIRE(modules.size() == 1);
  REQUIRE(modules[0].guest_path == "game/a.xex");
}

REX_TEST_CASE("An init module entry renders from an override directory", "[codegen]") {
  rex::test::TempFolder folder;
  fs::create_directories(folder.path / "init");
  rex::test::WriteText(folder.path / "init" / "manifest_module.inja",
                       "override {{ m.guest_path }}\n");
  rex::codegen::TemplateRegistry registry;
  registry.LoadOverrides(folder.path);
  const nlohmann::json data = {{"m", ModuleEntry()}};
  REQUIRE(registry.Render("init/manifest_module", data.dump()) == "override game/a.xex\n");
}

REX_TEST_CASE("An init module entry loads back with its guest path", "[codegen]") {
  rex::test::TempFolder folder;
  rex::codegen::TemplateRegistry registry;
  const nlohmann::json data = {{"m", ModuleEntry()}};
  const auto manifest = rex::codegen::ManifestConfig::Load(
      WriteProject(folder, registry.Render("init/manifest_module", data.dump())));
  REQUIRE(manifest);
  const auto modules = ModulesOf(manifest);
  REQUIRE(modules.size() == 1);
  REQUIRE(modules[0].guest_path == "game/a.xex");

  rex::test::TempFolder full_folder;
  Touch(full_folder.path / "default.xex");
  fs::create_directories(full_folder.path / "game");
  Touch(full_folder.path / "game" / "a.xex");
  const nlohmann::json full = {
      {"names", {{"original", "demo"}}},
      {"sdk_version", "1.0"},
      {"sdk_version_full", "1.0.0"},
      {"generated_on", "2026-10-11"},
      {"include_stamp", false},
      {"xex_path", "default.xex"},
      {"game_root", ""},
      {"out_directory_path", "generated"},
      {"modules", nlohmann::json::array({ModuleEntry()})},
  };
  const auto full_path = full_folder.path / "demo_manifest.toml";
  std::ofstream(full_path) << registry.Render("init/manifest_toml", full.dump());
  const auto full_manifest = rex::codegen::ManifestConfig::Load(full_path);
  REQUIRE(full_manifest);
  const auto full_modules = ModulesOf(full_manifest);
  REQUIRE(full_modules.size() == 1);
  REQUIRE(full_modules[0].guest_path == "game/a.xex");
}

REX_TEST_CASE("A manifest keeps the top level keys as a shared layer", "[codegen]") {
  rex::test::TempFolder folder;
  Touch(folder.path / "default.xex");
  const auto path = folder.path / "demo_manifest.toml";
  std::ofstream(path) << R"(skip_lr = true
longjmp_address = 0x82001000
[functions]
0x82001000 = { name = "shared_fn" }
)" << kProject;
  const auto manifest = rex::codegen::ManifestConfig::Load(path);
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK(manifest->shared.functions.contains(0x82001000));
  CHECK(manifest->shared.skip_lr);
  CHECK(manifest->entrypoint.recompiler.skip_lr);
  CHECK(manifest->entrypoint.recompiler.functions.empty());
  CHECK(manifest->entrypoint.recompiler.longjmp_address == 0);
}

REX_TEST_CASE("A manifest reads the hook source folders", "[codegen]") {
  rex::test::TempFolder folder;
  Touch(folder.path / "default.xex");
  const auto path = folder.path / "demo_manifest.toml";
  std::ofstream(path) << "[project]\nname = \"demo\"\nhook_sources = [\"src\", \"hooks/extra\"]\n"
                         "[entrypoint]\nfile_path = \"default.xex\"\n";
  const auto manifest = rex::codegen::ManifestConfig::Load(path);
  REQUIRE(manifest);
  CHECK(manifest.value_or(rex::codegen::ManifestConfig{}).hook_sources ==
        std::vector<std::string>{"src", "hooks/extra"});
}

REX_TEST_CASE("A manifest without hook source folders has none", "[codegen]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(WriteProject(folder, ""));
  REQUIRE(manifest);
  CHECK(manifest.value_or(rex::codegen::ManifestConfig{}).hook_sources.empty());
}

REX_TEST_CASE("A manifest rejects a hook source entry that is not a folder string", "[codegen]") {
  const char* const bad[] = {"hook_sources = \"src\"\n", "hook_sources = [1]\n",
                             "hook_sources = [\"\"]\n"};
  for (const char* line : bad) {
    rex::test::TempFolder folder;
    Touch(folder.path / "default.xex");
    const auto path = folder.path / "demo_manifest.toml";
    std::ofstream(path) << "[project]\nname = \"demo\"\n"
                        << line << "[entrypoint]\nfile_path = \"default.xex\"\n";
    INFO(line);
    CHECK_FALSE(rex::codegen::ManifestConfig::Load(path));
  }
}

REX_TEST_CASE("The init manifest scans the src folder for hooks", "[codegen]") {
  rex::test::TempFolder folder;
  Touch(folder.path / "default.xex");
  const nlohmann::json data = {
      {"names", {{"original", "demo"}}},
      {"sdk_version", "1.0"},
      {"sdk_version_full", "1.0.0"},
      {"generated_on", "2026-10-11"},
      {"include_stamp", true},
      {"xex_path", "default.xex"},
      {"game_root", ""},
      {"out_directory_path", "generated"},
      {"modules", nlohmann::json::array()},
  };
  rex::codegen::TemplateRegistry registry;
  const auto path = folder.path / "demo_manifest.toml";
  std::ofstream(path) << registry.Render("init/manifest_toml", data.dump());
  const auto manifest = rex::codegen::ManifestConfig::Load(path);
  REQUIRE(manifest);
  CHECK(manifest.value_or(rex::codegen::ManifestConfig{}).hook_sources ==
        std::vector<std::string>{"src"});
}

namespace {

bool Mentions(const std::vector<std::string>& warnings, std::string_view text) {
  return std::ranges::any_of(warnings, [text](const std::string& warning) {
    return warning.find(text) != std::string::npos;
  });
}

fs::path WriteKeyed(const rex::test::TempFolder& folder, std::string_view project_keys,
                    std::string_view entrypoint_keys, std::string_view module_keys,
                    std::string_view shared_keys) {
  Touch(folder.path / "default.xex");
  fs::create_directories(folder.path / "game");
  Touch(folder.path / "game" / "a.xex");
  const auto path = folder.path / "demo_manifest.toml";
  std::ofstream(path) << shared_keys << "\n[project]\nname = \"demo\"\n"
                      << project_keys << "\n[entrypoint]\nfile_path = \"default.xex\"\n"
                      << entrypoint_keys
                      << "\n[[modules]]\nguest_path = \"game/a.xex\"\nfile_path = \"game/a.xex\"\n"
                      << module_keys;
  return path;
}

}  // namespace

REX_TEST_CASE("An unknown project key warns with the file", "[codegen][keys]") {
  rex::test::TempFolder folder;
  const auto manifest =
      rex::codegen::ManifestConfig::Load(WriteKeyed(folder, "game_rooot = \"x\"\n", "", "", ""));
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK(Mentions(manifest->warnings, "game_rooot"));
  CHECK(Mentions(manifest->warnings, "demo_manifest.toml"));
}

REX_TEST_CASE("A mistyped project key warns", "[codegen][keys]") {
  rex::test::TempFolder folder;
  const auto manifest =
      rex::codegen::ManifestConfig::Load(WriteKeyed(folder, "sdk_version = 5\n", "", "", ""));
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK(Mentions(manifest->warnings, "sdk_version"));
  CHECK(Mentions(manifest->warnings, "string"));
}

REX_TEST_CASE("An unknown entrypoint or module key warns on that binary", "[codegen][keys]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(
      WriteKeyed(folder, "", "skip_lrr = true\n", "ctr_as_locall = true\n", ""));
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK(Mentions(manifest->entrypoint.recompiler.load_warnings, "skip_lrr"));
  CHECK(Mentions(manifest->entrypoint.recompiler.load_warnings, "[entrypoint]"));
  CHECK_FALSE(Mentions(manifest->entrypoint.recompiler.load_warnings, "ctr_as_locall"));
  REQUIRE(manifest->modules.size() == 1);
  CHECK(Mentions(manifest->modules[0].recompiler.load_warnings, "ctr_as_locall"));
  CHECK(Mentions(manifest->modules[0].recompiler.load_warnings, "[[modules]]"));
}

REX_TEST_CASE("A shared layer warning is reported once", "[codegen][keys]") {
  rex::test::TempFolder folder;
  const auto manifest =
      rex::codegen::ManifestConfig::Load(WriteKeyed(folder, "", "", "", "skip_msrr = true\n"));
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK(Mentions(manifest->shared.load_warnings, "skip_msrr"));
  CHECK_FALSE(Mentions(manifest->entrypoint.recompiler.load_warnings, "skip_msrr"));
  CHECK_FALSE(Mentions(manifest->modules[0].recompiler.load_warnings, "skip_msrr"));
}

REX_TEST_CASE("A manifest with only known keys has no warnings", "[codegen][keys]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(
      WriteKeyed(folder, "sdk_version = \"1.0.0\"\nhook_sources = []\n", "", "", ""));
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK(manifest->warnings.empty());
  CHECK(manifest->shared.load_warnings.empty());
  CHECK(manifest->entrypoint.recompiler.load_warnings.empty());
  CHECK(manifest->modules[0].recompiler.load_warnings.empty());
}

namespace {

std::optional<rex::codegen::ManifestConfig> LoadVariants(const rex::test::TempFolder& folder,
                                                         std::string_view top,
                                                         std::string_view variants) {
  const auto path = folder.path / "demo_manifest.toml";
  std::ofstream(path) << "out_directory_path = \"generated\"\n"
                      << top << "[project]\nname = \"demo\"\n"
                      << variants;
  return rex::codegen::ManifestConfig::Load(path);
}

constexpr std::string_view kTwoVariants =
    "[variant.global.entrypoint]\nfile_path = \"global.xex\"\n"
    "[variant.asia.entrypoint]\nfile_path = \"asia.xex\"\n";

}  // namespace

REX_TEST_CASE("A manifest with variants refuses modules and top level address entries",
              "[codegen]") {
  rex::test::TempFolder folder;
  const auto loaded = LoadVariants(folder, "", kTwoVariants);
  REQUIRE(loaded);
  const auto manifest = loaded.value_or(rex::codegen::ManifestConfig{});
  REQUIRE(manifest.variants.size() == 2);
  CHECK(manifest.variants[0].name == "global");
  CHECK(manifest.variants[1].name == "asia");
  CHECK(manifest.variants[1].binary.recompiler.file_path == "asia.xex");
  CHECK(manifest.GetOutDirectory() == "generated");

  const std::string with_modules =
      std::string(kTwoVariants) + "[[modules]]\nfile_path = \"a.dll\"\nguest_path = \"a.dll\"\n";
  CHECK_FALSE(LoadVariants(folder, "", with_modules));
  CHECK_FALSE(
      LoadVariants(folder, "", std::string(kTwoVariants) + "[entrypoint]\nfile_path = \"x\"\n"));
  for (const char* entry :
       {"[functions.0x82000100]\nname = \"alpha\"\n",
        "[[switch_tables]]\naddress = 0x82000100\nregister = 3\nlabels = [1]\n",
        "[[midasm_hook]]\naddress = 0x82000100\nname = \"hook\"\n",
        "[[invalid_instructions]]\ndata = 1\nsize = 4\n", "[shim]\nname = 0x82000100\n"}) {
    INFO(entry);
    CHECK_FALSE(LoadVariants(folder, "", std::string(kTwoVariants) + entry));
  }
  CHECK_FALSE(
      LoadVariants(folder, "", std::string(kTwoVariants) + "[mmio.gpu]\nread = [0x7FC80000]\n"));
  CHECK_FALSE(LoadVariants(
      folder, "",
      std::string(kTwoVariants) + "[analysis]\nexception_handler_funcs = [0x82000100]\n"));
  for (const char* key : {"setjmp_address = 0x82000100\n", "longjmp_address = 0x82000100\n",
                          "function_table_base = 0x82000100\n"}) {
    INFO(key);
    CHECK_FALSE(LoadVariants(folder, key, kTwoVariants));
  }
  CHECK_FALSE(LoadVariants(folder, "",
                           "[variant.\"not an identifier\".entrypoint]\nfile_path = \"a.xex\"\n"));
  CHECK_FALSE(LoadVariants(folder, "", "[variant.global]\nfile_path = \"global.xex\"\n"));
  CHECK(LoadVariants(folder, "skip_lr = true\n", kTwoVariants));
}

REX_TEST_CASE("A manifest with variants refuses binary keys that a variant cannot set",
              "[codegen]") {
  rex::test::TempFolder folder;
  for (const char* key : {"out_directory_path", "project_name", "template_dir"}) {
    INFO(key);
    CHECK_FALSE(LoadVariants(folder, "",
                             std::format("[variant.global.entrypoint]\nfile_path = \"global.xex\"\n"
                                         "{} = \"other\"\n",
                                         key)));
  }
  for (const char* key : {"project_name", "template_dir"}) {
    INFO(key);
    { std::ofstream(folder.path / "included.toml") << key << " = \"other\"\n"; }
    CHECK_FALSE(LoadVariants(folder, "",
                             "[variant.global.entrypoint]\nfile_path = \"global.xex\"\n"
                             "includes = [\"included.toml\"]\n"));
  }
  const auto loaded = LoadVariants(folder, "template_dir = \"templates\"\n", kTwoVariants);
  REQUIRE(loaded);
  const auto manifest = loaded.value_or(rex::codegen::ManifestConfig{});
  for (const auto& variant : manifest.variants) {
    CHECK(variant.binary.recompiler.template_dir == "templates");
    CHECK(variant.binary.recompiler.project_name == "demo");
  }
}

REX_TEST_CASE("A manifest with variants refuses names that differ only in case", "[codegen]") {
  rex::test::TempFolder folder;
  CHECK_FALSE(LoadVariants(folder, "",
                           "[variant.Asia.entrypoint]\nfile_path = \"a.xex\"\n"
                           "[variant.asia.entrypoint]\nfile_path = \"b.xex\"\n"));
  CHECK(LoadVariants(folder, "",
                     "[variant.Asia.entrypoint]\nfile_path = \"a.xex\"\n"
                     "[variant.Europe.entrypoint]\nfile_path = \"b.xex\"\n"));
}

REX_TEST_CASE(
    "A manifest with variants refuses more than eight variants and names a compiler defines",
    "[codegen]") {
  rex::test::TempFolder folder;
  std::string nine;
  for (int index = 0; index < 9; ++index) {
    nine += std::format("[variant.v{}.entrypoint]\nfile_path = \"v{}.xex\"\n", index, index);
  }
  CHECK_FALSE(LoadVariants(folder, "", nine));
  std::string eight;
  for (int index = 0; index < 8; ++index) {
    eight += std::format("[variant.v{}.entrypoint]\nfile_path = \"v{}.xex\"\n", index, index);
  }
  CHECK(LoadVariants(folder, "", eight).has_value());
  for (const char* name : {"linux", "unix", "i386", "_hidden"}) {
    INFO(name);
    CHECK_FALSE(LoadVariants(
        folder, "", std::format("[variant.{}.entrypoint]\nfile_path = \"a.xex\"\n", name)));
  }
}

REX_TEST_CASE("A manifest reads the shaders section", "[codegen][shaders]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(WriteProject(folder, R"([shaders]
input = "assets"
layout = "config/shader_layout.toml"
include_directories = ["shaders", "more"]
out_directory_path = "generated/shaders"
targets = ["dxil", "spirv"]
dxc_directory = "tools"
)"));
  if (!manifest || !manifest->shaders) {
    FAIL("the manifest did not load with a shaders section");
    return;
  }
  const rex::codegen::ShadersConfig& shaders = *manifest->shaders;
  CHECK(shaders.input == "assets");
  CHECK(shaders.layout == "config/shader_layout.toml");
  CHECK(shaders.include_directories == std::vector<std::string>{"shaders", "more"});
  CHECK(shaders.out_directory_path == "generated/shaders");
  CHECK(shaders.targets == std::vector<std::string>{"dxil", "spirv"});
  CHECK(shaders.dxc_directory == "tools");
  // The section is not a key of the shared layer.
  CHECK(manifest->shared.load_warnings.empty());
  CHECK(manifest->entrypoint.recompiler.load_warnings.empty());
}

REX_TEST_CASE("A shaders section needs only the input and the output folder",
              "[codegen][shaders]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(
      WriteProject(folder, "[shaders]\ninput = \"assets\"\nout_directory_path = \"out\"\n"));
  if (!manifest || !manifest->shaders) {
    FAIL("the manifest did not load with a shaders section");
    return;
  }
  const rex::codegen::ShadersConfig& shaders = *manifest->shaders;
  CHECK(shaders.layout.empty());
  CHECK(shaders.include_directories.empty());
  CHECK(shaders.targets.empty());
  CHECK(shaders.dxc_directory.empty());
}

REX_TEST_CASE("A manifest without a shaders section has none", "[codegen][shaders]") {
  rex::test::TempFolder folder;
  const auto manifest = rex::codegen::ManifestConfig::Load(WriteProject(folder, ""));
  if (!manifest) {
    FAIL("the manifest did not load");
    return;
  }
  CHECK_FALSE(manifest->shaders.has_value());
}

REX_TEST_CASE("A shaders section with a key that is not known or a wrong type is refused",
              "[codegen][shaders]") {
  const char* const bad[] = {
      "[shaders]\ninput = \"a\"\nout_directory_path = \"o\"\nlayuot = \"x\"\n",
      "[shaders]\nout_directory_path = \"o\"\n",
      "[shaders]\ninput = \"a\"\n",
      "[shaders]\ninput = 1\nout_directory_path = \"o\"\n",
      "[shaders]\ninput = \"a\"\nout_directory_path = \"o\"\ntargets = \"dxil\"\n",
      "[shaders]\ninput = \"a\"\nout_directory_path = \"o\"\ninclude_directories = [1]\n",
  };
  for (const char* text : bad) {
    INFO(text);
    rex::test::TempFolder folder;
    CHECK_FALSE(rex::codegen::ManifestConfig::Load(WriteProject(folder, text)).has_value());
  }
}
