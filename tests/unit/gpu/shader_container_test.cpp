/**
 * @file        tests/unit/gpu/shader_container_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <string>
#include <vector>

#include <rex/hash.h>
#include <rex/xenos/shader_cache.h>

#include "gpu/shader_container_builder.h"
#include "xenos/shader/shader_container.h"

namespace {

using rex::u16;
using rex::u32;
using rex::u8;
using namespace rex::xenos;
using namespace shader_test;

Fixture FullVertex() {
  Fixture f;
  f.vertex = true;
  f.constants = {{"alpha", ConstantRegisterSet::kFloat, 4, 3},
                 {"beta", ConstantRegisterSet::kInt, 1, 1},
                 {"gamma", ConstantRegisterSet::kBool, 2, 1},
                 {"delta", ConstantRegisterSet::kSampler, 0, 1}};
  f.floats = {{8, {0x3F800000, 0x40000000, 0x40400000, 0x40800000}},
              {12, {0x41200000, 0x41A00000}}};
  f.ints = {{8992 + 12, {0x01020304}}, {8992 + 20, {0x0A0B0C0D, 0x0E0F1011}}};
  f.bools = {{8960, {{0xFFFFFFFE, 0x00000001}}}, {8964, {{0xFFFF0000, 0x00000004}, {0, 7}}}};
  f.elements = {{ShaderUsage::kPosition, 0, 0}, {ShaderUsage::kTexCoord, 2, 5}};
  f.interpolators = {{ShaderUsage::kTexCoord, 1, 3}, {ShaderUsage::kColor, 0, 7}};
  return f;
}

Fixture FullPixel() {
  Fixture f = FullVertex();
  f.vertex = false;
  f.elements.clear();
  f.pixel_outputs = kPixelOutputColor0 | kPixelOutputDepth;
  // A pixel shader stores its float literals with a base of 256.
  f.floats[0].register_index += 256;
  f.floats[1].register_index += 256;
  return f;
}

void ExpectFailure(const std::vector<u8>& bytes, const char* field) {
  auto result = ShaderContainer::Parse(bytes);
  REQUIRE_FALSE(result.has_value());
  INFO(result.error().message);
  CHECK(result.error().message.find(field) != std::string::npos);
}

/** Cuts the container at an offset and lets the header size state the cut. */
std::vector<u8> CutAt(const std::vector<u8>& bytes, size_t length) {
  std::vector<u8> cut(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(length));
  SetU32(cut, kVirtualSizeAt, static_cast<u32>(length));
  SetU32(cut, kPhysicalSizeAt, 0);
  return cut;
}

}  // namespace

