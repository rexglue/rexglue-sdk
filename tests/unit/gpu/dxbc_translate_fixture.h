/**
 * @file        tests/unit/gpu/dxbc_translate_fixture.h
 * @brief       DXBC translation of test ucode and a walker over the translated shader code.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/pipeline/shader/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/xenos_settings.h"

namespace rex::test {

/** Changes the default modification before the translation. */
using DXBCModificationEdit = std::function<void(rex::gpu::DXBCShaderTranslator::Modification&)>;

/** The default options with the console's results, which the tests expect. */
inline rex::gpu::DXBCOptions ConsoleDXBCOptions() {
  rex::gpu::DXBCOptions options;
  options.vertex_math = rex::gpu::MathAccuracy::kExact;
  options.pixel_math = rex::gpu::MathAccuracy::kExact;
  options.texture_fetch = rex::gpu::MathAccuracy::kExact;
  return options;
}

/**
 * A DXBC translator with bindless resources, an analyzed shader and its translation with the
 * default modification, optionally edited, built once and translated many times.
 */
class PreparedDXBC {
 public:
  PreparedDXBC(std::span<const rex::u32> ucode, rex::xenos::ShaderType type, bool rov,
               const rex::gpu::XenosSettings& settings,
               rex::gpu::GraphicsProvider::GPUVendorID vendor =
                   rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
               const DXBCModificationEdit& edit = {}, rex::u32 draw_resolution_scale = 1)
      : translator_(settings, ConsoleDXBCOptions(), vendor, true, rov, false, true,
                    draw_resolution_scale, draw_resolution_scale),
        shader_(type, 1, ucode.data(), ucode.size(), std::endian::native) {
    rex::string::StringBuffer disassembly;
    shader_.AnalyzeUcode(disassembly, "");
    const rex::u32 register_count = shader_.GetDynamicAddressableRegisterCount(2);
    rex::gpu::DXBCShaderTranslator::Modification modification(
        type == rex::xenos::ShaderType::kVertex
            ? translator_.GetDefaultVertexShaderModification(register_count)
            : translator_.GetDefaultPixelShaderModification(register_count));
    if (edit) {
      edit(modification);
    }
    translation_ = shader_.GetOrCreateTranslation(modification.value);
  }

  PreparedDXBC(const PreparedDXBC&) = delete;
  PreparedDXBC& operator=(const PreparedDXBC&) = delete;

  /** Translates the analyzed shader again, with no early return for a done translation. */
  bool Translate() { return translator_.TranslateAnalyzedShader(*translation_); }

  /** Returns the container of the last translation. */
  const std::vector<rex::u8>& Bytes() const { return translation_->GetTranslatedBinary(); }

  bool IsValid() const { return translation_->IsValid(); }

  rex::gpu::DXBCShaderTranslator& Translator() { return translator_; }

  const rex::gpu::DXBCShader& Shader() const { return shader_; }

 private:
  rex::gpu::DXBCShaderTranslator translator_;
  rex::gpu::DXBCShader shader_;
  rex::gpu::Shader::Translation* translation_ = nullptr;
};

/** Translates ucode once and returns the DXBC container, requiring success. */
inline std::vector<rex::u8> TranslateDXBC(std::span<const rex::u32> ucode,
                                          rex::xenos::ShaderType type, bool rov,
                                          const rex::gpu::XenosSettings& settings,
                                          rex::gpu::GraphicsProvider::GPUVendorID vendor =
                                              rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                                          const DXBCModificationEdit& edit = {}) {
  PreparedDXBC prepared(ucode, type, rov, settings, vendor, edit);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  return prepared.Bytes();
}

