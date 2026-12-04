/**
 * @file        tests/unit/gpu/spirv_translator_test.cpp
 * @brief       SPIR-V translations of small hand written shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <cstring>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"

namespace {

using rex::u32;

constexpr u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);

/** Translates a pixel shader of one exec_end with one ALU instruction, all features on. */
std::vector<u32> TranslatePixelAlu(const std::array<u32, 3>& alu) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  std::copy(alu.begin(), alu.end(), ucode.begin() + 3);

  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  rex::gpu::SPIRVShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                               std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  const std::vector<rex::u8>& binary = translation->GetTranslatedBinary();
  std::vector<u32> words(binary.size() / sizeof(u32));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(u32));
  return words;
}

/**
 * Reports whether the module selects 1.0 or 0.0 on the condition of a branch to a demote to
 * helper invocation, the value a kill writes.
 */
bool SelectsKillCondition(const std::vector<u32>& words) {
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpSelect = 169;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpDemoteToHelperInvocation = 5380;

  std::unordered_map<u32, u32> constant_bits;
  std::unordered_map<u32, u32> branch_condition_by_true_label;
  std::set<u32> demote_labels;
  std::vector<std::array<u32, 3>> selects;
  u32 label = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpConstant && count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpLabel) {
      label = words[i + 1];
    } else if (opcode == kOpBranchConditional) {
      branch_condition_by_true_label[words[i + 2]] = words[i + 1];
    } else if (opcode == kOpDemoteToHelperInvocation) {
      demote_labels.insert(label);
    } else if (opcode == kOpSelect) {
      selects.push_back({words[i + 3], words[i + 4], words[i + 5]});
    }
    i += count;
  }

  std::set<u32> kill_conditions;
  for (u32 demote_label : demote_labels) {
    if (auto it = branch_condition_by_true_label.find(demote_label);
        it != branch_condition_by_true_label.end()) {
      kill_conditions.insert(it->second);
    }
  }
  REQUIRE_FALSE(kill_conditions.empty());
  for (const auto& [condition, if_true, if_false] : selects) {
    if (kill_conditions.contains(condition) && constant_bits.contains(if_true) &&
        constant_bits.contains(if_false) && constant_bits[if_true] == std::bit_cast<u32>(1.0f) &&
        constant_bits[if_false] == std::bit_cast<u32>(0.0f)) {
      return true;
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("A scalar kill writes 1 when it kills and 0 when it doesn't",
              "[gpu][shader][spirv]") {
  // kills_eq r1.x, r0.w
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kKillsEq);
  CHECK(SelectsKillCondition(
      TranslatePixelAlu({(1 << 8) | (0b0001 << 20) | (kKillsEq << 26), 0, u32{1} << 29})));
}

REX_TEST_CASE("A vector kill writes 1 when it kills and 0 when it doesn't",
              "[gpu][shader][spirv]") {
  // kill_eq r1.x, r0, r1
  constexpr u32 kKillEq = std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kKillEq);
  CHECK(SelectsKillCondition(TranslatePixelAlu(
      {1 | (0b0001 << 16), 0, (1 << 8) | (kKillEq << 24) | (u32{1} << 30) | (u32{1} << 31)})));
}
