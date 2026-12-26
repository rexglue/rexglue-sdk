/**
 * @file        tests/unit/codegen/single_access_test.cpp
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
constexpr u32 kLfs = 0xC0230010;
constexpr u32 kLfsx = 0x7C23242E;
constexpr u32 kLfsu = 0xC4230010;
constexpr u32 kLfsux = 0x7C23246E;
constexpr u32 kStfs = 0xD0230010;
constexpr u32 kStfsx = 0x7C23252E;
constexpr u32 kStfsu = 0xD4230010;
constexpr u32 kStfsux = 0x7C23256E;
constexpr u32 kStfsSlot50 = 0xD0210050;
constexpr u32 kLfsSlot50 = 0xC0410050;

constexpr std::string_view kBothExact =
    "[entrypoint.accuracy]\nlfs = \"exact\"\nstfs = \"exact\"\n";

struct Form {
  u32 word;
  std::string_view fast;
  std::string_view exact;
};

constexpr Form kForms[] = {
    {kLfs, "\ttemp.u32 = REX_LOAD_U32(ctx.r3.u32 + 16);\n\tctx.f1.f64 = f64(temp.f32);\n",
     "\ttemp.u32 = REX_LOAD_U32(ctx.r3.u32 + 16);\n"
     "\tctx.f1.u64 = rex::ppc::SingleToDouble(temp.u32);\n"},
    {kLfsx, "\ttemp.u32 = REX_LOAD_U32(ctx.r3.u32 + ctx.r4.u32);\n\tctx.f1.f64 = f64(temp.f32);\n",
     "\ttemp.u32 = REX_LOAD_U32(ctx.r3.u32 + ctx.r4.u32);\n"
     "\tctx.f1.u64 = rex::ppc::SingleToDouble(temp.u32);\n"},
    {kLfsu,
     "\tea = 16 + ctx.r3.u32;\n\ttemp.u32 = REX_LOAD_U32(ea);\n"
     "\tctx.f1.f64 = f64(temp.f32);\n\tctx.r3.u32 = ea;\n",
     "\tea = 16 + ctx.r3.u32;\n\ttemp.u32 = REX_LOAD_U32(ea);\n"
     "\tctx.f1.u64 = rex::ppc::SingleToDouble(temp.u32);\n\tctx.r3.u32 = ea;\n"},
    {kLfsux,
     "\tea = ctx.r3.u32 + ctx.r4.u32;\n\ttemp.u32 = REX_LOAD_U32(ea);\n"
     "\tctx.f1.f64 = f64(temp.f32);\n\tctx.r3.u32 = ea;\n",
     "\tea = ctx.r3.u32 + ctx.r4.u32;\n\ttemp.u32 = REX_LOAD_U32(ea);\n"
     "\tctx.f1.u64 = rex::ppc::SingleToDouble(temp.u32);\n\tctx.r3.u32 = ea;\n"},
    {kStfs, "\ttemp.f32 = f32(ctx.f1.f64);\n\tREX_STORE_U32(ctx.r3.u32 + 16, temp.u32);\n",
     "\ttemp.u32 = rex::ppc::DoubleToSingle(ctx.f1.u64);\n"
     "\tREX_STORE_U32(ctx.r3.u32 + 16, temp.u32);\n"},
    {kStfsx, "\ttemp.f32 = f32(ctx.f1.f64);\n\tREX_STORE_U32(ctx.r3.u32 + ctx.r4.u32, temp.u32);\n",
     "\ttemp.u32 = rex::ppc::DoubleToSingle(ctx.f1.u64);\n"
     "\tREX_STORE_U32(ctx.r3.u32 + ctx.r4.u32, temp.u32);\n"},
    {kStfsu,
     "\tea = 16 + ctx.r3.u32;\n\ttemp.f32 = f32(ctx.f1.f64);\n"
     "\tREX_STORE_U32(ea, temp.u32);\n\tctx.r3.u32 = ea;\n",
     "\tea = 16 + ctx.r3.u32;\n\ttemp.u32 = rex::ppc::DoubleToSingle(ctx.f1.u64);\n"
     "\tREX_STORE_U32(ea, temp.u32);\n\tctx.r3.u32 = ea;\n"},
    {kStfsux,
     "\ttemp.f32 = f32(ctx.f1.f64);\n\tea = ctx.r3.u32 + ctx.r4.u32;\n"
     "\tREX_STORE_U32(ea, temp.u32);\n\tctx.r3.u32 = ea;\n",
     "\ttemp.u32 = rex::ppc::DoubleToSingle(ctx.f1.u64);\n\tea = ctx.r3.u32 + ctx.r4.u32;\n"
     "\tREX_STORE_U32(ea, temp.u32);\n\tctx.r3.u32 = ea;\n"},
};

std::string Generate(const std::vector<u32>& words, std::string_view flags) {
  const rex::test::PDataEntry pdata[] = {
      {rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset,
       static_cast<u32>(words.size())}};
  rex::test::TempFolder folder;
  const auto result =
      rex::test::GenerateFromImage(folder, rex::test::BuildCodeImage(words, pdata), flags);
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

REX_TEST_CASE("Single loads and stores use host conversions by default", "[codegen][single]") {
  for (const Form& form : kForms) {
    CAPTURE(form.word);
    const auto tree = Generate({form.word, kBlr}, "");
    CHECK(Has(tree, "ctx.fpscr.DisableFlushMode();\n"));
    CHECK(Has(tree, form.fast));
  }
}

REX_TEST_CASE("Exact single loads and stores convert the bits with no host float operation",
              "[codegen][single]") {
  for (const Form& form : kForms) {
    CAPTURE(form.word);
    const auto tree = Generate({form.word, kBlr}, kBothExact);
    CHECK(Has(tree, form.exact));
    CHECK_FALSE(Has(tree, "FlushMode"));
  }
}

REX_TEST_CASE("The lfs and stfs accuracy keys are independent", "[codegen][single]") {
  const auto tree = Generate({kLfs, kStfs, kBlr}, "[entrypoint.accuracy]\nlfs = \"exact\"\n");
  CHECK(Has(tree, "rex::ppc::SingleToDouble(temp.u32);"));
  CHECK(Has(tree, "temp.f32 = f32(ctx.f1.f64);"));
}

REX_TEST_CASE("Exact single loads and stores use the held stack slot", "[codegen][single]") {
  const std::string flags = "forward_stack_stores = true\n" + std::string(kBothExact);
  const auto tree = Generate({kStfsSlot50, kLfsSlot50, kBlr}, flags);
  CHECK(Has(tree, "fwd0.u32 = rex::ppc::DoubleToSingle(ctx.f1.u64);"));
  CHECK(Has(tree, "ctx.f2.u64 = rex::ppc::SingleToDouble(fwd0.u32);"));
}
