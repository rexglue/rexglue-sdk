/**
 * @file        tests/unit/gpu/spirv_translator_test.cpp
 * @brief       SPIR-V translations of small ucode shaders built in the test.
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
#include <cstddef>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/ucode.h>

#include <SPIRV/GLSL.std.450.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/xenos_settings.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;

constexpr u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);

/**
 * Translates ucode with the given features. A vertex shader takes the host vertex shader type and
 * the interpolator mask of its modification.
 */
std::vector<u32> Translate(const rex::gpu::SPIRVShaderTranslator::Features& features,
                           std::span<const u32> ucode, rex::xenos::ShaderType type,
                           bool edram_fragment_shader_interlock = false,
                           rex::gpu::Shader::HostVertexShaderType host_vertex_shader_type =
                               rex::gpu::Shader::HostVertexShaderType::kVertex,
                           u32 interpolator_mask = 0) {
  // With the fragment shader interlock, 2x MSAA is emulated as 4x.
  const bool native_2x = !edram_fragment_shader_interlock;
  rex::gpu::SPIRVShaderTranslator translator(features, native_2x, native_2x,
                                             edram_fragment_shader_interlock);
  rex::test::SetMathAccuracy(translator);
  rex::gpu::SPIRVShader shader(type, 1, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  const u32 register_count = shader.GetDynamicAddressableRegisterCount(2);
  rex::gpu::SPIRVShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(register_count));
  if (type == rex::xenos::ShaderType::kVertex) {
    modification.value =
        translator.GetDefaultVertexShaderModification(register_count, host_vertex_shader_type);
    modification.vertex.interpolator_mask = interpolator_mask;
  }
  rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  const std::vector<rex::u8>& binary = translation->GetTranslatedBinary();
  std::vector<u32> words(binary.size() / sizeof(u32));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(u32));
  return words;
}

/**
 * Translates ucode with all features on, as a pixel shader unless told otherwise, optionally
 * without demote to helper invocation.
 */
std::vector<u32> Translate(std::span<const u32> ucode,
                           rex::xenos::ShaderType type = rex::xenos::ShaderType::kPixel,
                           bool edram_fragment_shader_interlock = false,
                           bool demote_to_helper_invocation = true) {
  rex::gpu::SPIRVShaderTranslator::Features features(true);
  features.demote_to_helper_invocation = demote_to_helper_invocation;
  return Translate(features, ucode, type, edram_fragment_shader_interlock);
}

/** Translates a pixel shader of one exec_end with one ALU instruction. */
std::vector<u32> TranslatePixelALU(const std::array<u32, 3>& alu) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  std::copy(alu.begin(), alu.end(), ucode.begin() + 3);
  return Translate(ucode);
}

constexpr u32 kLoopStart = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopStart);
constexpr u32 kLoopEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopEnd);
constexpr u32 kExec = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExec);
constexpr u32 kMax = std::to_underlying(rex::xenos::ucode::ALUVectorOpcode::kMax);

/**
 * Translates a pixel shader of one loop over one ALU instruction, max r0, r0, r0: loop_start,
 * exec, loop_end, then exec_end.
 */
std::vector<u32> TranslatePixelLoop() {
  std::array<u32, 9> ucode{};
  // loop_start i0, L3 and exec 2, 1.
  ucode[0] = 3;
  ucode[1] = (kLoopStart << 12) | ((2 | (1 << 12)) << 16);
  ucode[2] = kExec << 28;
  // loop_end i0, L1 and exec_end 2, 0. An exec address is never below the end of control flow.
  ucode[3] = 1;
  ucode[4] = (kLoopEnd << 12) | (2 << 16);
  ucode[5] = kExecEnd << 28;
  ucode[6] = 0b1111 << 16;
  ucode[8] = (kMax << 24) | (u32{0b111} << 29);
  return Translate(ucode);
}

/**
 * Translates a vertex shader of one exec_end with vfetch_full r1, r0.x, vf0 of the given format,
 * destination swizzle, sign, normalization and exponent adjustment.
 */
std::vector<u32> TranslateVertexFetch(rex::xenos::VertexFormat format, u32 dest_swizzle,
                                      bool is_signed, bool is_integer,
                                      rex::xenos::SignedRepeatingFractionMode signed_rf_mode,
                                      int exp_adjust) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12) | (0b01 << 16);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 12) | (1 << 19);
  ucode[4] = dest_swizzle | (u32{is_signed} << 12) | (u32{is_integer} << 13) |
             (std::to_underlying(signed_rf_mode) << 14) | (std::to_underlying(format) << 16) |
             ((static_cast<u32>(exp_adjust) & 0b111111) << 24);
  ucode[5] = 4;
  return Translate(ucode, rex::xenos::ShaderType::kVertex);
}

/**
 * Returns the host sample mask bits that a 2x as 4x guest sample mask takes its sample 1 from: the
 * offsets of the single bit extracts inserted at bit 1 of the mask.
 */
std::set<u32> SampleMask2xSample1Sources(const std::vector<u32>& words) {
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpBitFieldInsert = 201;
  constexpr u32 kOpBitFieldUExtract = 203;

  std::set<u32> uint_types;
  std::unordered_map<u32, u32> uint_constants;
  std::unordered_map<u32, std::array<u32, 3>> extracts;
  std::set<u32> sources;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpTypeInt && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && uint_types.contains(words[i + 1])) {
      uint_constants[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpBitFieldUExtract) {
      extracts[words[i + 2]] = {words[i + 3], words[i + 4], words[i + 5]};
    } else if (opcode == kOpBitFieldInsert) {
      const u32 base = words[i + 3];
      const auto extract = extracts.find(words[i + 4]);
      const auto offset = uint_constants.find(words[i + 5]);
      const auto bits = uint_constants.find(words[i + 6]);
      if (extract != extracts.end() && extract->second[0] == base &&
          offset != uint_constants.end() && offset->second == 1 && bits != uint_constants.end() &&
          bits->second == 31 && uint_constants.contains(extract->second[1]) &&
          uint_constants.contains(extract->second[2]) && uint_constants[extract->second[2]] == 1) {
        sources.insert(uint_constants[extract->second[1]]);
      }
    }
    i += count;
  }
  return sources;
}

/**
 * Reports whether every path from the start of the first function with an instruction that the
 * predicate accepts passes through the fragment shader interlock begin before that instruction.
 */
bool InterlockBeginDominates(const std::vector<u32>& words,
                             const std::function<bool(u32 opcode)>& is_target) {
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranch = 249;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpSwitch = 251;
  constexpr u32 kOpBeginInvocationInterlock = 5364;

  struct Function {
    u32 entry = 0;
    std::unordered_map<u32, std::vector<u32>> successors;
    u32 begin_block = 0;
    u32 target_block = 0;
    bool begin_before_target_in_block = false;
  };
  std::vector<Function> functions;
  u32 label = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpFunction) {
      functions.emplace_back();
    } else if (opcode == kOpLabel && !functions.empty()) {
      label = words[i + 1];
      if (!functions.back().entry) {
        functions.back().entry = label;
      }
    } else if (opcode == kOpBranch) {
      functions.back().successors[label].push_back(words[i + 1]);
    } else if (opcode == kOpBranchConditional) {
      functions.back().successors[label].push_back(words[i + 2]);
      functions.back().successors[label].push_back(words[i + 3]);
    } else if (opcode == kOpSwitch) {
      functions.back().successors[label].push_back(words[i + 2]);
      for (u32 j = 4; j < count; j += 2) {
        functions.back().successors[label].push_back(words[i + j]);
      }
    } else if (opcode == kOpBeginInvocationInterlock) {
      functions.back().begin_block = label;
    } else if (!functions.empty() && !functions.back().target_block && is_target(opcode)) {
      functions.back().target_block = label;
      functions.back().begin_before_target_in_block = functions.back().begin_block == label;
    }
    i += count;
  }
  for (const Function& function : functions) {
    if (!function.target_block) {
      continue;
    }
    if (!function.begin_block) {
      return false;
    }
    if (function.begin_block == function.target_block) {
      return function.begin_before_target_in_block;
    }
    // Look for the target's block without going through the begin's.
    std::set<u32> visited{function.entry};
    std::vector<u32> pending{function.entry};
    while (!pending.empty()) {
      const u32 block = pending.back();
      pending.pop_back();
      if (block == function.target_block) {
        return false;
      }
      if (block == function.begin_block) {
        continue;
      }
      if (const auto it = function.successors.find(block); it != function.successors.end()) {
        for (u32 successor : it->second) {
          if (visited.insert(successor).second) {
            pending.push_back(successor);
          }
        }
      }
    }
    return true;
  }
  FAIL("no target instruction");
  return false;
}

/**
 * Reports whether every path from the start of the function that ends the fragment shader interlock
 * passes through its begin first.
 */
bool InterlockBeginDominatesEnd(const std::vector<u32>& words) {
  constexpr u32 kOpEndInvocationInterlock = 5365;
  return InterlockBeginDominates(words,
                                 [](u32 opcode) { return opcode == kOpEndInvocationInterlock; });
}

/** Reports whether the first image sample instruction is after the interlock begin. */
bool InterlockBeginDominatesImageSample(const std::vector<u32>& words) {
  return InterlockBeginDominates(words, [](u32 opcode) {
    switch (static_cast<spv::Op>(opcode)) {
      case spv::Op::OpImageSampleImplicitLod:
      case spv::Op::OpImageSampleExplicitLod:
      case spv::Op::OpImageSampleDrefImplicitLod:
      case spv::Op::OpImageSampleDrefExplicitLod:
      case spv::Op::OpImageSampleProjImplicitLod:
      case spv::Op::OpImageSampleProjExplicitLod:
      case spv::Op::OpImageSampleProjDrefImplicitLod:
      case spv::Op::OpImageSampleProjDrefExplicitLod:
        return true;
      default:
        return false;
    }
  });
}

/**
 * Reports whether every derivative instruction is in a block that every path from the start of its
 * function to a return passes through, so outside any branch.
 */
bool DerivativesOutsideBranches(const std::vector<u32>& words) {
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpFunctionEnd = 56;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranch = 249;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpSwitch = 251;
  constexpr u32 kOpReturn = 253;
  constexpr u32 kOpReturnValue = 254;

  struct Function {
    u32 entry = 0;
    std::unordered_map<u32, std::vector<u32>> successors;
    std::set<u32> returns;
    std::set<u32> derivative_blocks;
  };
  std::vector<Function> functions;
  u32 label = 0;
  bool in_function = false;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpFunction) {
      functions.emplace_back();
      in_function = true;
    } else if (opcode == kOpFunctionEnd) {
      in_function = false;
    } else if (in_function) {
      Function& function = functions.back();
      if (opcode == kOpLabel) {
        label = words[i + 1];
        if (!function.entry) {
          function.entry = label;
        }
      } else if (opcode == kOpBranch) {
        function.successors[label].push_back(words[i + 1]);
      } else if (opcode == kOpBranchConditional) {
        function.successors[label].push_back(words[i + 2]);
        function.successors[label].push_back(words[i + 3]);
      } else if (opcode == kOpSwitch) {
        function.successors[label].push_back(words[i + 2]);
        for (u32 j = 4; j < count; j += 2) {
          function.successors[label].push_back(words[i + j]);
        }
      } else if (opcode == kOpReturn || opcode == kOpReturnValue) {
        function.returns.insert(label);
      } else if (opcode >= static_cast<u32>(spv::Op::OpDPdx) &&
                 opcode <= static_cast<u32>(spv::Op::OpFwidthCoarse)) {
        function.derivative_blocks.insert(label);
      }
    }
    i += count;
  }
  bool any_derivative = false;
  for (const Function& function : functions) {
    for (u32 derivative_block : function.derivative_blocks) {
      any_derivative = true;
      if (derivative_block == function.entry) {
        continue;
      }
      // Look for a return without going through the derivative's block.
      std::set<u32> visited{function.entry};
      std::vector<u32> pending{function.entry};
      while (!pending.empty()) {
        const u32 block = pending.back();
        pending.pop_back();
        if (function.returns.contains(block)) {
          return false;
        }
        if (const auto it = function.successors.find(block); it != function.successors.end()) {
          for (u32 successor : it->second) {
            if (successor != derivative_block && visited.insert(successor).second) {
              pending.push_back(successor);
            }
          }
        }
      }
    }
  }
  if (!any_derivative) {
    FAIL("no derivative instruction");
  }
  return true;
}

struct PhiCheck {
  /** Phi incoming values not defined in a block that dominates their incoming block. */
  u32 undominated_incoming = 0;
  /** Phi results nothing uses. */
  u32 unused = 0;
  /** Phis after another instruction of their block, other than OpLine and OpNoLine. */
  u32 misplaced = 0;
};

/** Checks the phis of the module's functions, as spirv-val would for dominance. */
PhiCheck CheckPhis(const std::vector<u32>& words) {
  constexpr u32 kOpLine = 8;
  constexpr u32 kOpNoLine = 317;
  constexpr u32 kOpFunction = 54;
  constexpr u32 kOpFunctionEnd = 56;
  constexpr u32 kOpPhi = 245;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranch = 249;
  constexpr u32 kOpBranchConditional = 250;
  constexpr u32 kOpSwitch = 251;
  // Instructions in blocks with no result id.
  static const std::set<u32> kNoResult = {8,   62,  63,  99,   218,  219,  224, 225,
                                          228, 246, 247, 249,  250,  251,  252, 253,
                                          254, 255, 317, 4416, 5364, 5365, 5380};

  PhiCheck check;
  std::unordered_map<u32, u32> uses;
  struct Phi {
    u32 result;
    std::vector<std::pair<u32, u32>> incoming;
  };
  size_t i = 5;
  while (i < words.size()) {
    // One function: its blocks, their successors, where each id is defined, and its phis.
    u32 entry = 0;
    u32 label = 0;
    std::vector<u32> blocks;
    std::unordered_map<u32, std::vector<u32>> successors;
    std::unordered_map<u32, u32> definition_block;
    std::vector<Phi> phis;
    bool in_function = false;
    bool block_past_phis = false;
    for (; i < words.size();) {
      const u32 opcode = words[i] & 0xFFFF;
      const u32 count = words[i] >> 16;
      if (!count) {
        i = words.size();
        break;
      }
      for (u32 j = 1; j < count; ++j) {
        ++uses[words[i + j]];
      }
      if (opcode == kOpFunction) {
        in_function = true;
      } else if (opcode == kOpFunctionEnd) {
        i += count;
        break;
      } else if (in_function && opcode == kOpLabel) {
        label = words[i + 1];
        blocks.push_back(label);
        block_past_phis = false;
        if (!entry) {
          entry = label;
        }
      } else if (in_function && label) {
        if (opcode == kOpPhi) {
          check.misplaced += block_past_phis;
        } else if (opcode != kOpLine && opcode != kOpNoLine) {
          block_past_phis = true;
        }
        if (opcode == kOpBranch) {
          successors[label].push_back(words[i + 1]);
        } else if (opcode == kOpBranchConditional) {
          successors[label].push_back(words[i + 2]);
          successors[label].push_back(words[i + 3]);
        } else if (opcode == kOpSwitch) {
          successors[label].push_back(words[i + 2]);
          for (u32 j = 4; j < count; j += 2) {
            successors[label].push_back(words[i + j]);
          }
        }
        if (!kNoResult.contains(opcode) && count >= 3) {
          definition_block.try_emplace(words[i + 2], label);
        }
        if (opcode == kOpPhi) {
          Phi phi{words[i + 2], {}};
          for (u32 j = 3; j + 1 < count; j += 2) {
            phi.incoming.emplace_back(words[i + j], words[i + j + 1]);
          }
          phis.push_back(std::move(phi));
        }
      }
      i += count;
    }
    if (!entry) {
      continue;
    }
    // Iterative dominators: a block is dominated by itself and what dominates all predecessors.
    std::unordered_map<u32, std::vector<u32>> predecessors;
    for (const auto& [block, targets] : successors) {
      for (u32 target : targets) {
        predecessors[target].push_back(block);
      }
    }
    const std::set<u32> all(blocks.begin(), blocks.end());
    std::unordered_map<u32, std::set<u32>> dominators;
    for (u32 block : blocks) {
      dominators[block] = block == entry ? std::set<u32>{entry} : all;
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (u32 block : blocks) {
        if (block == entry || !predecessors.contains(block)) {
          continue;
        }
        std::set<u32> common = all;
        for (u32 predecessor : predecessors[block]) {
          std::set<u32> kept;
          for (u32 dominator : dominators[predecessor]) {
            if (common.contains(dominator)) {
              kept.insert(dominator);
            }
          }
          common = std::move(kept);
        }
        common.insert(block);
        if (common != dominators[block]) {
          dominators[block] = std::move(common);
          changed = true;
        }
      }
    }
    for (const Phi& phi : phis) {
      for (const auto& [value, parent] : phi.incoming) {
        const auto definition = definition_block.find(value);
        if (definition != definition_block.end() &&
            !dominators[parent].contains(definition->second)) {
          ++check.undominated_incoming;
        }
      }
    }
    for (const Phi& phi : phis) {
      // Its own result id counted once.
      if (uses[phi.result] <= 1) {
        ++check.unused;
      }
    }
  }
  return check;
}

