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

#include "xenos/shader/shader_container.h"

namespace {

using rex::u16;
using rex::u32;
using rex::u8;
using namespace rex::xenos;

struct FixtureConstant {
  std::string name;
  ConstantRegisterSet register_set;
  u16 register_index;
  u16 register_count;
};

struct FixtureFloat {
  u16 register_index;
  std::vector<u32> values;
};

struct FixtureInt {
  u16 register_index;
  std::vector<u32> values;
};

/** Field values of a container, assembled into bytes by Build. */
struct Fixture {
  bool vertex = true;
  bool constant_table = true;
  bool definition_table = true;
  std::vector<FixtureConstant> constants;
  std::vector<FixtureFloat> floats;
  std::vector<FixtureInt> ints;
  std::vector<u32> bools;
  std::vector<ShaderVertexElement> elements;
  std::vector<ShaderInterpolator> interpolators;
  u32 pixel_outputs = 0;
  u32 list_skip = 0;
  std::vector<u32> microcode{0x11111111, 0x22222222, 0x33333333};
};

void PutU32(std::vector<u8>& out, u32 value) {
  const rex::be_u32 stored(value);
  const size_t at = out.size();
  out.resize(at + sizeof(stored));
  std::memcpy(out.data() + at, &stored, sizeof(stored));
}

void SetU32(std::vector<u8>& out, size_t offset, u32 value) {
  const rex::be_u32 stored(value);
  std::memcpy(out.data() + offset, &stored, sizeof(stored));
}

void PutU16(std::vector<u8>& out, u16 value) {
  const rex::be_u16 stored(value);
  const size_t at = out.size();
  out.resize(at + sizeof(stored));
  std::memcpy(out.data() + at, &stored, sizeof(stored));
}

/** Header offsets of Build, for the tests that corrupt one field. */
constexpr size_t kFlagsAt = 0x0;
constexpr size_t kVirtualSizeAt = 0x4;
constexpr size_t kPhysicalSizeAt = 0x8;
constexpr size_t kConstantTableAt = 0x10;
constexpr size_t kDefinitionTableAt = 0x14;
constexpr size_t kShaderAt = 0x18;

struct Built {
  std::vector<u8> bytes;
  size_t constant_table_start = 0;
  size_t definition_table_start = 0;
  size_t shader_start = 0;
};

Built Build(const Fixture& f) {
  Built built;
  std::vector<u8>& v = built.bytes;
  std::vector<u8> physical;

  for (int i = 0; i < 9; ++i) {
    PutU32(v, 0);
  }
  const u32 flags = 0x102A1100 | (f.vertex ? 1 : 0);
  SetU32(v, kFlagsAt, flags);

  if (f.constant_table) {
    built.constant_table_start = v.size();
    SetU32(v, kConstantTableAt, static_cast<u32>(v.size()));
    PutU32(v, 0);
    const size_t table = v.size();
    for (int i = 0; i < 7; ++i) {
      PutU32(v, 0);
    }
    SetU32(v, table + 12, static_cast<u32>(f.constants.size()));
    SetU32(v, table + 16, 28);
    size_t name_offset = 28 + 20 * f.constants.size();
    for (const FixtureConstant& c : f.constants) {
      PutU32(v, static_cast<u32>(name_offset));
      PutU16(v, static_cast<u16>(c.register_set));
      PutU16(v, c.register_index);
      PutU16(v, c.register_count);
      PutU16(v, 0);
      PutU32(v, 0);
      PutU32(v, 0);
      name_offset += c.name.size() + 1;
    }
    for (const FixtureConstant& c : f.constants) {
      v.insert(v.end(), c.name.begin(), c.name.end());
      v.push_back(0);
    }
    while (v.size() % 4 != 0) {
      v.push_back(0);
    }
  }

  if (f.definition_table) {
    built.definition_table_start = v.size();
    SetU32(v, kDefinitionTableAt, static_cast<u32>(v.size()));
    for (int i = 0; i < 5; ++i) {
      PutU32(v, 0);
    }
    for (const FixtureFloat& lit : f.floats) {
      PutU32(v, (u32{lit.register_index} << 16) | static_cast<u32>(lit.values.size()));
      PutU32(v, static_cast<u32>(physical.size()));
      for (u32 word : lit.values) {
        PutU32(physical, word);
      }
      while (physical.size() % 16 != 0) {
        PutU32(physical, 0);
      }
    }
    PutU32(v, 0);
    for (const FixtureInt& lit : f.ints) {
      PutU32(v, (u32{lit.register_index} << 16) | static_cast<u32>(lit.values.size()));
      for (u32 word : lit.values) {
        PutU32(v, word);
      }
      PutU32(v, 0);
    }
    PutU32(v, 0);
    for (u32 word : f.bools) {
      PutU32(v, word);
    }
    PutU32(v, 0);
  }

  built.shader_start = v.size();
  SetU32(v, kShaderAt, static_cast<u32>(v.size()));
  const size_t shader_header = f.vertex ? 0x24 : 0x20;
  for (size_t i = 0; i < shader_header / 4; ++i) {
    PutU32(v, 0);
  }
  const size_t shader = built.shader_start;
  SetU32(v, shader, static_cast<u32>(physical.size()));
  SetU32(v, shader + 4, static_cast<u32>(f.microcode.size() * 4));
  SetU32(v, shader + 0x14, static_cast<u32>(f.interpolators.size()) << 5);
  SetU32(v, shader + 0x18, f.list_skip);
  SetU32(v, shader + 0x1C, f.vertex ? static_cast<u32>(f.elements.size()) : f.pixel_outputs);
  // Only a vertex shader has words to skip before its lists.
  for (u32 i = 0; f.vertex && i < f.list_skip; ++i) {
    PutU32(v, 0xFFFFFFFF);
  }
  for (const ShaderVertexElement& e : f.elements) {
    PutU32(v, u32{e.address} | (static_cast<u32>(e.usage) << 12) | (u32{e.usage_index} << 16));
  }
  for (const ShaderInterpolator& i : f.interpolators) {
    PutU32(v, u32{i.usage_index} | (static_cast<u32>(i.usage) << 4) | (u32{i.register_index} << 8));
  }

  SetU32(v, kVirtualSizeAt, static_cast<u32>(v.size()));
  const size_t microcode_at = physical.size();
  for (u32 word : f.microcode) {
    PutU32(physical, word);
  }
  SetU32(v, shader, static_cast<u32>(microcode_at));
  SetU32(v, kPhysicalSizeAt, static_cast<u32>(physical.size()));
  v.insert(v.end(), physical.begin(), physical.end());
  return built;
}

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
  f.bools = {0x00000001, 0x00000004};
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