/** What WalkDXBCShader found in the SHEX or SHDR chunk of a container. */
struct DXBCShaderStats {
  bool found = false;
  rex::u32 instruction_count = 0;
  /** Instructions by opcode, declarations included. */
  std::map<rex::u32, rex::u32> opcodes;
  /** Opcodes in shader order, declarations included. */
  std::vector<rex::u32> sequence;
  /** The dwords of the chunk from the version token to the end of the walk. */
  std::vector<rex::u32> code;
  /** The offset in code of each instruction in sequence. */
  std::vector<rex::u32> offsets;
  /** The length token of the chunk, in dwords, with the version and length tokens. */
  rex::u32 length_dwords = 0;
  /** The dwords of the version and length tokens plus every walked instruction. */
  rex::u32 walked_dwords = 0;
};

/**
 * Walks the instructions of the SHEX or SHDR chunk. The walk stops at an instruction of length 0
 * or one that runs past the chunk, so a malformed chunk leaves walked_dwords short.
 */
inline DXBCShaderStats WalkDXBCShader(std::span<const rex::u8> container) {
  namespace dxbc = rex::gpu::dxbc;
  constexpr rex::u32 kShaderEx = std::to_underlying(dxbc::BlobHeader::FourCC::kShaderEx);
  constexpr rex::u32 kShader = dxbc::BuildFourCC('S', 'H', 'D', 'R');
  constexpr rex::u32 kCustomData = rex::u32{std::to_underlying(dxbc::Opcode::kCustomData)};
  const auto read = [&container](size_t offset) {
    rex::u32 value = 0;
    if (offset + sizeof(value) <= container.size()) {
      std::memcpy(&value, container.data() + offset, sizeof(value));
    }
    return value;
  };

  DXBCShaderStats stats;
  if (container.size() < sizeof(dxbc::ContainerHeader) ||
      read(0) != dxbc::ContainerHeader::kFourCC) {
    return stats;
  }
  const rex::u32 blob_count = read(offsetof(dxbc::ContainerHeader, blob_count));
  for (rex::u32 i = 0; i < blob_count; ++i) {
    const rex::u32 blob_offset = read(sizeof(dxbc::ContainerHeader) + sizeof(rex::u32) * i);
    const rex::u32 fourcc = read(blob_offset);
    if (fourcc != kShaderEx && fourcc != kShader) {
      continue;
    }
    const size_t body = size_t{blob_offset} + sizeof(dxbc::BlobHeader);
    const rex::u32 body_dwords = read(blob_offset + sizeof(rex::u32)) / sizeof(rex::u32);
    stats.found = true;
    stats.length_dwords = read(body + sizeof(rex::u32));
    const rex::u32 end = std::min(stats.length_dwords, body_dwords);
    rex::u32 position = 2;
    while (position < end) {
      const rex::u32 token = read(body + size_t{position} * sizeof(rex::u32));
      const rex::u32 opcode = token & 0x7FF;
      const rex::u32 length = opcode == kCustomData && position + 1 < end
                                  ? read(body + size_t{position + 1} * sizeof(rex::u32))
                                  : (token >> 24) & 0x7F;
      if (!length || length > end - position) {
        break;
      }
      ++stats.instruction_count;
      ++stats.opcodes[opcode];
      stats.sequence.push_back(opcode);
      stats.offsets.push_back(position);
      position += length;
    }
    stats.walked_dwords = std::min(position, end);
    for (rex::u32 dword = 0; dword < stats.walked_dwords; ++dword) {
      stats.code.push_back(read(body + size_t{dword} * sizeof(rex::u32)));
    }
    break;
  }
  return stats;
}

/** The number of instructions with the opcode. */
inline rex::u32 CountOpcode(const DXBCShaderStats& stats, rex::gpu::dxbc::Opcode opcode) {
  const auto it = stats.opcodes.find(rex::u32{std::to_underlying(opcode)});
  return it != stats.opcodes.end() ? it->second : 0;
}