/** Translates a pixel shader writing color 0, max oC0, r0, r0, for the interlock. */
std::vector<u32> TranslateInterlockColor0(bool demote_to_helper_invocation) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 15) | (0b1111 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  return Translate(ucode, rex::xenos::ShaderType::kPixel, true, demote_to_helper_invocation);
}

/** As TranslateInterlockColor0, with the default modification changed by edit. */
std::vector<u32> TranslateInterlockColor0(
    bool demote_to_helper_invocation,
    const std::function<void(rex::gpu::SPIRVShaderTranslator::Modification&)>& edit) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 15) | (0b1111 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  options.demote_to_helper_invocation = demote_to_helper_invocation;
  options.edit_modification = edit;
  return rex::test::TranslateSPIRV(ucode, options);
}

/** Translates the corpus pixel shader of 1 tfetch and 8 ALU for the interlock. */
std::vector<u32> TranslateInterlockFetch(
    const std::function<void(rex::gpu::SPIRVShaderTranslator::Modification&)>& edit) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  options.edit_modification = edit;
  return rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 8), options);
}

/**
 * Translates the pixel shader writing one color, max oC<color_target>, r0, r0, for host render
 * targets with the premultiply masks of the modification.
 */
std::vector<u32> TranslateColorPremultiplied(u32 color_target, u32 color_mask, u32 alpha_mask) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = color_target | (1 << 15) | (0b1111 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  rex::gpu::SPIRVShaderTranslator::Features features(true);
  rex::gpu::SPIRVShaderTranslator translator(features, true, true, false);
  rex::gpu::SPIRVShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                               std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::SPIRVShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  modification.pixel.premultiply_color_by_source_alpha = color_mask;
  modification.pixel.premultiply_alpha_by_source_alpha = alpha_mask;
  rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  const std::vector<rex::u8>& binary = translation->GetTranslatedBinary();
  std::vector<u32> words(binary.size() / sizeof(u32));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(u32));
  return words;
}

/** Counts the OpSwitch instructions with exactly case_count literals. */
u32 CountSwitchesWithCases(const std::vector<u32>& words, u32 case_count) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpSwitch &&
        ((words[i] >> 16) - 3) / 2 == case_count) {
      ++count;
    }
  }
  return count;
}

/**
 * Counts the color format switches: those with the 8_8_8_8 format and flags literal, which no
 * blend, stencil or sample count switch has.
 */
u32 CountFormatSwitches(const std::vector<u32>& words) {
  constexpr u32 kFormat8888 = rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(
      rex::xenos::ColorRenderTargetFormat::k_8_8_8_8);
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) != spv::Op::OpSwitch) {
      continue;
    }
    for (size_t j = 3; j + 1 < (words[i] >> 16); j += 2) {
      if (words[i + j] == kFormat8888) {
        ++count;
        break;
      }
    }
  }
  return count;
}

constexpr rex::xenos::ColorRenderTargetFormat kColorRenderTargetFormats[] = {
    rex::xenos::ColorRenderTargetFormat::k_8_8_8_8,
    rex::xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_16_16,
    rex::xenos::ColorRenderTargetFormat::k_16_16_16_16,
    rex::xenos::ColorRenderTargetFormat::k_16_16_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16,
    rex::xenos::ColorRenderTargetFormat::k_32_FLOAT,
    rex::xenos::ColorRenderTargetFormat::k_32_32_FLOAT,
};

constexpr rex::xenos::MSAASamples kMSAASampleCounts[] = {
    rex::xenos::MSAASamples::k1X, rex::xenos::MSAASamples::k2X, rex::xenos::MSAASamples::k4X};

/** Sets the guest sample count built into an interlock pixel shader. */
std::function<void(rex::gpu::SPIRVShaderTranslator::Modification&)> BakeMSAASamples(
    rex::xenos::MSAASamples msaa_samples) {
  return [msaa_samples](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
    modification.pixel_interlock.msaa_samples =
        rex::gpu::SPIRVShaderTranslator::EncodeInterlockMSAASamples(msaa_samples);
  };
}

u32 CountOpcode(const std::vector<u32>& words, spv::Op opcode) {
  u32 count = 0;
  for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == opcode) {
      ++count;
    }
    if (!(words[i] >> 16)) {
      break;
    }
  }
  return count;
}

/** Returns the text of an OpName's string operand, which starts at word `first`. */
std::string NameString(const std::vector<u32>& words, size_t first, size_t end) {
  std::string name;
  for (size_t i = first; i < end; ++i) {
    for (u32 byte = 0; byte < 4; ++byte) {
      const char c = static_cast<char>((words[i] >> (byte * 8)) & 0xFF);
      if (!c) {
        return name;
      }
      name.push_back(c);
    }
  }
  return name;
}

u32 CountUnboundedRelativeAccesses(const std::vector<u32>& words) {
  constexpr u32 kOpName = 5;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpAccessChain = 65;
  constexpr u32 kOpSelect = 169;
  constexpr u32 kOpULessThan = 176;
  constexpr u32 kOpExtInst = 12;

  u32 registers = 0;
  u32 float_constants = 0;
  std::set<u32> constants;
  std::set<u32> unsigned_less;
  std::set<u32> bounded;
  // Float constants are bounded by a minimum with the entry after the 256 constants.
  std::set<u32> bounded_constants;
  std::map<u32, u32> constant_values;
  u32 unbounded = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpName) {
      const std::string name = NameString(words, i + 2, i + count);
      if (name == "xe_var_registers") {
        registers = words[i + 1];
      } else if (name == "xe_uniform_float_constants") {
        float_constants = words[i + 1];
      }
    } else if (opcode == kOpConstant) {
      constants.insert(words[i + 2]);
      constant_values[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpExtInst && words[i + 4] == GLSLstd450UMin && count == 7) {
      const auto limit = constant_values.find(words[i + 6]);
      if (limit != constant_values.end() && limit->second == 256) {
        bounded_constants.insert(words[i + 2]);
      }
    } else if (opcode == kOpULessThan) {
      unsigned_less.insert(words[i + 2]);
    } else if (opcode == kOpSelect && unsigned_less.contains(words[i + 3])) {
      bounded.insert(words[i + 2]);
    } else if (opcode == kOpAccessChain && count >= 5) {
      size_t index_word = 0;
      const std::set<u32>* bounded_indices = &bounded;
      if (registers && words[i + 3] == registers) {
        index_word = i + 4;
      } else if (float_constants && words[i + 3] == float_constants && count >= 6) {
        index_word = i + 5;
        bounded_indices = &bounded_constants;
      }
      if (index_word && !constants.contains(words[index_word]) &&
          !bounded_indices->contains(words[index_word])) {
        ++unbounded;
      }
    }
    i += count;
  }
  return unbounded;
}

/** Returns max r[1 + aL], c[5 + a0], r[2 + aL] in one exec_end. */
std::array<u32, 6> RelativeMaxUcode() {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = 1 | (1 << 6) | (0b1111 << 16);
  ucode[4] = (u32{1} << 29) | (u32{1} << 31);
  ucode[5] = ((2 | 0x40) << 8) | (5 << 16) | (kMax << 24) | (u32{1} << 29) | (u32{1} << 30);
  return ucode;
}

/** Returns max to an export register, r0, r0 in one exec_end. */
std::array<u32, 6> ExportMaxUcode(rex::xenos::ucode::ExportRegister export_register) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = std::to_underlying(export_register) | (1 << 15) | (0b1111 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  return ucode;
}

struct VectorSelectCheck {
  /** Selects with a vector result type. */
  u32 vector_selects = 0;
  /** Vector selects whose condition is not a bool vector with the result's component count. */
  u32 mismatched_conditions = 0;
};

/**
 * Checks the condition of every select with a vector result, which before SPIR-V 1.4 must be a
 * vector with the same component count.
 */
VectorSelectCheck CheckVectorSelects(const std::vector<u32>& words) {
  constexpr u32 kOpTypeBool = 20;
  constexpr u32 kOpTypeVector = 23;
  constexpr u32 kOpSelect = 169;

  std::set<u32> bool_types;
  std::unordered_map<u32, u32> vector_component_counts;
  std::unordered_map<u32, u32> bool_value_types;
  VectorSelectCheck check;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpTypeBool) {
      bool_types.insert(words[i + 1]);
    } else if (opcode == kOpTypeVector) {
      vector_component_counts[words[i + 1]] = words[i + 3];
      if (bool_types.contains(words[i + 2])) {
        bool_types.insert(words[i + 1]);
      }
    } else if (count >= 3 && bool_types.contains(words[i + 1])) {
      bool_value_types[words[i + 2]] = words[i + 1];
    }
    if (opcode == kOpSelect) {
      const auto result_count = vector_component_counts.find(words[i + 1]);
      if (result_count != vector_component_counts.end()) {
        ++check.vector_selects;
        const auto condition_type = bool_value_types.find(words[i + 3]);
        const auto condition_count = condition_type != bool_value_types.end()
                                         ? vector_component_counts.find(condition_type->second)
                                         : vector_component_counts.end();
        if (condition_count == vector_component_counts.end() ||
            condition_count->second != result_count->second) {
          ++check.mismatched_conditions;
        }
      }
    }
    i += count;
  }
  return check;
}

/**
 * Returns the members of the system constants block whose offset breaks the standard uniform
 * buffer layout: scalars aligned to 4, two-component vectors to 8, three- and four-component
 * vectors and arrays to 16, and array strides of 16.
 */
std::vector<std::string> MisalignedSystemConstants(const std::vector<u32>& words) {
  constexpr u32 kOpMemberName = 6;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpMemberDecorate = 72;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpTypeFloat = 22;
  constexpr u32 kOpTypeVector = 23;
  constexpr u32 kOpTypeArray = 28;
  constexpr u32 kOpTypeStruct = 30;
  constexpr u32 kDecorationArrayStride = 6;
  constexpr u32 kDecorationOffset = 35;

  // Base alignment and array stride of each type.
  std::unordered_map<u32, u32> alignment;
  std::unordered_map<u32, u32> array_stride;
  std::unordered_map<u32, std::unordered_map<u32, u32>> member_offsets;
  std::unordered_map<u32, std::unordered_map<u32, std::string>> member_names;
  std::unordered_map<u32, std::vector<u32>> struct_members;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpMemberName) {
      member_names[words[i + 1]][words[i + 2]] = NameString(words, i + 3, i + count);
    } else if (opcode == kOpDecorate && words[i + 2] == kDecorationArrayStride) {
      array_stride[words[i + 1]] = words[i + 3];
    } else if (opcode == kOpMemberDecorate && words[i + 3] == kDecorationOffset) {
      member_offsets[words[i + 1]][words[i + 2]] = words[i + 4];
    } else if (opcode == kOpTypeInt || opcode == kOpTypeFloat) {
      alignment[words[i + 1]] = 4;
    } else if (opcode == kOpTypeVector) {
      alignment[words[i + 1]] = words[i + 3] == 2 ? 8 : 16;
    } else if (opcode == kOpTypeArray) {
      alignment[words[i + 1]] = 16;
    } else if (opcode == kOpTypeStruct) {
      struct_members[words[i + 1]].assign(words.begin() + static_cast<std::ptrdiff_t>(i + 2),
                                          words.begin() + static_cast<std::ptrdiff_t>(i + count));
    }
    i += count;
  }
  std::vector<std::string> misaligned;
  for (const auto& [struct_id, members] : struct_members) {
    if (!member_names[struct_id].contains(0) || member_names[struct_id][0] != "flags" ||
        !member_offsets.contains(struct_id)) {
      continue;
    }
    for (u32 member = 0; member < members.size(); ++member) {
      const u32 type = members[member];
      const u32 offset = member_offsets[struct_id][member];
      const bool bad_stride = array_stride.contains(type) && array_stride[type] % 16 != 0;
      if (offset % alignment[type] != 0 || bad_stride) {
        misaligned.push_back(member_names[struct_id][member]);
      }
    }
  }
  return misaligned;
}

struct LoopStartBranch {
  bool found = false;
  bool pushes_before_branch = false;
  bool pushes_anywhere = false;
};

/**
 * Finds the block that branches on whether a loop's count, extracted from its loop constant, is
 * 0, and whether that block stores to the loop count or aL stack before branching.
 */
LoopStartBranch FindLoopStartBranch(const std::vector<u32>& words) {
  constexpr u32 kOpName = 5;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpIEqual = 170;
  constexpr u32 kOpBitFieldUExtract = 203;
  constexpr u32 kOpLabel = 248;
  constexpr u32 kOpBranchConditional = 250;

  std::set<u32> loop_stacks;
  std::set<u32> uint_types;
  std::set<u32> uint_zeros;
  std::set<u32> extracts;
  std::set<u32> count_is_zero;
  LoopStartBranch result;
  bool block_pushes = false;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpName) {
      const std::string name = NameString(words, i + 2, i + count);
      if (name == "xe_var_loop_count" || name == "xe_var_loop_address") {
        loop_stacks.insert(words[i + 1]);
      }
    } else if (opcode == kOpTypeInt && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && uint_types.contains(words[i + 1]) &&
               words[i + 3] == 0) {
      uint_zeros.insert(words[i + 2]);
    } else if (opcode == kOpBitFieldUExtract) {
      extracts.insert(words[i + 2]);
    } else if (opcode == kOpIEqual && extracts.contains(words[i + 3]) &&
               uint_zeros.contains(words[i + 4])) {
      count_is_zero.insert(words[i + 2]);
    } else if (opcode == kOpLabel) {
      block_pushes = false;
    } else if (opcode == kOpStore && loop_stacks.contains(words[i + 1])) {
      block_pushes = true;
      result.pushes_anywhere = true;
    } else if (opcode == kOpBranchConditional && count_is_zero.contains(words[i + 1])) {
      result.found = true;
      result.pushes_before_branch |= block_pushes;
    }
    i += count;
  }
  return result;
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

REX_TEST_CASE("A scalar kill writes 1 when it kills and 0 when it doesn't", "[gpu]") {
  // kills_eq r1.x, r0.w
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kKillsEq);
  CHECK(SelectsKillCondition(
      TranslatePixelALU({(1 << 8) | (0b0001 << 20) | (kKillsEq << 26), 0, u32{1} << 29})));
}

REX_TEST_CASE("A vector kill writes 1 when it kills and 0 when it doesn't", "[gpu]") {
  // kill_eq r1.x, r0, r1
  constexpr u32 kKillEq = std::to_underlying(rex::xenos::ucode::ALUVectorOpcode::kKillEq);
  CHECK(SelectsKillCondition(TranslatePixelALU(
      {1 | (0b0001 << 16), 0, (1 << 8) | (kKillEq << 24) | (u32{1} << 30) | (u32{1} << 31)})));
}

REX_TEST_CASE("A loop start skips a loop with a count of 0 before it pushes the loop stacks",
              "[gpu]") {
  const LoopStartBranch branch = FindLoopStartBranch(TranslatePixelLoop());
  REQUIRE(branch.found);
  CHECK(branch.pushes_anywhere);
  CHECK_FALSE(branch.pushes_before_branch);
}

