/**
 * @file        tests/unit/codegen/config_keys_test.cpp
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
#include <string>
#include <string_view>
#include <vector>

#include "codegen/config.h"

using rex::codegen::Accuracy;
using rex::codegen::RecompilerConfig;
using rex::test::WriteText;

namespace {

constexpr const char* kBase = "file_path = \"game.xex\"\nout_directory_path = \"out\"\n";

bool Mentions(const std::vector<std::string>& warnings, std::string_view text) {
  return std::ranges::any_of(warnings, [text](const std::string& warning) {
    return warning.find(text) != std::string::npos;
  });
}

struct Loaded {
  RecompilerConfig config;
  bool ok = false;
};

Loaded LoadBody(std::string_view body) {
  rex::test::TempFolder folder("rexglue_config_keys_");
  WriteText(folder.path / "game.toml", std::string(kBase) + std::string(body));
  Loaded loaded;
  loaded.ok = loaded.config.Load((folder.path / "game.toml").string());
  return loaded;
}

}  // namespace

REX_TEST_CASE("An unknown top level key warns with its name and file", "[codegen][config][keys]") {
  const auto loaded = LoadBody("skip_lrr = true\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "skip_lrr"));
  CHECK(Mentions(loaded.config.load_warnings, "game.toml"));
}

REX_TEST_CASE("A key with the wrong type warns and the load still succeeds",
              "[codegen][config][keys]") {
  const auto loaded = LoadBody("skip_lr = \"yes\"\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "skip_lr"));
  CHECK(Mentions(loaded.config.load_warnings, "boolean"));
}

REX_TEST_CASE("An unknown key inside a table warns with the full key path",
              "[codegen][config][keys]") {
  const auto loaded = LoadBody("[analysis]\nbogus = 1\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "analysis.bogus"));
}

REX_TEST_CASE("An unknown key in a function entry warns with the address",
              "[codegen][config][keys]") {
  const auto loaded = LoadBody("[functions]\n0x82000000 = { nam = \"x\" }\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "functions.0x82000000.nam"));
}

REX_TEST_CASE("An unknown key in an array entry warns with the entry number",
              "[codegen][config][keys]") {
  const auto loaded =
      LoadBody("[[midasm_hook]]\naddress = 0x82000000\nname = \"hook\"\nadress = 1\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "midasm_hook[0].adress"));
}

REX_TEST_CASE("Keys of removed settings warn as unknown", "[codegen][config][keys]") {
  const auto loaded = LoadBody(
      "indirect_calls = [0x82000010]\n[analysis]\nmax_jump_extension = 1\n"
      "large_function_threshold = 1\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "indirect_calls"));
  CHECK(Mentions(loaded.config.load_warnings, "analysis.max_jump_extension"));
  CHECK(Mentions(loaded.config.load_warnings, "analysis.large_function_threshold"));
}

REX_TEST_CASE("A table that uses only known keys has no warnings", "[codegen][config][keys]") {
  const auto loaded = LoadBody(
      "project_name = \"demo\"\ntemplate_dir = \"t\"\nlongjmp_address = 0x82000000\n"
      "setjmp_address = 0x82000004\nskip_lr = true\nskip_msr = true\nctr_as_local = true\n"
      "xer_as_local = true\nreserved_as_local = true\ncr_as_local = true\n"
      "non_argument_as_local = true\nnon_volatile_as_local = true\nforward_stack_stores = true\n"
      "generate_exception_handlers = true\nis_dll = false\n"
      "[analysis]\n"
      "exception_handler_funcs = [0x82000020]\n"
      "[functions]\n0x82000030 = { size = 8, name = \"f\", share_registers = true }\n"
      "[[invalid_instructions]]\ndata = 0x82000040\nsize = 4\n"
      "[[switch_tables]]\naddress = 0x82000050\nregister = 11\nlabels = [0x82000054]\n"
      "[[midasm_hook]]\naddress = 0x82000060\nname = \"h\"\nregisters = [\"r3\"]\nreturn = true\n"
      "[mmio.gpu]\nread = [0x82000070]\nwrite = [0x82000074]\n"
      "[mmio.apu]\nread = [0x82000078]\nwrite = [0x8200007c]\n"
      "[accuracy]\nvmaddfp = \"exact\"\nvnmsubfp = \"fast\"\nvmsum3fp128 = \"exact\"\n"
      "vmsum4fp128 = \"exact\"\nvrefp = \"fast\"\nvrsqrtefp = \"fast\"\nvexptefp = \"exact\"\n"
      "fres = \"fast\"\nfrsqrte = \"exact\"\nlfs = \"exact\"\nstfs = \"fast\"\n");
  CHECK(loaded.config.load_warnings.empty());
}

REX_TEST_CASE("An accuracy key set to exact applies only to its instruction",
              "[codegen][config][keys]") {
  const auto defaults = LoadBody("");
  const auto& da = defaults.config.accuracy;
  CHECK(da.vmaddfp == Accuracy::kFast);
  CHECK(da.vnmsubfp == Accuracy::kFast);
  CHECK(da.vmsum3fp128 == Accuracy::kFast);
  CHECK(da.vmsum4fp128 == Accuracy::kFast);
  CHECK(da.vrefp == Accuracy::kFast);
  CHECK(da.vrsqrtefp == Accuracy::kFast);
  CHECK(da.vexptefp == Accuracy::kFast);
  CHECK(da.fres == Accuracy::kFast);
  CHECK(da.frsqrte == Accuracy::kFast);
  CHECK(da.lfs == Accuracy::kFast);
  CHECK(da.stfs == Accuracy::kFast);

  const auto loaded = LoadBody("[accuracy]\nvmsum4fp128 = \"exact\"\nvrefp = \"fast\"\n");
  CHECK(loaded.config.load_warnings.empty());
  const auto& a = loaded.config.accuracy;
  CHECK(a.vmaddfp == Accuracy::kFast);
  CHECK(a.vnmsubfp == Accuracy::kFast);
  CHECK(a.vmsum3fp128 == Accuracy::kFast);
  CHECK(a.vmsum4fp128 == Accuracy::kExact);
  CHECK(a.vrefp == Accuracy::kFast);
  CHECK(a.vrsqrtefp == Accuracy::kFast);
  CHECK(a.vexptefp == Accuracy::kFast);
  CHECK(a.fres == Accuracy::kFast);
  CHECK(a.frsqrte == Accuracy::kFast);
  CHECK(a.lfs == Accuracy::kFast);
  CHECK(a.stfs == Accuracy::kFast);
}

REX_TEST_CASE("An accuracy value other than fast or exact warns and keeps fast",
              "[codegen][config][keys]") {
  const auto loaded = LoadBody("[accuracy]\nvexptefp = \"precise\"\n");
  CHECK(loaded.ok);
  CHECK(Mentions(loaded.config.load_warnings, "accuracy.vexptefp"));
  CHECK(loaded.config.accuracy.vexptefp == Accuracy::kFast);
}

REX_TEST_CASE("An accuracy key for an instruction without a fast form warns",
              "[codegen][config][keys]") {
  const auto loaded = LoadBody("[accuracy]\nvlogefp = \"fast\"\n");
  CHECK(Mentions(loaded.config.load_warnings, "accuracy.vlogefp"));
}

REX_TEST_CASE("A vector_math table warns with the new table name and is not read",
              "[codegen][config][keys]") {
  const auto loaded = LoadBody("[vector_math]\nvrefp = \"exact\"\n");
  CHECK(loaded.ok);
  REQUIRE(loaded.config.load_warnings.size() == 1);
  CHECK(Mentions(loaded.config.load_warnings, "[vector_math] table has no effect"));
  CHECK(Mentions(loaded.config.load_warnings, "[accuracy]"));
  CHECK(loaded.config.accuracy.vrefp == Accuracy::kFast);
}

REX_TEST_CASE("A function table base that is not 64 KB aligned fails validation",
              "[codegen][config][keys]") {
  RecompilerConfig config;
  config.function_table_base = 0x8E001000;
  const auto result = config.Validate();
  CHECK_FALSE(result.valid);
  CHECK(Mentions(result.errors, "function_table_base"));
}

REX_TEST_CASE("A function table base outside the heap range fails validation",
              "[codegen][config][keys]") {
  RecompilerConfig below;
  below.function_table_base = 0x7FFF0000;
  RecompilerConfig above;
  above.function_table_base = 0x90000000;
  CHECK_FALSE(below.Validate().valid);
  CHECK_FALSE(above.Validate().valid);
}

REX_TEST_CASE("A function table base inside the heap range loads", "[codegen][config][keys]") {
  const auto loaded = LoadBody("function_table_base = 0x8E000000\n");
  CHECK(loaded.ok);
  CHECK(loaded.config.function_table_base == 0x8E000000);
}

REX_TEST_CASE("A misaligned function table base fails the load", "[codegen][config][keys]") {
  CHECK_FALSE(LoadBody("function_table_base = 0x8E001000\n").ok);
}

REX_TEST_CASE("The keys of the xd3d table are known and others warn", "[codegen][config][keys]") {
  const auto loaded = LoadBody("[xd3d]\nconstants_offset = 0x480\nstride = 4\n");
  CHECK(loaded.ok);
  CHECK_FALSE(Mentions(loaded.config.load_warnings, "xd3d.constants_offset"));
  CHECK(Mentions(loaded.config.load_warnings, "xd3d.stride"));
}