REX_TEST_CASE("A vertex container with every table parses", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  auto result = ShaderContainer::Parse(built.bytes);
  REQUIRE(result.has_value());
  const ShaderContainer& c = *result;
  CHECK(c.GetType() == ShaderContainerType::kVertex);
  CHECK(c.GetSize() == built.bytes.size());

  REQUIRE(c.GetMicrocode().size() == 3);
  CHECK(rex::byte_swap(c.GetMicrocode()[0]) == 0x11111111);
  CHECK(rex::byte_swap(c.GetMicrocode()[2]) == 0x33333333);

  REQUIRE(c.GetConstants().size() == 4);
  CHECK(c.GetConstants()[0].name == "alpha");
  CHECK(c.GetConstants()[0].register_set == ConstantRegisterSet::kFloat);
  CHECK(c.GetConstants()[0].register_index == 4);
  CHECK(c.GetConstants()[0].register_count == 3);
  CHECK(c.GetConstants()[3].name == "delta");
  CHECK(c.GetConstants()[3].register_set == ConstantRegisterSet::kSampler);

  REQUIRE(c.GetFloatLiterals().size() == 2);
  CHECK(c.GetFloatLiterals()[0].register_index == 8);
  CHECK(c.GetFloatLiteralRegister(c.GetFloatLiterals()[0]) == 8);
  CHECK(c.GetFloatLiterals()[0].float_count == 4);
  CHECK(c.GetFloatLiterals()[0].values ==
        std::vector<u32>{0x3F800000, 0x40000000, 0x40400000, 0x40800000});
  CHECK(c.GetFloatLiterals()[1].float_count == 2);
  CHECK(c.GetFloatLiterals()[1].values.size() == 4);
  CHECK(c.GetFloatLiterals()[1].values[1] == 0x41A00000);

  REQUIRE(c.GetIntLiterals().size() == 2);
  CHECK(c.GetIntLiterals()[0].register_index == 9004);
  CHECK(ShaderContainer::GetIntLiteralRegister(c.GetIntLiterals()[0]) == 3);
  CHECK(ShaderContainer::GetIntLiteralRegister(c.GetIntLiterals()[1]) == 5);
  CHECK(c.GetIntLiterals()[1].values == std::vector<u32>{0x0A0B0C0D, 0x0E0F1011});

  REQUIRE(c.GetBoolLiterals().size() == 2);
  CHECK(c.GetBoolLiterals()[0].register_index == 8960);
  REQUIRE(c.GetBoolLiterals()[0].words.size() == 1);
  CHECK(c.GetBoolLiterals()[0].words[0].mask == 0xFFFFFFFE);
  CHECK(c.GetBoolLiterals()[0].words[0].value == 1);
  CHECK(c.GetBoolLiterals()[1].register_index == 8964);
  REQUIRE(c.GetBoolLiterals()[1].words.size() == 2);
  CHECK(c.GetBoolLiterals()[1].words[1].mask == 0);
  CHECK(c.GetBoolLiterals()[1].words[1].value == 7);

  REQUIRE(c.GetVertexElements().size() == 2);
  CHECK(c.GetVertexElements()[1].usage == ShaderUsage::kTexCoord);
  CHECK(c.GetVertexElements()[1].usage_index == 2);
  CHECK(c.GetVertexElements()[1].address == 5);

  REQUIRE(c.GetInterpolators().size() == 2);
  CHECK(c.GetInterpolators()[1].usage == ShaderUsage::kColor);
  CHECK(c.GetInterpolators()[1].register_index == 7);
  CHECK(c.GetPixelOutputs() == 0);
}

REX_TEST_CASE("A pixel container with every table parses", "[gpu][shader]") {
  const Built built = Build(FullPixel());
  auto result = ShaderContainer::Parse(built.bytes);
  REQUIRE(result.has_value());
  const ShaderContainer& c = *result;
  CHECK(c.GetType() == ShaderContainerType::kPixel);
  CHECK(c.GetPixelOutputs() == (kPixelOutputColor0 | kPixelOutputDepth));
  CHECK(c.GetVertexElements().empty());
  REQUIRE(c.GetInterpolators().size() == 2);
  CHECK(c.GetInterpolators()[0].usage == ShaderUsage::kTexCoord);
  CHECK(c.GetInterpolators()[0].usage_index == 1);
  CHECK(c.GetInterpolators()[0].register_index == 3);
  CHECK(c.GetConstants().size() == 4);
  CHECK(c.GetMicrocode().size() == 3);
}

REX_TEST_CASE("A container without a constant table parses with an empty table", "[gpu][shader]") {
  Fixture f = FullVertex();
  f.constant_table = false;
  auto result = ShaderContainer::Parse(Build(f).bytes);
  REQUIRE(result.has_value());
  CHECK(result->GetConstants().empty());
  CHECK(result->GetFloatLiterals().size() == 2);
  CHECK(result->GetMicrocode().size() == 3);
}

REX_TEST_CASE("A container without a definition table has no literals", "[gpu][shader]") {
  Fixture f = FullPixel();
  f.definition_table = false;
  auto result = ShaderContainer::Parse(Build(f).bytes);
  REQUIRE(result.has_value());
  CHECK(result->GetFloatLiterals().empty());
  CHECK(result->GetIntLiterals().empty());
  CHECK(result->GetBoolLiterals().empty());
}

REX_TEST_CASE("A container truncated inside the constant table is an error", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  ExpectFailure(CutAt(built.bytes, built.constant_table_start + 20), "constant table");
  ExpectFailure(CutAt(built.bytes, built.constant_table_start + 40), "constant entries");
}

REX_TEST_CASE("A container truncated inside the definition table is an error", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  ExpectFailure(CutAt(built.bytes, built.definition_table_start + 10), "definition table");
  ExpectFailure(CutAt(built.bytes, built.definition_table_start + 24), "past the");
}