/** The index in the sequence of the first instruction with one of the opcodes, or SIZE_MAX. */
inline size_t FirstIndexOf(const DXBCShaderStats& stats,
                           std::initializer_list<rex::gpu::dxbc::Opcode> opcodes) {
  for (size_t i = 0; i < stats.sequence.size(); ++i) {
    for (const rex::gpu::dxbc::Opcode opcode : opcodes) {
      if (stats.sequence[i] == rex::u32{std::to_underlying(opcode)}) {
        return i;
      }
    }
  }
  return std::numeric_limits<size_t>::max();
}

/** The index in the sequence of the last instruction with one of the opcodes, or SIZE_MAX. */
inline size_t LastIndexOf(const DXBCShaderStats& stats,
                          std::initializer_list<rex::gpu::dxbc::Opcode> opcodes) {
  for (size_t i = stats.sequence.size(); i-- > 0;) {
    for (const rex::gpu::dxbc::Opcode opcode : opcodes) {
      if (stats.sequence[i] == rex::u32{std::to_underlying(opcode)}) {
        return i;
      }
    }
  }
  return std::numeric_limits<size_t>::max();
}

/** The dwords of the instruction at the sequence index, the opcode token included. */
inline std::span<const rex::u32> InstructionDwords(const DXBCShaderStats& stats, size_t index) {
  const rex::u32 begin = stats.offsets[index];
  const rex::u32 end =
      index + 1 < stats.offsets.size() ? stats.offsets[index + 1] : stats.walked_dwords;
  return std::span<const rex::u32>(stats.code).subspan(begin, end - begin);
}

/** The operand token of a scalar 32-bit immediate. */
inline constexpr rex::u32 kDXBCScalarImmediateToken =
    (rex::u32{std::to_underlying(rex::gpu::dxbc::OperandType::kImmediate32)} << 12) | 1;

/** A component of a temp register. */
struct DXBCTempComponent {
  rex::u32 temp = 0;
  rex::u32 component = 0;
  bool operator==(const DXBCTempComponent&) const = default;
};

/** The dwords of the operand at the offset, or 0 for an operand with non-immediate indices. */
inline rex::u32 DXBCOperandDwords(std::span<const rex::u32> dwords, size_t at) {
  if (at >= dwords.size()) {
    return 0;
  }
  const rex::u32 token = dwords[at];
  const rex::u32 type = (token >> 12) & 0xFF;
  if (type == std::to_underlying(rex::gpu::dxbc::OperandType::kImmediate32)) {
    return 1 + ((token & 3) == 2 ? 4 : 1);
  }
  rex::u32 length = 1 + (token >> 31);
  for (rex::u32 i = 0; i < ((token >> 20) & 3); ++i) {
    if ((token >> (22 + 3 * i)) & 7) {
      return 0;
    }
    ++length;
  }
  return at + length <= dwords.size() ? length : 0;
}

/**
 * Decodes a temp operand at the offset that names a single component: a one-bit write mask, a
 * select, or a swizzle of one component. Returns nullopt for anything else.
 */
inline std::optional<DXBCTempComponent> DecodeDXBCTempComponent(std::span<const rex::u32> dwords,
                                                                size_t at) {
  if (at + 1 >= dwords.size()) {
    return std::nullopt;
  }
  const rex::u32 token = dwords[at];
  // A 4-component temp with an immediate 1D index and no modifier.
  if ((token & 3) != 2 || (token & 0xFFFFF000) != (1 << 20)) {
    return std::nullopt;
  }
  rex::u32 component = 0;
  switch ((token >> 2) & 3) {
    case 0: {
      const rex::u32 mask = (token >> 4) & 0xF;
      if (std::popcount(mask) != 1) {
        return std::nullopt;
      }
      component = std::countr_zero(mask);
      break;
    }
    case 1: {
      const rex::u32 swizzle = (token >> 4) & 0xFF;
      component = swizzle & 3;
      if (swizzle != component * 0b01010101) {
        return std::nullopt;
      }
      break;
    }
    case 2:
      component = (token >> 4) & 3;
      break;
    default:
      return std::nullopt;
  }
  return DXBCTempComponent{dwords[at + 1], component};
}