REX_TEST_CASE("Vertex fetches outside of the buffer take one branch for all dwords", "[gpu]") {
  using rex::xenos::VertexFormat;
  constexpr auto kZeroClamp = rex::xenos::SignedRepeatingFractionMode::kZeroClampMinusOne;
  const std::vector<u32> none = TranslateVertexFetch(VertexFormat::k_32_FLOAT, 0b111'111'111'111,
                                                     false, false, kZeroClamp, 0);
  for (const auto& [format, swizzle, is_vector] :
       {std::tuple{VertexFormat::k_32_32_32_32_FLOAT, 0b011'010'001'000u, true},
        std::tuple{VertexFormat::k_32_32_32_32_FLOAT, 0b011'111'111'000u, true},
        std::tuple{VertexFormat::k_32_FLOAT, 0b011'010'001'000u, false}}) {
    CAPTURE(std::to_underlying(format), swizzle);
    const std::vector<u32> words =
        TranslateVertexFetch(format, swizzle, false, false, kZeroClamp, 0);
    CHECK(CountOpcode(words, spv::Op::OpAny) == CountOpcode(none, spv::Op::OpAny) + is_vector);
    // The other two are for the byte order.
    CHECK(CountOpcode(words, spv::Op::OpSelectionMerge) ==
          CountOpcode(none, spv::Op::OpSelectionMerge) + 3);
  }
}

REX_TEST_CASE("Normalized vertex fetches multiply once more if 24 bits are not whole repeats",
              "[gpu]") {
  using rex::xenos::VertexFormat;
  constexpr u32 kSwizzleXYZW = 0b011'010'001'000;
  constexpr auto kZeroClamp = rex::xenos::SignedRepeatingFractionMode::kZeroClampMinusOne;
  for (const auto& [format, is_signed, multiplications] :
       {std::tuple{VertexFormat::k_8_8_8_8, false, 1u},
        std::tuple{VertexFormat::k_8_8_8_8, true, 2u}, std::tuple{VertexFormat::k_16_16, false, 2u},
        std::tuple{VertexFormat::k_16_16, true, 2u}, std::tuple{VertexFormat::k_32_32, false, 1u},
        std::tuple{VertexFormat::k_32, true, 1u}}) {
    CAPTURE(std::to_underlying(format), is_signed);
    const std::vector<u32> integer =
        TranslateVertexFetch(format, kSwizzleXYZW, is_signed, true, kZeroClamp, 0);
    const std::vector<u32> normalized =
        TranslateVertexFetch(format, kSwizzleXYZW, is_signed, false, kZeroClamp, 0);
    CHECK(CountOpcode(normalized, spv::Op::OpFMul) ==
          CountOpcode(integer, spv::Op::OpFMul) + multiplications);
    // The console ignores the mode of signed values.
    CHECK(TranslateVertexFetch(format, kSwizzleXYZW, is_signed, false,
                               rex::xenos::SignedRepeatingFractionMode::kNoZero, 0) == normalized);
  }
}

REX_TEST_CASE("The exponent bias of a vertex fetch multiplies only values that stay in range",
              "[gpu]") {
  using rex::xenos::VertexFormat;
  constexpr u32 kSwizzleX = 0b111'111'111'000;
  constexpr u32 kSwizzleXYZW = 0b011'010'001'000;
  constexpr auto kZeroClamp = rex::xenos::SignedRepeatingFractionMode::kZeroClampMinusOne;
  for (const auto& [format, swizzle, is_integer, is_multiplication] :
       {std::tuple{VertexFormat::k_32_FLOAT, kSwizzleXYZW, false, false},
        std::tuple{VertexFormat::k_32_32_32_32_FLOAT, kSwizzleX, false, false},
        std::tuple{VertexFormat::k_32_32_32_32_FLOAT, kSwizzleXYZW, false, false},
        std::tuple{VertexFormat::k_16_16_FLOAT, kSwizzleX, false, true},
        std::tuple{VertexFormat::k_8_8_8_8, kSwizzleXYZW, false, true},
        std::tuple{VertexFormat::k_32, kSwizzleXYZW, true, true}}) {
    for (const int exp_adjust : {-3, 5}) {
      CAPTURE(std::to_underlying(format), swizzle, exp_adjust);
      const std::vector<u32> adjusted =
          TranslateVertexFetch(format, swizzle, false, is_integer, kZeroClamp, exp_adjust);
      const std::vector<u32> plain =
          TranslateVertexFetch(format, swizzle, false, is_integer, kZeroClamp, 0);
      CHECK(CountOpcode(adjusted, spv::Op::OpFMul) ==
            CountOpcode(plain, spv::Op::OpFMul) + is_multiplication);
      CHECK((CountOpcode(adjusted, spv::Op::OpSelect) > CountOpcode(plain, spv::Op::OpSelect)) !=
            is_multiplication);
    }
  }
}

REX_TEST_CASE("2x MSAA emulated as 4x takes guest sample 1 from host sample 3", "[gpu]") {
  // An empty pixel shader, exec_end 1, 0, translated for the fragment shader interlock.
  std::array<u32, 6> ucode{};
  ucode[0] = 1;
  ucode[1] = kExecEnd << 12;
  CHECK(SampleMask2xSample1Sources(Translate(ucode, rex::xenos::ShaderType::kPixel, true)) ==
        std::set<u32>{3});
}

REX_TEST_CASE("A pixel that may be killed begins the interlock before its depth test", "[gpu]") {
  // Exporting depth moves the depth test after the shader, and kills_eq can kill the pixel:
  // max oDepth.x, r0, r0 + kills_eq r0.w.
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kKillsEq);
  constexpr u32 kDepth = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSDepth);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = kDepth | (1 << 15) | (0b0001 << 16) | (kKillsEq << 26);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  CHECK(InterlockBeginDominatesEnd(Translate(ucode, rex::xenos::ShaderType::kPixel, true)));
}

REX_TEST_CASE("The late interlock depth test takes the depth derivatives before any branch",
              "[gpu]") {
  // Exporting memory moves the depth test after the shader, and kills_eq can kill the pixel, so the
  // test runs in the branch on a pixel not killed: max eM0, r0, r0 + kills_eq r0.w.
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kKillsEq);
  constexpr u32 kExportData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = kExportData0 | (1 << 15) | (0b1111 << 16) | (kKillsEq << 26);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  for (bool demote_to_helper_invocation : {false, true}) {
    CAPTURE(demote_to_helper_invocation);
    CHECK(DerivativesOutsideBranches(
        Translate(ucode, rex::xenos::ShaderType::kPixel, true, demote_to_helper_invocation)));
  }
}

REX_TEST_CASE("The interlock sample mask after alpha to coverage is defined on every path",
              "[gpu]") {
  CHECK(CheckPhis(TranslateInterlockColor0(false)).undominated_incoming == 0);
  CHECK(CheckPhis(TranslateInterlockColor0(true)).undominated_incoming == 0);
}

REX_TEST_CASE("Alpha to coverage changes the interlock sample mask with demote to helper",
              "[gpu]") {
  CHECK(CheckPhis(TranslateInterlockColor0(true)).unused == 0);
}

namespace {

/** Whether the module declares the capability. */
bool HasCapability(const std::vector<u32>& words, spv::Capability capability) {
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpCapability &&
        words[i + 1] == static_cast<u32>(capability)) {
      return true;
    }
  }
  return false;
}

/** Execution scope and direction constants of each OpGroupNonUniformQuadSwap, in order. */
std::vector<std::pair<u32, u32>> QuadSwapScopesAndDirections(const std::vector<u32>& words) {
  std::map<u32, u32> constants;
  std::vector<std::pair<u32, u32>> swaps;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (op == spv::Op::OpConstant) {
      constants[words[i + 2]] = words[i + 3];
    } else if (op == spv::Op::OpGroupNonUniformQuadSwap) {
      swaps.emplace_back(constants.at(words[i + 3]), constants.at(words[i + 5]));
    }
  }
  return swaps;
}

}  // namespace

REX_TEST_CASE("The early interlock depth test keeps quads executing with quad swaps when set",
              "[gpu]") {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 15) | (0b1111 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  rex::gpu::SPIRVShaderTranslator::Features features(true);
  CHECK_FALSE(features.interlock_quad_swaps);
  const std::vector<u32> derivatives =
      Translate(features, ucode, rex::xenos::ShaderType::kPixel, true);
  CHECK(CountOpcode(derivatives, spv::Op::OpDPdxFine) == 1);
  CHECK(QuadSwapScopesAndDirections(derivatives).empty());
  CHECK_FALSE(HasCapability(derivatives, spv::Capability::GroupNonUniformQuad));

  features.interlock_quad_swaps = true;
  const std::vector<u32> quad_swaps =
      Translate(features, ucode, rex::xenos::ShaderType::kPixel, true);
  CHECK(CountOpcode(quad_swaps, spv::Op::OpDPdxFine) == 0);
  const std::vector<std::pair<u32, u32>> expected = {{static_cast<u32>(spv::Scope::Subgroup), 0},
                                                     {static_cast<u32>(spv::Scope::Subgroup), 1}};
  CHECK(QuadSwapScopesAndDirections(quad_swaps) == expected);
  CHECK(HasCapability(quad_swaps, spv::Capability::GroupNonUniformQuad));
}

REX_TEST_CASE("Relative register and constant indices are bounded before they index", "[gpu]") {
  for (rex::xenos::ShaderType type :
       {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel}) {
    CHECK(CountUnboundedRelativeAccesses(Translate(RelativeMaxUcode(), type)) == 0);
  }
}

REX_TEST_CASE("Vector selects take a condition with the same component count in SPIR-V 1.0",
              "[gpu]") {
  using rex::gpu::Shader;
  using rex::xenos::ShaderType;
  using rex::xenos::ucode::ExportRegister;
  rex::gpu::SPIRVShaderTranslator::Features features(false);
  features.vertex_pipeline_stores_and_atomics = true;
  const std::array<std::pair<const char*, std::vector<u32>>, 4> modules = {{
      {"relative operands in a vertex shader",
       Translate(features, RelativeMaxUcode(), ShaderType::kVertex)},
      {"relative operands in a pixel shader",
       Translate(features, RelativeMaxUcode(), ShaderType::kPixel)},
      {"rectangle list vertex loop",
       Translate(features, ExportMaxUcode(ExportRegister::kVSInterpolator0), ShaderType::kVertex,
                 false, Shader::HostVertexShaderType::kRectangleListAsTriangleStrip, 0b1)},
      {"memory export",
       Translate(features, ExportMaxUcode(ExportRegister::kExportData0), ShaderType::kVertex)},
  }};
  for (const auto& [name, words] : modules) {
    INFO(name);
    const VectorSelectCheck check = CheckVectorSelects(words);
    CHECK(check.vector_selects != 0);
    CHECK(check.mismatched_conditions == 0);
  }
}

REX_TEST_CASE("The system constants follow the standard uniform buffer layout", "[gpu]") {
  // exec_end with no instructions, as a vertex and as a pixel shader.
  std::array<u32, 3> ucode{};
  ucode[0] = 1;
  ucode[1] = kExecEnd << 12;
  for (rex::xenos::ShaderType type :
       {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel}) {
    const std::vector<std::string> misaligned = MisalignedSystemConstants(Translate(ucode, type));
    CAPTURE(misaligned);
    CHECK(misaligned.empty());
  }
}

REX_TEST_CASE("RT0 output is multiplied by the source alpha for a MIN or MAX source factor",
              "[gpu]") {
  const u32 plain = CountOpcode(TranslateColorPremultiplied(0, 0, 0), spv::Op::OpFMul);
  CHECK(CountOpcode(TranslateColorPremultiplied(0, 0b0001, 0), spv::Op::OpFMul) == plain + 3);
  CHECK(CountOpcode(TranslateColorPremultiplied(0, 0, 0b0001), spv::Op::OpFMul) == plain + 1);
  CHECK(CountOpcode(TranslateColorPremultiplied(0, 0b0001, 0b0001), spv::Op::OpFMul) == plain + 4);
}

REX_TEST_CASE("RT1 to RT3 output is multiplied by the source alpha by its own mask bit", "[gpu]") {
  for (u32 rt = 1; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
    CAPTURE(rt);
    const u32 bit = u32{1} << rt;
    const u32 plain = CountOpcode(TranslateColorPremultiplied(rt, 0, 0), spv::Op::OpFMul);
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, bit, 0), spv::Op::OpFMul) == plain + 3);
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, 0, bit), spv::Op::OpFMul) == plain + 1);
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, bit, bit), spv::Op::OpFMul) == plain + 4);
    // Bits of other render targets leave this one alone.
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, 0b1111 & ~bit, 0b1111 & ~bit),
                      spv::Op::OpFMul) == plain);
  }
}

REX_TEST_CASE("Only host render target modifications ask for sample rate shading", "[gpu]") {
  using Modification = rex::gpu::SPIRVShaderTranslator::Modification;
  Modification modification;
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Truncating;
  CHECK(rex::gpu::SPIRVShaderTranslator::IsSampleRateShading(modification, false, false));
  CHECK_FALSE(rex::gpu::SPIRVShaderTranslator::IsSampleRateShading(modification, true, false));
  CHECK_FALSE(rex::gpu::SPIRVShaderTranslator::IsSampleRateShading(modification, false, true));
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Rounding;
  CHECK(rex::gpu::SPIRVShaderTranslator::IsSampleRateShading(modification, false, false));
  CHECK_FALSE(rex::gpu::SPIRVShaderTranslator::IsSampleRateShading(modification, true, false));
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kEarlyHint;
  CHECK_FALSE(rex::gpu::SPIRVShaderTranslator::IsSampleRateShading(modification, false, false));
}

REX_TEST_CASE("The FSI view of the pixel modification shares the common fields", "[gpu]") {
  rex::gpu::SPIRVShaderTranslator::Modification modification;
  modification.pixel.interpolator_mask = 0x8421;
  modification.pixel.interpolators_centroid = 0x0180;
  modification.pixel.dynamic_addressable_register_count = 0x65;
  modification.pixel.param_gen_enable = 1;
  modification.pixel.param_gen_interpolator = 0b1010;
  modification.pixel.param_gen_point = 1;
  CHECK(modification.pixel_interlock.interpolator_mask == 0x8421);
  CHECK(modification.pixel_interlock.interpolators_centroid == 0x0180);
  CHECK(modification.pixel_interlock.dynamic_addressable_register_count == 0x65);
  CHECK(modification.pixel_interlock.param_gen_enable == 1);
  CHECK(modification.pixel_interlock.param_gen_interpolator == 0b1010);
  CHECK(modification.pixel_interlock.param_gen_point == 1);
  CHECK(modification.pixel_interlock.depth_stencil_off == 0);

  rex::gpu::SPIRVShaderTranslator::Modification depth_stencil_off;
  depth_stencil_off.pixel_interlock.depth_stencil_off = 1;
  CHECK(depth_stencil_off.value == rex::u64{1} << 46);
}

REX_TEST_CASE("The interlock encoder sets depth and stencil off from the draw state", "[gpu]") {
  rex::gpu::SPIRVShaderTranslator::Modification modification;
  modification.pixel.interpolator_mask = 0x00FF;
  modification.pixel.dynamic_addressable_register_count = 7;
  const rex::u64 common = modification.value;
  // The fields shared with host render targets, below depth_stencil_off.
  constexpr rex::u64 kCommonMask = (rex::u64{1} << 46) - 1;
  rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
  specialization.depth_stencil_disabled = true;
  rex::gpu::SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.depth_stencil_off == 1);
  CHECK((modification.value & kCommonMask) == common);
  specialization.depth_stencil_disabled = false;
  rex::gpu::SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.depth_stencil_off == 0);
  CHECK((modification.value & kCommonMask) == common);
}

REX_TEST_CASE("An FSI draw without depth and stencil samples textures before the interlock",
              "[gpu]") {
  const std::vector<u32> generic = TranslateInterlockFetch({});
  const std::vector<u32> off =
      TranslateInterlockFetch([](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
        modification.pixel_interlock.depth_stencil_off = 1;
      });
  CHECK(InterlockBeginDominatesImageSample(generic));
  CHECK_FALSE(InterlockBeginDominatesImageSample(off));
  CHECK(InterlockBeginDominatesEnd(off));
  const PhiCheck phis = CheckPhis(off);
  CHECK(phis.undominated_incoming == 0);
  CHECK(phis.unused == 0);
  // The early path's quad check and the depth test's derivative are gone.
  CHECK(CountOpcode(generic, spv::Op::OpDPdxFine) == 1);
  CHECK(CountOpcode(off, spv::Op::OpDPdxFine) == 0);
  CHECK(CountOpcode(generic, spv::Op::OpDPdxCoarse) - CountOpcode(off, spv::Op::OpDPdxCoarse) == 1);
  for (bool demote : {false, true}) {
    INFO("demote to helper invocation " << demote);
    const std::vector<u32> color0 =
        TranslateInterlockColor0(demote, [](rex::gpu::SPIRVShaderTranslator::Modification& m) {
          m.pixel_interlock.depth_stencil_off = 1;
        });
    CHECK(InterlockBeginDominatesEnd(color0));
    CHECK(CheckPhis(color0).undominated_incoming == 0);
    CHECK(CheckPhis(color0).unused == 0);
  }
}

REX_TEST_CASE("The interlock MSAA encoding round-trips", "[gpu]") {
  using rex::gpu::SPIRVShaderTranslator;
  using rex::xenos::MSAASamples;
  CHECK(SPIRVShaderTranslator::EncodeInterlockMSAASamples(std::nullopt) == 0);
  CHECK(SPIRVShaderTranslator::EncodeInterlockMSAASamples(MSAASamples::k1X) == 1);
  CHECK(SPIRVShaderTranslator::EncodeInterlockMSAASamples(MSAASamples::k2X) == 2);
  CHECK(SPIRVShaderTranslator::EncodeInterlockMSAASamples(MSAASamples::k4X) == 3);
  CHECK_FALSE(SPIRVShaderTranslator::DecodeInterlockMSAASamples(0).has_value());
  CHECK(SPIRVShaderTranslator::DecodeInterlockMSAASamples(1) == MSAASamples::k1X);
  CHECK(SPIRVShaderTranslator::DecodeInterlockMSAASamples(2) == MSAASamples::k2X);
  CHECK(SPIRVShaderTranslator::DecodeInterlockMSAASamples(3) == MSAASamples::k4X);

  SPIRVShaderTranslator::Modification modification;
  auto msaa_bits = [&modification]() { return (modification.value >> 47) & 0b11; };
  rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
  specialization.msaa_samples = MSAASamples::k4X;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(msaa_bits() == 3);
  specialization.msaa_samples = MSAASamples::k1X;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(msaa_bits() == 1);
  specialization.msaa_samples.reset();
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(msaa_bits() == 0);
}

REX_TEST_CASE("FSI shaders with a baked sample count have no sample count switch", "[gpu]") {
  using rex::xenos::MSAASamples;
  for (bool demote : {false, true}) {
    INFO("demote to helper invocation " << demote);
    const std::vector<u32> generic = TranslateInterlockColor0(demote);
    CHECK(CountSwitchesWithCases(generic, 2) > 0);
    std::array<size_t, 3> word_counts{};
    for (MSAASamples msaa_samples : {MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k4X}) {
      INFO("MSAA " << std::to_underlying(msaa_samples));
      const std::vector<u32> baked =
          TranslateInterlockColor0(demote, BakeMSAASamples(msaa_samples));
      CHECK(CountSwitchesWithCases(baked, 2) == 0);
      CHECK(InterlockBeginDominatesEnd(baked));
      const PhiCheck phis = CheckPhis(baked);
      CHECK(phis.undominated_incoming == 0);
      CHECK(phis.unused == 0);
      word_counts[std::to_underlying(msaa_samples)] = baked.size();
    }
    CHECK(word_counts[0] < word_counts[2]);
    CHECK(word_counts[2] <= generic.size());
  }
}

