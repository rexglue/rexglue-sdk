/**
 * @file        tests/unit/gpu/spirv_subgroup_vote_test.cpp
 * @brief       Predicated control flow decided for the whole subgroup in SPIR-V translations.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::gpu::SPIRVShaderTranslator;
using rex::test::ucode_corpus_detail::Instruction;
using rex::xenos::ShaderType;
namespace detail = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;

constexpr u32 kPSColor0 = std::to_underlying(ucode::ExportRegister::kPSColor0);
constexpr u32 kVSPosition = std::to_underlying(ucode::ExportRegister::kVSPosition);

u32 OpcodeBits(ucode::ControlFlowOpcode opcode) {
  return std::to_underlying(opcode) << 12;
}

/** add r<dest>, r<src>, r<src>. */
Instruction Add(u32 dest, u32 src) {
  return detail::Alu(ucode::AluVectorOpcode::kAdd, dest, false, 0b1111, {src, true}, {src, true},
                     {0, true});
}

/** Predicates an ALU instruction on p0 == condition. */
Instruction PredicatedAlu(Instruction instruction, bool condition) {
  instruction.words[1] |= (u32{1} << 28) | (u32{condition} << 27);
  return instruction;
}

/** Predicates a texture fetch on p0 == condition. */
Instruction PredicatedTextureFetch(Instruction instruction, bool condition) {
  instruction.words[1] |= u32{1} << 31;
  instruction.words[2] |= u32{condition} << 31;
  return instruction;
}

/** Control flow and the instructions placed after it. */
class Program {
 public:
  explicit Program(u32 cf_count) : base_((cf_count + 1) / 2) {}

  /** An exec of the body, run on p0 == predicate when predicated. */
  Program& Exec(bool end, const std::vector<Instruction>& body, bool predicated = false,
                bool predicate = true) {
    u32 sequence = 0;
    for (u32 i = 0; i < body.size(); ++i) {
      sequence |= u32{body[i].is_fetch} << (i * 2);
    }
    const u32 low = (base_ + static_cast<u32>(instructions_.size())) |
                    (static_cast<u32>(body.size()) << 12) | (sequence << 16);
    if (predicated) {
      cf_.emplace_back(
          low, (u32{predicate} << 10) | OpcodeBits(end ? ucode::ControlFlowOpcode::kCondExecPredEnd
                                                       : ucode::ControlFlowOpcode::kCondExecPred));
    } else {
      cf_.emplace_back(low, (u32{1} << 9) | OpcodeBits(end ? ucode::ControlFlowOpcode::kExecEnd
                                                           : ucode::ControlFlowOpcode::kExec));
    }
    instructions_.insert(instructions_.end(), body.begin(), body.end());
    return *this;
  }

  Program& ControlFlow(u32 low, u32 high) {
    cf_.emplace_back(low, high);
    return *this;
  }

  std::vector<u32> Words() const {
    std::vector<u32> words(size_t{base_ + instructions_.size()} * 3);
    for (u32 i = 0; i < cf_.size(); ++i) {
      detail::WriteControlFlow(words, i, cf_[i].first, cf_[i].second);
    }
    for (size_t i = 0; i < instructions_.size(); ++i) {
      std::copy(instructions_[i].words.begin(), instructions_[i].words.end(),
                words.begin() + static_cast<std::ptrdiff_t>((base_ + i) * 3));
    }
    return words;
  }

 private:
  u32 base_;
  std::vector<std::pair<u32, u32>> cf_;
  std::vector<Instruction> instructions_;
};

/** (p0 == predicate) exec of add r1, r0, r0, predicated or not, then exec_end exporting r1. */
std::vector<u32> PredicatedExecProgram(ShaderType type, bool predicate, bool alu_predicated) {
  const Instruction add = Add(1, 0);
  return Program(2)
      .Exec(false, {alu_predicated ? PredicatedAlu(add, predicate) : add}, true, predicate)
      .Exec(true, {detail::Export(type == ShaderType::kPixel ? kPSColor0 : kVSPosition, 1)})
      .Words();
}

/** (p0 == predicate) jmp L2, exec of add r1, r0, r0, then exec_end exporting r1 at L2. */
std::vector<u32> PredicatedJumpProgram(bool predicate) {
  return Program(3)
      .ControlFlow(2 | (u32{1} << 14),
                   (u32{predicate} << 10) | OpcodeBits(ucode::ControlFlowOpcode::kCondJmp))
      .Exec(false, {Add(1, 0)})
      .Exec(true, {detail::Export(kPSColor0, 1)})
      .Words();
}