REX_TEST_CASE("A container truncated inside the shader is an error", "[gpu][shader]") {
  Fixture f = FullVertex();
  f.floats.clear();
  const Built built = Build(f);
  ExpectFailure(CutAt(built.bytes, built.shader_start + 8), "shader header");
  ExpectFailure(CutAt(built.bytes, built.shader_start + 0x24), "microcode");
}

REX_TEST_CASE("A container shorter than its header is an error", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  ExpectFailure(std::vector<u8>(built.bytes.begin(), built.bytes.begin() + 12), "header");
}

REX_TEST_CASE("An offset outside the container is an error", "[gpu][shader]") {
  const Built built = Build(FullVertex());

  std::vector<u8> bad_constants = built.bytes;
  SetU32(bad_constants, kConstantTableAt, static_cast<u32>(built.bytes.size()));
  ExpectFailure(bad_constants, "constant table");

  std::vector<u8> bad_definitions = built.bytes;
  SetU32(bad_definitions, kDefinitionTableAt, static_cast<u32>(built.bytes.size() + 100));
  ExpectFailure(bad_definitions, "definition table");

  std::vector<u8> bad_shader = built.bytes;
  SetU32(bad_shader, kShaderAt, static_cast<u32>(built.bytes.size()));
  ExpectFailure(bad_shader, "shader header");

  std::vector<u8> bad_microcode = built.bytes;
  SetU32(bad_microcode, built.shader_start, 0x100000);
  ExpectFailure(bad_microcode, "microcode");

  std::vector<u8> bad_count = built.bytes;
  SetU32(bad_count, built.constant_table_start + 4 + 12, 0x10000);
  ExpectFailure(bad_count, "constant entries");

  std::vector<u8> bad_sizes = built.bytes;
  SetU32(bad_sizes, kPhysicalSizeAt, 0x7FFFFFFF);
  ExpectFailure(bad_sizes, "physical size");
}

REX_TEST_CASE("A container with a wrong magic is an error", "[gpu][shader]") {
  std::vector<u8> bytes = Build(FullPixel()).bytes;
  SetU32(bytes, kFlagsAt, 0x102B1101);
  CHECK_FALSE(ShaderContainer::HasContainerFlags(bytes));
  ExpectFailure(bytes, "magic");
}

REX_TEST_CASE("The container flags test matches both shader types", "[gpu][shader]") {
  CHECK(ShaderContainer::HasContainerFlags(Build(FullVertex()).bytes));
  CHECK(ShaderContainer::HasContainerFlags(Build(FullPixel()).bytes));
  CHECK_FALSE(ShaderContainer::HasContainerFlags(std::vector<u8>{0x10, 0x2A}));
}

REX_TEST_CASE("A constant name without a terminator is an error", "[gpu][shader]") {
  Fixture f;
  f.definition_table = false;
  f.constants = {{"name", ConstantRegisterSet::kFloat, 0, 1}};
  const Built built = Build(f);
  const size_t terminator = built.constant_table_start + 4 + 28 + 20 + 4;
  ExpectFailure(CutAt(built.bytes, terminator), "not terminated");
}

REX_TEST_CASE("The container hash covers the declared size only", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  auto plain = ShaderContainer::Parse(built.bytes);
  REQUIRE(plain.has_value());
  CHECK(plain->GetHash() == rex::HashXXH3(built.bytes));
  auto plain_file = rex::xenos::GetShaderHash(built.bytes);
  REQUIRE(plain_file.has_value());
  CHECK(*plain_file == plain->GetHash());

  std::vector<u8> padded = built.bytes;
  padded.insert(padded.end(), {0xDE, 0xAD, 0xBE, 0xEF});
  auto with_tail = ShaderContainer::Parse(padded);
  REQUIRE(with_tail.has_value());
  CHECK(with_tail->GetSize() == built.bytes.size());
  CHECK(with_tail->GetHash() == plain->GetHash());
  auto tail_file = rex::xenos::GetShaderHash(padded);
  REQUIRE(tail_file.has_value());
  CHECK(*tail_file == *plain_file);

  std::vector<u8> changed = built.bytes;
  changed.back() ^= 0xFF;
  auto other = ShaderContainer::Parse(changed);
  REQUIRE(other.has_value());
  CHECK(other->GetHash() != plain->GetHash());
  auto changed_file = rex::xenos::GetShaderHash(changed);
  REQUIRE(changed_file.has_value());
  CHECK(*changed_file == other->GetHash());

  const std::vector<u8> short_file(built.bytes.begin(), built.bytes.begin() + 8);
  CHECK_FALSE(rex::xenos::GetShaderHash(short_file).has_value());
  std::vector<u8> no_magic = built.bytes;
  no_magic[0] = 0;
  CHECK_FALSE(rex::xenos::GetShaderHash(no_magic).has_value());
}