REX_TEST_CASE("FSI shaders writing depth with a baked sample count keep a valid interlock",
              "[gpu]") {
  // The depth test after the shader: max oC0, r0, r0 then max oDepth.x, r0, r0 + kills_eq r0.w.
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kKillsEq);
  constexpr u32 kDepth = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSDepth);
  std::array<u32, 9> ucode{};
  ucode[0] = 1 | (2 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 15) | (0b1111 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  ucode[6] = kDepth | (1 << 15) | (0b0001 << 16) | (kKillsEq << 26);
  ucode[8] = (kMax << 24) | (u32{0b111} << 29);
  const std::optional<rex::xenos::MSAASamples> counts[] = {
      std::nullopt, rex::xenos::MSAASamples::k1X, rex::xenos::MSAASamples::k2X,
      rex::xenos::MSAASamples::k4X};
  for (bool demote : {false, true}) {
    for (const std::optional<rex::xenos::MSAASamples>& msaa_samples : counts) {
      for (u32 depth_stencil_off = 0; depth_stencil_off < 2; ++depth_stencil_off) {
        INFO("demote " << demote << ", MSAA "
                       << msaa_samples
                              .transform([](rex::xenos::MSAASamples value) {
                                return static_cast<int>(std::to_underlying(value));
                              })
                              .value_or(-1)
                       << ", depth and stencil off " << depth_stencil_off);
        rex::test::SPIRVTranslateOptions options;
        options.fsi = true;
        options.demote_to_helper_invocation = demote;
        options.edit_modification = [&](rex::gpu::SPIRVShaderTranslator::Modification& m) {
          m.pixel_interlock.msaa_samples =
              rex::gpu::SPIRVShaderTranslator::EncodeInterlockMSAASamples(msaa_samples);
          m.pixel_interlock.depth_stencil_off = depth_stencil_off;
        };
        const std::vector<u32> words = rex::test::TranslateSPIRV(ucode, options);
        // No quad check of the early path.
        CHECK(CountOpcode(words, spv::Op::OpDPdxFine) == 0);
        CHECK(InterlockBeginDominatesEnd(words));
        const PhiCheck phis = CheckPhis(words);
        CHECK(phis.undominated_incoming == 0);
        CHECK(phis.unused == 0);
      }
    }
  }
}

REX_TEST_CASE("Baked 2x MSAA emulated as 4x takes guest sample 1 from host sample 3", "[gpu]") {
  // An empty pixel shader, exec_end 1, 0.
  std::array<u32, 6> ucode{};
  ucode[0] = 1;
  ucode[1] = kExecEnd << 12;
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  options.edit_modification = BakeMSAASamples(rex::xenos::MSAASamples::k2X);
  CHECK(SampleMask2xSample1Sources(rex::test::TranslateSPIRV(ucode, options)) == std::set<u32>{3});
  options.edit_modification = BakeMSAASamples(rex::xenos::MSAASamples::k1X);
  CHECK(SampleMask2xSample1Sources(rex::test::TranslateSPIRV(ucode, options)).empty());
}

REX_TEST_CASE("The interlock encoder bakes the formats of written RT0 to RT2 only", "[gpu]") {
  using rex::gpu::SPIRVShaderTranslator;
  using rex::xenos::ColorRenderTargetFormat;
  rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
  SPIRVShaderTranslator::Modification modification;
  // rt_formats_baked and the formats, from bit 50 up.
  auto format_bits = [&modification]() { return modification.value >> 50; };
  specialization.color_formats[3] = ColorRenderTargetFormat::k_16_16_16_16;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.rt_formats_baked == 0);
  CHECK(format_bits() == 0);

  specialization.color_formats[0] = ColorRenderTargetFormat::k_16_16;
  specialization.color_formats[2] = ColorRenderTargetFormat::k_2_10_10_10_FLOAT;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.rt_formats_baked == 1);
  CHECK(modification.pixel_interlock.rt0_format ==
        std::to_underlying(ColorRenderTargetFormat::k_16_16));
  CHECK(modification.pixel_interlock.rt1_format == 0);
  CHECK(modification.pixel_interlock.rt2_format ==
        std::to_underlying(ColorRenderTargetFormat::k_2_10_10_10_FLOAT));
  CHECK(format_bits() == (1 | (rex::u64{4} << 1) | (rex::u64{3} << 9)));

  specialization.color_formats[0].reset();
  specialization.color_formats[2] = ColorRenderTargetFormat::k_32_32_FLOAT;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(format_bits() == (1 | (rex::u64{15} << 9)));
  CHECK_FALSE(modification.value >> 63);
}

namespace {

/** Reports whether the module has a 32-bit float constant with the value. */
bool HasFloatConstant(const std::vector<u32>& words, float value) {
  constexpr u32 kOpTypeFloat = 22;
  constexpr u32 kOpConstant = 43;
  std::set<u32> float_types;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    if (opcode == kOpTypeFloat && words[i + 2] == 32) {
      float_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && float_types.contains(words[i + 1]) &&
               words[i + 3] == std::bit_cast<u32>(value)) {
      return true;
    }
  }
  return false;
}

/** Returns true when a module has a 32-bit constant with the bits, of any type. */
bool HasConstantBits(const std::vector<u32>& words, u32 bits) {
  constexpr u32 kOpConstant = 43;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if ((words[i] & 0xFFFF) == kOpConstant && (words[i] >> 16) == 4 && words[i + 3] == bits) {
      return true;
    }
  }
  return false;
}

/** Counts the GLSL.std.450 instructions of a kind. */
u32 CountGLSLInstructions(const std::vector<u32>& words, GLSLstd450 instruction) {
  constexpr u32 kOpExtInstImport = 11;
  constexpr u32 kOpExtInst = 12;
  constexpr char kGLSLName[] = "GLSL.std.450";
  std::set<u32> glsl_sets;
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    if (opcode == kOpExtInstImport && (words[i] >> 16) * sizeof(u32) >= 8 + sizeof(kGLSLName) &&
        !std::memcmp(&words[i + 2], kGLSLName, sizeof(kGLSLName))) {
      glsl_sets.insert(words[i + 1]);
    } else if (opcode == kOpExtInst && glsl_sets.contains(words[i + 3]) &&
               words[i + 4] == static_cast<u32>(instruction)) {
      ++count;
    }
  }
  return count;
}

/** The pack and unpack code that a color render target format takes. */
enum class FormatCode : rex::u8 { k8888, k8888Gamma, k10, k10Float, k16, k16Float, k32Float };

FormatCode GetFormatCode(rex::xenos::ColorRenderTargetFormat format) {
  using rex::xenos::ColorRenderTargetFormat;
  switch (format) {
    case ColorRenderTargetFormat::k_8_8_8_8:
      return FormatCode::k8888;
    case ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return FormatCode::k8888Gamma;
    case ColorRenderTargetFormat::k_2_10_10_10:
    case ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return FormatCode::k10;
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return FormatCode::k10Float;
    case ColorRenderTargetFormat::k_16_16:
    case ColorRenderTargetFormat::k_16_16_16_16:
      return FormatCode::k16;
    case ColorRenderTargetFormat::k_16_16_FLOAT:
    case ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return FormatCode::k16Float;
    default:
      return FormatCode::k32Float;
  }
}

/** Translates the color 0 shader at 1x MSAA with blending and the RT0 format built in. */
std::vector<u32> TranslateInterlockColor0Format(rex::xenos::ColorRenderTargetFormat format) {
  return TranslateInterlockColor0(true, [format](rex::gpu::SPIRVShaderTranslator::Modification& m) {
    BakeMSAASamples(rex::xenos::MSAASamples::k1X)(m);
    m.pixel_interlock.rt_formats_baked = 1;
    m.pixel_interlock.rt0_format = std::to_underlying(format);
  });
}

}  // namespace

REX_TEST_CASE("A baked RT0 format packs and unpacks with the code of that format", "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  const std::vector<u32> format_32 =
      TranslateInterlockColor0Format(ColorRenderTargetFormat::k_32_FLOAT);
  const std::vector<u32> format_32_32 =
      TranslateInterlockColor0Format(ColorRenderTargetFormat::k_32_32_FLOAT);
  // The second component of a 32_32 destination.
  CHECK(CountOpcode(format_32_32, spv::Op::OpBitcast) ==
        CountOpcode(format_32, spv::Op::OpBitcast) + 1);
  // The second dword of 64bpp samples.
  CHECK(CountOpcode(format_32_32, spv::Op::OpStore) > CountOpcode(format_32, spv::Op::OpStore));
  CHECK(CountOpcode(format_32_32, spv::Op::OpLoad) > CountOpcode(format_32, spv::Op::OpLoad));
  for (ColorRenderTargetFormat format : kColorRenderTargetFormats) {
    INFO("format " << std::to_underlying(format));
    const std::vector<u32> words = TranslateInterlockColor0Format(format);
    const FormatCode code = GetFormatCode(format);
    const bool is_64bpp = rex::xenos::IsColorRenderTargetFormat64bpp(format);
    const bool is_8888 = code == FormatCode::k8888 || code == FormatCode::k8888Gamma;
    const bool is_gamma = code == FormatCode::k8888Gamma;
    const bool is_10 = code == FormatCode::k10 || code == FormatCode::k10Float;
    // Pack.
    CHECK(HasFloatConstant(words, 255.0f) == is_8888);
    CHECK(HasFloatConstant(words, 1023.0f / 8.0f) == is_gamma);
    CHECK(HasFloatConstant(words, 1023.0f) == (code == FormatCode::k10 || is_gamma));
    CHECK(HasFloatConstant(words, 3.0f) == is_10);
    CHECK(HasConstantBits(words, std::bit_cast<u32>(31.875f)) == (code == FormatCode::k10Float));
    CHECK(HasFloatConstant(words, 32767.0f / 32.0f) == (code == FormatCode::k16));
    CHECK((CountGLSLInstructions(words, GLSLstd450PackHalf2x16) != 0) ==
          (code == FormatCode::k16Float));
    // Unpack.
    CHECK(HasFloatConstant(words, 1.0f / 255.0f) == is_8888);
    CHECK(HasFloatConstant(words, 255.0f * 1024.0f) == is_gamma);
    CHECK(HasFloatConstant(words, 1.0f / 1023.0f) == (code == FormatCode::k10 || is_gamma));
    CHECK(HasFloatConstant(words, 1.0f / 3.0f) == is_10);
    CHECK((CountGLSLInstructions(words, GLSLstd450FindUMsb) >
           CountGLSLInstructions(format_32, GLSLstd450FindUMsb)) == (code == FormatCode::k10Float));
    CHECK(HasFloatConstant(words, 32.0f / 32767.0f) == (code == FormatCode::k16));
    const u32 components_16 = is_64bpp ? 4 : 2;
    CHECK(CountOpcode(words, spv::Op::OpBitFieldSExtract) -
              CountOpcode(format_32, spv::Op::OpBitFieldSExtract) ==
          (code == FormatCode::k16 ? components_16 : 0));
    CHECK(CountGLSLInstructions(words, GLSLstd450UnpackHalf2x16) ==
          (code == FormatCode::k16Float ? components_16 / 2 : 0));
    // Access to the second dword.
    const std::vector<u32>& same_size = is_64bpp ? format_32_32 : format_32;
    CHECK(CountOpcode(words, spv::Op::OpStore) == CountOpcode(same_size, spv::Op::OpStore));
    CHECK(CountOpcode(words, spv::Op::OpLoad) == CountOpcode(same_size, spv::Op::OpLoad));
  }
}

REX_TEST_CASE("A baked RT0 format leaves no format switch", "[gpu]") {
  for (rex::xenos::MSAASamples msaa_samples : kMSAASampleCounts) {
    const std::vector<u32> generic = TranslateInterlockColor0(true, BakeMSAASamples(msaa_samples));
    CHECK(CountFormatSwitches(generic) > 0);
    for (rex::xenos::ColorRenderTargetFormat format : kColorRenderTargetFormats) {
      INFO("MSAA " << std::to_underlying(msaa_samples) << ", format "
                   << std::to_underlying(format));
      const std::vector<u32> baked = TranslateInterlockColor0(
          true, [msaa_samples, format](rex::gpu::SPIRVShaderTranslator::Modification& m) {
            BakeMSAASamples(msaa_samples)(m);
            m.pixel_interlock.rt_formats_baked = 1;
            m.pixel_interlock.rt0_format = std::to_underlying(format);
          });
      CHECK(CountFormatSwitches(baked) == 0);
      CHECK(CountSwitchesWithCases(baked, 13) > 0);
      CHECK(InterlockBeginDominatesEnd(baked));
      const PhiCheck phis = CheckPhis(baked);
      CHECK(phis.undominated_incoming == 0);
      CHECK(phis.unused == 0);
      CHECK(baked.size() < generic.size());
    }
  }
}

REX_TEST_CASE("RT3 keeps the run-time format switch", "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  options.edit_modification = [](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
    modification.pixel_interlock.rt_formats_baked = 1;
  };
  const std::vector<u32> rt3 = rex::test::TranslateSPIRV(
      ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor3), options);
  CHECK(CountFormatSwitches(rt3) > 0);
  const std::vector<u32> rt0 = rex::test::TranslateSPIRV(
      ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor0), options);
  CHECK(CountFormatSwitches(rt0) == 0);
}

REX_TEST_CASE("The interlock encoder sets no blending from the draw state", "[gpu]") {
  rex::gpu::SPIRVShaderTranslator::Modification modification;
  rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
  specialization.no_blend = true;
  rex::gpu::SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.no_rt_blending == 1);
  CHECK(((modification.value >> 49) & 1) == 1);
  specialization.no_blend = false;
  rex::gpu::SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.no_rt_blending == 0);
  CHECK(((modification.value >> 49) & 1) == 0);
}

namespace {

/** Checks that an FSI shader for the draw state has a blend path only with blending. */
void CheckFSIBlendPath(bool demote, rex::xenos::MSAASamples msaa_samples,
                       std::optional<rex::xenos::ColorRenderTargetFormat> format,
                       u32 depth_stencil_off) {
  INFO("demote " << demote << ", MSAA " << std::to_underlying(msaa_samples) << ", format "
                 << format
                        .transform([](rex::xenos::ColorRenderTargetFormat value) {
                          return static_cast<int>(std::to_underlying(value));
                        })
                        .value_or(-1)
                 << ", depth and stencil off " << depth_stencil_off);
  std::array<std::vector<u32>, 2> modules;
  for (u32 no_rt_blending = 0; no_rt_blending < 2; ++no_rt_blending) {
    modules[no_rt_blending] =
        TranslateInterlockColor0(demote, [&](rex::gpu::SPIRVShaderTranslator::Modification& m) {
          BakeMSAASamples(msaa_samples)(m);
          if (format) {
            m.pixel_interlock.rt_formats_baked = 1;
            m.pixel_interlock.rt0_format = std::to_underlying(*format);
          }
          m.pixel_interlock.no_rt_blending = no_rt_blending;
          m.pixel_interlock.depth_stencil_off = depth_stencil_off;
        });
    CHECK(InterlockBeginDominatesEnd(modules[no_rt_blending]));
    const PhiCheck phis = CheckPhis(modules[no_rt_blending]);
    CHECK(phis.undominated_incoming == 0);
    CHECK(phis.unused == 0);
  }
  CHECK(CountSwitchesWithCases(modules[0], 13) > 0);
  CHECK(CountSwitchesWithCases(modules[1], 13) == 0);
  CHECK(modules[1].size() < modules[0].size());
}

}  // namespace

REX_TEST_CASE("An FSI shader with no blending has no blend path for every render target format",
              "[gpu]") {
  CheckFSIBlendPath(false, rex::xenos::MSAASamples::k4X, std::nullopt, 0);
  for (rex::xenos::ColorRenderTargetFormat format : kColorRenderTargetFormats) {
    CheckFSIBlendPath(false, rex::xenos::MSAASamples::k4X, format, 0);
  }
}

REX_TEST_CASE("An FSI shader with no blending has no blend path for every sample count", "[gpu]") {
  for (bool demote : {false, true}) {
    for (rex::xenos::MSAASamples msaa_samples : kMSAASampleCounts) {
      for (u32 depth_stencil_off = 0; depth_stencil_off < 2; ++depth_stencil_off) {
        CheckFSIBlendPath(demote, msaa_samples, std::nullopt, depth_stencil_off);
      }
    }
  }
  // A 64bpp format stores two words in each sample of the loop.
  for (rex::xenos::MSAASamples msaa_samples : kMSAASampleCounts) {
    CheckFSIBlendPath(false, msaa_samples, rex::xenos::ColorRenderTargetFormat::k_16_16_16_16, 0);
  }
}

