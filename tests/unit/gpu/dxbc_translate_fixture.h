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
               const DXBCModificationEdit& edit = {})
      : translator_(settings, rex::gpu::DXBCOptions{}, vendor, true, rov),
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
      position += length;
    }
    stats.walked_dwords = std::min(position, end);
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

}  // namespace rex::test