/** loop i0 over add r1, r1, r1 with a break on p0 == predicate, then exec_end exporting r1. */
std::vector<u32> PredicatedBreakProgram(bool predicate) {
  return Program(4)
      .ControlFlow(3, OpcodeBits(ucode::ControlFlowOpcode::kLoopStart))
      .Exec(false, {Add(1, 1)})
      .ControlFlow(1 | (u32{1} << 21),
                   (u32{predicate} << 10) | OpcodeBits(ucode::ControlFlowOpcode::kLoopEnd))
      .Exec(true, {detail::Export(kPSColor0, 1)})
      .Words();
}

/** (p0 == predicate) call L3, exec_end exporting r1, and at L3 add r1, r1, r1 then ret. */
std::vector<u32> PredicatedCallProgram(bool predicate) {
  return Program(5)
      .Exec(false, {Add(1, 0)})
      .ControlFlow(3 | (u32{1} << 14),
                   (u32{predicate} << 10) | OpcodeBits(ucode::ControlFlowOpcode::kCondCall))
      .Exec(true, {detail::Export(kPSColor0, 1)})
      .Exec(false, {Add(1, 1)})
      .ControlFlow(0, OpcodeBits(ucode::ControlFlowOpcode::kReturn))
      .Words();
}

/** exec_end of (p0 == predicate) tfetch2D r1, r0.xy, tf0 with the computed LOD, exporting r1. */
std::vector<u32> PredicatedTextureFetchProgram(ShaderType type, bool predicate) {
  return Program(1)
      .Exec(true, {PredicatedTextureFetch(detail::TextureFetch2D(1, 0, 0), predicate),
                   detail::Export(type == ShaderType::kPixel ? kPSColor0 : kVSPosition, 1)})
      .Words();
}

/** How a translation decides on the predicate. */
struct PredicateDecisions {
  u32 version = 0;
  bool vote_capability = false;
  /** Subgroup votes on the predicate, and on its inverse. */
  u32 any = 0;
  u32 any_inverted = 0;
  u32 all = 0;
  u32 all_inverted = 0;
  /** Votes on something else or with a scope other than the subgroup. */
  u32 other_votes = 0;
  /** Conditional branches on the predicate or its inverse in the invocation. */
  u32 per_lane_branches = 0;
};

PredicateDecisions Analyze(const std::vector<u32>& words) {
  constexpr u32 kOpName = 5;
  constexpr u32 kOpCapability = 17;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpLoad = 61;
  constexpr u32 kOpLogicalNot = 168;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpGroupNonUniformAll = 334;
  constexpr u32 kOpGroupNonUniformAny = 335;
  constexpr u32 kCapabilityGroupNonUniformVote = 62;
  constexpr u32 kScopeSubgroup = 3;

  PredicateDecisions decisions;
  REQUIRE(words.size() > 5);
  decisions.version = words[1];
  u32 predicate_variable = 0;
  std::unordered_map<u32, u32> constants;
  std::set<u32> loads;
  std::set<u32> inverted_loads;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    REQUIRE(count != 0);
    REQUIRE(i + count <= words.size());
    if (opcode == kOpName && count > 2) {
      std::string_view name(reinterpret_cast<const char*>(&words[i + 2]),
                            (count - 2) * sizeof(u32));
      if (name.substr(0, name.find('\0')) == "xe_var_predicate") {
        predicate_variable = words[i + 1];
      }
    } else if (opcode == kOpCapability && words[i + 1] == kCapabilityGroupNonUniformVote) {
      decisions.vote_capability = true;
    } else if (opcode == kOpConstant && count == 4) {
      constants[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpLoad && predicate_variable && words[i + 3] == predicate_variable) {
      loads.insert(words[i + 2]);
    } else if (opcode == kOpLogicalNot && loads.contains(words[i + 3])) {
      inverted_loads.insert(words[i + 2]);
    } else if (opcode == kOpGroupNonUniformAll || opcode == kOpGroupNonUniformAny) {
      const auto scope = constants.find(words[i + 3]);
      const bool subgroup = scope != constants.end() && scope->second == kScopeSubgroup;
      const bool all = opcode == kOpGroupNonUniformAll;
      if (subgroup && loads.contains(words[i + 4])) {
        ++(all ? decisions.all : decisions.any);
      } else if (subgroup && inverted_loads.contains(words[i + 4])) {
        ++(all ? decisions.all_inverted : decisions.any_inverted);
      } else {
        ++decisions.other_votes;
      }
    } else if (opcode == kOpBranchConditional &&
               (loads.contains(words[i + 1]) || inverted_loads.contains(words[i + 1]))) {
      ++decisions.per_lane_branches;
    }
    i += count;
  }
  REQUIRE(predicate_variable != 0);
  return decisions;
}