REX_TEST_CASE("Interlock draws ask only for pixel modifications with a sample count", "[gpu]") {
  using rex::gpu::SPIRVShaderTranslator;
  // Interlock modifications in storage from before the specialization set only the common fields.
  SPIRVShaderTranslator::Modification modification;
  modification.pixel.interpolator_mask = 0x00FF;
  modification.pixel.dynamic_addressable_register_count = 7;
  CHECK_FALSE(SPIRVShaderTranslator::IsInterlockPixelModificationRequested(modification));
  rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
  for (rex::xenos::MSAASamples msaa_samples : kMSAASampleCounts) {
    for (bool depth_stencil_disabled : {false, true}) {
      for (bool no_blend : {false, true}) {
        for (rex::u32 written_mask : {0b0000u, 0b0001u, 0b1000u}) {
          INFO("MSAA " << std::to_underlying(msaa_samples) << ", depth and stencil disabled "
                       << depth_stencil_disabled << ", no blend " << no_blend << ", written "
                       << written_mask);
          specialization.msaa_samples = msaa_samples;
          specialization.depth_stencil_disabled = depth_stencil_disabled;
          specialization.no_blend = no_blend;
          for (rex::u32 rt = 0; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
            specialization.color_formats[rt].reset();
            if ((written_mask >> rt) & 1) {
              specialization.color_formats[rt] = rex::xenos::ColorRenderTargetFormat::k_8_8_8_8;
            }
          }
          SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
          CHECK(SPIRVShaderTranslator::IsInterlockPixelModificationRequested(modification));
        }
      }
    }
  }
  specialization.msaa_samples.reset();
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK_FALSE(SPIRVShaderTranslator::IsInterlockPixelModificationRequested(modification));
}

REX_TEST_CASE("A SPIR-V translation is published only when the backend marks it translated",
              "[gpu]") {
  // An empty pixel shader, exec_end 1, 0.
  std::array<u32, 6> ucode{};
  ucode[0] = 1;
  ucode[1] = kExecEnd << 12;
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  rex::gpu::SPIRVShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                               std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  CHECK(translation->IsValid());
  CHECK_FALSE(translation->GetTranslatedBinary().empty());
  CHECK_FALSE(translation->IsTranslated());
  translation->MarkTranslated();
  CHECK(translation->IsTranslated());
}

REX_TEST_CASE("A failed translation is not published by the translator", "[gpu]") {
  // exec_end of one fetch at address 1 with the undefined fetch opcode 2.
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12) | (0b01 << 16);
  ucode[1] = kExecEnd << 12;
  ucode[3] = 2;
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  rex::gpu::SPIRVShader shader(rex::xenos::ShaderType::kPixel, 2, ucode.data(), ucode.size(),
                               std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(2)));
  CHECK_FALSE(translator.TranslateAnalyzedShader(*translation));
  CHECK_FALSE(translation->IsValid());
  CHECK_FALSE(translation->IsTranslated());
}

REX_TEST_CASE("The SPIR-V memexport checks all 12 bits of the Z marker of eA", "[gpu]") {
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpTypeVector = 23;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpConstantComposite = 44;

  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::vector<u32> words = rex::test::TranslateSPIRV(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant), options);

  std::set<u32> uint_types;
  std::set<u32> uint4_types;
  std::unordered_map<u32, u32> uint_constants;
  std::set<std::array<u32, 4>> uint4_constants;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpTypeInt && words[i + 2] == 32 && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (opcode == kOpTypeVector && uint_types.contains(words[i + 2]) && words[i + 3] == 4) {
      uint4_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && uint_types.contains(words[i + 1])) {
      uint_constants[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpConstantComposite && count == 7 && uint4_types.contains(words[i + 1])) {
      std::array<u32, 4> values{};
      bool all_known = true;
      for (u32 c = 0; c < 4; ++c) {
        const auto constant = uint_constants.find(words[i + 3 + c]);
        all_known = all_known && constant != uint_constants.end();
        if (constant != uint_constants.end()) {
          values[c] = constant->second;
        }
      }
      if (all_known) {
        uint4_constants.insert(values);
      }
    }
    i += count;
  }
  CHECK(uint4_constants.contains(std::to_array(rex::xenos::kMemExportAddressCheckShifts)));
  CHECK(uint4_constants.contains(std::to_array(rex::xenos::kMemExportAddressCheckValues)));
  CHECK(uint4_constants.contains({30, 23, 20, 23}));
  CHECK(uint4_constants.contains({0x1, 0x96, 0x4B0, 0x96}));
  // The exponent only check of Z.
  CHECK_FALSE(uint4_constants.contains({30, 23, 23, 23}));
  CHECK_FALSE(uint4_constants.contains({0x1, 0x96, 0x96, 0x96}));
}

namespace {

/** The uint constants that are an operand of an OpBitwiseAnd in the module. */
std::set<u32> SPIRVAndMasks(const std::vector<u32>& words) {
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpBitwiseAnd = 199;
  std::set<u32> uint_types;
  std::unordered_map<u32, u32> uint_constants;
  std::set<u32> masks;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpTypeInt && words[i + 2] == 32 && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && uint_types.contains(words[i + 1])) {
      uint_constants[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpBitwiseAnd && count == 5) {
      for (u32 operand = 3; operand < 5; ++operand) {
        const auto constant = uint_constants.find(words[i + operand]);
        if (constant != uint_constants.end()) {
          masks.insert(constant->second);
        }
      }
    }
    i += count;
  }
  return masks;
}

}  // namespace

REX_TEST_CASE("The SPIR-V vertex fetch masks the buffer base to physical memory", "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::set<u32> masks =
      SPIRVAndMasks(rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(1, 0), options));
  CHECK(masks.contains(0x1FFFFFFFu >> 2));
}

REX_TEST_CASE("The SPIR-V memexport masks the stream base to physical memory", "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::set<u32> masks = SPIRVAndMasks(rex::test::TranslateSPIRV(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant), options));
  CHECK(masks.contains(0x1FFFFFFFu));
}

REX_TEST_CASE("The SPIR-V memexport saturates integer channels to their range", "[gpu]") {
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpTypeFloat = 22;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kGLSLstd450FClamp = 43;
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::vector<u32> words = rex::test::TranslateSPIRV(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant), options);
  std::set<u32> float_types;
  std::unordered_map<u32, float> float_constants;
  std::set<std::pair<float, float>> scalar_clamps;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpTypeFloat && words[i + 2] == 32) {
      float_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && float_types.contains(words[i + 1])) {
      float_constants[words[i + 2]] = std::bit_cast<float>(words[i + 3]);
    } else if (opcode == kOpExtInst && count == 8 && words[i + 4] == kGLSLstd450FClamp) {
      const auto min = float_constants.find(words[i + 6]);
      const auto max = float_constants.find(words[i + 7]);
      if (min != float_constants.end() && max != float_constants.end()) {
        scalar_clamps.emplace(min->second, max->second);
      }
    }
    i += count;
  }
  // k_8 and k_16, signed and unsigned.
  CHECK(scalar_clamps.contains({-128.0f, 127.0f}));
  CHECK(scalar_clamps.contains({0.0f, 255.0f}));
  CHECK(scalar_clamps.contains({-32768.0f, 32767.0f}));
  CHECK(scalar_clamps.contains({0.0f, 65535.0f}));
}

REX_TEST_CASE("The SPIR-V memexport keeps the components of a written element that no mask has",
              "[gpu]") {
  namespace corpus = rex::test::ucode_corpus_detail;
  using Vector = rex::xenos::ucode::ALUVectorOpcode;
  constexpr u32 kAddress = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportAddress);
  constexpr u32 kData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);
  constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);
  const auto count_selects = [&](u32 second_mask) {
    const auto export_data = [&](u32 mask) {
      return corpus::ALU(Vector::kMax, kData0, true, mask, {1, true}, {1, true}, {0, true});
    };
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kVertex;
    const std::vector<u32> words = rex::test::TranslateSPIRV(
        corpus::AssembleExecs(
            {corpus::ALU(Vector::kMad, kAddress, true, 0b1111, {0, true}, {0, false}, {5, false}),
             export_data(0b0001), export_data(second_mask), corpus::Export(kPosition, 0)}),
        options);
    CHECK(CheckPhis(words).undominated_incoming == 0);
    u32 selects = 0;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      selects += static_cast<u32>(static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpSelect);
    }
    return selects;
  };
  CHECK(count_selects(0b0110) == count_selects(0b1111) + 1);
}

REX_TEST_CASE("The SPIR-V memexport of two elements places the phis first in their blocks",
              "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const PhiCheck phis = CheckPhis(
      rex::test::TranslateSPIRV(rex::test::BuildMemExportTwoElementVertexUcode(), options));
  CHECK(phis.misplaced == 0);
  CHECK(phis.undominated_incoming == 0);
}

namespace {

/**
 * Reports whether the last store to the FragDepth built-in selects between a depth and that depth
 * times 0.5.
 */
bool FragDepthSelectsHalf(const std::vector<u32>& words) {
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpDecorate = 71;
  constexpr u32 kOpStore = 62;
  constexpr u32 kOpFMul = 133;
  constexpr u32 kOpSelect = 169;
  constexpr u32 kDecorationBuiltIn = 11;
  constexpr u32 kBuiltInFragDepth = 22;

  std::set<u32> frag_depth;
  std::unordered_map<u32, u32> constant_bits;
  std::unordered_map<u32, std::array<u32, 2>> fmuls;
  std::unordered_map<u32, std::array<u32, 3>> selects;
  u32 stored = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (opcode == kOpDecorate && count == 4 && words[i + 2] == kDecorationBuiltIn &&
        words[i + 3] == kBuiltInFragDepth) {
      frag_depth.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpFMul) {
      fmuls[words[i + 2]] = {words[i + 3], words[i + 4]};
    } else if (opcode == kOpSelect) {
      selects[words[i + 2]] = {words[i + 3], words[i + 4], words[i + 5]};
    } else if (opcode == kOpStore && frag_depth.contains(words[i + 1])) {
      stored = words[i + 2];
    }
  }
  const auto select = selects.find(stored);
  if (select == selects.end()) {
    return false;
  }
  const auto fmul = fmuls.find(select->second[1]);
  if (fmul == fmuls.end() || fmul->second[0] != select->second[2]) {
    return false;
  }
  const auto half = constant_bits.find(fmul->second[1]);
  return half != constant_bits.end() && half->second == std::bit_cast<u32>(0.5f);
}

}  // namespace

REX_TEST_CASE("Host render targets convert an exported float24 depth", "[gpu]") {
  // max oDepth.x, r0, r0.
  constexpr u32 kDepth = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSDepth);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = kDepth | (1 << 15) | (0b0001 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  CHECK(FragDepthSelectsHalf(Translate(ucode)));

  // Rounding to the nearest value, ties up, adds half a step before the cut.
  using Modification = rex::gpu::SPIRVShaderTranslator::Modification;
  const auto translate = [&ucode](Modification::DepthStencilMode mode) {
    rex::test::SPIRVTranslateOptions options;
    options.edit_modification = [mode](Modification& modification) {
      modification.pixel.depth_stencil_mode = mode;
    };
    return rex::test::TranslateSPIRV(ucode, options);
  };
  const std::vector<u32> rounding = translate(Modification::DepthStencilMode::kFloat24Rounding);
  const std::vector<u32> cutting = translate(Modification::DepthStencilMode::kFloat24Truncating);
  CHECK(CountOpcode(rounding, spv::Op::OpIAdd) == CountOpcode(cutting, spv::Op::OpIAdd) + 1);
  CHECK(CountOpcode(rounding, spv::Op::OpBitFieldUExtract) ==
        CountOpcode(cutting, spv::Op::OpBitFieldUExtract));
}

namespace {

/** The case literals of every OpSwitch. */
std::set<u32> SwitchCaseLiterals(const std::vector<u32>& words) {
  constexpr u32 kOpSwitch = 251;
  std::set<u32> literals;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if ((words[i] & 0xFFFF) == kOpSwitch) {
      const u32 count = words[i] >> 16;
      // Selector and default, then literal and label pairs.
      for (u32 j = 3; j + 1 < count; j += 2) {
        literals.insert(words[i + j]);
      }
    }
  }
  return literals;
}

/**
 * The constant pairs of the OpSelect instructions that an OpPhi takes, as (value if true, value if
 * false), with -1 for an operand that is not a constant.
 */
std::set<std::pair<int, int>> PhiSelectConstants(const std::vector<u32>& words) {
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpSelect = 169;
  constexpr u32 kOpPhi = 245;
  std::unordered_map<u32, u32> constant_bits;
  std::unordered_map<u32, std::pair<u32, u32>> selects;
  std::set<u32> phi_values;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (opcode == kOpConstant && count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpSelect) {
      selects[words[i + 2]] = {words[i + 4], words[i + 5]};
    } else if (opcode == kOpPhi) {
      for (u32 j = 3; j < count; j += 2) {
        phi_values.insert(words[i + j]);
      }
    }
  }
  auto constant = [&](u32 id) {
    const auto it = constant_bits.find(id);
    return it != constant_bits.end() ? static_cast<int>(it->second) : -1;
  };
  std::set<std::pair<int, int>> pairs;
  for (u32 value : phi_values) {
    const auto select = selects.find(value);
    if (select != selects.end()) {
      pairs.insert({constant(select->second.first), constant(select->second.second)});
    }
  }
  return pairs;
}

}  // namespace

REX_TEST_CASE("A call enters the main loop at its target and returns after itself", "[gpu]") {
  const std::vector<u32> words = rex::test::TranslateSPIRV(rex::test::BuildCallPixelUcode());
  const std::set<u32> literals = SwitchCaseLiterals(words);
  CHECK(literals.contains(2));
  CHECK(literals.contains(3));
  const std::set<std::pair<int, int>> selects = PhiSelectConstants(words);
  // The call goes to 3, or to 2 after itself when the stack is full.
  CHECK(selects.contains({3, 2}));
  // The return goes to the stacked address, or to 5 after itself outside a call.
  CHECK(selects.contains({-1, 5}));
}

namespace {

/** The bit offsets of the OpBitFieldUExtract instructions with a constant offset and count of 4. */
std::multiset<u32> UnsignedFourBitFieldOffsets(const std::vector<u32>& words) {
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpBitFieldUExtract = 203;
  std::unordered_map<u32, u32> constant_bits;
  std::multiset<u32> offsets;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (opcode == kOpConstant && count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpBitFieldUExtract && count == 6) {
      const auto offset = constant_bits.find(words[i + 4]);
      const auto bits = constant_bits.find(words[i + 5]);
      if (offset != constant_bits.end() && bits != constant_bits.end() && bits->second == 4) {
        offsets.insert(offset->second);
      }
    }
  }
  return offsets;
}

}  // namespace

REX_TEST_CASE("An unnormalized 2D fetch reads the mip levels its fetch constant locks", "[gpu]") {
  std::vector<u32> ucode = rex::test::BuildPixelUcode(1, 1);
  const std::multiset<u32> normalized =
      UnsignedFourBitFieldOffsets(rex::test::TranslateSPIRV(ucode));
  CHECK(!normalized.contains(2));
  // The tfetch is the first instruction, after one control flow pair. Bit 25 is
  // UnnormalizedTextureCoords.
  ucode[3] |= u32{1} << 25;
  const std::multiset<u32> unnormalized =
      UnsignedFourBitFieldOffsets(rex::test::TranslateSPIRV(ucode));
  // One read selects the locked level and one the level of a base map.
  CHECK(unnormalized.count(2) == 2);
  // The unsigned-biased bit count of component 1 is a 4 bit field at 6 in both.
  CHECK(unnormalized.count(6) == normalized.count(6) + 1);
}

namespace {

/**
 * Translates a pixel shader at 2x resolution scale with PsParamGen in r1 and counts the Floor
 * instructions taking a position already divided by 2.
 */
u32 CountParamGenPositionsDividedBy2(std::span<const u32> ucode) {
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpFDiv = 136;
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false, 2, 2);
  rex::gpu::SPIRVShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                               std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::SPIRVShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(4)));
  modification.pixel.interpolator_mask = 0b11;
  modification.pixel.param_gen_enable = 1;
  modification.pixel.param_gen_interpolator = 1;
  rex::gpu::Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
  REQUIRE(translator.TranslateAnalyzedShader(*translation));
  const std::vector<rex::u8>& binary = translation->GetTranslatedBinary();
  std::vector<u32> words(binary.size() / sizeof(u32));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(u32));

  std::unordered_map<u32, u32> constant_bits;
  std::set<u32> divided_by_2;
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 word_count = words[i] >> 16;
    if (opcode == kOpConstant && word_count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpFDiv) {
      const auto divisor = constant_bits.find(words[i + 4]);
      if (divisor != constant_bits.end() && divisor->second == std::bit_cast<u32>(2.0f)) {
        divided_by_2.insert(words[i + 2]);
      }
    } else if (opcode == kOpExtInst && word_count == 6 && words[i + 4] == GLSLstd450Floor &&
               divided_by_2.contains(words[i + 5])) {
      ++count;
    }
  }
  return count;
}

}  // namespace

REX_TEST_CASE("A memory exporting pixel shader gets the guest pixel position at scale", "[gpu]") {
  CHECK(CountParamGenPositionsDividedBy2(rex::test::BuildMemExportVertexUcode(
            rex::test::SecondMemExportStream::kConstant, true)) == 2);
  CHECK(CountParamGenPositionsDividedBy2(rex::test::BuildPixelUcode(1, 1)) == 0);
}

