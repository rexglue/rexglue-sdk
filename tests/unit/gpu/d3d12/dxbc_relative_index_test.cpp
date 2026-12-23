/**
 * @file        tests/unit/gpu/d3d12/dxbc_relative_index_test.cpp
 * @brief       Relative register and float constant indices are bounded before they index in DXBC.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"

namespace {

using rex::u32;
using rex::test::DXBCTempComponent;
namespace dxbc = rex::gpu::dxbc;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

constexpr u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);
constexpr u32 kMax = std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kMax);

enum class Relative : rex::u8 { kNone, kA0, kAL };

/**
 * Returns max dest, c[5 + constant_relative], r[2 + aL if register_relative] in one exec_end,
 * with dest r[1 + aL] if register_relative, or r1.
 */
std::array<u32, 6> RelativeMaxUcode(Relative constant_relative, bool register_relative) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = 1 | (register_relative ? 1 << 6 : 0) | (0b1111 << 16);
  if (constant_relative != Relative::kNone) {
    ucode[4] = (constant_relative == Relative::kA0 ? u32{1} << 29 : 0) | (u32{1} << 31);
  }
  ucode[5] = ((2 | (register_relative ? 0x40 : 0)) << 8) | (5 << 16) | (kMax << 24) |
             (u32{1} << 29) | (u32{1} << 30);
  return ucode;
}

/** An operand of a non-declaration instruction. */
struct Operand {
  u32 type = 0;
  /** The temp component of the relative part of the last index, if relative. */
  std::optional<DXBCTempComponent> relative;
  /** Whether the relative index also has an immediate offset. */
  bool relative_offset = false;
  /** The value of an immediate with one value in every component. */
  u32 immediate = 0;
  bool scalar_immediate = false;
  /** The write mask of a temp written through a mask. */
  u32 temp = UINT32_MAX;
  u32 mask = 0;
  u32 size = 0;
};

std::optional<Operand> ParseOperand(std::span<const u32> dwords, size_t at) {
  if (at >= dwords.size()) {
    return std::nullopt;
  }
  const u32 token = dwords[at];
  Operand operand;
  operand.type = (token >> 12) & 0xFF;
  size_t position = at + 1 + (token >> 31);
  if (operand.type == std::to_underlying(dxbc::OperandType::kImmediate32)) {
    // A vector immediate with one value in every component counts as that scalar.
    const size_t count = (token & 3) == 1 ? 1 : 4;
    if (position + count <= dwords.size()) {
      operand.scalar_immediate = true;
      operand.immediate = dwords[position];
      for (size_t i = 1; i < count; ++i) {
        operand.scalar_immediate &= dwords[position + i] == operand.immediate;
      }
    }
    position += count;
  } else {
    if ((token & 3) == 2 && !((token >> 2) & 3)) {
      operand.mask = (token >> 4) & 0xF;
    }
    const u32 dimensions = (token >> 20) & 3;
    for (u32 i = 0; i < dimensions; ++i) {
      const u32 representation = (token >> (22 + 3 * i)) & 7;
      if (representation > 4) {
        return std::nullopt;
      }
      const bool relative = representation >= 2;
      const size_t immediates = representation == 1 || representation == 4 ? 2
                                : representation == 2                      ? 0
                                                                           : 1;
      if (i == 0 && representation == 0 && position < dwords.size()) {
        operand.temp = dwords[position];
      }
      position += immediates;
      if (relative) {
        const std::optional<DXBCTempComponent> component =
            rex::test::DecodeDXBCTempComponent(dwords, position);
        if (!component) {
          return std::nullopt;
        }
        operand.relative = component;
        operand.relative_offset = immediates != 0 && dwords[position - 1] != 0;
        position += 2;
      }
    }
  }
  if (position > dwords.size()) {
    return std::nullopt;
  }
  operand.size = static_cast<u32>(position - at);
  return operand;
}

