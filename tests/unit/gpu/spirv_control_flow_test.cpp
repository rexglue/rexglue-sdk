/**
 * @file        tests/unit/gpu/spirv_control_flow_test.cpp
 * @brief       The main loop of translated SPIR-V shaders around guest code no flow reaches.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <set>
#include <utility>
#include <vector>

#include <rex/xenos/ucode.h>

#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;

/**
 * alloc, exec_end, a cond_jmp to L3 that no flow reaches as it follows the exec_end, and exec_end
 * at L3. Native endian.
 */
std::vector<u32> JumpAfterExecEndProgram() {
  namespace detail = rex::test::ucode_corpus_detail;
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  constexpr u32 kAddress = 2;
  constexpr u32 kCondition = u32{1} << 10;
  const auto opcode = [](Opcode op) { return std::to_underlying(op) << 12; };
  std::vector<u32> ucode(size_t{kAddress + 1} * 3);
  detail::WriteControlFlow(ucode, 0, 0, (u32{1} << 9) | opcode(Opcode::kAlloc));
  detail::WriteExec(ucode, 1, true, kAddress, 1, 0);
  detail::WriteControlFlow(ucode, 2, 3, kCondition | opcode(Opcode::kCondJmp));
  detail::WriteExec(ucode, 3, true, kAddress, 1, 0);
  const auto add = detail::Alu(rex::xenos::ucode::AluVectorOpcode::kAdd, 1, false, 0b1111,
                               {0, true}, {2, false}, {0, true});
  std::copy(add.words.begin(), add.words.end(),
            ucode.begin() + static_cast<std::ptrdiff_t>(kAddress) * 3);
  return ucode;
}

}  // namespace

REX_TEST_CASE("Every OpPhi parent of a shader with a jump after exec_end is a block of the module",
              "[gpu][shader][spirv]") {
  for (auto type : {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel}) {
    rex::test::SPIRVTranslateOptions options;
    options.type = type;
    const std::vector<u32> words = rex::test::TranslateSPIRV(JumpAfterExecEndProgram(), options);
    std::set<u32> labels;
    std::vector<u32> phi_parents;
    // Instructions start after the 5-word header. OpLabel is 248 and OpPhi is 245.
    for (size_t i = 5; i < words.size();) {
      const u32 word_count = words[i] >> 16;
      const u32 opcode = words[i] & 0xFFFF;
      REQUIRE(word_count != 0);
      if (opcode == 248) {
        labels.insert(words[i + 1]);
      } else if (opcode == 245) {
        for (size_t parent = i + 4; parent < i + word_count; parent += 2) {
          phi_parents.push_back(words[parent]);
        }
      }
      i += word_count;
    }
    CAPTURE(static_cast<int>(type));
    for (const u32 parent : phi_parents) {
      CAPTURE(parent);
      CHECK(labels.contains(parent));
    }
  }
}