namespace {

/** The value instructions of a SPIR-V module by result ID, to follow their operands. */
class SPIRVValueGraph {
 public:
  explicit SPIRVValueGraph(const std::vector<u32>& words) : words_(words) {
    constexpr u32 kOpName = 5;
    constexpr u32 kOpConstant = 43;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
      const u32 count = words[i] >> 16;
      if (static_cast<u32>(op) == kOpName) {
        names_[NameString(words, i + 2, i + count)] = words[i + 1];
      } else if (static_cast<u32>(op) == kOpConstant && count == 4) {
        constant_bits_[words[i + 2]] = words[i + 3];
      }
      if (FirstOperand(op) && count >= 3) {
        definitions_.emplace(words[i + 2], i);
      }
    }
  }

  u32 Named(const std::string& name) const {
    const auto it = names_.find(name);
    return it != names_.end() ? it->second : 0;
  }

  std::optional<u32> ConstantBits(u32 id) const {
    const auto it = constant_bits_.find(id);
    return it != constant_bits_.end() ? std::optional<u32>(it->second) : std::nullopt;
  }

  /** The results of the instructions of an opcode whose operand words pass the filter. */
  std::set<u32> Results(spv::Op op, const std::function<bool(const u32* words)>& filter) const {
    std::set<u32> results;
    for (const auto& [id, index] : definitions_) {
      if (static_cast<spv::Op>(words_[index] & 0xFFFF) == op && filter(&words_[index])) {
        results.insert(id);
      }
    }
    return results;
  }

  /** The OpBitFieldSExtract or OpBitFieldUExtract results with a constant offset and count. */
  std::set<u32> BitFieldExtracts(spv::Op op, u32 offset, u32 count) const {
    return Results(op, [&](const u32* words) {
      return ConstantBits(words[4]) == offset && ConstantBits(words[5]) == count;
    });
  }

  /** Whether the value is one of the targets or computed from one. */
  bool DependsOn(u32 id, const std::set<u32>& targets) const {
    std::set<u32> visited;
    std::vector<u32> pending = {id};
    while (!pending.empty()) {
      const u32 current = pending.back();
      pending.pop_back();
      if (targets.contains(current)) {
        return true;
      }
      if (!visited.insert(current).second) {
        continue;
      }
      const auto it = definitions_.find(current);
      if (it == definitions_.end()) {
        continue;
      }
      const size_t index = it->second;
      const auto op = static_cast<spv::Op>(words_[index] & 0xFFFF);
      const size_t end = index + (words_[index] >> 16);
      const size_t first = index + FirstOperand(op);
      // Literals follow the IDs of these.
      size_t last = end;
      if (op == spv::Op::OpLoad || op == spv::Op::OpCompositeExtract) {
        last = first + 1;
      } else if (op == spv::Op::OpVectorShuffle) {
        last = first + 2;
      }
      for (size_t i = first; i < last; ++i) {
        pending.push_back(words_[i]);
      }
    }
    return false;
  }

 private:
  /** The word of the first ID operand of a value instruction, 0 for an unfollowed opcode. */
  static u32 FirstOperand(spv::Op op) {
    switch (op) {
      case spv::Op::OpExtInst:
        return 5;
      case spv::Op::OpLoad:
      case spv::Op::OpAccessChain:
      case spv::Op::OpCompositeConstruct:
      case spv::Op::OpCompositeExtract:
      case spv::Op::OpVectorShuffle:
      case spv::Op::OpConvertUToF:
      case spv::Op::OpConvertSToF:
      case spv::Op::OpBitcast:
      case spv::Op::OpFNegate:
      case spv::Op::OpIAdd:
      case spv::Op::OpISub:
      case spv::Op::OpFAdd:
      case spv::Op::OpFSub:
      case spv::Op::OpFMul:
      case spv::Op::OpFDiv:
      case spv::Op::OpIMul:
      case spv::Op::OpUMulExtended:
      case spv::Op::OpBitwiseOr:
      case spv::Op::OpVectorTimesScalar:
      case spv::Op::OpSelect:
      case spv::Op::OpShiftLeftLogical:
      case spv::Op::OpShiftRightLogical:
      case spv::Op::OpBitwiseAnd:
      case spv::Op::OpBitFieldSExtract:
      case spv::Op::OpBitFieldUExtract:
      case spv::Op::OpPhi:
        return 3;
      default:
        return 0;
    }
  }

  const std::vector<u32>& words_;
  std::unordered_map<u32, size_t> definitions_;
  std::unordered_map<std::string, u32> names_;
  std::unordered_map<u32, u32> constant_bits_;
};

/** The gradient operands of every OpImageSampleExplicitLod with only the Grad operands. */
std::vector<std::pair<u32, u32>> SampleGradients(const std::vector<u32>& words) {
  std::vector<std::pair<u32, u32>> gradients;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpImageSampleExplicitLod &&
        (words[i] >> 16) == 8 && words[i + 5] == static_cast<u32>(spv::ImageOperandsMask::Grad)) {
      gradients.emplace_back(words[i + 6], words[i + 7]);
    }
  }
  return gradients;
}

}  // namespace

REX_TEST_CASE("A 2D fetch ignores the gradient exponent biases of the fetch constant", "[gpu]") {
  std::vector<u32> ucode = rex::test::BuildPixelUcode(1, 1);
  // The tfetch is the first instruction, after one control flow pair. Bit 0 of its third word is
  // UseRegisterGradients.
  ucode[5] |= 1;
  const std::vector<u32> words = rex::test::TranslateSPIRV(ucode);
  const SPIRVValueGraph graph(words);
  const std::set<u32> gradient_h = {graph.Named("xe_var_tfetch_gradients_h")};
  const std::set<u32> gradient_v = {graph.Named("xe_var_tfetch_gradients_v")};
  CHECK(graph.BitFieldExtracts(spv::Op::OpBitFieldSExtract, 22, 5).empty());
  CHECK(graph.BitFieldExtracts(spv::Op::OpBitFieldSExtract, 27, 5).empty());
  const std::vector<std::pair<u32, u32>> gradients = SampleGradients(words);
  REQUIRE(!gradients.empty());
  for (const auto& [x, y] : gradients) {
    CHECK(graph.DependsOn(x, gradient_h));
    CHECK_FALSE(graph.DependsOn(x, gradient_v));
    CHECK(graph.DependsOn(y, gradient_v));
    CHECK_FALSE(graph.DependsOn(y, gradient_h));
  }
}

namespace {

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** Index of the named member of the system constants block, UINT32_MAX if absent. */
u32 SystemConstantMember(const std::vector<u32>& words, const std::string& name) {
  constexpr u32 kOpMemberName = 6;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 count = words[i] >> 16;
    if ((words[i] & 0xFFFF) == kOpMemberName && NameString(words, i + 3, i + count) == name) {
      return words[i + 2];
    }
  }
  return UINT32_MAX;
}

/** The OpAccessChain results into the system constants at the member. */
std::set<u32> SystemConstantAccesses(const std::vector<u32>& words, const std::string& name) {
  const SPIRVValueGraph graph(words);
  const u32 block = graph.Named("xe_uniform_system_constants");
  const u32 member = SystemConstantMember(words, name);
  return graph.Results(spv::Op::OpAccessChain, [&](const u32* instruction) {
    return (instruction[0] >> 16) == 5 && instruction[3] == block &&
           graph.ConstantBits(instruction[4]) == member;
  });
}

/** The OpAccessChain results into the system constants at the member, with any element indices. */
std::set<u32> SystemConstantElementAccesses(const std::vector<u32>& words,
                                            const std::string& name) {
  const SPIRVValueGraph graph(words);
  const u32 block = graph.Named("xe_uniform_system_constants");
  const u32 member = SystemConstantMember(words, name);
  return graph.Results(spv::Op::OpAccessChain, [&](const u32* access) {
    return access[3] == block && graph.ConstantBits(access[4]) == member;
  });
}

/** The OpBitwiseAnd results with a constant operand of the bits. */
std::set<u32> AndsWith(const SPIRVValueGraph& graph, u32 bits) {
  return graph.Results(spv::Op::OpBitwiseAnd, [&](const u32* op) {
    return graph.ConstantBits(op[3]) == bits || graph.ConstantBits(op[4]) == bits;
  });
}

/** The first operand of each OpBitwiseAnd with a constant second operand of the bits. */
std::multiset<u32> ValuesAndedWith(const SPIRVValueGraph& graph, u32 bits) {
  std::multiset<u32> values;
  graph.Results(spv::Op::OpBitwiseAnd, [&](const u32* op) {
    if (graph.ConstantBits(op[4]) == bits) {
      values.insert(op[3]);
    }
    return false;
  });
  return values;
}

/** The count of instructions of the opcode. */
u32 CountOps(const std::vector<u32>& words, spv::Op op) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<spv::Op>(words[i] & 0xFFFF) == op;
  }
  return count;
}

/** The count of GLSL.std.450 instructions of the opcode. */
u32 CountGLSL(const std::vector<u32>& words, u32 glsl_opcode) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<spv::Op>(words[i] & 0xFFFF) == spv::Op::OpExtInst &&
             words[i + 4] == glsl_opcode;
  }
  return count;
}

/** tfetch2D r1, r0, tf0 exported to oC0, with the instruction's mag filter. */
std::vector<u32> BuildFixedConversionUcode(
    rex::xenos::TextureFilter mag_filter = rex::xenos::TextureFilter::kUseFetchConst,
    rex::xenos::TextureFilter min_filter = rex::xenos::TextureFilter::kUseFetchConst) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[1] = (fetch.words[1] & ~(u32{0b1111} << 12)) |
                   (std::to_underlying(mag_filter) << 12) | (std::to_underlying(min_filter) << 14);
  return detail::AssembleExecs(
      {fetch, detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
}

std::vector<u32> TranslateFixedConversion(
    rex::xenos::TextureFilter mag_filter = rex::xenos::TextureFilter::kUseFetchConst,
    rex::xenos::TextureFilter min_filter = rex::xenos::TextureFilter::kUseFetchConst) {
  return rex::test::TranslateSPIRV(BuildFixedConversionUcode(mag_filter, min_filter));
}

}  // namespace

REX_TEST_CASE("Fetches convert fixed-point textures with the bits of the fetch constant", "[gpu]") {
  const std::vector<u32> words = TranslateFixedConversion();
  const SPIRVValueGraph graph(words);
  CHECK(SystemConstantElementAccesses(words, "texture_conversion_bits").size() == 1);
  for (u32 i = 0; i < 4; ++i) {
    CAPTURE(i);
    // The width of an unsigned-biased component.
    CHECK(graph.BitFieldExtracts(spv::Op::OpBitFieldUExtract, 6 * i, 6).size() == 1);
  }
  // Point sampled, fixed-point formats, fractions (for the conversion and for each of the four
  // unsigned-biased components), snapped fractions, and snapped fractions with a least field of up
  // to 7.
  CHECK(AndsWith(graph, u32{1} << 26).size() == 1);
  CHECK(AndsWith(graph, (u32{1} << 26) - 1).size() == 1);
  CHECK(AndsWith(graph, u32{1} << 24).size() == 1 + 4);
  // The snapped fractions and the loaded gamma components of integers.
  CHECK(AndsWith(graph, u32{1} << 25).size() == 1 + 1);
  CHECK(AndsWith(graph, (u32{1} << 25) | (u32{0b11} << 30)).size() == 1);
  // Flags of the components that the cache read as unsigned in integers.
  CHECK(AndsWith(graph, u32{0xF} << 28).size() == 1);
  // Two's complement components are negative when they are flagged and the stored code is at least
  // half of the range.
  // The step adds one to the three of the rest of the fetch.
  CHECK(CountOps(words, spv::Op::OpLogicalAnd) == 3 + 1);
}

REX_TEST_CASE("Only fetches that may point sample snap narrow components and round integers",
              "[gpu]") {
  // The texel of a snapped component with a least field of up to 7 and of one with a higher least
  // field, the fraction and the integer.
  CHECK(CountGLSL(TranslateFixedConversion(), GLSLstd450RoundEven) == 4);
  const std::vector<u32> linear = TranslateFixedConversion(rex::xenos::TextureFilter::kLinear);
  CHECK(CountGLSL(linear, GLSLstd450RoundEven) == 1);
  CHECK(AndsWith(SPIRVValueGraph(linear), u32{1} << 26).empty());
  CHECK(AndsWith(SPIRVValueGraph(linear), (u32{1} << 25) | (u32{0b11} << 30)).empty());
  // Point mag and min filters in the instruction also round the stored value of each of the four
  // unsigned-biased components.
  CHECK(CountGLSL(TranslateFixedConversion(rex::xenos::TextureFilter::kPoint,
                                           rex::xenos::TextureFilter::kPoint),
                  GLSLstd450RoundEven) ==
        CountGLSL(TranslateFixedConversion(), GLSLstd450RoundEven) + 4);
}

REX_TEST_CASE("Fast fetches test for a fraction before the other fixed-point conversions",
              "[gpu]") {
  // The positions of the last test of the fraction bit, which the conversion makes, and of the
  // test of any fixed-point field.
  const auto tests = [](const std::vector<u32>& words) {
    const SPIRVValueGraph graph(words);
    const std::set<u32> fraction = AndsWith(graph, u32{1} << 24);
    const std::set<u32> fixed = AndsWith(graph, (u32{1} << 26) - 1);
    REQUIRE(fixed.size() == 1);
    std::pair<size_t, size_t> positions = {};
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      if (static_cast<spv::Op>(words[i] & 0xFFFF) != spv::Op::OpBitwiseAnd) {
        continue;
      }
      if (fraction.contains(words[i + 2])) {
        positions.first = i;
      } else if (fixed.contains(words[i + 2])) {
        positions.second = i;
      }
    }
    return positions;
  };
  rex::test::SPIRVTranslateOptions options;
  options.texture_fetch = rex::gpu::MathAccuracy::kFast;
  const auto fast = tests(rex::test::TranslateSPIRV(
      BuildFixedConversionUcode(rex::xenos::TextureFilter::kUseFetchConst,
                                rex::xenos::TextureFilter::kUseFetchConst),
      options));
  CHECK(fast.first < fast.second);
  const auto exact = tests(TranslateFixedConversion());
  CHECK(exact.first > exact.second);
}

REX_TEST_CASE("Unsigned-biased fetches round 8 bit components to multiples of 2^-14", "[gpu]") {
  const std::vector<u32> words = TranslateFixedConversion();
  const SPIRVValueGraph graph(words);
  const auto multiplies_by = [&](f32 factor) {
    return graph.Results(spv::Op::OpFMul, [&](const u32* op) {
      return graph.ConstantBits(op[4]) == std::bit_cast<u32>(factor);
    });
  };
  const std::set<u32> grid = multiplies_by(16384.0f);
  const std::set<u32> grid_back = multiplies_by(1.0f / 16384.0f);
  // One for each of the four unsigned-biased components.
  REQUIRE(grid.size() == 4);
  REQUIRE(grid_back.size() == 4);
  for (const u32 back : grid_back) {
    CHECK(graph.DependsOn(back, grid));
  }
}

REX_TEST_CASE("Half float vertex fetches convert the bits with integer operations", "[gpu]") {
  using rex::xenos::VertexFormat;
  constexpr auto kZeroClamp = rex::xenos::SignedRepeatingFractionMode::kZeroClampMinusOne;
  for (const auto& [format, word_count] :
       {std::pair{VertexFormat::k_16_16_FLOAT, size_t{1}},
        std::pair{VertexFormat::k_16_16_16_16_FLOAT, size_t{2}}}) {
    CAPTURE(std::to_underlying(format));
    const std::vector<u32> words =
        TranslateVertexFetch(format, 0b011'010'001'000, false, false, kZeroClamp, 0);
    const SPIRVValueGraph graph(words);
    // The host's conversion may flush half denormals.
    CHECK(CountGLSL(words, GLSLstd450UnpackHalf2x16) == 0);
    // Vector constants with equal components, the first operand of each OpBitwiseOr and the second
    // of each OpULessThan.
    std::map<u32, u32> vector_bits;
    std::map<u32, u32> or_first_operands;
    std::map<u32, u32> less_than_bounds;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      const u32 count = words[i] >> 16;
      const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
      if (op == spv::Op::OpBitwiseOr && count == 5) {
        or_first_operands[words[i + 2]] = words[i + 3];
        continue;
      }
      if (op == spv::Op::OpULessThan && count == 5) {
        less_than_bounds[words[i + 2]] = words[i + 4];
        continue;
      }
      if (op != spv::Op::OpConstantComposite || count < 4) {
        continue;
      }
      const std::optional<u32> first = graph.ConstantBits(words[i + 3]);
      if (!first) {
        continue;
      }
      bool same = true;
      for (u32 j = 4; same && j < count; ++j) {
        same = graph.ConstantBits(words[i + j]) == first;
      }
      if (same) {
        vector_bits[words[i + 2]] = *first;
      }
    }
    const auto is_vector_of = [&](u32 id, u32 bits) {
      const auto it = vector_bits.find(id);
      return it != vector_bits.end() && it->second == bits;
    };
    const std::set<u32> shifted = graph.Results(
        spv::Op::OpShiftLeftLogical, [&](const u32* op) { return is_vector_of(op[4], 13); });
    const std::set<u32> normal = graph.Results(spv::Op::OpIAdd, [&](const u32* op) {
      return shifted.contains(op[3]) && is_vector_of(op[4], 0x38000000);
    });
    // Exponent 0 moves the highest set bit of the mantissa, with no float operation.
    const std::set<u32> denormal = graph.Results(
        spv::Op::OpExtInst, [&](const u32* op) { return op[4] == GLSLstd450FindUMsb; });
    // Magnitudes below 0x400 have exponent 0.
    const std::set<u32> selected = graph.Results(spv::Op::OpSelect, [&](const u32* op) {
      const auto bound = less_than_bounds.find(op[3]);
      return bound != less_than_bounds.end() && is_vector_of(bound->second, 0x400) &&
             graph.DependsOn(op[4], denormal) && normal.contains(op[5]);
    });
    CHECK(selected.size() == word_count);
    // The sign is set on the bits and the result is their bitcast.
    std::set<u32> with_sign;
    for (const auto& [result, first_operand] : or_first_operands) {
      if (selected.contains(first_operand)) {
        with_sign.insert(result);
      }
    }
    CHECK(with_sign.size() == word_count);
    CHECK(
        graph.Results(spv::Op::OpBitcast, [&](const u32* op) { return with_sign.contains(op[3]); })
            .size() == word_count);
  }
}