/** True if the instruction at the sequence index writes the temp component. */
inline bool WritesDXBCTempComponent(const DXBCShaderStats& stats, size_t index,
                                    DXBCTempComponent target) {
  const std::span<const rex::u32> dwords = InstructionDwords(stats, index);
  size_t at = 1;
  while (at < dwords.size() && (dwords[at - 1] >> 31)) {
    ++at;
  }
  while (at < dwords.size()) {
    const rex::u32 length = DXBCOperandDwords(dwords, at);
    if (!length) {
      break;
    }
    // Destinations use a write mask, sources a swizzle or a select.
    const rex::u32 token = dwords[at];
    if ((token & 3) == 2 && !((token >> 2) & 3) && (token & 0xFF000) == 0 &&
        ((token >> 20) & 3) == 1 && dwords[at + 1 + (token >> 31)] == target.temp &&
        ((token >> (4 + target.component)) & 1)) {
      return true;
    }
    at += length;
  }
  return false;
}

/** An `iadd rN.c, rN.c, l(step)` instruction. */
struct DXBCTempStep {
  DXBCTempComponent target;
  rex::i32 step = 0;
};

/** Decodes the instruction at the sequence index as a DXBCTempStep, or nullopt. */
inline std::optional<DXBCTempStep> DecodeDXBCTempStep(const DXBCShaderStats& stats, size_t index) {
  if (stats.sequence[index] != rex::u32{std::to_underlying(rex::gpu::dxbc::Opcode::kIAdd)}) {
    return std::nullopt;
  }
  const std::span<const rex::u32> dwords = InstructionDwords(stats, index);
  if (dwords.size() != 7 || (dwords[0] >> 31) || dwords[5] != kDXBCScalarImmediateToken) {
    return std::nullopt;
  }
  const std::optional<DXBCTempComponent> dest = DecodeDXBCTempComponent(dwords, 1);
  const std::optional<DXBCTempComponent> src = DecodeDXBCTempComponent(dwords, 3);
  if (!dest || dest != src || ((dwords[1] >> 2) & 3)) {
    return std::nullopt;
  }
  return DXBCTempStep{*dest, static_cast<rex::i32>(dwords[6])};
}

/** The temp component of the address of the ld_uav_typed or store_uav_typed, or nullopt. */
inline std::optional<DXBCTempComponent> DecodeDXBCUAVTypedAddress(const DXBCShaderStats& stats,
                                                                  size_t index) {
  const rex::u32 opcode = stats.sequence[index];
  if (opcode != rex::u32{std::to_underlying(rex::gpu::dxbc::Opcode::kLdUAVTyped)} &&
      opcode != rex::u32{std::to_underlying(rex::gpu::dxbc::Opcode::kStoreUAVTyped)}) {
    return std::nullopt;
  }
  const std::span<const rex::u32> dwords = InstructionDwords(stats, index);
  if (dwords.empty() || (dwords[0] >> 31)) {
    return std::nullopt;
  }
  const rex::u32 dest_length = DXBCOperandDwords(dwords, 1);
  return dest_length ? DecodeDXBCTempComponent(dwords, 1 + dest_length) : std::nullopt;
}

/** The number of instructions with the opcode whose last source is the scalar immediate. */
inline rex::u32 CountOpcodeWithImmediate(const DXBCShaderStats& stats,
                                         rex::gpu::dxbc::Opcode opcode, rex::u32 immediate) {
  rex::u32 count = 0;
  for (size_t i = 0; i < stats.sequence.size(); ++i) {
    if (stats.sequence[i] != rex::u32{std::to_underlying(opcode)}) {
      continue;
    }
    const std::span<const rex::u32> dwords = InstructionDwords(stats, i);
    if (dwords.size() >= 3 && dwords[dwords.size() - 2] == kDXBCScalarImmediateToken &&
        dwords.back() == immediate) {
      ++count;
    }
  }
  return count;
}

}  // namespace rex::test
