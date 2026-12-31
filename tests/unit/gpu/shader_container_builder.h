/**
 * @file        tests/unit/gpu/shader_container_builder.h
 * @brief       Assembles compiled shader containers from field values for the tests
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstring>
#include <string>
#include <vector>

#include <rex/hash.h>

#include "xenos/shader/shader_container.h"

namespace shader_test {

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

struct FixtureBool {
  u16 register_index;
  std::vector<ShaderBoolLiteral::Word> words;
};

/** Field values of a container, assembled into bytes by Build. */
struct Fixture {
  bool vertex = true;
  bool constant_table = true;
  bool definition_table = true;
  std::vector<FixtureConstant> constants;
  std::vector<FixtureFloat> floats;
  std::vector<FixtureInt> ints;
  std::vector<FixtureBool> bools;
  std::vector<ShaderVertexElement> elements;
  std::vector<ShaderInterpolator> interpolators;
  u32 pixel_outputs = 0;
  u32 list_skip = 0;
  u8 pixel_position_register = 0;
  bool bool_terminator = true;
  std::vector<u32> microcode{0x11111111, 0x22222222, 0x33333333};
};

inline void PutU32(std::vector<u8>& out, u32 value) {
  const rex::be_u32 stored(value);
  const size_t at = out.size();
  out.resize(at + sizeof(stored));
  std::memcpy(out.data() + at, &stored, sizeof(stored));
}

inline void SetU32(std::vector<u8>& out, size_t offset, u32 value) {
  const rex::be_u32 stored(value);
  std::memcpy(out.data() + offset, &stored, sizeof(stored));
}

inline void PutU16(std::vector<u8>& out, u16 value) {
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

inline Built Build(const Fixture& f) {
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
    }
    PutU32(v, 0);
    for (const FixtureBool& lit : f.bools) {
      PutU32(v, (u32{lit.register_index} << 16) | static_cast<u32>(2 * lit.words.size()));
      for (const ShaderBoolLiteral::Word& word : lit.words) {
        PutU32(v, word.mask);
        PutU32(v, word.value);
      }
    }
    if (f.bool_terminator) {
      PutU32(v, 0);
    }
    SetU32(v, built.definition_table_start + 16,
           static_cast<u32>(v.size() - built.definition_table_start - 20));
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
  SetU32(v, shader + 0xC, u32{f.pixel_position_register} << 8);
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

}  // namespace shader_test