namespace {

/** tfetch r1, r0, tf0 exported to oC0, with the instruction's mag filter, dimension and
 * coordinates. */
std::vector<u32> BuildDimensionUcode(rex::xenos::TextureFilter mag_filter,
                                     rex::xenos::FetchOpDimension dimension, bool unnormalized) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] |= u32{unnormalized} << 25;
  fetch.words[1] = (fetch.words[1] & ~(u32{0b11} << 12)) | (std::to_underlying(mag_filter) << 12);
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) | (std::to_underlying(dimension) << 14);
  return detail::AssembleExecs(
      {fetch, detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
}

std::vector<u32> TranslateDimensionFetch(
    rex::xenos::FetchOpDimension dimension = rex::xenos::FetchOpDimension::k2D, u32 scale = 1) {
  rex::test::SPIRVTranslateOptions options;
  options.draw_resolution_scale = scale;
  return rex::test::TranslateSPIRV(
      BuildDimensionUcode(rex::xenos::TextureFilter::kUseFetchConst, dimension, false), options);
}

/** The OpFMul results with a constant second operand. */
std::set<u32> ConstantMultiples(const SPIRVValueGraph& graph, f32 constant) {
  return graph.Results(spv::Op::OpFMul, [&](const u32* op) {
    return graph.ConstantBits(op[4]) == std::bit_cast<u32>(constant);
  });
}

}  // namespace

namespace {

/** tfetchCube r1, r0, tf0 exported to oC0, with bits added to words 2 and 0 of the instruction. */
std::vector<u32> TranslateCubeFetch(u32 word_2 = 0, u32 word_0 = 0) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] |= word_0;
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) |
                   (std::to_underlying(rex::xenos::FetchOpDimension::kCube) << 14) | word_2;
  return rex::test::TranslateSPIRV(detail::AssembleExecs(
      {fetch,
       detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)}));
}

/** The z offset of word 2 of a texture fetch, in halves of a texel. */
constexpr u32 OffsetZ(u32 halves) {
  return halves << 26;
}

/** The count of the sums with a value limited to 0 to 1. */
size_t CountSumsOfLimited(const std::vector<u32>& words) {
  const SPIRVValueGraph graph(words);
  const std::set<u32> limited = graph.Results(spv::Op::OpExtInst, [&](const u32* op) {
    return op[4] == GLSLstd450NClamp && graph.ConstantBits(op[6]) == std::bit_cast<u32>(0.0f) &&
           graph.ConstantBits(op[7]) == std::bit_cast<u32>(1.0f);
  });
  return graph
      .Results(spv::Op::OpFAdd,
               [&](const u32* op) { return limited.contains(op[3]) || limited.contains(op[4]); })
      .size();
}

}  // namespace

REX_TEST_CASE("Cube fetches add a texel offset to the coordinate limited to the face", "[gpu]") {
  constexpr u32 kOffsetX = u32{4} << 16;
  constexpr u32 kUnnormalized = u32{1} << 25;
  for (const u32 word_0 : {u32{0}, kUnnormalized}) {
    CAPTURE(word_0);
    CHECK(CountSumsOfLimited(TranslateCubeFetch(kOffsetX, word_0)) ==
          CountSumsOfLimited(TranslateCubeFetch(0, word_0)) + 2);
  }
}

REX_TEST_CASE("Cube fetches ignore the z offset", "[gpu]") {
  CHECK(TranslateCubeFetch(OffsetZ(3)) == TranslateCubeFetch());
}

REX_TEST_CASE("Cube fetches take register gradients in face units", "[gpu]") {
  constexpr u32 kRegisterGradients = 1;
  constexpr u32 kUnnormalized = u32{1} << 25;
  // The projection of a direction onto a face takes dot products.
  CHECK(CountOpcode(TranslateCubeFetch(), spv::Op::OpDot) != 0);
  CHECK(CountOpcode(TranslateCubeFetch(kRegisterGradients), spv::Op::OpDot) == 0);
  // Unnormalized register gradients are divided by the size of the face.
  CHECK(CountOpcode(TranslateCubeFetch(kRegisterGradients, kUnnormalized), spv::Op::OpFDiv) ==
        CountOpcode(TranslateCubeFetch(0, kUnnormalized), spv::Op::OpFDiv) + 4);
}

REX_TEST_CASE("Texture fetches truncate the coordinates to 1/64 of a texel", "[gpu]") {
  using rex::xenos::FetchOpDimension;
  // The third coordinate of a cube map is the face.
  for (const auto& [dimension, axis_count] :
       {std::pair(FetchOpDimension::k1D, 1u), std::pair(FetchOpDimension::k2D, 2u),
        std::pair(FetchOpDimension::k3DOrStacked, 3u), std::pair(FetchOpDimension::kCube, 2u)}) {
    CAPTURE(static_cast<int>(dimension));
    const std::vector<u32> words = TranslateDimensionFetch(dimension);
    CHECK(CountGLSL(words, GLSLstd450Trunc) >= axis_count);
    CHECK(ConstantMultiples(SPIRVValueGraph(words), 64.0f).size() == axis_count);
  }
}

REX_TEST_CASE("Fast texture fetches leave the coordinates and fractions to the host sampler",
              "[gpu]") {
  using rex::xenos::TextureFilter;
  // A bilinear 2D fetch.
  const std::vector<u32> ucode =
      BuildFixedConversionUcode(TextureFilter::kLinear, TextureFilter::kLinear);
  rex::test::SPIRVTranslateOptions options;
  options.texture_fetch = rex::gpu::MathAccuracy::kFast;
  const std::vector<u32> fast = rex::test::TranslateSPIRV(ucode, options);
  const std::vector<u32> exact = rex::test::TranslateSPIRV(ucode);
  CHECK(ConstantMultiples(SPIRVValueGraph(fast), 64.0f).empty());
  CHECK(ConstantMultiples(SPIRVValueGraph(exact), 64.0f).size() == 2);
  CHECK(CountGLSL(fast, GLSLstd450RoundEven) == 0);
  CHECK(CountGLSL(exact, GLSLstd450RoundEven) == 1);
  // Without an offset, a fast fetch divides only the margin of the halfway border by the size.
  const auto offset_divisions = [](const std::vector<u32>& words) {
    const SPIRVValueGraph graph(words);
    return graph
        .Results(spv::Op::OpFDiv,
                 [&](const u32* op) {
                   return graph.ConstantBits(op[3]) ==
                          std::bit_cast<u32>(rex::gpu::kTextureCoordinateRoundingOffset);
                 })
        .size();
  };
  CHECK(offset_divisions(fast) == offset_divisions(exact));
  CHECK(CheckPhis(fast).undominated_incoming == 0);
}

REX_TEST_CASE("Fast texture fetches keep the cut on constants that getWeights reads", "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  // getWeights of the constant, then tfetch2D of tf0 and of tf1.
  const auto translate = [](u32 weights_constant, rex::gpu::MathAccuracy texture_fetch) {
    detail::Instruction weights = detail::TextureFetch2D(3, 0, weights_constant);
    weights.words[0] = (weights.words[0] & ~u32{0b11111}) |
                       std::to_underlying(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
    rex::test::SPIRVTranslateOptions options;
    options.texture_fetch = texture_fetch;
    return rex::test::TranslateSPIRV(
        detail::AssembleExecs(
            {weights, detail::TextureFetch2D(1, 0, 0), detail::TextureFetch2D(2, 0, 1),
             detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)}),
        options);
  };
  const auto cut_axes = [&](u32 weights_constant, rex::gpu::MathAccuracy texture_fetch) {
    return ConstantMultiples(SPIRVValueGraph(translate(weights_constant, texture_fetch)), 64.0f)
        .size();
  };
  CHECK(cut_axes(0, rex::gpu::MathAccuracy::kFast) == 2);
  CHECK(cut_axes(1, rex::gpu::MathAccuracy::kFast) == 2);
  CHECK(cut_axes(2, rex::gpu::MathAccuracy::kFast) == 0);
  CHECK(cut_axes(0, rex::gpu::MathAccuracy::kExact) == 4);
}

namespace {

/** tfetch3D r1, r0, tf0 exported to oC0, with the instruction's volume mag and min filters. */
std::vector<u32> TranslateVolumeFetch(rex::xenos::TextureFilter vol_filter) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[1] = (fetch.words[1] & ~(u32{0b1111} << 24)) |
                   (std::to_underlying(vol_filter) << 24) | (std::to_underlying(vol_filter) << 26);
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) |
                   (std::to_underlying(rex::xenos::FetchOpDimension::k3DOrStacked) << 14);
  return rex::test::TranslateSPIRV(detail::AssembleExecs(
      {fetch,
       detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)}));
}

/** The count of instructions of the opcode with a constant of the bits as the second operand. */
u32 CountWithConstantOperand(const std::vector<u32>& words, spv::Op op, u32 bits) {
  const SPIRVValueGraph graph(words);
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<spv::Op>(words[i] & 0xFFFF) == op && (words[i] >> 16) >= 5 &&
             graph.ConstantBits(words[i + 4]) == bits;
  }
  return count;
}

/** The OpSelect results between two constants. */
std::set<u32> ConstantSelections(const SPIRVValueGraph& graph, u32 true_bits, u32 false_bits) {
  return graph.Results(spv::Op::OpSelect, [&](const u32* op) {
    return graph.ConstantBits(op[4]) == true_bits && graph.ConstantBits(op[5]) == false_bits;
  });
}

}  // namespace

REX_TEST_CASE("Stacked texture layers take linear weights in 1/32, the halfway border and NaN as 0",
              "[gpu]") {
  using rex::xenos::TextureFilter;
  const std::vector<u32> point = TranslateVolumeFetch(TextureFilter::kPoint);
  const std::vector<u32> linear = TranslateVolumeFetch(TextureFilter::kLinear);
  const std::vector<u32> from_fetch_constant = TranslateVolumeFetch(TextureFilter::kUseFetchConst);
  // The weight of the second layer cut to 1/32, only with a linear filter.
  const size_t point_cuts = ConstantMultiples(SPIRVValueGraph(point), 32.0f).size();
  CHECK(ConstantMultiples(SPIRVValueGraph(linear), 32.0f).size() == point_cuts + 1);
  CHECK(ConstantMultiples(SPIRVValueGraph(from_fetch_constant), 32.0f).size() == point_cuts + 1);
  // A linear filter takes the border from kClampToHalfway, a point filter from kClampToBorder.
  constexpr u32 kHalfway = std::to_underlying(rex::xenos::ClampMode::kClampToHalfway);
  constexpr u32 kBorder = std::to_underlying(rex::xenos::ClampMode::kClampToBorder);
  CHECK(CountWithConstantOperand(linear, spv::Op::OpUGreaterThanEqual, kHalfway) ==
        CountWithConstantOperand(point, spv::Op::OpUGreaterThanEqual, kHalfway) + 1);
  CHECK(ConstantSelections(SPIRVValueGraph(from_fetch_constant), kHalfway, kBorder).size() ==
        ConstantSelections(SPIRVValueGraph(point), kHalfway, kBorder).size() + 1);
  // Repeat and mirrored repeat take a coordinate at the limit, NaN and infinities, as 0.
  constexpr u32 kLimit = std::bit_cast<u32>(static_cast<f32>(1 << 24));
  const u32 limit_tests =
      CountWithConstantOperand(TranslateDimensionFetch(), spv::Op::OpFOrdLessThan, kLimit);
  for (const std::vector<u32>* words : {&point, &linear, &from_fetch_constant}) {
    CHECK(CountWithConstantOperand(*words, spv::Op::OpFOrdLessThan, kLimit) == limit_tests + 1);
  }
}

REX_TEST_CASE("Only stacked fetches read the layer border colors", "[gpu]") {
  const std::vector<u32> stacked =
      TranslateDimensionFetch(rex::xenos::FetchOpDimension::k3DOrStacked);
  // One for each of the two layers of the linear filter.
  CHECK(SystemConstantElementAccesses(stacked, "texture_layer_border_colors").size() == 2);
  for (const auto dimension : {rex::xenos::FetchOpDimension::k1D, rex::xenos::FetchOpDimension::k2D,
                               rex::xenos::FetchOpDimension::kCube}) {
    CAPTURE(static_cast<int>(dimension));
    CHECK(SystemConstantElementAccesses(TranslateDimensionFetch(dimension),
                                        "texture_layer_border_colors")
              .empty());
  }
}

REX_TEST_CASE("The coordinate truncation takes the texels of resolution scaled textures", "[gpu]") {
  const std::vector<u32> words = TranslateDimensionFetch(rex::xenos::FetchOpDimension::k2D, 3);
  const SPIRVValueGraph graph(words);
  // The size of each axis by the scale for a resolution scaled texture.
  const std::set<u32> size_host = ConstantMultiples(graph, 3.0f);
  CHECK(size_host.size() == 2);
  const std::set<u32> fractions = ConstantMultiples(graph, 64.0f);
  REQUIRE(fractions.size() == 2);
  for (const u32 fraction : fractions) {
    CHECK(graph.DependsOn(fraction, size_host));
  }
}

REX_TEST_CASE("Fetches clamp coordinates to the border only for the clamp modes that need it",
              "[gpu]") {
  using rex::xenos::FetchOpDimension;
  for (const auto& [dimension, axis_count] :
       {std::pair(FetchOpDimension::k1D, 1u), std::pair(FetchOpDimension::k2D, 2u),
        std::pair(FetchOpDimension::k3DOrStacked, 3u), std::pair(FetchOpDimension::kCube, 2u)}) {
    CAPTURE(static_cast<int>(dimension));
    const std::vector<u32> words = TranslateDimensionFetch(dimension);
    const SPIRVValueGraph graph(words);
    // Bit 2 of the clamp mode of each axis, which every mode with a coordinate clamp has.
    constexpr u32 kModeBits[] = {UINT32_C(1) << 12, UINT32_C(1) << 15, UINT32_C(1) << 18};
    u32 bits = 0;
    for (u32 i = 0; i < axis_count; ++i) {
      bits |= kModeBits[i];
    }
    // Fetch constant word 0, as the mode tests of the first axis read it. The swizzle tests of
    // word 3 share the value of bit 12.
    const std::multiset<u32> mode_words = ValuesAndedWith(graph, UINT32_C(0b101) << 10);
    REQUIRE(mode_words.size() == 1);
    CHECK(ValuesAndedWith(graph, bits).count(*mode_words.begin()) == 1);
    for (u32 i = 0; i < 3; ++i) {
      CAPTURE(i);
      // kMirrorClampToHalfway and kMirrorClampToBorder.
      CHECK(AndsWith(graph, UINT32_C(0b101) << (10 + 3 * i)).size() == (i < axis_count));
    }
  }
}

REX_TEST_CASE("Cube maps are fetched from 2D arrays of their faces", "[gpu]") {
  const std::vector<u32> words = TranslateDimensionFetch(rex::xenos::FetchOpDimension::kCube);
  const SPIRVValueGraph graph(words);
  // No image has the cube dimension.
  CHECK(graph
            .Results(spv::Op::OpTypeImage,
                     [](const u32* op) { return op[3] == static_cast<u32>(spv::Dim::Cube); })
            .empty());
}

namespace {

/** A fetch of the opcode into r1 from r0.xy and tf0 with OffsetX 0.5, exported to oC0. */
std::vector<u32> BuildOffsetUcode(rex::xenos::ucode::FetchOpcode opcode) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) | std::to_underlying(opcode);
  fetch.words[2] |= u32{1} << 16;
  return detail::AssembleExecs(
      {fetch, detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
}

std::vector<u32> TranslateResolutionScaled(rex::xenos::ucode::FetchOpcode opcode, u32 scale,
                                           bool scaled_texture_offsets) {
  rex::test::SPIRVTranslateOptions options;
  options.draw_resolution_scale = scale;
  options.scaled_texture_offsets = scaled_texture_offsets;
  return rex::test::TranslateSPIRV(BuildOffsetUcode(opcode), options);
}

/** The OpFMul results of two constants. */
std::set<u32> ConstantProducts(const SPIRVValueGraph& graph, f32 a, f32 b) {
  return graph.Results(spv::Op::OpFMul, [&](const u32* op) {
    return graph.ConstantBits(op[3]) == std::bit_cast<u32>(a) &&
           graph.ConstantBits(op[4]) == std::bit_cast<u32>(b);
  });
}

}  // namespace