std::vector<Operand> ParseOperands(std::span<const u32> dwords) {
  std::vector<Operand> operands;
  size_t at = 1;
  while (at < dwords.size() && (dwords[at - 1] >> 31)) {
    ++at;
  }
  while (at < dwords.size()) {
    const std::optional<Operand> operand = ParseOperand(dwords, at);
    if (!operand) {
      break;
    }
    operands.push_back(*operand);
    at += operand->size;
  }
  return operands;
}

bool IsDeclaration(u32 opcode) {
  return (opcode >= std::to_underlying(dxbc::Opcode::kDclResource) &&
          opcode <= std::to_underlying(dxbc::Opcode::kDclGlobalFlags)) ||
         (opcode >= std::to_underlying(dxbc::Opcode::kDclStream) &&
          opcode < std::to_underlying(dxbc::Opcode::kLdUAVTyped)) ||
         opcode == std::to_underlying(dxbc::Opcode::kCustomData);
}

bool Is(u32 opcode, dxbc::Opcode expected) {
  return opcode == std::to_underlying(expected);
}

bool Writes(const Operand& destination, DXBCTempComponent target) {
  return destination.type == std::to_underlying(dxbc::OperandType::kTemp) &&
         destination.temp == target.temp && ((destination.mask >> target.component) & 1);
}

/** The relative register and float constant accesses of a translation. */
struct RelativeAccesses {
  u32 loads = 0;
  u32 stores = 0;
  /**
   * Accesses whose index has an offset or isn't bounded, for a register by a movc on the ult before
   * it, for a float constant by a umin with the entry after the 256 constants.
   */
  u32 unbounded = 0;
  /** Register loads whose value is not selected by the in range bit right after the load. */
  u32 unselected_loads = 0;
  /** The out of range index of every store. */
  std::vector<u32> store_sinks;
  /** The element count of x0, or 0. */
  u32 indexable_temp_size = 0;
};

RelativeAccesses FindRelativeAccesses(const rex::test::DXBCShaderStats& stats) {
  RelativeAccesses accesses;
  for (size_t i = 0; i < stats.sequence.size(); ++i) {
    const u32 opcode = stats.sequence[i];
    const std::span<const u32> dwords = rex::test::InstructionDwords(stats, i);
    if (Is(opcode, dxbc::Opcode::kDclIndexableTemp) && dwords.size() == 4) {
      accesses.indexable_temp_size = dwords[2];
    }
    if (IsDeclaration(opcode)) {
      continue;
    }
    const std::vector<Operand> operands = ParseOperands(dwords);
    for (size_t o = 0; o < operands.size(); ++o) {
      const Operand& operand = operands[o];
      if (!operand.relative ||
          (operand.type != std::to_underlying(dxbc::OperandType::kIndexableTemp) &&
           operand.type != std::to_underlying(dxbc::OperandType::kConstantBuffer))) {
        continue;
      }
      const bool is_store = o == 0;
      ++(is_store ? accesses.stores : accesses.loads);
      if (operand.type == std::to_underlying(dxbc::OperandType::kConstantBuffer)) {
        const std::vector<Operand> bound =
            i ? ParseOperands(rex::test::InstructionDwords(stats, i - 1)) : std::vector<Operand>();
        accesses.unbounded += operand.relative_offset || bound.size() != 3 ||
                              !Is(stats.sequence[i - 1], dxbc::Opcode::kUMin) ||
                              !Writes(bound[0], *operand.relative) || !bound[2].scalar_immediate ||
                              bound[2].immediate != 256;
        continue;
      }
      // The index must be a movc on the in range bit from the ult right before it.
      bool bounded = false;
      std::optional<u32> sink;
      std::optional<DXBCTempComponent> in_range;
      for (size_t j = i; j-- > 0;) {
        const std::vector<Operand> writer = ParseOperands(rex::test::InstructionDwords(stats, j));
        if (writer.empty() || !Writes(writer[0], *operand.relative)) {
          continue;
        }
        if (Is(stats.sequence[j], dxbc::Opcode::kMovC) && writer.size() == 4 &&
            writer[3].scalar_immediate && j > 0 && Is(stats.sequence[j - 1], dxbc::Opcode::kULT)) {
          const std::optional<DXBCTempComponent> test = rex::test::DecodeDXBCTempComponent(
              rex::test::InstructionDwords(stats, j), 1 + writer[0].size);
          const std::vector<Operand> ult =
              ParseOperands(rex::test::InstructionDwords(stats, j - 1));
          if (test && !ult.empty() && Writes(ult[0], *test)) {
            bounded = true;
            sink = writer[3].immediate;
            in_range = test;
          }
        }
        break;
      }
      if (!bounded || operand.relative_offset) {
        ++accesses.unbounded;
        continue;
      }
      if (is_store) {
        accesses.store_sinks.push_back(*sink);
        continue;
      }
      // A load is a mov to a temp, then a movc of that temp on the in range bit.
      bool selected = false;
      if (Is(opcode, dxbc::Opcode::kMov) && operands[0].mask && i + 1 < stats.sequence.size() &&
          Is(stats.sequence[i + 1], dxbc::Opcode::kMovC)) {
        const std::span<const u32> next = rex::test::InstructionDwords(stats, i + 1);
        const std::vector<Operand> movc = ParseOperands(next);
        const std::optional<DXBCTempComponent> test =
            movc.empty() ? std::nullopt
                         : rex::test::DecodeDXBCTempComponent(next, 1 + movc[0].size);
        selected = movc.size() == 4 && movc[0].temp == operands[0].temp &&
                   movc[0].mask == operands[0].mask && test == in_range &&
                   movc[3].scalar_immediate && movc[3].immediate == 0;
      }
      accesses.unselected_loads += selected ? 0 : 1;
      if (selected && *sink != 0) {
        ++accesses.unbounded;
      }
    }
  }
  return accesses;
}