PredicateDecisions TranslateAndAnalyze(const std::vector<u32>& ucode, ShaderType type, bool votes,
                                       const SPIRVShaderTranslator::Features* features = nullptr) {
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  options.subgroup_vote_control_flow = votes;
  if (features) {
    options.features = *features;
  }
  return Analyze(rex::test::TranslateSPIRV(ucode, options));
}

/** Checks that a translation decides everything for the invocation alone. */
void CheckNoVotes(const PredicateDecisions& decisions) {
  CHECK_FALSE(decisions.vote_capability);
  CHECK(decisions.any == 0);
  CHECK(decisions.any_inverted == 0);
  CHECK(decisions.all == 0);
  CHECK(decisions.all_inverted == 0);
  CHECK(decisions.other_votes == 0);
}

struct VulkanOwner : rex::gpu::vulkan::VulkanSettings {
  VulkanOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~VulkanOwner() { REX_SETTINGS().Unregister(*this); }
};

}  // namespace

REX_TEST_CASE("Subgroup vote control flow is off by default", "[gpu][shader][spirv][settings]") {
  VulkanOwner settings;
  CHECK_FALSE(settings.subgroup_vote_control_flow.Get());
}

REX_TEST_CASE("Subgroup votes need SPIR-V 1.3 and the vote operations", "[gpu][shader][spirv]") {
  constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  constexpr VkSubgroupFeatureFlags kVote =
      VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT;
  CHECK(SPIRVShaderTranslator::GetSubgroupVoteStages(spv::Spv_1_3, kVote, kStages) == kStages);
  CHECK(SPIRVShaderTranslator::GetSubgroupVoteStages(
            spv::Spv_1_5, kVote, VK_SHADER_STAGE_FRAGMENT_BIT) == VK_SHADER_STAGE_FRAGMENT_BIT);
  CHECK(SPIRVShaderTranslator::GetSubgroupVoteStages(spv::Spv_1_0, kVote, kStages) == 0);
  CHECK(SPIRVShaderTranslator::GetSubgroupVoteStages(spv::Spv_1_5, VK_SUBGROUP_FEATURE_BASIC_BIT,
                                                     kStages) == 0);
}

REX_TEST_CASE("A predicated exec runs for the whole subgroup if the predicate passes in any lane",
              "[gpu][shader][spirv]") {
  for (const ShaderType type : {ShaderType::kPixel, ShaderType::kVertex}) {
    for (const bool predicate : {true, false}) {
      CAPTURE(static_cast<int>(type), predicate);
      // The instructions inside, predicated like the exec, still check the predicate per lane.
      const PredicateDecisions voted =
          TranslateAndAnalyze(PredicatedExecProgram(type, predicate, true), type, true);
      CHECK(voted.vote_capability);
      CHECK(voted.version >= 0x10300);
      CHECK(voted.any == (predicate ? 1 : 0));
      CHECK(voted.any_inverted == (predicate ? 0 : 1));
      CHECK(voted.all + voted.all_inverted + voted.other_votes == 0);
      CHECK(voted.per_lane_branches == 1);
      // An instruction inside without a predicate runs in every lane.
      const PredicateDecisions unpredicated =
          TranslateAndAnalyze(PredicatedExecProgram(type, predicate, false), type, true);
      CHECK(unpredicated.any + unpredicated.any_inverted == 1);
      CHECK(unpredicated.per_lane_branches == 0);

      const PredicateDecisions per_lane =
          TranslateAndAnalyze(PredicatedExecProgram(type, predicate, true), type, false);
      CheckNoVotes(per_lane);
      CHECK(per_lane.per_lane_branches == 1);
      CHECK(TranslateAndAnalyze(PredicatedExecProgram(type, predicate, false), type, false)
                .per_lane_branches == 1);
    }
  }
}

REX_TEST_CASE("A predicated jump is taken only if the predicate passes in all lanes",
              "[gpu][shader][spirv]") {
  for (const bool predicate : {true, false}) {
    CAPTURE(predicate);
    const PredicateDecisions voted =
        TranslateAndAnalyze(PredicatedJumpProgram(predicate), ShaderType::kPixel, true);
    CHECK(voted.vote_capability);
    CHECK(voted.all == (predicate ? 1 : 0));
    CHECK(voted.all_inverted == (predicate ? 0 : 1));
    CHECK(voted.any + voted.any_inverted + voted.other_votes == 0);
    CHECK(voted.per_lane_branches == 0);

    const PredicateDecisions per_lane =
        TranslateAndAnalyze(PredicatedJumpProgram(predicate), ShaderType::kPixel, false);
    CheckNoVotes(per_lane);
    CHECK(per_lane.per_lane_branches == 1);
  }
}