REX_TEST_CASE("draw_resolution_scaled_texture_offsets is on by default", "[gpu]") {
  XenosOwner settings;
  CHECK(settings.draw_resolution_scaled_texture_offsets.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false, 2, 2);
  CHECK(translator.IsScaledTextureOffsets());
}

REX_TEST_CASE("Fetch offsets of resolution scaled textures step host texels with the setting",
              "[gpu]") {
  using rex::xenos::ucode::FetchOpcode;
  // The coordinate snap adds no rounding offset, and reads textures_resolution_scaled for the
  // snap size with either setting.
  constexpr f32 kOffset = 0.5f;
  const std::vector<u32> scaled = TranslateResolutionScaled(FetchOpcode::kTextureFetch, 2, true);
  const std::vector<u32> unscaled = TranslateResolutionScaled(FetchOpcode::kTextureFetch, 2, false);
  CHECK(SystemConstantAccesses(scaled, "textures_resolution_scaled").size() == 1);
  CHECK(ConstantProducts(SPIRVValueGraph(scaled), kOffset, 0.5f).size() == 1);
  CHECK(ConstantProducts(SPIRVValueGraph(unscaled), kOffset, 0.5f).empty());
}

REX_TEST_CASE("getWeights of resolution scaled textures is between host texels with the setting",
              "[gpu]") {
  using rex::xenos::ucode::FetchOpcode;
  const std::vector<u32> scaled =
      TranslateResolutionScaled(FetchOpcode::kGetTextureWeights, 2, true);
  const std::vector<u32> unscaled =
      TranslateResolutionScaled(FetchOpcode::kGetTextureWeights, 2, false);
  CHECK(SystemConstantAccesses(scaled, "textures_resolution_scaled").size() == 1);
  // The scale of the size of each axis.
  CHECK(ConstantSelections(SPIRVValueGraph(scaled), 2, 1).size() == 2);
  CHECK(SystemConstantAccesses(unscaled, "textures_resolution_scaled").empty());
  CHECK(ConstantSelections(SPIRVValueGraph(unscaled), 2, 1).empty());
}

namespace {

/** The instruction fields of a getWeights r1, r0, tf0 exported to oC0. */
struct WeightsFetch {
  rex::xenos::FetchOpDimension dimension = rex::xenos::FetchOpDimension::k2D;
  rex::xenos::TextureFilter filter = rex::xenos::TextureFilter::kUseFetchConst;
  bool unnormalized = false;
  /** OffsetY in 1/2 texels, 0 to 15. */
  u32 offset_y = 0;
  u32 scale = 1;
  bool scaled_texture_offsets = true;
};

std::vector<u32> TranslateWeights(const WeightsFetch& weights) {
  namespace detail = rex::test::ucode_corpus_detail;
  const u32 filter = std::to_underlying(weights.filter);
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) |
                   std::to_underlying(rex::xenos::ucode::FetchOpcode::kGetTextureWeights) |
                   (u32{weights.unnormalized} << 25);
  fetch.words[1] = (fetch.words[1] & ~((u32{0b1111} << 12) | (u32{0b1111} << 24))) |
                   (filter << 12) | (filter << 14) | (filter << 24) | (filter << 26);
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) |
                   (std::to_underlying(weights.dimension) << 14) | (weights.offset_y << 21);
  rex::test::SPIRVTranslateOptions options;
  options.draw_resolution_scale = weights.scale;
  options.scaled_texture_offsets = weights.scaled_texture_offsets;
  return rex::test::TranslateSPIRV(
      detail::AssembleExecs(
          {fetch,
           detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)}),
      options);
}

}  // namespace

REX_TEST_CASE("SPIR-V getWeights computes the weights in integers", "[gpu]") {
  using rex::xenos::FetchOpDimension;
  using rex::xenos::TextureFilter;
  for (const auto& [dimension, axis_count] :
       {std::pair(FetchOpDimension::k1D, 1u), std::pair(FetchOpDimension::k2D, 2u),
        std::pair(FetchOpDimension::k3DOrStacked, 3u)}) {
    CAPTURE(static_cast<int>(dimension));
    const std::vector<u32> words = TranslateWeights({.dimension = dimension});
    const SPIRVValueGraph graph(words);
    CHECK(CountOps(words, spv::Op::OpUMulExtended) == 1);
    CHECK(CountGLSL(words, GLSLstd450Fract) == 0);
    // The weight of each axis in 64ths, or 0 with a point filter in the fetch constant.
    const std::set<u32> weights = ConstantMultiples(graph, 1.0f / 64.0f);
    CHECK(weights.size() == axis_count);
    const std::set<u32> filters = dimension == FetchOpDimension::k3DOrStacked
                                      ? graph.BitFieldExtracts(spv::Op::OpBitFieldUExtract, 0, 1)
                                      : graph.BitFieldExtracts(spv::Op::OpBitFieldUExtract, 19, 2);
    CHECK(filters.size() == 1);
    const std::set<u32> selected = graph.Results(spv::Op::OpSelect, [&](const u32* op) {
      return weights.contains(op[4]) && graph.ConstantBits(op[5]) == 0u;
    });
    CHECK(selected.size() == axis_count);
    const std::set<u32> products =
        graph.Results(spv::Op::OpUMulExtended, [](const u32*) { return true; });
    for (const u32 weight : weights) {
      CHECK(graph.DependsOn(weight, products));
    }
    // The filter of the instruction replaces the one of the fetch constant.
    const std::vector<u32> linear =
        TranslateWeights({.dimension = dimension, .filter = TextureFilter::kLinear});
    CHECK(CountOps(linear, spv::Op::OpUMulExtended) == 1);
    CHECK(SPIRVValueGraph(linear).BitFieldExtracts(spv::Op::OpBitFieldUExtract, 19, 2).empty());
    const std::vector<u32> point =
        TranslateWeights({.dimension = dimension, .filter = TextureFilter::kPoint});
    CHECK(CountOps(point, spv::Op::OpUMulExtended) == 0);
    CHECK(CountGLSL(point, GLSLstd450Fract) == 0);
  }
}

REX_TEST_CASE("SPIR-V getWeights of cube maps and with offsets computes the weights in integers",
              "[gpu]") {
  using rex::xenos::FetchOpDimension;
  const auto count_sign_changes = [](const WeightsFetch& weights) {
    const std::vector<u32> words = TranslateWeights(weights);
    CHECK(CountOps(words, spv::Op::OpUMulExtended) == 1);
    CHECK(CountGLSL(words, GLSLstd450Fract) == 0);
    CHECK(ConstantMultiples(SPIRVValueGraph(words), 1.0f / 64.0f).size() ==
          (weights.dimension == FetchOpDimension::k1D ? 1u : 2u));
    return CountOps(words, spv::Op::OpBitwiseXor);
  };
  // Each offset changes the sign of the coordinate once. The start of a cube map face is one.
  const auto plain = count_sign_changes({});
  CHECK(count_sign_changes({.offset_y = 1}) == plain + 1);
  CHECK(count_sign_changes({.dimension = FetchOpDimension::kCube}) == plain + 1);
  CHECK(count_sign_changes({.dimension = FetchOpDimension::kCube, .offset_y = 1}) == plain + 2);
  // A 1D texture has no Y axis.
  CHECK(count_sign_changes({.dimension = FetchOpDimension::k1D, .offset_y = 1}) ==
        count_sign_changes({.dimension = FetchOpDimension::k1D}));
}

REX_TEST_CASE("SPIR-V getWeights multiplies the integer sizes by the resolution scale", "[gpu]") {
  for (const bool unnormalized : {false, true}) {
    CAPTURE(unnormalized);
    const std::vector<u32> scaled = TranslateWeights({.unnormalized = unnormalized, .scale = 3});
    const SPIRVValueGraph graph(scaled);
    CHECK(SystemConstantAccesses(scaled, "textures_resolution_scaled").size() == 1);
    const std::set<u32> scales = ConstantSelections(graph, 3, 1);
    CHECK(scales.size() == 2);
    const std::set<u32> sizes = graph.Results(
        spv::Op::OpIMul, [&](const u32* op) { return graph.DependsOn(op[4], scales); });
    CHECK(!sizes.empty());
    const std::set<u32> products =
        graph.Results(spv::Op::OpUMulExtended, [](const u32*) { return true; });
    REQUIRE(products.size() == 1);
    CHECK(graph.DependsOn(*products.begin(), sizes));
    // Coordinates in texels are multiplied by the scale.
    const std::set<u32> coordinates = graph.Results(
        spv::Op::OpFMul, [&](const u32* op) { return graph.DependsOn(op[4], scales); });
    CHECK(coordinates.size() == (unnormalized ? 1u : 0u));

    const std::vector<u32> unscaled = TranslateWeights(
        {.unnormalized = unnormalized, .scale = 3, .scaled_texture_offsets = false});
    CHECK(SystemConstantAccesses(unscaled, "textures_resolution_scaled").empty());
    CHECK(ConstantSelections(SPIRVValueGraph(unscaled), 3, 1).empty());
  }
}

namespace {

/** Counts the module's member decorations of the given kind. */
u32 CountMemberDecorations(const std::vector<u32>& words, spv::Decoration decoration) {
  u32 count = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    count += static_cast<spv::Op>(words[i] & 0xFFFFu) == spv::Op::OpMemberDecorate &&
             words[i + 3] == static_cast<u32>(decoration);
    i += word_count;
  }
  return count;
}

}  // namespace

REX_TEST_CASE("A SPIR-V memexport shader translates without store support", "[gpu]") {
  for (bool pixel : {false, true}) {
    for (bool all_other_features : {false, true}) {
      CAPTURE(pixel, all_other_features);
      rex::gpu::SPIRVShaderTranslator::Features features(all_other_features);
      features.vertex_pipeline_stores_and_atomics = false;
      features.fragment_stores_and_atomics = false;
      rex::test::SPIRVTranslateOptions options;
      options.type = pixel ? rex::xenos::ShaderType::kPixel : rex::xenos::ShaderType::kVertex;
      options.features = features;
      const std::vector<u32> words = rex::test::TranslateSPIRV(
          rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant, pixel),
          options);
      // The shared memory stays read only.
      CHECK(CountMemberDecorations(words, spv::Decoration::NonWritable) == 1);
      CHECK(CheckPhis(words).undominated_incoming == 0);
    }
  }
}

REX_TEST_CASE("A SPIR-V memexport vertex shader as compute skips its position export", "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
    modification.vertex.host_vertex_shader_type =
        rex::gpu::Shader::HostVertexShaderType::kMemExportCompute;
  };
  const std::vector<u32> words = rex::test::TranslateSPIRV(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant), options);
  u32 execution_model = UINT32_MAX;
  u32 output_variables = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const auto opcode = static_cast<spv::Op>(words[i] & 0xFFFFu);
    if (opcode == spv::Op::OpEntryPoint) {
      execution_model = words[i + 1];
    } else if (opcode == spv::Op::OpVariable &&
               words[i + 3] == static_cast<u32>(spv::StorageClass::Output)) {
      ++output_variables;
    }
    i += word_count;
  }
  CHECK(execution_model == static_cast<u32>(spv::ExecutionModel::GLCompute));
  CHECK(output_variables == 0);
  CHECK(CheckPhis(words).undominated_incoming == 0);
}

namespace {

/** sge r2, r0, r1, then max r3, r0, r1 with setp_eq of r0, written to the position or the color. */
std::vector<u32> BuildCompareUcode(rex::xenos::ShaderType type) {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::xenos::ucode::ALUScalarOpcode;
  using rex::xenos::ucode::ALUVectorOpcode;
  using rex::xenos::ucode::ExportRegister;
  return detail::AssembleExecs({
      detail::ALU(ALUVectorOpcode::kSge, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      detail::ALU(ALUVectorOpcode::kMax, 3, false, 0b1111, {0, true}, {1, true}, {0, true},
                  ALUScalarOpcode::kSetpEq, 4, 0b0001),
      detail::Export(
          std::to_underlying(type == rex::xenos::ShaderType::kPixel ? ExportRegister::kPSColor0
                                                                    : ExportRegister::kVSPosition),
          3),
  });
}

/**
 * Counts the flushes of compare operands. A flush is an OpSelect on the OpIEqual of the value's AND
 * with the exponent mask, between the value's AND with the sign bit and the value.
 */
u32 CountCompareFlushes(rex::xenos::ShaderType type, rex::gpu::MathAccuracy vertex_math,
                        rex::gpu::MathAccuracy pixel_math) {
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  options.vertex_math = vertex_math;
  options.pixel_math = pixel_math;
  const std::vector<u32> words = rex::test::TranslateSPIRV(BuildCompareUcode(type), options);
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpConstantComposite = 44;
  // Scalars, and vectors with equal components.
  std::map<u32, u32> constant_bits;
  // The value of each AND with the exponent mask and with the sign bit, by result.
  std::map<u32, u32> exponent_ands;
  std::map<u32, u32> sign_ands;
  // The value of each exponent field compared with another value, by result.
  std::map<u32, u32> exponent_compares;
  u32 flushes = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 count = words[i] >> 16;
    const u32 op = words[i] & 0xFFFF;
    if (op == kOpConstant && count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (op == kOpConstantComposite && count >= 4) {
      const auto first = constant_bits.find(words[i + 3]);
      bool equal = first != constant_bits.end();
      for (u32 j = 4; equal && j < count; ++j) {
        const auto component = constant_bits.find(words[i + j]);
        equal = component != constant_bits.end() && component->second == first->second;
      }
      if (equal) {
        constant_bits[words[i + 2]] = first->second;
      }
    } else if (static_cast<spv::Op>(op) == spv::Op::OpBitwiseAnd && count == 5) {
      const auto mask = constant_bits.find(words[i + 4]);
      if (mask != constant_bits.end() && mask->second == 0x7F800000) {
        exponent_ands[words[i + 2]] = words[i + 3];
      } else if (mask != constant_bits.end() && mask->second == 0x80000000) {
        sign_ands[words[i + 2]] = words[i + 3];
      }
    } else if (static_cast<spv::Op>(op) == spv::Op::OpIEqual && count == 5) {
      const auto exponent = exponent_ands.find(words[i + 3]);
      if (exponent != exponent_ands.end()) {
        exponent_compares[words[i + 2]] = exponent->second;
      }
    } else if (static_cast<spv::Op>(op) == spv::Op::OpSelect && count == 6) {
      const auto condition = exponent_compares.find(words[i + 3]);
      const auto sign = sign_ands.find(words[i + 4]);
      flushes += condition != exponent_compares.end() && sign != sign_ands.end() &&
                 condition->second == words[i + 5] && sign->second == words[i + 5];
    }
  }
  return flushes;
}

}  // namespace

REX_TEST_CASE("SPIR-V compares read flushed operands only in a stage with exact math", "[gpu]") {
  constexpr rex::gpu::MathAccuracy kFast = rex::gpu::MathAccuracy::kFast;
  constexpr rex::gpu::MathAccuracy kExact = rex::gpu::MathAccuracy::kExact;
  // Both operands of sge and of max, and the operand of setp_eq.
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kVertex, kExact, kFast) == 5);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kPixel, kExact, kFast) == 0);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kPixel, kFast, kExact) == 5);
  CHECK(CountCompareFlushes(rex::xenos::ShaderType::kVertex, kFast, kExact) == 0);
}

REX_TEST_CASE("The SPIR-V translator reports the fetch constants that a fetch filters", "[gpu]") {
  const std::vector<u32> ucode = rex::test::BuildForcedFilteringPixelUcode();
  rex::test::PreparedSPIRV prepared(ucode);
  REQUIRE(prepared.Translate());
  CHECK(prepared.GetShader().GetUsedTextureMaskAfterTranslation() == 0xFF);
  CHECK(prepared.GetShader().GetForcedFilteringTextureMaskAfterTranslation() ==
        rex::test::kForcedFilteringFetchMask);
}

REX_TEST_CASE("The interlock path keeps a 16_16 destination below -1", "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  for (ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_16_16, ColorRenderTargetFormat::k_16_16_16_16}) {
    INFO("format " << std::to_underlying(format));
    const std::vector<u32> words = TranslateInterlockColor0Format(format);
    const SPIRVValueGraph graph(words);
    std::set<u32> extracts = graph.BitFieldExtracts(spv::Op::OpBitFieldSExtract, 0, 16);
    extracts.merge(graph.BitFieldExtracts(spv::Op::OpBitFieldSExtract, 16, 16));
    const std::set<u32> conversions = graph.Results(
        spv::Op::OpConvertSToF, [&](const u32* op) { return extracts.contains(op[3]); });
    const std::set<u32> scaled =
        graph.Results(spv::Op::OpFMul, [&](const u32* op) { return conversions.contains(op[3]); });
    std::vector<u32> limits;
    graph.Results(spv::Op::OpExtInst, [&](const u32* op) {
      if (op[4] == static_cast<u32>(GLSLstd450FMax) && scaled.contains(op[6])) {
        limits.push_back(op[5]);
      }
      return false;
    });
    CHECK(limits.size() == (format == ColorRenderTargetFormat::k_16_16 ? 2u : 4u));
    for (u32 limit : limits) {
      CHECK(graph.ConstantBits(limit) == std::bit_cast<u32>(-32.0f));
    }
  }
}
