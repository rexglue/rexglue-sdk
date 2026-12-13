/**
 * @file        tests/unit/codegen/variant_address_test.cpp
 * @brief       Named guest addresses of a project with two variants
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>

#include "code_image.h"
#include "temp_folder.h"
#include "variant_project.h"

namespace {

namespace fs = std::filesystem;
using rex::test::AsiaAddress;
using rex::test::GlobalAddress;

constexpr std::string_view kBody = "REX_MIDASM_HOOK(NamedStep, (PPCRegister& value)) {}\n";

/** Writes a hook source file in the hooks folder of a project. */
void WriteHooks(const rex::test::TempFolder& folder, std::string_view text) {
  fs::create_directories(folder.path / "hooks");
  std::ofstream(folder.path / "hooks" / "hooks.cpp") << text;
}

/** Returns the text of one generated function. */
std::string FunctionBody(const std::string& tree, std::string_view name) {
  const auto begin = tree.find(std::format("DEFINE_REX_FUNC({})", name));
  if (begin == std::string::npos) {
    return {};
  }
  return tree.substr(begin, tree.find("\n}\n", begin) - begin);
}

std::string Sites(u32 site, u32 target = 0) {
  if (target == 0) {
    target = site;
  }
  return std::format("kSite = 0x{:08X}\nkTarget = 0x{:08X}\n", site, target);
}

}  // namespace

REX_TEST_CASE("A mid function hook at a named address attaches at each variant's address",
              "[codegen]") {
  rex::test::TempFolder folder;
  WriteHooks(folder, std::string(kBody) + "REX_MIDASM_AT(NamedStep, kSite, before, r3);\n");
  const auto result = rex::test::GenerateVariantProject(
      folder.path, Sites(GlobalAddress(3), GlobalAddress(3)), Sites(AsiaAddress(5), AsiaAddress(5)),
      "hook_sources = [\"hooks\"]\n");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const fs::path out = folder.path / "generated";
  const std::string global = rex::test::ReadGeneratedTree(out / "global");
  const std::string asia = rex::test::ReadGeneratedTree(out / "asia");
  CHECK(FunctionBody(global, "global_alpha").contains("NamedStep("));
  CHECK_FALSE(FunctionBody(global, "global_beta").contains("NamedStep("));
  CHECK(FunctionBody(asia, "asia_alpha").contains("NamedStep("));
  CHECK_FALSE(FunctionBody(asia, "asia_extra").contains("NamedStep("));
  CHECK_FALSE(FunctionBody(asia, "asia_beta").contains("NamedStep("));
}

REX_TEST_CASE("A named branch target resolves in each variant", "[codegen]") {
  rex::test::TempFolder folder;
  WriteHooks(folder,
             "REX_MIDASM_BRANCH(NamedBranch, (PPCRegister& value)) { return true; }\n"
             "REX_MIDASM_AT(NamedBranch, kSite, before, kTarget, r3);\n");
  const auto result = rex::test::GenerateVariantProject(
      folder.path, Sites(GlobalAddress(2), GlobalAddress(3)), Sites(AsiaAddress(4), AsiaAddress(5)),
      "hook_sources = [\"hooks\"]\n");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const fs::path out = folder.path / "generated";
  CHECK(FunctionBody(rex::test::ReadGeneratedTree(out / "global"), "global_alpha")
            .contains(std::format("goto loc_{:X};", GlobalAddress(3))));
  CHECK(FunctionBody(rex::test::ReadGeneratedTree(out / "asia"), "asia_alpha")
            .contains(std::format("goto loc_{:X};", AsiaAddress(5))));
}

REX_TEST_CASE("An unknown address name fails codegen with its file and line", "[codegen]") {
  rex::test::TempFolder folder;
  WriteHooks(folder, std::string(kBody) + "REX_MIDASM_AT(NamedStep, kNowhere, before, r3);\n");
  const auto result = rex::test::GenerateVariantProject(
      folder.path, Sites(GlobalAddress(3)), Sites(AsiaAddress(5)), "hook_sources = [\"hooks\"]\n");
  REQUIRE_FALSE(result);
  CHECK(result.error().message.contains("hooks.cpp:2"));
  CHECK(result.error().message.contains("'kNowhere'"));

  WriteHooks(folder,
             std::string(kBody) + std::format("REX_MIDASM_AT(NamedStep, 0x{:08X}, before, r3);\n",
                                              GlobalAddress(3)));
  const auto literal = rex::test::GenerateVariantProject(
      folder.path, Sites(GlobalAddress(3)), Sites(AsiaAddress(5)), "hook_sources = [\"hooks\"]\n");
  REQUIRE_FALSE(literal);
  CHECK(literal.error().message.contains("hooks.cpp:2"));
  CHECK(literal.error().message.contains(
      "a hook site needs an address name in a project with variants"));
}

REX_TEST_CASE("An address name missing from one variant fails codegen", "[codegen]") {
  rex::test::TempFolder folder;
  WriteHooks(folder, std::string(kBody) + "REX_MIDASM_AT(NamedStep, kOnlyGlobal, before, r3);\n");
  const std::string only_global = std::format("kOnlyGlobal = 0x{:08X}\n", GlobalAddress(3));
  const auto used = rex::test::GenerateVariantProject(folder.path, only_global, {},
                                                      "hook_sources = [\"hooks\"]\n");
  REQUIRE_FALSE(used);
  CHECK(used.error().message.contains("hooks.cpp:2"));
  CHECK(used.error().message.contains("variant 'asia' has no address name 'kOnlyGlobal'"));

  rex::test::TempFolder unused_folder;
  const auto unused = rex::test::GenerateVariantProject(unused_folder.path, only_global, {});
  REQUIRE_FALSE(unused);
  CHECK(unused.error().message.contains("Variant 'asia' has no address name 'kOnlyGlobal'"));
}
