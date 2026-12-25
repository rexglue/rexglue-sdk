/**
 * @file        tests/unit/gpu/spirv_control_flow_test.cpp
 * @brief       The main loop, returns, predicates and kills of translated SPIR-V shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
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

/** Calls visit with the opcode and the words of each instruction of a module. */
void ForEachInstruction(const std::vector<u32>& words,
                        const std::function<void(u32, const u32*, u32)>& visit) {
  // Instructions start after the 5-word header.
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    REQUIRE(word_count != 0);
    visit(words[i] & 0xFFFF, words.data() + i, word_count);
    i += word_count;
  }
}

u32 CountOpcode(const std::vector<u32>& words, u32 counted) {
  u32 count = 0;
  ForEachInstruction(words, [&](u32 opcode, const u32*, u32) { count += opcode == counted; });
  return count;
}

}  // namespace

REX_TEST_CASE("Every OpPhi parent of a shader with a jump after exec_end is a block of the module",
              "[gpu]") {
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

REX_TEST_CASE("A return outside a call goes on with the instruction after it", "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  // exec, ret, then at L2 exec_end.
  constexpr u32 kAddress = 2;
  std::vector<u32> ucode(size_t{kAddress + 2} * 3);
  detail::WriteExec(ucode, 0, false, kAddress, 1, 0);
  detail::WriteControlFlow(ucode, 1, 0,
                           std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kReturn) << 12);
  detail::WriteExec(ucode, 2, true, kAddress + 1, 1, 0);
  const detail::Instruction instructions[] = {
      detail::Alu(rex::xenos::ucode::AluVectorOpcode::kAdd, 1, false, 0b1111, {0, true}, {0, true},
                  {0, true}),
      detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)};
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(kAddress + i) * 3);
  }
  constexpr u32 kOpSwitch = 251;
  std::set<u32> cases;
  ForEachInstruction(rex::test::TranslateSPIRV(ucode),
                     [&](u32 opcode, const u32* words, u32 word_count) {
                       for (u32 i = 3; opcode == kOpSwitch && i < word_count; i += 2) {
                         cases.insert(words[i]);
                       }
                     });
  CHECK(cases.contains(2));
}

REX_TEST_CASE("An instruction predicated on the result of setp_clr reads the predicate again",
              "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  using Scalar = rex::xenos::ucode::AluScalarOpcode;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  const auto predicate_loads = [](Scalar opcode) {
    // Two instructions predicated on true with the scalar operation in the first.
    detail::Instruction set =
        detail::Alu(Vector::kMax, 1, false, 0, {0, true}, {0, true}, {0, true}, opcode, 1, 0b0001);
    detail::Instruction add =
        detail::Alu(Vector::kAdd, 2, false, 0b1111, {0, true}, {0, true}, {0, true});
    set.words[1] |= 0b11u << 27;
    add.words[1] |= 0b11u << 27;
    const std::vector<u32> words = rex::test::TranslateSPIRV(detail::AssembleExecs(
        {set, add,
         detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 2)}));
    constexpr u32 kOpName = 5;
    constexpr u32 kOpLoad = 61;
    u32 predicate = 0;
    u32 loads = 0;
    ForEachInstruction(words, [&](u32 opcode, const u32* instruction, u32) {
      if (opcode == kOpName &&
          std::string_view(reinterpret_cast<const char*>(instruction + 2)) == "xe_var_predicate") {
        predicate = instruction[1];
      } else if (opcode == kOpLoad && instruction[3] == predicate) {
        ++loads;
      }
    });
    return loads;
  };
  CHECK(predicate_loads(Scalar::kAdds) == 1);
  CHECK(predicate_loads(Scalar::kSetpRstr) == 2);
  CHECK(predicate_loads(Scalar::kSetpClr) == 2);
}

REX_TEST_CASE("SPIR-V keeps the predicate of the vector operation when both operations write one",
              "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  using Scalar = rex::xenos::ucode::AluScalarOpcode;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  constexpr u32 kOpName = 5;
  constexpr u32 kOpLoad = 61;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpLogicalAnd = 167;
  // V for each store of the predicate of the vector operation and S for each other store.
  const auto predicate_stores = [](Vector vector, Scalar scalar) {
    const std::vector<u32> words = rex::test::TranslateSPIRV(detail::AssembleExecs(
        {detail::Alu(vector, 1, false, 0b1111, {0, true}, {1, true}, {2, true}, scalar, 2, 0b0001),
         detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)}));
    u32 predicate = 0;
    std::set<u32> vector_results;
    // The predicate that each load gives, by the ID of the load.
    std::map<u32, char> loads;
    std::string stores;
    ForEachInstruction(words, [&](u32 opcode, const u32* instruction, u32) {
      if (opcode == kOpName &&
          std::string_view(reinterpret_cast<const char*>(instruction + 2)) == "xe_var_predicate") {
        predicate = instruction[1];
      } else if (opcode == kOpLogicalAnd) {
        vector_results.insert(instruction[2]);
      } else if (opcode == kOpLoad && instruction[3] == predicate) {
        loads[instruction[2]] = stores.empty() ? '0' : stores.back();
      } else if (opcode == kOpStore && instruction[1] == predicate) {
        const auto load = loads.find(instruction[2]);
        stores += load != loads.end()                       ? load->second
                  : vector_results.contains(instruction[2]) ? 'V'
                                                            : 'S';
      }
    });
    return stores;
  };
  for (const Vector vector :
       {Vector::kSetpEqPush, Vector::kSetpNePush, Vector::kSetpGtPush, Vector::kSetpGePush}) {
    CHECK(predicate_stores(vector, Scalar::kRetainPrev).ends_with("V"));
    for (const Scalar scalar :
         {Scalar::kSetpEq, Scalar::kSetpNe, Scalar::kSetpGt, Scalar::kSetpGe, Scalar::kSetpInv,
          Scalar::kSetpPop, Scalar::kSetpClr, Scalar::kSetpRstr}) {
      CAPTURE(static_cast<int>(vector), static_cast<int>(scalar));
      CHECK(predicate_stores(vector, scalar).ends_with("VSV"));
      CHECK(predicate_stores(Vector::kMax, scalar).ends_with("S"));
    }
  }
}

REX_TEST_CASE("Only pixel shaders demote in SPIR-V for a kill", "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  using Scalar = rex::xenos::ucode::AluScalarOpcode;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  constexpr u32 kOpDemoteToHelperInvocation = 5380;
  const std::vector<u32> ucode = detail::AssembleExecs(
      {detail::Alu(Vector::kKillGt, 1, false, 0b1111, {0, true}, {1, true}, {0, true}),
       detail::Alu(Vector::kMax, 2, false, 0, {0, true}, {0, true}, {0, true}, Scalar::kKillsGt, 2,
                   0b0001)});
  rex::test::SPIRVTranslateOptions options;
  CHECK(CountOpcode(rex::test::TranslateSPIRV(ucode, options), kOpDemoteToHelperInvocation) == 2);
  options.type = rex::xenos::ShaderType::kVertex;
  CHECK(CountOpcode(rex::test::TranslateSPIRV(ucode, options), kOpDemoteToHelperInvocation) == 0);
}
