/**
 * @file        tests/unit/codegen/variant_project_test.cpp
 * @brief       The two variant project that the compile test builds, written and checked
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "fixture_dir.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>

#include <rex/platform/process.h>

#include "temp_folder.h"
#include "variant_project.h"

namespace {

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

REX_TEST_CASE("The project with two variants is written for the compile test", "[codegen]") {
  rex::test::TempFolder scratch;
  std::filesystem::path folder = scratch.path;
  if (const auto given = rex::platform::GetEnvironmentValue("REX_VARIANT_PROJECT_DIR")) {
    folder = std::filesystem::path(*given);
  }
  const auto result = rex::test::GenerateVariantProject(
      folder, {}, {},
      std::format("hook_sources = [\"{}\"]\n",
                  rex::test::ResolveTestDataPath(REX_VARIANTS_HOOK_DIR).generic_string()));
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);

  const std::filesystem::path out = folder / "generated";
  const std::string shared = ReadText(out / "demo_slots.cpp");
  CHECK(shared.contains("extern \"C\" REX_FUNC(alpha)"));
  CHECK(shared.contains("extern \"C\" REX_FUNC(__imp__beta)"));
  CHECK_FALSE(shared.contains("extra"));
  for (const char* variant : {"global", "asia"}) {
    const std::string tree = ReadText(out / variant / "demo_slots.cpp");
    CHECK(tree.contains(std::string(variant) + "_alpha,"));
    CHECK(tree.contains(std::string("__imp__") + variant + "_alpha,"));
    CHECK_FALSE(tree.contains(std::string(variant) + "_extra,"));
    CHECK(std::filesystem::exists(out / variant / "demo_recomp.0.cpp"));
    CHECK(std::filesystem::exists(out / variant / "demo_init.cpp"));
    CHECK(std::filesystem::exists(out / variant / "demo_register.cpp"));
  }
  CHECK(std::filesystem::exists(out / "demo_variants.cpp"));
}

REX_TEST_CASE("The project with one variant is written for the compile test", "[codegen]") {
  rex::test::TempFolder scratch;
  std::filesystem::path folder = scratch.path;
  if (const auto given = rex::platform::GetEnvironmentValue("REX_VARIANT_SINGLE_PROJECT_DIR")) {
    folder = std::filesystem::path(*given);
  }
  const auto result = rex::test::GenerateVariantProject(folder, {}, {}, {}, false);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  CHECK(std::filesystem::exists(folder / "generated" / "global" / "demo_recomp.0.cpp"));
}

REX_TEST_CASE("A manifest with one variant table writes the variant forms", "[codegen]") {
  rex::test::TempFolder folder;
  const auto result = rex::test::GenerateVariantProject(folder.path, {}, {}, {}, false);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const std::filesystem::path out = folder.path / "generated";
  const std::string variants = ReadText(out / "rex_variants.h");
  CHECK(variants.contains("#define REX_VARIANT_COUNT 1"));
  CHECK(variants.contains("#define REX_VARIANTS(X) X(global)"));
  CHECK(
      ReadText(out / "demo_addresses.h").contains("inline rex::ppc::NamedAddress kCounterAddress"));
  CHECK(ReadText(out / "global" / "demo_slots.cpp").contains("rex_named_global_alpha"));
  CHECK_FALSE(std::filesystem::exists(out / "asia"));
}

REX_TEST_CASE("Generating a tree again leaves the slot files of the tree alone", "[codegen]") {
  rex::test::TempFolder folder;
  REQUIRE(rex::test::GenerateVariantProject(folder.path));
  const std::filesystem::path slots = folder.path / "generated" / "global" / "demo_slots.cpp";
  const std::filesystem::path header = folder.path / "generated" / "global" / "demo_slots.h";
  const auto cpp_time = std::filesystem::last_write_time(slots);
  const auto header_time = std::filesystem::last_write_time(header);
  REQUIRE(rex::test::GenerateVariantProject(folder.path));
  CHECK((std::filesystem::last_write_time(slots) == cpp_time));
  CHECK((std::filesystem::last_write_time(header) == header_time));
}