REX_TEST_CASE("A predicated loop break is taken only if the predicate passes in all lanes",
              "[gpu][shader][spirv]") {
  // Breaking on p0 needs p0 in all lanes. Breaking on !p0 continues while p0 is set in any lane.
  const PredicateDecisions on_set =
      TranslateAndAnalyze(PredicatedBreakProgram(true), ShaderType::kPixel, true);
  CHECK(on_set.vote_capability);
  CHECK(on_set.all == 1);
  CHECK(on_set.all_inverted + on_set.any + on_set.any_inverted + on_set.other_votes == 0);
  const PredicateDecisions on_clear =
      TranslateAndAnalyze(PredicatedBreakProgram(false), ShaderType::kPixel, true);
  CHECK(on_clear.vote_capability);
  CHECK(on_clear.any == 1);
  CHECK(on_clear.any_inverted + on_clear.all + on_clear.all_inverted + on_clear.other_votes == 0);

  CheckNoVotes(TranslateAndAnalyze(PredicatedBreakProgram(true), ShaderType::kPixel, false));
  CheckNoVotes(TranslateAndAnalyze(PredicatedBreakProgram(false), ShaderType::kPixel, false));
}

REX_TEST_CASE("A predicated call is made if the predicate passes in any lane",
              "[gpu][shader][spirv]") {
  for (const bool predicate : {true, false}) {
    CAPTURE(predicate);
    const PredicateDecisions voted =
        TranslateAndAnalyze(PredicatedCallProgram(predicate), ShaderType::kPixel, true);
    CHECK(voted.vote_capability);
    CHECK(voted.any == (predicate ? 1 : 0));
    CHECK(voted.any_inverted == (predicate ? 0 : 1));
    CHECK(voted.all + voted.all_inverted + voted.other_votes == 0);
    CHECK(voted.per_lane_branches == 0);

    const PredicateDecisions per_lane =
        TranslateAndAnalyze(PredicatedCallProgram(predicate), ShaderType::kPixel, false);
    CheckNoVotes(per_lane);
    CHECK(per_lane.per_lane_branches == 1);
  }
}

REX_TEST_CASE("A predicated pixel shader fetch with a computed LOD runs for the whole subgroup",
              "[gpu][shader][spirv]") {
  for (const bool predicate : {true, false}) {
    CAPTURE(predicate);
    // The fetch runs if any lane passes, and only the passing lanes store the result.
    const PredicateDecisions pixel = TranslateAndAnalyze(
        PredicatedTextureFetchProgram(ShaderType::kPixel, predicate), ShaderType::kPixel, true);
    CHECK(pixel.vote_capability);
    CHECK(pixel.any == (predicate ? 1 : 0));
    CHECK(pixel.any_inverted == (predicate ? 0 : 1));
    CHECK(pixel.all + pixel.all_inverted + pixel.other_votes == 0);
    CHECK(pixel.per_lane_branches == 1);
    // A vertex shader fetch takes an explicit LOD, so it stays per lane.
    const PredicateDecisions vertex = TranslateAndAnalyze(
        PredicatedTextureFetchProgram(ShaderType::kVertex, predicate), ShaderType::kVertex, true);
    CheckNoVotes(vertex);
    CHECK(vertex.per_lane_branches == 1);

    const PredicateDecisions per_lane = TranslateAndAnalyze(
        PredicatedTextureFetchProgram(ShaderType::kPixel, predicate), ShaderType::kPixel, false);
    CheckNoVotes(per_lane);
    CHECK(per_lane.per_lane_branches == 1);
  }
}

REX_TEST_CASE("Subgroup votes are used only in shader stages that support them",
              "[gpu][shader][spirv]") {
  SPIRVShaderTranslator::Features features(true);
  features.subgroup_vote_stages = VK_SHADER_STAGE_FRAGMENT_BIT;
  const PredicateDecisions pixel = TranslateAndAnalyze(
      PredicatedExecProgram(ShaderType::kPixel, true, true), ShaderType::kPixel, true, &features);
  CHECK(pixel.vote_capability);
  CHECK(pixel.any == 1);
  const PredicateDecisions vertex = TranslateAndAnalyze(
      PredicatedExecProgram(ShaderType::kVertex, true, true), ShaderType::kVertex, true, &features);
  CheckNoVotes(vertex);
  CHECK(vertex.per_lane_branches == 1);

  features.subgroup_vote_stages = 0;
  CheckNoVotes(TranslateAndAnalyze(PredicatedExecProgram(ShaderType::kPixel, true, true),
                                   ShaderType::kPixel, true, &features));

  // Below SPIR-V 1.3 there are no subgroup operations.
  features.subgroup_vote_stages = VK_SHADER_STAGE_ALL;
  features.spirv_version = spv::Spv_1_0;
  CheckNoVotes(TranslateAndAnalyze(PredicatedExecProgram(ShaderType::kPixel, true, true),
                                   ShaderType::kPixel, true, &features));
}