  CHECK(c.GetBoolLiteralWordCount() == 2);
  CHECK(c.GetBoolLiteralWords().size() == 8);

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
  CHECK(result->GetBoolLiteralWordCount() == 0);
}

REX_TEST_CASE("A container truncated inside the constant table is an error", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  ExpectFailure(CutAt(built.bytes, built.constant_table_start + 20), "constant table");
  ExpectFailure(CutAt(built.bytes, built.constant_table_start + 40), "constant entries");
}

REX_TEST_CASE("A container truncated inside the definition table is an error", "[gpu][shader]") {
  const Built built = Build(FullVertex());
  ExpectFailure(CutAt(built.bytes, built.definition_table_start + 10), "definition table");
  ExpectFailure(CutAt(built.bytes, built.definition_table_start + 24), "float literal");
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

  std::vector<u8> padded = built.bytes;
  padded.insert(padded.end(), {0xDE, 0xAD, 0xBE, 0xEF});
  auto with_tail = ShaderContainer::Parse(padded);
  REQUIRE(with_tail.has_value());
  CHECK(with_tail->GetSize() == built.bytes.size());
  CHECK(with_tail->GetHash() == plain->GetHash());

  std::vector<u8> changed = built.bytes;
  changed.back() ^= 0xFF;
  auto other = ShaderContainer::Parse(changed);
  REQUIRE(other.has_value());
  CHECK(other->GetHash() != plain->GetHash());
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