RelativeAccesses Translate(const std::array<u32, 6>& ucode, rex::xenos::ShaderType type,
                           const rex::gpu::XenosSettings& settings) {
  const rex::test::DXBCShaderStats stats =
      rex::test::WalkDXBCShader(rex::test::TranslateDXBC(ucode, type, false, settings));
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
  return FindRelativeAccesses(stats);
}

}  // namespace

REX_TEST_CASE("Relative register and constant indices are bounded before they index in DXBC",
              "[gpu]") {
  XenosOwner settings;
  for (rex::xenos::ShaderType type :
       {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel}) {
    CAPTURE(type);
    SECTION("relative register store and load and a0 relative constant") {
      const RelativeAccesses accesses =
          Translate(RelativeMaxUcode(Relative::kA0, true), type, settings);
      CHECK(accesses.loads == 2);
      CHECK(accesses.stores >= 1);
      CHECK(accesses.unbounded == 0);
      CHECK(accesses.unselected_loads == 0);
      // A store out of range goes to the extra register at the end of x0.
      REQUIRE(accesses.indexable_temp_size >= 2);
      for (u32 sink : accesses.store_sinks) {
        CHECK(sink == accesses.indexable_temp_size - 1);
      }
    }
    SECTION("aL relative constant with absolute registers") {
      const RelativeAccesses accesses =
          Translate(RelativeMaxUcode(Relative::kAL, false), type, settings);
      CHECK(accesses.loads == 1);
      CHECK(accesses.stores == 0);
      CHECK(accesses.unbounded == 0);
      CHECK(accesses.unselected_loads == 0);
      CHECK(accesses.indexable_temp_size == 0);
    }
    SECTION("absolute operands index nothing relatively") {
      const RelativeAccesses accesses =
          Translate(RelativeMaxUcode(Relative::kNone, false), type, settings);
      CHECK(accesses.loads == 0);
      CHECK(accesses.stores == 0);
    }
  }
}
