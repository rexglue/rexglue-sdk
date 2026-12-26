/**
 * @file        tests/unit/codegen/system_emit_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "code_image.h"
#include "rex_test.h"
#include "temp_folder.h"

#include <string>
#include <string_view>
#include <vector>

namespace {

using rex::u32;

constexpr u32 kBlr = 0x4E800020;
constexpr u32 kMftbR3 = 0x7C6C42E6;
constexpr u32 kMftbuR3 = 0x7C6D42E6;

std::string Generate(const std::vector<u32>& words) {
  const rex::test::PDataEntry pdata[] = {
      {rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset,
       static_cast<u32>(words.size())}};
  rex::test::TempFolder folder;
  const auto result =
      rex::test::GenerateFromImage(folder, rex::test::BuildCodeImage(words, pdata), "");
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  const auto tree = rex::test::ReadGeneratedTree(folder.path / "generated" / "entry");
  const auto begin = tree.find("DEFINE_REX_FUNC(xstart)");
  REQUIRE(begin != std::string::npos);
  return tree.substr(begin, tree.find("\n}\n", begin) - begin);
}

bool Has(const std::string& tree, std::string_view text) {
  return tree.find(text) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("mftb reads the whole time base", "[codegen][system]") {
  const auto tree = Generate({kMftbR3, kBlr});
  CHECK(Has(tree, ".u64 = REX_QUERY_TIMEBASE();"));
}

REX_TEST_CASE("mftbu reads the upper half of the time base", "[codegen][system]") {
  const auto tree = Generate({kMftbuR3, kBlr});
  CHECK(Has(tree, ".u64 = REX_QUERY_TIMEBASE() >> 32;"));
}