REX_TEST_CASE("A vertex container skips the words before its lists", "[gpu][shader]") {
  Fixture f = FullVertex();
  f.list_skip = 3;
  auto result = ShaderContainer::Parse(Build(f).bytes);
  REQUIRE(result.has_value());
  REQUIRE(result->GetVertexElements().size() == 2);
  CHECK(result->GetVertexElements()[1].address == 5);
  REQUIRE(result->GetInterpolators().size() == 2);
  CHECK(result->GetInterpolators()[1].register_index == 7);
}

REX_TEST_CASE("A pixel container reads its interpolators from the header end", "[gpu][shader]") {
  Fixture f = FullPixel();
  f.list_skip = 5;
  auto result = ShaderContainer::Parse(Build(f).bytes);
  REQUIRE(result.has_value());
  REQUIRE(result->GetInterpolators().size() == 2);
  CHECK(result->GetInterpolators()[0].usage == ShaderUsage::kTexCoord);
  CHECK(result->GetInterpolators()[0].register_index == 3);
  CHECK(result->GetInterpolators()[1].usage == ShaderUsage::kColor);
}

REX_TEST_CASE("A pixel float literal stored at 256 plus n covers register n", "[gpu][shader]") {
  Fixture f = FullPixel();
  auto result = ShaderContainer::Parse(Build(f).bytes);
  REQUIRE(result.has_value());
  const ShaderContainer& c = *result;
  CHECK(c.GetFloatLiterals()[0].register_index == 264);
  CHECK(c.GetFloatLiteralRegister(c.GetFloatLiterals()[0]) == 8);
  CHECK(c.CoversFloatRegister(8));
  CHECK(c.CoversFloatRegister(12));
  CHECK_FALSE(c.CoversFloatRegister(13));
  CHECK_FALSE(c.CoversFloatRegister(9));
  CHECK_FALSE(c.CoversFloatRegister(264));
}

REX_TEST_CASE("A float literal ends at the last register of its stage", "[gpu][shader]") {
  struct Case {
    bool vertex;
    u16 register_index;
    size_t float_count;
    bool is_accepted;
  };
  const Case cases[] = {
      {true, 0, 1024, true},       {true, 255, 4, true},         {true, 0, 1028, false},
      {true, 255, 8, false},       {true, 256, 4, false},        {false, 256, 1024, true},
      {false, 256 + 255, 4, true}, {false, 256 + 255, 8, false}, {false, 512, 4, false},
  };
  for (const Case& test : cases) {
    CAPTURE(test.vertex, test.register_index, test.float_count);
    Fixture f;
    f.vertex = test.vertex;
    f.floats = {{test.register_index, std::vector<u32>(test.float_count, 0)}};
    const Built built = Build(f);
    if (test.is_accepted) {
      CHECK(ShaderContainer::Parse(built.bytes).has_value());
    } else {
      ExpectFailure(built.bytes, "float registers");
    }
  }
}

REX_TEST_CASE("Constant table entries cover registers without a base in either shader type",
              "[gpu][shader]") {
  for (const Fixture& f : {FullVertex(), FullPixel()}) {
    auto result = ShaderContainer::Parse(Build(f).bytes);
    REQUIRE(result.has_value());
    CHECK(result->CoversFloatRegister(4));
    CHECK(result->CoversFloatRegister(6));
    CHECK_FALSE(result->CoversFloatRegister(7));
  }
}

REX_TEST_CASE("A definition table that ends at the int literals has no bool literals",
              "[gpu][shader]") {
  Fixture f = FullPixel();
  f.bools.clear();
  f.bool_terminator = false;
  auto result = ShaderContainer::Parse(Build(f).bytes);
  REQUIRE(result.has_value());
  CHECK(result->GetIntLiterals().size() == 2);
  CHECK(result->GetBoolLiterals().empty());
  CHECK(result->GetInterpolators().size() == 2);
}
