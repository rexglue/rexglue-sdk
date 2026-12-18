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

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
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
#include "gpu/xenos/interlock_fixed_blend.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/texture_tri_clamp.h"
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
std::vector<u32> TranslatePixelAlu(const std::array<u32, 3>& alu) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  std::copy(alu.begin(), alu.end(), ucode.begin() + 3);
  return Translate(ucode);
}

constexpr u32 kLoopStart = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopStart);
constexpr u32 kLoopEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopEnd);
constexpr u32 kExec = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExec);
constexpr u32 kMax = std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kMax);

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
      case spv::OpImageSampleImplicitLod:
      case spv::OpImageSampleExplicitLod:
      case spv::OpImageSampleDrefImplicitLod:
      case spv::OpImageSampleDrefExplicitLod:
      case spv::OpImageSampleProjImplicitLod:
      case spv::OpImageSampleProjExplicitLod:
      case spv::OpImageSampleProjDrefImplicitLod:
      case spv::OpImageSampleProjDrefExplicitLod:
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
      } else if (opcode >= spv::OpDPdx && opcode <= spv::OpFwidthCoarse) {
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
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpSwitch &&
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
    if (static_cast<spv::Op>(words[i] & 0xFFFF) != spv::OpSwitch) {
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
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kKillsEq);
  CHECK(SelectsKillCondition(
      TranslatePixelAlu({(1 << 8) | (0b0001 << 20) | (kKillsEq << 26), 0, u32{1} << 29})));
}

REX_TEST_CASE("A vector kill writes 1 when it kills and 0 when it doesn't", "[gpu]") {
  // kill_eq r1.x, r0, r1
  constexpr u32 kKillEq = std::to_underlying(rex::xenos::ucode::AluVectorOpcode::kKillEq);
  CHECK(SelectsKillCondition(TranslatePixelAlu(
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
    CHECK(CountOpcode(words, spv::OpAny) == CountOpcode(none, spv::OpAny) + is_vector);
    // The other two are for the byte order.
    CHECK(CountOpcode(words, spv::OpSelectionMerge) ==
          CountOpcode(none, spv::OpSelectionMerge) + 3);
  }
}

REX_TEST_CASE("Normalized vertex fetches multiply once more if 24 bits are not whole repeats",
              "[gpu][shader]") {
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
    CHECK(CountOpcode(normalized, spv::OpFMul) ==
          CountOpcode(integer, spv::OpFMul) + multiplications);
    // The console ignores the mode of signed values.
    CHECK(TranslateVertexFetch(format, kSwizzleXYZW, is_signed, false,
                               rex::xenos::SignedRepeatingFractionMode::kNoZero, 0) == normalized);
  }
}

REX_TEST_CASE("The exponent bias of a vertex fetch multiplies only values that stay in range",
              "[gpu][shader]") {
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
      CHECK(CountOpcode(adjusted, spv::OpFMul) ==
            CountOpcode(plain, spv::OpFMul) + is_multiplication);
      CHECK((CountOpcode(adjusted, spv::OpSelect) > CountOpcode(plain, spv::OpSelect)) !=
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
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kKillsEq);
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
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kKillsEq);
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
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpCapability &&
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
    if (op == spv::OpConstant) {
      constants[words[i + 2]] = words[i + 3];
    } else if (op == spv::OpGroupNonUniformQuadSwap) {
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
  CHECK(CountOpcode(derivatives, spv::OpDPdxFine) == 1);
  CHECK(QuadSwapScopesAndDirections(derivatives).empty());
  CHECK_FALSE(HasCapability(derivatives, spv::CapabilityGroupNonUniformQuad));

  features.interlock_quad_swaps = true;
  const std::vector<u32> quad_swaps =
      Translate(features, ucode, rex::xenos::ShaderType::kPixel, true);
  CHECK(CountOpcode(quad_swaps, spv::OpDPdxFine) == 0);
  const std::vector<std::pair<u32, u32>> expected = {{spv::ScopeSubgroup, 0},
                                                     {spv::ScopeSubgroup, 1}};
  CHECK(QuadSwapScopesAndDirections(quad_swaps) == expected);
  CHECK(HasCapability(quad_swaps, spv::CapabilityGroupNonUniformQuad));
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
  const u32 plain = CountOpcode(TranslateColorPremultiplied(0, 0, 0), spv::OpFMul);
  CHECK(CountOpcode(TranslateColorPremultiplied(0, 0b0001, 0), spv::OpFMul) == plain + 3);
  CHECK(CountOpcode(TranslateColorPremultiplied(0, 0, 0b0001), spv::OpFMul) == plain + 1);
  CHECK(CountOpcode(TranslateColorPremultiplied(0, 0b0001, 0b0001), spv::OpFMul) == plain + 4);
}

REX_TEST_CASE("RT1 to RT3 output is multiplied by the source alpha by its own mask bit", "[gpu]") {
  for (u32 rt = 1; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
    CAPTURE(rt);
    const u32 bit = u32{1} << rt;
    const u32 plain = CountOpcode(TranslateColorPremultiplied(rt, 0, 0), spv::OpFMul);
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, bit, 0), spv::OpFMul) == plain + 3);
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, 0, bit), spv::OpFMul) == plain + 1);
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, bit, bit), spv::OpFMul) == plain + 4);
    // Bits of other render targets leave this one alone.
    CHECK(CountOpcode(TranslateColorPremultiplied(rt, 0b1111 & ~bit, 0b1111 & ~bit), spv::OpFMul) ==
          plain);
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
  modification.pixel.interpolators_centroid = 0x8020;
  modification.pixel.dynamic_addressable_register_count = 0xA5;
  modification.SetParamGenInterpolator(8);
  modification.pixel.param_gen_point = 1;
  CHECK(modification.pixel_interlock.interpolator_mask == 0x8421);
  CHECK(modification.pixel_interlock.interpolators_centroid == 0x8120);
  CHECK(modification.GetParamGenInterpolator() == 8);
  CHECK(modification.pixel_interlock.dynamic_addressable_register_count == 0xA5);
  CHECK(modification.pixel_interlock.rt3_format == 0);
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
  CHECK(CountOpcode(generic, spv::OpDPdxFine) == 1);
  CHECK(CountOpcode(off, spv::OpDPdxFine) == 0);
  CHECK(CountOpcode(generic, spv::OpDPdxCoarse) - CountOpcode(off, spv::OpDPdxCoarse) == 1);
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
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kKillsEq);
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
        CHECK(CountOpcode(words, spv::OpDPdxFine) == 0);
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

REX_TEST_CASE("The PsParamGen register takes the centroid bit of an interpolator that is not read",
              "[gpu][shader]") {
  rex::gpu::SPIRVShaderTranslator::Modification modification;
  modification.pixel.interpolator_mask = 0xFFFF;
  modification.pixel.interpolators_centroid = 0x0180;
  CHECK(modification.GetParamGenInterpolator() == UINT32_MAX);
  for (u32 i = 0; i < rex::xenos::kMaxInterpolators; ++i) {
    rex::gpu::SPIRVShaderTranslator::Modification param_gen = modification;
    param_gen.SetParamGenInterpolator(i);
    CHECK(param_gen.GetParamGenInterpolator() == i);
    CHECK(param_gen.pixel.interpolator_mask == (0xFFFF & ~(1u << i)));
    CHECK((param_gen.pixel.interpolators_centroid & param_gen.pixel.interpolator_mask) ==
          (0x0180 & ~(1u << i)));
    CHECK(param_gen.value >> 32 == modification.value >> 32);
  }
}

REX_TEST_CASE("The interlock encoder bakes the formats of the written render targets", "[gpu]") {
  using rex::gpu::SPIRVShaderTranslator;
  using rex::xenos::ColorRenderTargetFormat;
  rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
  SPIRVShaderTranslator::Modification modification;
  // rt_formats_baked and the formats of RT0 to RT2, from bit 50 up, RT3's from bit 40.
  auto format_bits = [&modification]() { return modification.value >> 50; };
  auto rt3_format_bits = [&modification]() { return (modification.value >> 40) & 0b11111; };
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.rt_formats_baked == 0);
  CHECK(format_bits() == 0);
  CHECK(rt3_format_bits() == 0);

  specialization.color_formats[3] = ColorRenderTargetFormat::k_16_16_16_16;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(modification.pixel_interlock.rt_formats_baked == 1);
  CHECK(modification.pixel_interlock.rt3_format ==
        std::to_underlying(ColorRenderTargetFormat::k_16_16_16_16));
  CHECK(format_bits() == 1);
  CHECK(rt3_format_bits() == 5);
  // Not a PsParamGen register.
  CHECK(modification.GetParamGenInterpolator() == UINT32_MAX);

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
  CHECK(rt3_format_bits() == 5);

  specialization.color_formats[0].reset();
  specialization.color_formats[3].reset();
  specialization.color_formats[2] = ColorRenderTargetFormat::k_32_32_FLOAT;
  SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
  CHECK(format_bits() == (1 | (rex::u64{15} << 9)));
  CHECK(rt3_format_bits() == 0);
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
  CHECK(CountOpcode(format_32_32, spv::OpBitcast) == CountOpcode(format_32, spv::OpBitcast) + 1);
  // The second dword of 64bpp samples.
  CHECK(CountOpcode(format_32_32, spv::OpStore) > CountOpcode(format_32, spv::OpStore));
  CHECK(CountOpcode(format_32_32, spv::OpLoad) > CountOpcode(format_32, spv::OpLoad));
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
    CHECK(HasFloatConstant(words, 31.875f) == (code == FormatCode::k10Float));
    CHECK(HasFloatConstant(words, 32767.0f / 32.0f) == (code == FormatCode::k16));
    CHECK((CountGLSLInstructions(words, GLSLstd450PackHalf2x16) != 0) ==
          (code == FormatCode::k16Float));
    // Float16 rounds to nearest even before the pack.
    CHECK(HasFloatConstant(words, 1.0f / 16777216.0f) == (code == FormatCode::k16Float));
    // Unpack.
    CHECK(HasFloatConstant(words, 1.0f / 255.0f) == is_8888);
    CHECK(HasFloatConstant(words, 255.0f * 1024.0f) == is_gamma);
    CHECK(HasFloatConstant(words, 1.0f / 1023.0f) == (code == FormatCode::k10 || is_gamma));
    CHECK(HasFloatConstant(words, 1.0f / 3.0f) == is_10);
    CHECK((CountGLSLInstructions(words, GLSLstd450FindUMsb) != 0) ==
          (code == FormatCode::k10Float));
    CHECK(HasFloatConstant(words, 32.0f / 32767.0f) == (code == FormatCode::k16));
    const u32 components_16 = is_64bpp ? 4 : 2;
    CHECK(CountOpcode(words, spv::OpBitFieldSExtract) -
              CountOpcode(format_32, spv::OpBitFieldSExtract) ==
          (code == FormatCode::k16 ? components_16 : 0));
    CHECK(CountGLSLInstructions(words, GLSLstd450UnpackHalf2x16) ==
          (code == FormatCode::k16Float ? components_16 / 2 : 0));
    // Access to the second dword.
    const std::vector<u32>& same_size = is_64bpp ? format_32_32 : format_32;
    CHECK(CountOpcode(words, spv::OpStore) == CountOpcode(same_size, spv::OpStore));
    CHECK(CountOpcode(words, spv::OpLoad) == CountOpcode(same_size, spv::OpLoad));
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

REX_TEST_CASE("Every render target packs and unpacks with its own baked format", "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  using rex::xenos::ucode::ExportRegister;
  constexpr ExportRegister kTargets[] = {ExportRegister::kPSColor0, ExportRegister::kPSColor1,
                                         ExportRegister::kPSColor2, ExportRegister::kPSColor3};
  // The shader that writes a render target, with formats for the render targets or without.
  const auto translate = [&](u32 rt,
                             std::optional<std::array<ColorRenderTargetFormat, 4>> formats) {
    rex::test::SPIRVTranslateOptions options;
    options.fsi = true;
    options.edit_modification = [&](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
      rex::gpu::draw_state::InterlockPixelShaderSpecialization specialization;
      specialization.msaa_samples = rex::xenos::MSAASamples::k1X;
      specialization.no_blend = false;
      if (formats) {
        std::ranges::copy(*formats, specialization.color_formats.begin());
      }
      rex::gpu::SPIRVShaderTranslator::SetInterlockPixelModification(modification, specialization);
    };
    return rex::test::TranslateSPIRV(ExportMaxUcode(kTargets[rt]), options);
  };
  for (u32 rt = 0; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
    CAPTURE(rt);
    const std::vector<u32> generic = translate(rt, std::nullopt);
    CHECK(CountFormatSwitches(generic) > 0);
    for (ColorRenderTargetFormat format : kColorRenderTargetFormats) {
      CAPTURE(std::to_underlying(format));
      // The others have a format of another size and code.
      std::array<ColorRenderTargetFormat, 4> formats;
      formats.fill(format == ColorRenderTargetFormat::k_16_16_FLOAT
                       ? ColorRenderTargetFormat::k_32_32_FLOAT
                       : ColorRenderTargetFormat::k_16_16_FLOAT);
      formats[rt] = format;
      const std::vector<u32> baked = translate(rt, formats);
      CHECK(CountFormatSwitches(baked) == 0);
      CHECK(baked.size() < generic.size());
      const FormatCode code = GetFormatCode(format);
      CHECK(HasFloatConstant(baked, 255.0f) ==
            (code == FormatCode::k8888 || code == FormatCode::k8888Gamma));
      CHECK(HasFloatConstant(baked, 31.875f) == (code == FormatCode::k10Float));
      CHECK(HasFloatConstant(baked, 32767.0f / 32.0f) == (code == FormatCode::k16));
      CHECK((CountGLSLInstructions(baked, GLSLstd450PackHalf2x16) != 0) ==
            (code == FormatCode::k16Float));
      // The formats of the render targets it does not write change nothing.
      formats.fill(format);
      CHECK(translate(rt, formats) == baked);
    }
  }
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
              "[gpu][shader]") {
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

REX_TEST_CASE("A failed translation is not published by the translator", "[gpu][shader]") {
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

REX_TEST_CASE("The SPIR-V memexport checks all 12 bits of the Z marker of eA",
              "[gpu][shader][memexport]") {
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

REX_TEST_CASE("The SPIR-V vertex fetch masks the buffer base to physical memory", "[gpu][shader]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::set<u32> masks =
      SPIRVAndMasks(rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(1, 0), options));
  CHECK(masks.contains(0x1FFFFFFFu >> 2));
}

REX_TEST_CASE("The SPIR-V memexport masks the stream base to physical memory",
              "[gpu][shader][memexport]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::set<u32> masks = SPIRVAndMasks(rex::test::TranslateSPIRV(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant), options));
  CHECK(masks.contains(0x1FFFFFFFu));
}

REX_TEST_CASE("The SPIR-V memexport saturates integer channels to their range",
              "[gpu][shader][memexport]") {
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

REX_TEST_CASE("The SPIR-V memexport of two elements places the phis first in their blocks",
              "[gpu][shader][memexport]") {
  for (bool console_conversion : {false, true}) {
    CAPTURE(console_conversion);
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kVertex;
    options.memexport_console_conversion = console_conversion;
    const PhiCheck phis = CheckPhis(
        rex::test::TranslateSPIRV(rex::test::BuildMemExportTwoElementVertexUcode(), options));
    CHECK(phis.misplaced == 0);
    CHECK(phis.undominated_incoming == 0);
  }
}

REX_TEST_CASE("The SPIR-V memexport console conversion is emitted only when asked",
              "[gpu][shader][memexport]") {
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpShiftRightArithmetic = 195;
  constexpr u32 kGLSLstd450Trunc = 3;
  struct Found {
    bool shift_right_arithmetic = false;
    bool trunc = false;
    bool nan_saturate = false;
  };
  auto translate = [](bool console) {
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kVertex;
    options.memexport_console_conversion = console;
    const std::vector<u32> words = rex::test::TranslateSPIRV(
        rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant), options);
    std::set<u32> int_types;
    Found found;
    for (size_t i = 5; i < words.size();) {
      const u32 opcode = words[i] & 0xFFFF;
      const u32 count = words[i] >> 16;
      if (!count) {
        break;
      }
      if (opcode == kOpTypeInt && words[i + 2] == 32) {
        int_types.insert(words[i + 1]);
      } else if (opcode == kOpConstant && count == 4 && int_types.contains(words[i + 1]) &&
                 words[i + 3] == 0x7F800000u) {
        found.nan_saturate = true;
      } else if (opcode == kOpShiftRightArithmetic) {
        found.shift_right_arithmetic = true;
      } else if (opcode == kOpExtInst && words[i + 4] == kGLSLstd450Trunc) {
        found.trunc = true;
      }
      i += count;
    }
    return found;
  };
  const Found host = translate(false);
  CHECK_FALSE(host.shift_right_arithmetic);
  CHECK_FALSE(host.trunc);
  CHECK_FALSE(host.nan_saturate);
  const Found console = translate(true);
  CHECK(console.shift_right_arithmetic);
  CHECK(console.trunc);
  CHECK(console.nan_saturate);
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

REX_TEST_CASE("Host render targets halve an exported float24 depth as the viewport does", "[gpu]") {
  // max oDepth.x, r0, r0.
  constexpr u32 kDepth = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSDepth);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = kDepth | (1 << 15) | (0b0001 << 16);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  CHECK(FragDepthSelectsHalf(Translate(ucode)));
}

namespace {

/** The bit offsets of the OpBitFieldSExtract instructions with a constant offset and count of 5. */
std::multiset<u32> SignedFiveBitFieldOffsets(const std::vector<u32>& words) {
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpBitFieldSExtract = 202;
  std::unordered_map<u32, u32> constant_bits;
  std::multiset<u32> offsets;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (opcode == kOpConstant && count == 4) {
      constant_bits[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpBitFieldSExtract && count == 6) {
      const auto offset = constant_bits.find(words[i + 4]);
      const auto bits = constant_bits.find(words[i + 5]);
      if (offset != constant_bits.end() && bits != constant_bits.end() && bits->second == 5) {
        offsets.insert(offset->second);
      }
    }
  }
  return offsets;
}

}  // namespace

REX_TEST_CASE("A computed LOD fetch scales its gradients by the per-axis exponent biases",
              "[gpu]") {
  const std::multiset<u32> offsets =
      SignedFiveBitFieldOffsets(rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 1)));
  CHECK(offsets.count(22) == 1);
  CHECK(offsets.count(27) == 1);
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
  CHECK(!normalized.contains(6));
  // The tfetch is the first instruction, after one control flow pair. Bit 25 is
  // UnnormalizedTextureCoords.
  ucode[3] |= u32{1} << 25;
  const std::multiset<u32> unnormalized =
      UnsignedFourBitFieldOffsets(rex::test::TranslateSPIRV(ucode));
  CHECK(unnormalized.count(2) == 1);
  CHECK(unnormalized.count(6) == 1);
}

namespace {

/**
 * Translates a pixel shader at 2x resolution scale with PsParamGen in r1 and counts the Floor
 * instructions taking a position already divided by 2.
 */
u32 CountParamGenPositionsDividedBy2(std::span<const u32> ucode,
                                     bool param_gen_guest_pixel = false) {
  constexpr u32 kOpExtInst = 12;
  constexpr u32 kOpConstant = 43;
  constexpr u32 kOpFDiv = 136;
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false, 2, 2);
  translator.SetResolutionScaleParamGenGuestPixel(param_gen_guest_pixel);
  rex::gpu::SPIRVShader shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(),
                               std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  rex::gpu::SPIRVShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(4)));
  modification.pixel.interpolator_mask = 0b11;
  modification.SetParamGenInterpolator(1);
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

REX_TEST_CASE(
    "resolution_scale_param_gen_guest_pixel gives a pixel shader rounding the position "
    "the guest pixel position",
    "[gpu]") {
  namespace corpus = rex::test::ucode_corpus_detail;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);
  // frc r2.xy, r1, as when taking the parity of the position.
  const std::vector<u32> frc_xy = corpus::AssembleExecs({
      corpus::Alu(Vector::kFrc, 2, false, 0b0011, {1, true}, {1, true}, {0, true}),
      corpus::Export(kColor0, 2),
  });
  CHECK(CountParamGenPositionsDividedBy2(frc_xy, true) == 2);
  CHECK(CountParamGenPositionsDividedBy2(frc_xy, false) == 0);
  // Rounding only Z and W, not the position, keeps the host pixel's place.
  const std::vector<u32> frc_zw = corpus::AssembleExecs({
      corpus::Alu(Vector::kFrc, 2, false, 0b1100, {1, true}, {1, true}, {0, true}),
      corpus::Export(kColor0, 2),
  });
  CHECK(CountParamGenPositionsDividedBy2(frc_zw, true) == 0);
  CHECK(CountParamGenPositionsDividedBy2(rex::test::BuildPixelUcode(1, 1), true) == 0);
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
      if (op == spv::OpLoad || op == spv::OpCompositeExtract) {
        last = first + 1;
      } else if (op == spv::OpVectorShuffle) {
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
      case spv::OpExtInst:
        return 5;
      case spv::OpLoad:
      case spv::OpAccessChain:
      case spv::OpCompositeConstruct:
      case spv::OpCompositeExtract:
      case spv::OpVectorShuffle:
      case spv::OpConvertUToF:
      case spv::OpConvertSToF:
      case spv::OpBitcast:
      case spv::OpFNegate:
      case spv::OpIAdd:
      case spv::OpISub:
      case spv::OpFAdd:
      case spv::OpFSub:
      case spv::OpFMul:
      case spv::OpFDiv:
      case spv::OpVectorTimesScalar:
      case spv::OpDot:
      case spv::OpSelect:
      case spv::OpShiftLeftLogical:
      case spv::OpShiftRightLogical:
      case spv::OpBitwiseAnd:
      case spv::OpINotEqual:
      case spv::OpIEqual:
      case spv::OpLogicalAnd:
      case spv::OpVectorExtractDynamic:
      case spv::OpImageQueryLod:
      case spv::OpBitFieldSExtract:
      case spv::OpBitFieldUExtract:
      case spv::OpPhi:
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
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpImageSampleExplicitLod &&
        (words[i] >> 16) == 8 && words[i + 5] == static_cast<u32>(spv::ImageOperandsGradMask)) {
      gradients.emplace_back(words[i + 6], words[i + 7]);
    }
  }
  return gradients;
}

}  // namespace

REX_TEST_CASE("A 2D fetch scales each register gradient by the exponent bias of its axis",
              "[gpu]") {
  std::vector<u32> ucode = rex::test::BuildPixelUcode(1, 1);
  // The tfetch is the first instruction, after one control flow pair. Bit 0 of its third word is
  // UseRegisterGradients.
  ucode[5] |= 1;
  const std::vector<u32> words = rex::test::TranslateSPIRV(ucode);
  const SPIRVValueGraph graph(words);
  const std::set<u32> gradient_h = {graph.Named("xe_var_tfetch_gradients_h")};
  const std::set<u32> gradient_v = {graph.Named("xe_var_tfetch_gradients_v")};
  const std::set<u32> exp_adjust_h = graph.BitFieldExtracts(spv::OpBitFieldSExtract, 22, 5);
  const std::set<u32> exp_adjust_v = graph.BitFieldExtracts(spv::OpBitFieldSExtract, 27, 5);
  REQUIRE(exp_adjust_h.size() == 1);
  REQUIRE(exp_adjust_v.size() == 1);
  const std::vector<std::pair<u32, u32>> gradients = SampleGradients(words);
  REQUIRE(!gradients.empty());
  for (const auto& [x, y] : gradients) {
    CHECK(graph.DependsOn(x, gradient_h));
    CHECK(graph.DependsOn(x, exp_adjust_h));
    CHECK_FALSE(graph.DependsOn(x, gradient_v));
    CHECK_FALSE(graph.DependsOn(x, exp_adjust_v));
    CHECK(graph.DependsOn(y, gradient_v));
    CHECK(graph.DependsOn(y, exp_adjust_v));
    CHECK_FALSE(graph.DependsOn(y, gradient_h));
    CHECK_FALSE(graph.DependsOn(y, exp_adjust_h));
  }
}

namespace {

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** A tfetch r1, r0, tf0 with UseRegisterGradients, exported to oC0 or the position. */
struct RegisterGradientUcodeOptions {
  rex::xenos::ShaderType type = rex::xenos::ShaderType::kPixel;
  rex::xenos::FetchOpDimension dimension = rex::xenos::FetchOpDimension::k2D;
  rex::xenos::AnisoFilter aniso_filter = rex::xenos::AnisoFilter::kUseFetchConst;
  bool use_computed_lod = true;
  bool use_register_gradients = true;
};

std::vector<u32> BuildRegisterGradientUcode(const RegisterGradientUcodeOptions& options) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[1] = (fetch.words[1] & ~(u32{0b111} << 18) & ~(u32{1} << 28)) |
                   (std::to_underlying(options.aniso_filter) << 18) |
                   (u32{options.use_computed_lod} << 28);
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) | u32{options.use_register_gradients} |
                   (std::to_underlying(options.dimension) << 14);
  const auto export_register = options.type == rex::xenos::ShaderType::kVertex
                                   ? rex::xenos::ucode::ExportRegister::kVSPosition
                                   : rex::xenos::ucode::ExportRegister::kPSColor0;
  return detail::AssembleExecs({fetch, detail::Export(std::to_underlying(export_register), 1)});
}

std::vector<u32> TranslateRegisterGradients(const RegisterGradientUcodeOptions& options,
                                            bool register_gradient_aniso) {
  rex::test::SPIRVTranslateOptions translate_options;
  translate_options.type = options.type;
  translate_options.register_gradient_aniso = register_gradient_aniso;
  return rex::test::TranslateSPIRV(BuildRegisterGradientUcode(options), translate_options);
}

u32 CountOp(const std::vector<u32>& words, spv::Op op) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<spv::Op>(words[i] & 0xFFFF) == op;
  }
  return count;
}

/** The coordinate and LOD operands of every OpImageSampleExplicitLod with only the Lod operand. */
std::vector<std::pair<u32, u32>> SampleCoordinatesAndLODs(const std::vector<u32>& words) {
  std::vector<std::pair<u32, u32>> samples;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpImageSampleExplicitLod &&
        (words[i] >> 16) == 7 && words[i + 5] == static_cast<u32>(spv::ImageOperandsLodMask)) {
      samples.emplace_back(words[i + 4], words[i + 6]);
    }
  }
  return samples;
}

}  // namespace

REX_TEST_CASE("texture_register_gradient_aniso is off by default", "[gpu][texture]") {
  XenosOwner settings;
  CHECK_FALSE(settings.texture_register_gradient_aniso.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  CHECK_FALSE(translator.IsRegisterGradientAniso());
}

REX_TEST_CASE("A 2D register gradient fetch walks its anisotropic taps with an explicit LOD",
              "[gpu][texture]") {
  for (const auto type : {rex::xenos::ShaderType::kPixel, rex::xenos::ShaderType::kVertex}) {
    CAPTURE(std::to_underlying(type));
    RegisterGradientUcodeOptions options;
    options.type = type;
    const std::vector<u32> host = TranslateRegisterGradients(options, false);
    const std::vector<u32> words = TranslateRegisterGradients(options, true);
    CHECK(CountOp(words, spv::OpLoopMerge) == CountOp(host, spv::OpLoopMerge) + 1);
    CHECK(SampleCoordinatesAndLODs(host).empty());
    CHECK(SampleGradients(words).empty());
    const SPIRVValueGraph graph(words);
    // Neither gradient exponent bias.
    CHECK(graph.BitFieldExtracts(spv::OpBitFieldSExtract, 22, 5).empty());
    CHECK(graph.BitFieldExtracts(spv::OpBitFieldSExtract, 27, 5).empty());
    const std::set<u32> gradient_h = {graph.Named("xe_var_tfetch_gradients_h")};
    const std::set<u32> gradient_v = {graph.Named("xe_var_tfetch_gradients_v")};
    // The anisotropy of word 3, the aniso bias of word 5 and the LOD bias of word 4.
    const std::set<u32> anisotropy = graph.BitFieldExtracts(spv::OpBitFieldUExtract, 25, 3);
    const std::set<u32> aniso_bias = graph.BitFieldExtracts(spv::OpBitFieldUExtract, 5, 4);
    const std::set<u32> lod_bias = graph.BitFieldExtracts(spv::OpBitFieldSExtract, 12, 10);
    REQUIRE(anisotropy.size() == 1);
    REQUIRE(aniso_bias.size() == 1);
    REQUIRE(lod_bias.size() == 1);
    // The mag or min aniso walk bit of word 4 by the LOD.
    const std::set<u32> walk_bit_offsets = graph.Results(spv::OpSelect, [&](const u32* select) {
      return graph.ConstantBits(select[4]) == 11u && graph.ConstantBits(select[5]) == 10u;
    });
    CHECK(walk_bit_offsets.size() == 1);
    const std::vector<std::pair<u32, u32>> samples = SampleCoordinatesAndLODs(words);
    REQUIRE(!samples.empty());
    for (const auto& [coordinates, lod] : samples) {
      CHECK(graph.DependsOn(coordinates, gradient_h));
      CHECK(graph.DependsOn(coordinates, gradient_v));
      CHECK(graph.DependsOn(coordinates, anisotropy));
      CHECK(graph.DependsOn(lod, gradient_h));
      CHECK(graph.DependsOn(lod, gradient_v));
      CHECK(graph.DependsOn(lod, anisotropy));
      CHECK(graph.DependsOn(lod, aniso_bias));
      CHECK(graph.DependsOn(lod, lod_bias));
    }
  }
}

REX_TEST_CASE("The anisotropy of a register gradient fetch instruction is a constant tap limit",
              "[gpu][texture]") {
  RegisterGradientUcodeOptions options;
  options.aniso_filter = rex::xenos::AnisoFilter::kMax41;
  const std::vector<u32> words = TranslateRegisterGradients(options, true);
  const SPIRVValueGraph graph(words);
  CHECK(graph.BitFieldExtracts(spv::OpBitFieldUExtract, 25, 3).empty());
  const std::vector<std::pair<u32, u32>> samples = SampleCoordinatesAndLODs(words);
  REQUIRE(!samples.empty());
  // log2 of the 4 taps of 4:1, subtracted from log2 of the major axis.
  const std::set<u32> anisotropy_lod = graph.Results(spv::OpFSub, [&](const u32* sub) {
    return graph.ConstantBits(sub[4]) == std::bit_cast<u32>(2.0f);
  });
  CHECK(anisotropy_lod.size() == 1);
  for (const auto& [coordinates, lod] : samples) {
    CHECK(graph.DependsOn(lod, anisotropy_lod));
  }
}

REX_TEST_CASE("texture_register_gradient_aniso leaves other fetches to the host",
              "[gpu][texture]") {
  std::vector<RegisterGradientUcodeOptions> cases;
  for (const auto dimension :
       {rex::xenos::FetchOpDimension::k1D, rex::xenos::FetchOpDimension::k3DOrStacked,
        rex::xenos::FetchOpDimension::kCube}) {
    RegisterGradientUcodeOptions options;
    options.dimension = dimension;
    cases.push_back(options);
  }
  RegisterGradientUcodeOptions implicit_gradients;
  implicit_gradients.use_register_gradients = false;
  cases.push_back(implicit_gradients);
  RegisterGradientUcodeOptions explicit_lod;
  explicit_lod.use_computed_lod = false;
  cases.push_back(explicit_lod);
  for (const RegisterGradientUcodeOptions& options : cases) {
    CAPTURE(std::to_underlying(options.dimension), options.use_register_gradients,
            options.use_computed_lod);
    CHECK(TranslateRegisterGradients(options, true) == TranslateRegisterGradients(options, false));
  }
}

namespace {

/** Options translating at the scale with PsParamGen in r1 and r0 interpolated. */
rex::test::SPIRVTranslateOptions ParamGenOptions(u32 scale) {
  rex::test::SPIRVTranslateOptions options;
  options.draw_resolution_scale = scale;
  options.edit_modification = [](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
    modification.pixel.interpolator_mask = 0b11;
    modification.SetParamGenInterpolator(1);
  };
  return options;
}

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
  return graph.Results(spv::OpAccessChain, [&](const u32* instruction) {
    return (instruction[0] >> 16) == 5 && instruction[3] == block &&
           graph.ConstantBits(instruction[4]) == member;
  });
}

/** The coordinates of every implicit or explicit LOD image sample. */
std::vector<u32> SampleCoordinates(const std::vector<u32>& words) {
  std::vector<u32> coordinates;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (op == spv::OpImageSampleImplicitLod || op == spv::OpImageSampleExplicitLod) {
      coordinates.push_back(words[i + 4]);
    }
  }
  return coordinates;
}

namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;
constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

/** floor r2.xy, r1 then tfetch2D r3, r<coordinates>, tf0, with PsParamGen in r1. */
std::vector<u32> BuildRoundedPositionFetchUcode(u32 coordinates) {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kFloor, 2, false, 0b0011, {1, true}, {1, true}, {0, true}),
      corpus::TextureFetch2D(3, coordinates, 0),
      corpus::Alu(Vector::kAdd, 3, false, 0b1111, {3, true}, {2, true}, {0, true}),
      corpus::Export(kColor0, 3),
  });
}

}  // namespace

REX_TEST_CASE(
    "A fetch at the guest pixel position restores the host pixel in scissor sized "
    "textures",
    "[gpu][texture]") {
  rex::test::SPIRVTranslateOptions options = ParamGenOptions(2);
  options.resolution_scale_param_gen_guest_pixel = true;
  const std::vector<u32> words =
      rex::test::TranslateSPIRV(BuildRoundedPositionFetchUcode(1), options);
  const std::set<u32> scissor_sized = SystemConstantAccesses(words, "textures_scissor_sized");
  REQUIRE(scissor_sized.size() == 1);
  const SPIRVValueGraph graph(words);
  const std::vector<u32> coordinates = SampleCoordinates(words);
  REQUIRE(!coordinates.empty());
  for (u32 coordinate : coordinates) {
    CHECK(graph.DependsOn(coordinate, scissor_sized));
  }
}

REX_TEST_CASE("Only fetches at the guest pixel position read textures_scissor_sized",
              "[gpu][texture]") {
  rex::test::SPIRVTranslateOptions options = ParamGenOptions(2);
  // Off.
  CHECK(
      SystemConstantAccesses(rex::test::TranslateSPIRV(BuildRoundedPositionFetchUcode(1), options),
                             "textures_scissor_sized")
          .empty());
  options.resolution_scale_param_gen_guest_pixel = true;
  // At the interpolant r0.
  CHECK(
      SystemConstantAccesses(rex::test::TranslateSPIRV(BuildRoundedPositionFetchUcode(0), options),
                             "textures_scissor_sized")
          .empty());
  // The position not rounded, so at the host pixel.
  CHECK(SystemConstantAccesses(rex::test::TranslateSPIRV(corpus::AssembleExecs({
                                                             corpus::TextureFetch2D(3, 1, 0),
                                                             corpus::Export(kColor0, 3),
                                                         }),
                                                         options),
                               "textures_scissor_sized")
            .empty());
  // Not scaled.
  rex::test::SPIRVTranslateOptions unscaled = ParamGenOptions(1);
  unscaled.resolution_scale_param_gen_guest_pixel = true;
  CHECK(
      SystemConstantAccesses(rex::test::TranslateSPIRV(BuildRoundedPositionFetchUcode(1), unscaled),
                             "textures_scissor_sized")
          .empty());
}

namespace {

/** Counts the instructions of the opcode. */
size_t CountOps(const std::vector<u32>& words, spv::Op op) {
  size_t count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<spv::Op>(words[i] & 0xFFFF) == op;
  }
  return count;
}

}  // namespace

REX_TEST_CASE(
    "resolution_scale_param_gen_texel_fraction keeps a fetch at the host pixel position "
    "within the host texel",
    "[gpu][texture]") {
  // The OpDPdxCoarse and OpDPdyCoarse counts with the setting off and on.
  const auto derivatives = [](const std::vector<u32>& ucode,
                              rex::test::SPIRVTranslateOptions options) {
    std::array<size_t, 4> counts;
    for (u32 i = 0; i < 2; ++i) {
      options.resolution_scale_param_gen_texel_fraction = i != 0;
      const std::vector<u32> words = rex::test::TranslateSPIRV(ucode, options);
      counts[size_t{i} * 2] = CountOps(words, spv::OpDPdxCoarse);
      counts[size_t{i} * 2 + 1] = CountOps(words, spv::OpDPdyCoarse);
    }
    return counts;
  };
  // tfetch2D r3, r1, tf0 at the unrounded position, whether X and Y step by one host texel per
  // host pixel.
  const std::vector<u32> ucode = corpus::AssembleExecs({
      corpus::TextureFetch2D(3, 1, 0),
      corpus::Export(kColor0, 3),
  });
  const std::array<size_t, 4> at_position = derivatives(ucode, ParamGenOptions(2));
  CHECK(at_position[2] == at_position[0] + 2);
  CHECK(at_position[3] == at_position[1] + 2);
  // Not at an interpolant, the guest pixel position, or without resolution scale.
  const std::array<size_t, 4> at_interpolant =
      derivatives(BuildRoundedPositionFetchUcode(0), ParamGenOptions(2));
  CHECK(at_interpolant[2] == at_interpolant[0]);
  CHECK(at_interpolant[3] == at_interpolant[1]);
  rex::test::SPIRVTranslateOptions guest_pixel = ParamGenOptions(2);
  guest_pixel.resolution_scale_param_gen_guest_pixel = true;
  const std::array<size_t, 4> at_guest_pixel =
      derivatives(BuildRoundedPositionFetchUcode(1), guest_pixel);
  CHECK(at_guest_pixel[2] == at_guest_pixel[0]);
  CHECK(at_guest_pixel[3] == at_guest_pixel[1]);
  const std::array<size_t, 4> unscaled = derivatives(ucode, ParamGenOptions(1));
  CHECK(unscaled[2] == unscaled[0]);
  CHECK(unscaled[3] == unscaled[1]);
}

namespace {

/** The literal components of every OpVectorShuffle of two float4 vectors. */
std::vector<std::array<u32, 4>> Float4Shuffles(const std::vector<u32>& words) {
  std::vector<std::array<u32, 4>> shuffles;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpVectorShuffle && (words[i] >> 16) == 9) {
      shuffles.push_back({words[i + 5], words[i + 6], words[i + 7], words[i + 8]});
    }
  }
  return shuffles;
}

/** mul r2.x, r0.y, c0 then a vertex fetch indexed by r2.x, with r0 and r1 interpolated. */
std::vector<u32> BuildInterpolatedVertexFetchUcode() {
  corpus::Instruction mul =
      corpus::Alu(Vector::kMul, 2, false, 0b0001, {0, true}, {0, false}, {0, true});
  // X of source 1 from its Y.
  mul.words[1] |= u32{1} << 16;
  return corpus::AssembleExecs({
      mul,
      corpus::VertexFetchPosition(3, 2),
      corpus::Alu(Vector::kAdd, 3, false, 0b1111, {3, true}, {1, true}, {0, true}),
      corpus::Export(kColor0, 3),
  });
}

}  // namespace

REX_TEST_CASE(
    "resolution_scale_vertex_fetch_guest_center takes interpolants reaching a vertex "
    "fetch address at the guest pixel center",
    "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.draw_resolution_scale = 2;
  options.edit_modification = [](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
    modification.pixel.interpolator_mask = 0b11;
  };
  const std::vector<u32> off =
      rex::test::TranslateSPIRV(BuildInterpolatedVertexFetchUcode(), options);
  CHECK(CountOps(off, spv::OpDPdx) == 0);
  options.resolution_scale_vertex_fetch_guest_center = true;
  const std::vector<u32> on =
      rex::test::TranslateSPIRV(BuildInterpolatedVertexFetchUcode(), options);
  // Only r0, with Y from the guest pixel center.
  CHECK(CountOps(on, spv::OpDPdx) == 1);
  CHECK(CountOps(on, spv::OpDPdy) == 1);
  size_t guest_center_shuffles = 0;
  for (const std::array<u32, 4>& shuffle : Float4Shuffles(on)) {
    guest_center_shuffles += shuffle == std::array<u32, 4>{0, 5, 2, 3};
  }
  CHECK(guest_center_shuffles == 1);
  // Without resolution scale.
  options.draw_resolution_scale = 1;
  CHECK(CountOps(rex::test::TranslateSPIRV(BuildInterpolatedVertexFetchUcode(), options),
                 spv::OpDPdx) == 0);
}

namespace {

/** Whether a struct member has the name. */
bool HasMemberName(const std::vector<u32>& words, std::string_view name) {
  constexpr u32 kOpMemberName = 6;
  for (size_t i = 5; i < words.size();) {
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if ((words[i] & 0xFFFF) == kOpMemberName && NameString(words, i + 3, i + count) == name) {
      return true;
    }
    i += count;
  }
  return false;
}

/** Translates max to oC0 from r0, with PsParamGen in r0 if param_gen. */
std::vector<u32> TranslateParamGen(bool param_gen, bool window_offset_in_edram_base,
                                   rex::xenos::ShaderType type = rex::xenos::ShaderType::kPixel) {
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  options.window_offset_in_edram_base = window_offset_in_edram_base;
  if (param_gen) {
    options.edit_modification = [](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
      modification.SetParamGenInterpolator(0);
    };
  }
  return rex::test::TranslateSPIRV(ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor0),
                                   options);
}

}  // namespace

REX_TEST_CASE("PsParamGen adds the window offset in the EDRAM bases only when configured",
              "[gpu][window_offset]") {
  const std::vector<u32> param_gen = TranslateParamGen(true, false);
  const std::vector<u32> param_gen_window_offset = TranslateParamGen(true, true);
  // X and Y.
  CHECK(CountOpcode(param_gen_window_offset, spv::OpFAdd) ==
        CountOpcode(param_gen, spv::OpFAdd) + 2);
  CHECK_FALSE(HasMemberName(param_gen, "param_gen_window_offset"));
  CHECK(HasMemberName(param_gen_window_offset, "param_gen_window_offset"));
  CHECK(MisalignedSystemConstants(param_gen_window_offset).empty());

  // Without PsParamGen, only the declaration differs.
  const std::vector<u32> plain = TranslateParamGen(false, false);
  const std::vector<u32> plain_window_offset = TranslateParamGen(false, true);
  CHECK(CountOpcode(plain_window_offset, spv::OpFAdd) == CountOpcode(plain, spv::OpFAdd));
  CHECK(HasMemberName(plain_window_offset, "param_gen_window_offset"));
  CHECK(HasMemberName(TranslateParamGen(false, true, rex::xenos::ShaderType::kVertex),
                      "param_gen_window_offset"));
  CHECK_FALSE(HasMemberName(TranslateParamGen(false, false, rex::xenos::ShaderType::kVertex),
                            "param_gen_window_offset"));
}

namespace {

constexpr rex::xenos::ColorRenderTargetFormat kFixed10Formats[] = {
    rex::xenos::ColorRenderTargetFormat::k_8_8_8_8,
    rex::xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10,
    rex::xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
};

/** Switches of a 10-bit blend factor: kZero, the 12 operand factors and kSrcAlphaSaturate. */
constexpr u32 kFixed10FactorCases = 14;
/** Switches of a float color blend factor: the 12 operand factors and kSrcAlphaSaturate. */
constexpr u32 kFloatFactorCases = 13;
/** Switches of a float alpha blend factor, where kSrcAlphaSaturate is 1 as the default. */
constexpr u32 kFloatAlphaFactorCases = 12;
/** Switches on a run time format among the fixed point formats, with 8_8_8_8 as the default. */
constexpr u32 kFixed10FormatCases = 3;

/**
 * Translates the color 0 shader for the interlock with blending unless no_rt_blending, and with
 * the RT0 format built in when given.
 */
std::vector<u32> TranslateInterlockColor0Blend(
    bool fixed_point_blend, std::optional<rex::xenos::ColorRenderTargetFormat> format,
    u32 no_rt_blending = 0, rex::xenos::MSAASamples msaa_samples = rex::xenos::MSAASamples::k1X) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  options.interlock_fixed_point_blend = fixed_point_blend;
  options.edit_modification = [=](rex::gpu::SPIRVShaderTranslator::Modification& m) {
    BakeMSAASamples(msaa_samples)(m);
    if (format) {
      m.pixel_interlock.rt_formats_baked = 1;
      m.pixel_interlock.rt0_format = std::to_underlying(*format);
    }
    m.pixel_interlock.no_rt_blending = no_rt_blending;
  };
  return rex::test::TranslateSPIRV(ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor0),
                                   options);
}

/** Reports whether the module has a 32-bit integer constant with the value. */
bool HasIntConstant(const std::vector<u32>& words, u32 value) {
  constexpr u32 kOpTypeInt = 21;
  constexpr u32 kOpConstant = 43;
  std::set<u32> int_types;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const u32 opcode = words[i] & 0xFFFF;
    if (opcode == kOpTypeInt && words[i + 2] == 32) {
      int_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && int_types.contains(words[i + 1]) && words[i + 3] == value) {
      return true;
    }
  }
  return false;
}

void CheckInterlockStructure(const std::vector<u32>& words) {
  CHECK(InterlockBeginDominatesEnd(words));
  const PhiCheck phis = CheckPhis(words);
  CHECK(phis.undominated_incoming == 0);
  CHECK(phis.unused == 0);
}

}  // namespace

REX_TEST_CASE("interlock_fixed_point_blend is off by default", "[gpu]") {
  XenosOwner settings;
  CHECK_FALSE(settings.interlock_fixed_point_blend.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, true);
  CHECK_FALSE(translator.IsInterlockFixedPointBlend());
}

REX_TEST_CASE("A baked fixed point format blends in 10-bit integers with the fixed point blend",
              "[gpu]") {
  for (rex::xenos::ColorRenderTargetFormat format : kFixed10Formats) {
    INFO("format " << std::to_underlying(format));
    const std::vector<u32> off = TranslateInterlockColor0Blend(false, format);
    const std::vector<u32> on = TranslateInterlockColor0Blend(true, format);
    CHECK(CountSwitchesWithCases(off, kFloatFactorCases) == 2);
    CHECK(CountSwitchesWithCases(off, kFloatAlphaFactorCases) == 2);
    CHECK(CountSwitchesWithCases(off, kFixed10FactorCases) == 0);
    CHECK(CountSwitchesWithCases(on, kFloatFactorCases) == 0);
    CHECK(CountSwitchesWithCases(on, kFloatAlphaFactorCases) == 0);
    // Source and destination factors of the color and the alpha.
    CHECK(CountSwitchesWithCases(on, kFixed10FactorCases) == 4);
    CHECK(CountFormatSwitches(on) == 0);
    CHECK(CountSwitchesWithCases(on, kFixed10FormatCases) ==
          CountSwitchesWithCases(off, kFixed10FormatCases));
    // The exact unorm conversion of the source and the constant.
    CHECK_FALSE(HasFloatConstant(off, 8388608.0f));
    CHECK(HasFloatConstant(on, 8388608.0f));
    // The 2-bit alpha of the destination times 341.
    CHECK(HasIntConstant(on, 0x155) == !rex::gpu::interlock_fixed_blend::Is8bpc(format));
    CHECK_FALSE(HasIntConstant(off, 0x155));
    // No float unpacking of the destination.
    CHECK_FALSE(HasFloatConstant(on, 1.0f / 255.0f));
    CHECK_FALSE(HasFloatConstant(on, 1.0f / 1023.0f));
    CheckInterlockStructure(on);
  }
}

REX_TEST_CASE("Other formats translate the same with the fixed point blend", "[gpu]") {
  for (rex::xenos::ColorRenderTargetFormat format : kColorRenderTargetFormats) {
    if (rex::gpu::interlock_fixed_blend::IsFixed10Format(format)) {
      continue;
    }
    INFO("format " << std::to_underlying(format));
    CHECK(TranslateInterlockColor0Blend(true, format) ==
          TranslateInterlockColor0Blend(false, format));
    CHECK(TranslateInterlockColor0Blend(true, format, 1) ==
          TranslateInterlockColor0Blend(false, format, 1));
  }
}

REX_TEST_CASE(
    "Unblended fixed point writes use the exact unorm conversion with the fixed point "
    "blend",
    "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  const std::vector<u32> off_8888 =
      TranslateInterlockColor0Blend(false, ColorRenderTargetFormat::k_8_8_8_8, 1);
  const std::vector<u32> on_8888 =
      TranslateInterlockColor0Blend(true, ColorRenderTargetFormat::k_8_8_8_8, 1);
  CHECK(HasFloatConstant(off_8888, 255.0f));
  CHECK_FALSE(HasFloatConstant(off_8888, 8388608.0f));
  CHECK_FALSE(HasFloatConstant(on_8888, 255.0f));
  CHECK(HasFloatConstant(on_8888, 8388608.0f));
  CheckInterlockStructure(on_8888);
  // AS_10_10_10_10 converts its alpha to 10 bits and shifts it to 2.
  auto shifts = [](bool fixed_point_blend, ColorRenderTargetFormat format) {
    return CountOpcode(TranslateInterlockColor0Blend(fixed_point_blend, format, 1),
                       spv::OpShiftRightLogical);
  };
  CHECK(shifts(false, ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) ==
        shifts(false, ColorRenderTargetFormat::k_2_10_10_10));
  CHECK(shifts(true, ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) ==
        shifts(true, ColorRenderTargetFormat::k_2_10_10_10) + 1);
  for (rex::xenos::ColorRenderTargetFormat format : kFixed10Formats) {
    INFO("format " << std::to_underlying(format));
    CheckInterlockStructure(TranslateInterlockColor0Blend(true, format, 1));
  }
}

REX_TEST_CASE("A run time format takes the 10-bit blend for the fixed point formats", "[gpu]") {
  for (rex::xenos::MSAASamples msaa_samples : kMSAASampleCounts) {
    INFO("MSAA " << std::to_underlying(msaa_samples));
    const u32 sample_count = UINT32_C(1) << std::to_underlying(msaa_samples);
    const std::vector<u32> off =
        TranslateInterlockColor0Blend(false, std::nullopt, 0, msaa_samples);
    const std::vector<u32> on = TranslateInterlockColor0Blend(true, std::nullopt, 0, msaa_samples);
    CHECK(CountSwitchesWithCases(off, kFixed10FactorCases) == 0);
    CHECK(CountSwitchesWithCases(on, kFixed10FactorCases) == 4 * sample_count);
    // The float blend stays for the other formats.
    CHECK(CountSwitchesWithCases(on, kFloatFactorCases) ==
          CountSwitchesWithCases(off, kFloatFactorCases));
    // The source once, then the destination and the result of every sample.
    CHECK(CountSwitchesWithCases(on, kFixed10FormatCases) -
              CountSwitchesWithCases(off, kFixed10FormatCases) ==
          1 + 2 * sample_count);
    CheckInterlockStructure(on);
  }
}

REX_TEST_CASE("RT3 takes the 10-bit blend for a run time or a baked fixed point format", "[gpu]") {
  using rex::xenos::ColorRenderTargetFormat;
  const auto translate = [](std::optional<ColorRenderTargetFormat> format) {
    rex::test::SPIRVTranslateOptions options;
    options.fsi = true;
    options.interlock_fixed_point_blend = true;
    options.edit_modification = [format](rex::gpu::SPIRVShaderTranslator::Modification& m) {
      BakeMSAASamples(rex::xenos::MSAASamples::k1X)(m);
      if (format) {
        m.pixel_interlock.rt_formats_baked = 1;
        m.pixel_interlock.rt3_format = std::to_underlying(*format);
      }
    };
    return rex::test::TranslateSPIRV(ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor3),
                                     options);
  };
  const std::vector<u32> run_time = translate(std::nullopt);
  CHECK(CountSwitchesWithCases(run_time, kFixed10FactorCases) == 4);
  CHECK(CountSwitchesWithCases(run_time, kFloatFactorCases) == 2);
  CHECK(CountSwitchesWithCases(run_time, kFloatAlphaFactorCases) == 2);
  CheckInterlockStructure(run_time);
  for (ColorRenderTargetFormat format : kColorRenderTargetFormats) {
    INFO("format " << std::to_underlying(format));
    const bool fixed = rex::gpu::interlock_fixed_blend::IsFixed10Format(format);
    const std::vector<u32> baked = translate(format);
    CHECK(CountSwitchesWithCases(baked, kFixed10FactorCases) == (fixed ? 4 : 0));
    CHECK(CountSwitchesWithCases(baked, kFloatFactorCases) == (fixed ? 0 : 2));
    CHECK(CountSwitchesWithCases(baked, kFloatAlphaFactorCases) == (fixed ? 0 : 2));
    CheckInterlockStructure(baked);
  }
}

namespace {

/** The index of the first instruction with the opcode, or SIZE_MAX. */
size_t FindOpcode(const std::vector<u32>& words, spv::Op opcode) {
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == opcode) {
      return i;
    }
  }
  return SIZE_MAX;
}

/** Counts the variables decorated with the binding. */
u32 CountBindingDecorations(const std::vector<u32>& words, u32 binding) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpDecorate && (words[i] >> 16) == 4 &&
        words[i + 2] == static_cast<u32>(spv::DecorationBinding) && words[i + 3] == binding) {
      ++count;
    }
  }
  return count;
}

/** Translates a pixel shader for the interlock with the ZPD counter and the modification edit. */
std::vector<u32> TranslateInterlockZpd(
    std::span<const u32> ucode, bool zpd_counter, bool demote_to_helper_invocation,
    const std::function<void(rex::gpu::SPIRVShaderTranslator::Modification&)>& edit) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  options.interlock_zpd_counter = zpd_counter;
  options.demote_to_helper_invocation = demote_to_helper_invocation;
  options.edit_modification = edit;
  return rex::test::TranslateSPIRV(ucode, options);
}

/** max eM0, r0, r0 with kills_eq r0.w, which tests depth late, after the shader. */
std::array<u32, 6> KillMemExportUcode() {
  constexpr u32 kKillsEq = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kKillsEq);
  constexpr u32 kExportData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = kExportData0 | (1 << 15) | (0b1111 << 16) | (kKillsEq << 26);
  ucode[5] = (kMax << 24) | (u32{0b111} << 29);
  return ucode;
}

/** Checks one atomic add after the interlock ends, of a bit count, with the counter bound. */
void CheckZpdCounterAdd(const std::vector<u32>& words) {
  CHECK(CountOpcode(words, spv::OpAtomicIAdd) == 1);
  CHECK(FindOpcode(words, spv::OpAtomicIAdd) > FindOpcode(words, spv::OpEndInvocationInterlockEXT));
  CHECK(FindOpcode(words, spv::OpBitCount) < FindOpcode(words, spv::OpEndInvocationInterlockEXT));
  CHECK(CountBindingDecorations(words, 2) == 1);
  CHECK(InterlockBeginDominatesEnd(words));
  const PhiCheck phis = CheckPhis(words);
  CHECK(phis.undominated_incoming == 0);
  CHECK(phis.unused == 0);
}

}  // namespace

REX_TEST_CASE("zpd_interlock_counter is off by default", "[gpu]") {
  XenosOwner settings;
  CHECK_FALSE(settings.zpd_interlock_counter.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, true);
  CHECK_FALSE(translator.IsInterlockZpdCounter());
}

REX_TEST_CASE("Interlock shaders add the samples that pass to the ZPD counter after the interlock",
              "[gpu]") {
  const std::array<u32, 6> color_0 = ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor0);
  const std::array<u32, 6> kill_memexport = KillMemExportUcode();
  for (bool demote : {false, true}) {
    for (rex::xenos::MSAASamples msaa_samples : kMSAASampleCounts) {
      for (u32 depth_stencil_off = 0; depth_stencil_off < 2; ++depth_stencil_off) {
        auto edit = [&](rex::gpu::SPIRVShaderTranslator::Modification& m) {
          BakeMSAASamples(msaa_samples)(m);
          m.pixel_interlock.depth_stencil_off = depth_stencil_off;
        };
        INFO("demote " << demote << ", MSAA " << std::to_underlying(msaa_samples)
                       << ", depth and stencil off " << depth_stencil_off);
        // The early depth test, then the late one.
        for (std::span<const u32> ucode :
             {std::span<const u32>(color_0), std::span<const u32>(kill_memexport)}) {
          const std::vector<u32> off = TranslateInterlockZpd(ucode, false, demote, edit);
          CHECK(CountOpcode(off, spv::OpAtomicIAdd) == 0);
          CHECK(CountBindingDecorations(off, 2) == 0);
          CheckZpdCounterAdd(TranslateInterlockZpd(ucode, true, demote, edit));
        }
      }
    }
  }
}

REX_TEST_CASE("The interlock depth-only shader adds its samples to the ZPD counter", "[gpu]") {
  for (bool zpd_counter : {false, true}) {
    INFO("ZPD counter " << zpd_counter);
    rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true),
                                               false, false, true);
    translator.SetInterlockZpdCounter(zpd_counter);
    const std::vector<rex::u8> bytes = translator.CreateDepthOnlyFragmentShader();
    std::vector<u32> words(bytes.size() / sizeof(u32));
    std::memcpy(words.data(), bytes.data(), words.size() * sizeof(u32));
    if (zpd_counter) {
      CheckZpdCounterAdd(words);
    } else {
      CHECK(CountOpcode(words, spv::OpAtomicIAdd) == 0);
    }
  }
}

REX_TEST_CASE("Host render target shaders translate the same with the ZPD counter", "[gpu]") {
  const std::array<u32, 6> color_0 = ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor0);
  rex::test::SPIRVTranslateOptions options;
  const std::vector<u32> off = rex::test::TranslateSPIRV(color_0, options);
  options.interlock_zpd_counter = true;
  CHECK(rex::test::TranslateSPIRV(color_0, options) == off);
}

REX_TEST_CASE("SPIR-V translators convert colors to unorm only when set", "[gpu]") {
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  CHECK_FALSE(translator.IsHostRenderTargetExactColor());
}

REX_TEST_CASE("Host render target colors convert to their unorm value with the exact unorm setting",
              "[gpu]") {
  for (rex::xenos::ucode::ExportRegister export_register :
       {rex::xenos::ucode::ExportRegister::kPSColor0,
        rex::xenos::ucode::ExportRegister::kPSColor3}) {
    INFO("export register " << std::to_underlying(export_register));
    const std::array<u32, 6> ucode = ExportMaxUcode(export_register);
    rex::test::SPIRVTranslateOptions options;
    const std::vector<u32> off = rex::test::TranslateSPIRV(ucode, options);
    options.host_render_target_exact_color = true;
    const std::vector<u32> on = rex::test::TranslateSPIRV(ucode, options);
    CHECK_FALSE(HasFloatConstant(off, 8388608.0f));
    CHECK(HasFloatConstant(on, 8388608.0f));
    for (float reciprocal : {1.0f / 255.0f, 1.0f / 1023.0f, 1.0f / 3.0f}) {
      CHECK(HasFloatConstant(on, reciprocal));
    }
    // Branches on whether there is a conversion and whether it is to float16.
    CHECK(CountOpcode(on, spv::OpSelectionMerge) == CountOpcode(off, spv::OpSelectionMerge) + 2);
    options.fixed16_s5_10 = true;
    const std::vector<u32> fixed16 = rex::test::TranslateSPIRV(ucode, options);
    CHECK(CountOpcode(fixed16, spv::OpSelectionMerge) ==
          CountOpcode(on, spv::OpSelectionMerge) + 1);
    CHECK_FALSE(HasFloatConstant(on, 1.0f / 32767.0f));
    CHECK(HasFloatConstant(fixed16, 1.0f / 32767.0f));
    for (const std::vector<u32>& spirv : {on, fixed16}) {
      const PhiCheck phis = CheckPhis(spirv);
      CHECK(phis.undominated_incoming == 0);
      CHECK(phis.unused == 0);
    }
  }
}

REX_TEST_CASE("Interlock shaders translate the same with the exact unorm setting", "[gpu]") {
  const std::array<u32, 6> ucode = ExportMaxUcode(rex::xenos::ucode::ExportRegister::kPSColor0);
  rex::test::SPIRVTranslateOptions options;
  options.fsi = true;
  const std::vector<u32> off = rex::test::TranslateSPIRV(ucode, options);
  options.host_render_target_exact_color = true;
  CHECK(rex::test::TranslateSPIRV(ucode, options) == off);
}

namespace {

/** A fetch of the opcode into r1 from r0.xyw and tf0, exported to oC0 or the position. */
std::vector<u32> BuildFetch2DAs3DUcode(
    rex::xenos::ShaderType type,
    rex::xenos::ucode::FetchOpcode opcode = rex::xenos::ucode::FetchOpcode::kTextureFetch) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  // The source swizzle takes the third component from W.
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111} & ~(u32{0b111111} << 26)) |
                   std::to_underlying(opcode) | (u32{0b11'01'00} << 26);
  const auto export_register = type == rex::xenos::ShaderType::kVertex
                                   ? rex::xenos::ucode::ExportRegister::kVSPosition
                                   : rex::xenos::ucode::ExportRegister::kPSColor0;
  return detail::AssembleExecs({fetch, detail::Export(std::to_underlying(export_register), 1)});
}

rex::test::SPIRVTranslateOptions Fetch2DAs3DOptions(rex::xenos::ShaderType type, bool setting,
                                                    bool modification_bit, bool fsi = false) {
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  options.fsi = fsi;
  options.fetch_2d_as_3d = setting;
  options.edit_modification = [type,
                               modification_bit](rex::gpu::SPIRVShaderTranslator::Modification& m) {
    if (type == rex::xenos::ShaderType::kVertex) {
      m.vertex.fetch_2d_as_3d = modification_bit;
    } else {
      m.pixel.fetch_2d_as_3d = modification_bit;
    }
  };
  return options;
}

using TextureBindingTuple = std::tuple<u32, rex::xenos::FetchOpDimension, bool>;

std::vector<TextureBindingTuple> TranslatedTextureBindings(
    const rex::test::PreparedSPIRV& prepared) {
  std::vector<TextureBindingTuple> bindings;
  for (const auto& binding : prepared.GetShader().GetTextureBindingsAfterTranslation()) {
    bindings.emplace_back(binding.fetch_constant, binding.dimension, binding.is_signed != 0);
  }
  return bindings;
}

/** The OpLoad results of a variable. */
std::set<u32> LoadsOf(const std::vector<u32>& words, u32 variable) {
  std::set<u32> loads;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpLoad && words[i + 3] == variable) {
      loads.insert(words[i + 2]);
    }
  }
  return loads;
}

/** The component literals of every OpVectorShuffle selecting three components. */
std::set<std::array<u32, 3>> ThreeComponentShuffles(const std::vector<u32>& words) {
  std::set<std::array<u32, 3>> shuffles;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpVectorShuffle && (words[i] >> 16) == 8) {
      shuffles.insert({words[i + 5], words[i + 6], words[i + 7]});
    }
  }
  return shuffles;
}

}  // namespace

REX_TEST_CASE("texture_fetch_2d_as_3d is off by default", "[gpu][texture]") {
  XenosOwner settings;
  CHECK_FALSE(settings.texture_fetch_2d_as_3d.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  CHECK_FALSE(translator.IsFetch2DAs3D());
  CHECK_FALSE(translator.IsFetch2DAs3DPossible(false));
  CHECK_FALSE(translator.IsFetch2DAs3DPossible(true));
}

REX_TEST_CASE("Pixel shaders on the interlock path don't fetch 2D as 3D", "[gpu][texture]") {
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), false,
                                             false, true);
  translator.SetFetch2DAs3D(true);
  CHECK(translator.IsFetch2DAs3DPossible(false));
  CHECK_FALSE(translator.IsFetch2DAs3DPossible(true));
}

REX_TEST_CASE("2D fetches bind the 3D textures of their fetch constant in every modification",
              "[gpu][texture]") {
  using rex::xenos::FetchOpDimension;
  const std::vector<TextureBindingTuple> bindings_2d = {{0, FetchOpDimension::k2D, false},
                                                        {0, FetchOpDimension::k2D, true}};
  std::vector<TextureBindingTuple> bindings_2d_3d = bindings_2d;
  bindings_2d_3d.emplace_back(0, FetchOpDimension::k3DOrStacked, false);
  bindings_2d_3d.emplace_back(0, FetchOpDimension::k3DOrStacked, true);
  for (const auto type : {rex::xenos::ShaderType::kPixel, rex::xenos::ShaderType::kVertex}) {
    for (const bool modification_bit : {false, true}) {
      CAPTURE(std::to_underlying(type), modification_bit);
      const std::vector<u32> ucode = BuildFetch2DAs3DUcode(type);
      rex::test::PreparedSPIRV with(ucode, Fetch2DAs3DOptions(type, true, modification_bit));
      REQUIRE(with.Translate());
      CHECK(TranslatedTextureBindings(with) == bindings_2d_3d);
      rex::test::PreparedSPIRV without(ucode, Fetch2DAs3DOptions(type, false, modification_bit));
      REQUIRE(without.Translate());
      CHECK(TranslatedTextureBindings(without) == bindings_2d);
    }
  }
  // A pixel shader on the interlock path keeps only the 2D bindings.
  rex::test::PreparedSPIRV fsi(
      BuildFetch2DAs3DUcode(rex::xenos::ShaderType::kPixel),
      Fetch2DAs3DOptions(rex::xenos::ShaderType::kPixel, true, false, true));
  REQUIRE(fsi.Translate());
  CHECK(TranslatedTextureBindings(fsi) == bindings_2d);
}

REX_TEST_CASE("A fetch_2d_as_3d modification fetches 2D as 3D with Z from the third source swizzle",
              "[gpu][texture]") {
  for (const auto type : {rex::xenos::ShaderType::kPixel, rex::xenos::ShaderType::kVertex}) {
    CAPTURE(std::to_underlying(type));
    const std::vector<u32> ucode = BuildFetch2DAs3DUcode(type);
    const std::vector<u32> words_2d =
        rex::test::TranslateSPIRV(ucode, Fetch2DAs3DOptions(type, true, false));
    const std::vector<u32> words_3d =
        rex::test::TranslateSPIRV(ucode, Fetch2DAs3DOptions(type, true, true));
    const SPIRVValueGraph graph_2d(words_2d);
    const SPIRVValueGraph graph_3d(words_3d);
    // The 3D images are bound in both but loaded only for the 3D fetch.
    REQUIRE(graph_2d.Named("xe_texture0_3d_u") != 0);
    REQUIRE(graph_3d.Named("xe_texture0_3d_u") != 0);
    CHECK(LoadsOf(words_2d, graph_2d.Named("xe_texture0_3d_u")).empty());
    CHECK(LoadsOf(words_2d, graph_2d.Named("xe_texture0_3d_s")).empty());
    CHECK(LoadsOf(words_3d, graph_3d.Named("xe_texture0_3d_u")).size() == 1);
    CHECK(LoadsOf(words_3d, graph_3d.Named("xe_texture0_3d_s")).size() == 1);
    // The coordinates are r0.xyw, and word 5 bits 9:10 choose between 3D and stacked.
    const std::array<u32, 3> xyw = {0, 1, 3};
    CHECK_FALSE(ThreeComponentShuffles(words_2d).contains(xyw));
    CHECK(ThreeComponentShuffles(words_3d).contains(xyw));
    CHECK(graph_2d.BitFieldExtracts(spv::OpBitFieldUExtract, 9, 2).empty());
    CHECK(graph_3d.BitFieldExtracts(spv::OpBitFieldUExtract, 9, 2).size() == 1);
  }
}

REX_TEST_CASE("getCompTexLOD2D of a fetch_2d_as_3d modification queries the LOD of the 3D image",
              "[gpu][texture]") {
  const std::vector<u32> ucode = BuildFetch2DAs3DUcode(
      rex::xenos::ShaderType::kPixel, rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  const std::vector<u32> words_2d = rex::test::TranslateSPIRV(
      ucode, Fetch2DAs3DOptions(rex::xenos::ShaderType::kPixel, true, false));
  const std::vector<u32> words_3d = rex::test::TranslateSPIRV(
      ucode, Fetch2DAs3DOptions(rex::xenos::ShaderType::kPixel, true, true));
  const SPIRVValueGraph graph_2d(words_2d);
  const SPIRVValueGraph graph_3d(words_3d);
  CHECK(LoadsOf(words_2d, graph_2d.Named("xe_texture0_3d_u")).empty());
  CHECK(LoadsOf(words_3d, graph_3d.Named("xe_texture0_3d_u")).size() == 1);
  // Signed and unsigned, of the 2D array, and of the 3D image and the stacked 2D array.
  CHECK(CountOp(words_2d, spv::OpImageQueryLod) == 2);
  CHECK(CountOp(words_3d, spv::OpImageQueryLod) == 4);
}

REX_TEST_CASE("Without texture_fetch_2d_as_3d the modification bit changes nothing",
              "[gpu][texture]") {
  for (const auto type : {rex::xenos::ShaderType::kPixel, rex::xenos::ShaderType::kVertex}) {
    CAPTURE(std::to_underlying(type));
    const std::vector<u32> ucode = BuildFetch2DAs3DUcode(type);
    CHECK(rex::test::TranslateSPIRV(ucode, Fetch2DAs3DOptions(type, false, true)) ==
          rex::test::TranslateSPIRV(ucode, Fetch2DAs3DOptions(type, false, false)));
  }
}

REX_TEST_CASE("fetch_2d_as_3d takes bit 45 of vertex and bit 61 of pixel modifications",
              "[gpu][texture]") {
  using Modification = rex::gpu::SPIRVShaderTranslator::Modification;
  Modification modification;
  modification.vertex.fetch_2d_as_3d = 1;
  CHECK(modification.value == rex::u64{1} << 45);
  modification.value = 0;
  modification.pixel.fetch_2d_as_3d = 1;
  CHECK(modification.value == rex::u64{1} << 61);
  // The 2 bit depth mode keeps the pixel fields after it below bit 61.
  modification.value = 0;
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Rounding;
  CHECK(modification.value == rex::u64{3} << 46);
  modification.value = 0;
  modification.pixel.premultiply_source_alpha_fixed16_scaled = 0b1111;
  CHECK(modification.value == rex::u64{0b1111} << 57);
  modification.value = 0;
  modification.pixel.interpolators_flat = 1;
  CHECK(modification.value == rex::u64{1} << 62);
}

namespace {

/** The OpAccessChain results into the system constants at the member, with any element indices. */
std::set<u32> SystemConstantElementAccesses(const std::vector<u32>& words,
                                            const std::string& name) {
  const SPIRVValueGraph graph(words);
  const u32 block = graph.Named("xe_uniform_system_constants");
  const u32 member = SystemConstantMember(words, name);
  return graph.Results(spv::OpAccessChain, [&](const u32* access) {
    return access[3] == block && graph.ConstantBits(access[4]) == member;
  });
}

/** The OpBitwiseAnd results with a constant operand of the bits. */
std::set<u32> AndsWith(const SPIRVValueGraph& graph, u32 bits) {
  return graph.Results(spv::OpBitwiseAnd, [&](const u32* op) {
    return graph.ConstantBits(op[3]) == bits || graph.ConstantBits(op[4]) == bits;
  });
}

/** The count of GLSL.std.450 instructions of the opcode. */
u32 CountGLSL(const std::vector<u32>& words, u32 glsl_opcode) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count +=
        static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpExtInst && words[i + 4] == glsl_opcode;
  }
  return count;
}

/** tfetch2D r1, r0, tf0 exported to oC0, with the instruction's mag filter. */
std::vector<u32> BuildFixedConversionUcode(
    rex::xenos::TextureFilter mag_filter = rex::xenos::TextureFilter::kUseFetchConst) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[1] = (fetch.words[1] & ~(u32{0b11} << 12)) | (std::to_underlying(mag_filter) << 12);
  return detail::AssembleExecs(
      {fetch, detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
}

std::vector<u32> TranslateFixedConversion(
    rex::xenos::TextureFilter mag_filter = rex::xenos::TextureFilter::kUseFetchConst) {
  return rex::test::TranslateSPIRV(BuildFixedConversionUcode(mag_filter), {});
}

}  // namespace

REX_TEST_CASE("Fetches convert fixed-point textures with the bits of the fetch constant",
              "[gpu][texture]") {
  const std::vector<u32> words = TranslateFixedConversion();
  const SPIRVValueGraph graph(words);
  CHECK(SystemConstantElementAccesses(words, "texture_conversion_bits").size() == 1);
  for (u32 i = 0; i < 4; ++i) {
    CAPTURE(i);
    // The width of an unsigned-biased component.
    CHECK(graph.BitFieldExtracts(spv::OpBitFieldUExtract, 6 * i, 6).size() == 1);
  }
  // Point sampled, fixed-point formats, fractions, snapped fractions.
  CHECK(AndsWith(graph, u32{1} << 26).size() == 1);
  CHECK(AndsWith(graph, (u32{1} << 26) - 1).size() == 1);
  CHECK(AndsWith(graph, u32{1} << 24).size() == 1);
  CHECK(AndsWith(graph, u32{1} << 25).size() == 1);
}

REX_TEST_CASE("Only fetches that may point sample snap narrow components and round integers",
              "[gpu][texture]") {
  // The texel of a snapped component, the fraction, and the integer.
  CHECK(CountGLSL(TranslateFixedConversion(), GLSLstd450RoundEven) == 3);
  const std::vector<u32> linear = TranslateFixedConversion(rex::xenos::TextureFilter::kLinear);
  CHECK(CountGLSL(linear, GLSLstd450RoundEven) == 1);
  CHECK(AndsWith(SPIRVValueGraph(linear), u32{1} << 26).empty());
}

namespace {

std::vector<u32> TranslateFetchVariant(u32 variant, bool fsi = false) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = fsi;
  if (!fsi) {
    options.edit_modification =
        [variant](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
          modification.pixel.texture_fetch_variant = variant;
        };
  }
  return rex::test::TranslateSPIRV(BuildFixedConversionUcode(), options);
}

}  // namespace

REX_TEST_CASE("Fetches of plain textures sample once and have no general conversion",
              "[gpu][texture]") {
  using namespace rex::gpu;
  const auto has_constant = [](const std::vector<u32>& words, f32 value) {
    for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
      if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpConstant &&
          words[i + 3] == std::bit_cast<u32>(value)) {
        return true;
      }
    }
    return false;
  };
  const std::vector<u32> general = TranslateFetchVariant(0);
  CHECK(CountOpcode(general, spv::OpImageSampleExplicitLod) == 2);
  CHECK(CountOpcode(general, spv::OpSwitch) >= 4);
  CHECK(CountGLSL(general, GLSLstd450Ldexp) >= 1);
  for (const u32 bits : {0u, kTextureFetchPlainSignedBit, kTextureFetchPlainGammaBit,
                         kTextureFetchPlainSignedBit | kTextureFetchPlainGammaBit}) {
    CAPTURE(bits);
    const std::vector<u32> plain = TranslateFetchVariant(kTextureFetchPlainBit | bits);
    CHECK(CountOpcode(plain, spv::OpImageSampleExplicitLod) ==
          ((bits & kTextureFetchPlainSignedBit) ? 2 : 1));
    CHECK(CountOpcode(plain, spv::OpSwitch) + 4 == CountOpcode(general, spv::OpSwitch));
    CHECK(CountOpcode(plain, spv::OpBranchConditional) <
          CountOpcode(general, spv::OpBranchConditional));
    CHECK(CountGLSL(plain, GLSLstd450Ldexp) < CountGLSL(general, GLSLstd450Ldexp));
    // One rounding per component, with other steps if signed.
    CHECK(CountGLSL(plain, GLSLstd450RoundEven) == 4);
    CHECK(has_constant(plain, kTexturePlainSteps));
    CHECK(has_constant(plain, kTexturePlainSignedSteps) ==
          ((bits & kTextureFetchPlainSignedBit) != 0));
    // The highest piece of the gamma curve.
    CHECK(has_constant(plain, -255.0f) == ((bits & kTextureFetchPlainGammaBit) != 0));
  }
}

REX_TEST_CASE("The interlock has no variants of texture fetches", "[gpu][texture]") {
  const std::vector<u32> words = TranslateFetchVariant(0, true);
  CHECK(CountOpcode(words, spv::OpImageSampleExplicitLod) == 2);
  CHECK(CountGLSL(words, GLSLstd450Ldexp) >= 1);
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

std::vector<u32> TranslateCoordinateSnap(
    bool coordinate_snap,
    rex::xenos::FetchOpDimension dimension = rex::xenos::FetchOpDimension::k2D, u32 scale = 1) {
  rex::test::SPIRVTranslateOptions options;
  options.texture_coordinate_snap = coordinate_snap;
  options.draw_resolution_scale = scale;
  return rex::test::TranslateSPIRV(
      BuildDimensionUcode(rex::xenos::TextureFilter::kUseFetchConst, dimension, false), options);
}

/** The OpFMul results with a constant second operand. */
std::set<u32> ConstantMultiples(const SPIRVValueGraph& graph, f32 constant) {
  return graph.Results(spv::OpFMul, [&](const u32* op) {
    return graph.ConstantBits(op[4]) == std::bit_cast<u32>(constant);
  });
}

}  // namespace

namespace {

/** The instructions of a module apart from its NoContraction decorations, and their targets. */
struct NoContractionModule {
  std::vector<u32> other_words;
  std::set<u32> decorated;
  /** The sums with a product or a negated product as an operand. */
  std::set<u32> sums_of_products;
};

NoContractionModule SplitNoContraction(const std::vector<u32>& words) {
  NoContractionModule module;
  std::set<u32> products;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    REQUIRE(word_count);
    const u32 op = words[i] & 0xFFFFu;
    if (op == spv::OpDecorate && words[i + 2] == spv::DecorationNoContraction) {
      module.decorated.insert(words[i + 1]);
      i += word_count;
      continue;
    }
    module.other_words.insert(module.other_words.end(),
                              words.begin() + static_cast<std::ptrdiff_t>(i),
                              words.begin() + static_cast<std::ptrdiff_t>(i + word_count));
    if (op == spv::OpFMul || op == spv::OpVectorTimesScalar ||
        (op == spv::OpFNegate && products.contains(words[i + 3]))) {
      products.insert(words[i + 2]);
    } else if ((op == spv::OpFAdd || op == spv::OpFSub) &&
               (products.contains(words[i + 3]) || products.contains(words[i + 4]))) {
      module.sums_of_products.insert(words[i + 2]);
    }
    i += word_count;
  }
  return module;
}

}  // namespace

REX_TEST_CASE("contracts_only_direct_products decorates only the sums of products",
              "[gpu][shader]") {
  for (bool pixel : {false, true}) {
    for (bool exact_color : {false, true}) {
      CAPTURE(pixel, exact_color);
      rex::test::SPIRVTranslateOptions options;
      options.type = pixel ? rex::xenos::ShaderType::kPixel : rex::xenos::ShaderType::kVertex;
      options.features = rex::gpu::SPIRVShaderTranslator::Features(true);
      options.texture_coordinate_snap = pixel;
      options.host_render_target_exact_color = exact_color;
      const std::vector<u32> ucode =
          pixel ? rex::test::BuildPixelUcode(2, 24) : rex::test::BuildVertexUcode(24, 4);
      const NoContractionModule all = SplitNoContraction(rex::test::TranslateSPIRV(ucode, options));
      options.features->contracts_only_direct_products = true;
      const NoContractionModule direct =
          SplitNoContraction(rex::test::TranslateSPIRV(ucode, options));
      CHECK(direct.other_words == all.other_words);
      std::set<u32> expected;
      std::ranges::set_intersection(all.decorated, all.sums_of_products,
                                    std::inserter(expected, expected.end()));
      CHECK(direct.decorated == expected);
      CHECK(direct.decorated.size() < all.decorated.size());
    }
  }
}

REX_TEST_CASE("texture_coordinate_snap is on by default", "[gpu][texture]") {
  XenosOwner settings;
  CHECK(settings.texture_coordinate_snap.Get());
}

REX_TEST_CASE("texture_coordinate_snap truncates the coordinates to 1/64 of a texel",
              "[gpu][texture]") {
  using rex::xenos::FetchOpDimension;
  // The third coordinate of a cube map is the face.
  for (const auto& [dimension, axis_count] :
       {std::pair(FetchOpDimension::k1D, 1u), std::pair(FetchOpDimension::k2D, 2u),
        std::pair(FetchOpDimension::k3DOrStacked, 3u), std::pair(FetchOpDimension::kCube, 2u)}) {
    CAPTURE(static_cast<int>(dimension));
    const std::vector<u32> words = TranslateCoordinateSnap(true, dimension);
    const std::vector<u32> host = TranslateCoordinateSnap(false, dimension);
    CHECK(CountGLSL(words, GLSLstd450Trunc) == CountGLSL(host, GLSLstd450Trunc) + axis_count);
    // The layers of a stacked texture aren't multiplied by the size.
    CHECK(ConstantMultiples(SPIRVValueGraph(words), 64.0f).size() ==
          axis_count + (dimension == FetchOpDimension::k3DOrStacked ? 1 : 0));
    CHECK(ConstantMultiples(SPIRVValueGraph(host), 64.0f).empty());
  }
}

REX_TEST_CASE("texture_coordinate_snap takes the texels of resolution scaled textures",
              "[gpu][texture][resolution_scale]") {
  const std::vector<u32> words =
      TranslateCoordinateSnap(true, rex::xenos::FetchOpDimension::k2D, 3);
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

REX_TEST_CASE("Cube maps are fetched from 2D arrays of their faces", "[gpu][texture]") {
  const std::vector<u32> words = TranslateCoordinateSnap(true, rex::xenos::FetchOpDimension::kCube);
  const SPIRVValueGraph graph(words);
  // No image has the cube dimension.
  CHECK(graph
            .Results(spv::OpTypeImage,
                     [](const u32* op) { return op[3] == static_cast<u32>(spv::DimCube); })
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
  return graph.Results(spv::OpFMul, [&](const u32* op) {
    return graph.ConstantBits(op[3]) == std::bit_cast<u32>(a) &&
           graph.ConstantBits(op[4]) == std::bit_cast<u32>(b);
  });
}

}  // namespace

REX_TEST_CASE("draw_resolution_scaled_texture_offsets is on by default", "[gpu][texture]") {
  XenosOwner settings;
  CHECK(settings.draw_resolution_scaled_texture_offsets.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false, 2, 2);
  CHECK(translator.IsScaledTextureOffsets());
}

REX_TEST_CASE("Fetch offsets of resolution scaled textures step host texels with the setting",
              "[gpu][texture][resolution_scale]") {
  using rex::xenos::ucode::FetchOpcode;
  constexpr f32 kOffset = 0.5f + 1.5f / 1024.0f;
  const std::vector<u32> scaled = TranslateResolutionScaled(FetchOpcode::kTextureFetch, 2, true);
  const std::vector<u32> unscaled = TranslateResolutionScaled(FetchOpcode::kTextureFetch, 2, false);
  CHECK(SystemConstantAccesses(scaled, "textures_resolution_scaled").size() == 1);
  CHECK(ConstantProducts(SPIRVValueGraph(scaled), kOffset, 0.5f).size() == 1);
  CHECK(SystemConstantAccesses(unscaled, "textures_resolution_scaled").empty());
  CHECK(ConstantProducts(SPIRVValueGraph(unscaled), kOffset, 0.5f).empty());
}

REX_TEST_CASE("getWeights of resolution scaled textures is between host texels with the setting",
              "[gpu][texture][resolution_scale]") {
  using rex::xenos::ucode::FetchOpcode;
  const std::vector<u32> scaled =
      TranslateResolutionScaled(FetchOpcode::kGetTextureWeights, 2, true);
  const std::vector<u32> unscaled =
      TranslateResolutionScaled(FetchOpcode::kGetTextureWeights, 2, false);
  const SPIRVValueGraph graph(scaled);
  CHECK(SystemConstantAccesses(scaled, "textures_resolution_scaled").size() == 1);
  // The size of both axes by the scale.
  CHECK(graph
            .Results(spv::OpFMul,
                     [&](const u32* op) {
                       return graph.ConstantBits(op[4]) == std::bit_cast<u32>(2.0f);
                     })
            .size() == 2);
  CHECK(SystemConstantAccesses(unscaled, "textures_resolution_scaled").empty());
  const SPIRVValueGraph unscaled_graph(unscaled);
  CHECK(unscaled_graph
            .Results(spv::OpFMul,
                     [&](const u32* op) {
                       return unscaled_graph.ConstantBits(op[4]) == std::bit_cast<u32>(2.0f);
                     })
            .empty());
}

REX_TEST_CASE("resolution_scale_param_gen_texel_fraction keeps guest texels without scaled offsets",
              "[gpu][texture][resolution_scale]") {
  const std::vector<u32> ucode = corpus::AssembleExecs({
      corpus::TextureFetch2D(3, 1, 0),
      corpus::Export(kColor0, 3),
  });
  rex::test::SPIRVTranslateOptions options = ParamGenOptions(2);
  options.scaled_texture_offsets = false;
  const std::vector<u32> plain = rex::test::TranslateSPIRV(ucode, options);
  options.resolution_scale_param_gen_texel_fraction = true;
  const std::vector<u32> words = rex::test::TranslateSPIRV(ucode, options);
  CHECK(CountOps(words, spv::OpDPdxCoarse) == CountOps(plain, spv::OpDPdxCoarse));
  CHECK(CountOps(words, spv::OpDPdyCoarse) == CountOps(plain, spv::OpDPdyCoarse));
}

namespace {

/** A tfetch r1, r0, tf0 exported to oC0 or the position, with the mip filter and LOD source. */
struct TriClampUcodeOptions {
  rex::xenos::ShaderType type = rex::xenos::ShaderType::kPixel;
  rex::xenos::FetchOpDimension dimension = rex::xenos::FetchOpDimension::k2D;
  rex::xenos::TextureFilter mip_filter = rex::xenos::TextureFilter::kUseFetchConst;
  bool use_computed_lod = false;
  bool use_register_gradients = false;
  rex::xenos::ucode::FetchOpcode opcode = rex::xenos::ucode::FetchOpcode::kTextureFetch;
};

std::vector<u32> BuildTriClampUcode(const TriClampUcodeOptions& options) {
  namespace detail = rex::test::ucode_corpus_detail;
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) | std::to_underlying(options.opcode);
  fetch.words[1] = (fetch.words[1] & ~(u32{0b11} << 16) & ~(u32{1} << 28)) |
                   (std::to_underlying(options.mip_filter) << 16) |
                   (u32{options.use_computed_lod} << 28);
  fetch.words[2] = (fetch.words[2] & ~(u32{0b11} << 14)) | u32{options.use_register_gradients} |
                   (std::to_underlying(options.dimension) << 14);
  const auto export_register = options.type == rex::xenos::ShaderType::kVertex
                                   ? rex::xenos::ucode::ExportRegister::kVSPosition
                                   : rex::xenos::ucode::ExportRegister::kPSColor0;
  return detail::AssembleExecs({fetch, detail::Export(std::to_underlying(export_register), 1)});
}

std::vector<u32> TranslateTriClamp(const TriClampUcodeOptions& options, bool tri_clamp,
                                   bool register_gradient_aniso = false) {
  rex::test::SPIRVTranslateOptions translate_options;
  translate_options.type = options.type;
  translate_options.texture_tri_clamp = tri_clamp;
  translate_options.register_gradient_aniso = register_gradient_aniso;
  return rex::test::TranslateSPIRV(BuildTriClampUcode(options), translate_options);
}

/** tri_clamp, bits 3:4 of word 5. */
std::set<u32> TriClampFields(const SPIRVValueGraph& graph) {
  return graph.BitFieldExtracts(spv::OpBitFieldUExtract, 3, 2);
}

/** The fetch constant's mip filter, bits 23:24 of word 3. */
std::set<u32> MipFilterFields(const SPIRVValueGraph& graph) {
  return graph.BitFieldExtracts(spv::OpBitFieldUExtract, 23, 2);
}

/** The constituents, as bits, of every vector OpVectorExtractDynamic indexes by a value. */
std::vector<std::vector<u32>> DynamicallyIndexedConstants(const std::vector<u32>& words,
                                                          const std::set<u32>& indices) {
  constexpr u32 kOpConstantComposite = 44;
  const SPIRVValueGraph graph(words);
  std::unordered_map<u32, std::vector<u32>> composites;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if ((words[i] & 0xFFFF) == kOpConstantComposite) {
      std::vector<u32>& constituents = composites[words[i + 2]];
      for (size_t j = i + 3; j < i + (words[i] >> 16); ++j) {
        constituents.push_back(graph.ConstantBits(words[j]).value_or(UINT32_MAX));
      }
    }
  }
  std::vector<std::vector<u32>> vectors;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpVectorExtractDynamic &&
        indices.contains(words[i + 4])) {
      const auto it = composites.find(words[i + 3]);
      vectors.push_back(it != composites.end() ? it->second : std::vector<u32>());
    }
  }
  return vectors;
}

std::vector<u32> FloatBits(const std::array<f32, 4>& values) {
  std::vector<u32> bits;
  bits.reserve(values.size());
  for (f32 value : values) {
    bits.push_back(std::bit_cast<u32>(value));
  }
  return bits;
}

}  // namespace

REX_TEST_CASE("texture_tri_clamp is off by default", "[gpu][texture]") {
  XenosOwner settings;
  CHECK_FALSE(settings.texture_tri_clamp.Get());
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true), true,
                                             true, false);
  CHECK_FALSE(translator.IsTextureTriClamp());
}

REX_TEST_CASE("texture_tri_clamp remaps an explicit LOD by the tri_clamp of word 5",
              "[gpu][texture]") {
  // An explicit LOD in a pixel shader, and a vertex shader's computed LOD of zero gradients.
  TriClampUcodeOptions pixel;
  TriClampUcodeOptions vertex;
  vertex.type = rex::xenos::ShaderType::kVertex;
  vertex.use_computed_lod = true;
  for (const TriClampUcodeOptions& options : {pixel, vertex}) {
    CAPTURE(std::to_underlying(options.type));
    const std::vector<u32> host = TranslateTriClamp(options, false);
    const std::vector<u32> words = TranslateTriClamp(options, true);
    const SPIRVValueGraph host_graph(host);
    const SPIRVValueGraph graph(words);
    CHECK(TriClampFields(host_graph).empty());
    CHECK(MipFilterFields(host_graph).empty());
    const std::set<u32> tri_clamp = TriClampFields(graph);
    const std::set<u32> mip_filter = MipFilterFields(graph);
    REQUIRE(tri_clamp.size() == 1);
    REQUIRE(mip_filter.size() == 1);
    // The scale and offset of the fraction, by the tri_clamp.
    const std::vector<std::vector<u32>> remaps = DynamicallyIndexedConstants(words, tri_clamp);
    REQUIRE(remaps.size() == 2);
    CHECK(remaps[0] == FloatBits(rex::gpu::kTextureTriClampScales));
    CHECK(remaps[1] == FloatBits(rex::gpu::kTextureTriClampOffsets));
    const std::vector<std::pair<u32, u32>> samples = SampleCoordinatesAndLODs(words);
    REQUIRE(!samples.empty());
    for (const auto& [coordinates, lod] : samples) {
      CHECK(graph.DependsOn(lod, tri_clamp));
      CHECK(graph.DependsOn(lod, mip_filter));
    }
    const std::vector<std::pair<u32, u32>> host_samples = SampleCoordinatesAndLODs(host);
    CHECK(host_samples.size() == samples.size());
  }
}

REX_TEST_CASE("A linear mip filter of the instruction takes no mip filter from word 3",
              "[gpu][texture]") {
  TriClampUcodeOptions options;
  options.mip_filter = rex::xenos::TextureFilter::kLinear;
  const std::vector<u32> words = TranslateTriClamp(options, true);
  const SPIRVValueGraph graph(words);
  const std::set<u32> tri_clamp = TriClampFields(graph);
  REQUIRE(tri_clamp.size() == 1);
  CHECK(MipFilterFields(graph).empty());
  const std::vector<std::pair<u32, u32>> samples = SampleCoordinatesAndLODs(words);
  REQUIRE(!samples.empty());
  for (const auto& [coordinates, lod] : samples) {
    CHECK(graph.DependsOn(lod, tri_clamp));
  }
}

REX_TEST_CASE("texture_tri_clamp leaves fetches whose mip filter is point or base map",
              "[gpu][texture]") {
  for (const auto mip_filter :
       {rex::xenos::TextureFilter::kPoint, rex::xenos::TextureFilter::kBaseMap}) {
    for (const bool use_computed_lod : {false, true}) {
      CAPTURE(std::to_underlying(mip_filter), use_computed_lod);
      TriClampUcodeOptions options;
      options.mip_filter = mip_filter;
      options.use_computed_lod = use_computed_lod;
      CHECK(TranslateTriClamp(options, true) == TranslateTriClamp(options, false));
    }
  }
}

REX_TEST_CASE("texture_tri_clamp remaps the LOD of the register gradient anisotropic taps",
              "[gpu][texture]") {
  TriClampUcodeOptions options;
  options.use_computed_lod = true;
  options.use_register_gradients = true;
  const std::vector<u32> host = TranslateTriClamp(options, false, true);
  const std::vector<u32> words = TranslateTriClamp(options, true, true);
  CHECK(TriClampFields(SPIRVValueGraph(host)).empty());
  const SPIRVValueGraph graph(words);
  const std::set<u32> tri_clamp = TriClampFields(graph);
  REQUIRE(tri_clamp.size() == 1);
  const std::vector<std::pair<u32, u32>> samples = SampleCoordinatesAndLODs(words);
  REQUIRE(!samples.empty());
  for (const auto& [coordinates, lod] : samples) {
    CHECK(graph.DependsOn(lod, tri_clamp));
    // The taps along the major axis keep their coordinates.
    CHECK_FALSE(graph.DependsOn(coordinates, tri_clamp));
  }
}

namespace {

/** The OpImageQueryLod results. */
std::set<u32> LODQueries(const SPIRVValueGraph& graph) {
  return graph.Results(spv::OpImageQueryLod, [](const u32*) { return true; });
}

/** The size of a 2D texture, bits 0:12 and 13:25 of word 2. */
std::set<u32> Size2DFields(const SPIRVValueGraph& graph) {
  std::set<u32> fields = graph.BitFieldExtracts(spv::OpBitFieldUExtract, 0, 13);
  fields.merge(graph.BitFieldExtracts(spv::OpBitFieldUExtract, 13, 13));
  return fields;
}

}  // namespace

REX_TEST_CASE("texture_tri_clamp scales implicit gradients to the queried LOD's threshold",
              "[gpu][texture]") {
  TriClampUcodeOptions options;
  options.use_computed_lod = true;
  const std::vector<u32> host = TranslateTriClamp(options, false);
  const std::vector<u32> words = TranslateTriClamp(options, true);
  // The LOD of the unsigned or the signed image.
  CHECK(CountOp(words, spv::OpImageQueryLod) == CountOp(host, spv::OpImageQueryLod) + 2);
  const SPIRVValueGraph graph(words);
  const std::set<u32> tri_clamp = TriClampFields(graph);
  REQUIRE(tri_clamp.size() == 1);
  const std::set<u32> mip_filter = MipFilterFields(graph);
  REQUIRE(mip_filter.size() == 1);
  const std::set<u32> queries = LODQueries(graph);
  REQUIRE(queries.size() == 2);
  // The isotropic LOD in texels and the exponent biases move the queried LOD.
  const std::set<u32> size = Size2DFields(graph);
  CHECK(size.size() == 2);
  const std::set<u32> exp_adjust_h = graph.BitFieldExtracts(spv::OpBitFieldSExtract, 22, 5);
  const std::set<u32> exp_adjust_v = graph.BitFieldExtracts(spv::OpBitFieldSExtract, 27, 5);
  REQUIRE(exp_adjust_h.size() == 1);
  REQUIRE(exp_adjust_v.size() == 1);
  const std::vector<std::pair<u32, u32>> gradients = SampleGradients(words);
  REQUIRE(!gradients.empty());
  CHECK(gradients.size() == SampleGradients(host).size());
  for (const auto& [x, y] : gradients) {
    for (const u32 gradient : {x, y}) {
      CHECK(graph.DependsOn(gradient, tri_clamp));
      CHECK(graph.DependsOn(gradient, mip_filter));
      CHECK(graph.DependsOn(gradient, queries));
      CHECK(graph.DependsOn(gradient, size));
      CHECK(graph.DependsOn(gradient, exp_adjust_h));
      CHECK(graph.DependsOn(gradient, exp_adjust_v));
    }
  }
  // Without the threshold, the gradients keep their scale of 1.
  const std::set<u32> unscaled = graph.Results(spv::OpPhi, [&](const u32* phi) {
    return graph.ConstantBits(phi[5]) == std::bit_cast<u32>(1.0f);
  });
  CHECK(unscaled.size() == 1);
}

REX_TEST_CASE("texture_tri_clamp scales register gradients to their isotropic LOD's threshold",
              "[gpu][texture]") {
  for (const auto type : {rex::xenos::ShaderType::kPixel, rex::xenos::ShaderType::kVertex}) {
    CAPTURE(std::to_underlying(type));
    TriClampUcodeOptions options;
    options.type = type;
    options.use_computed_lod = true;
    options.use_register_gradients = true;
    const std::vector<u32> host = TranslateTriClamp(options, false);
    const std::vector<u32> words = TranslateTriClamp(options, true);
    CHECK(CountOp(words, spv::OpImageQueryLod) == 0);
    const SPIRVValueGraph host_graph(host);
    const SPIRVValueGraph graph(words);
    const std::set<u32> tri_clamp = TriClampFields(graph);
    REQUIRE(tri_clamp.size() == 1);
    const std::set<u32> size = Size2DFields(graph);
    CHECK(size.size() == 2);
    const std::set<u32> gradient_h = {graph.Named("xe_var_tfetch_gradients_h")};
    const std::set<u32> gradient_v = {graph.Named("xe_var_tfetch_gradients_v")};
    const std::vector<std::pair<u32, u32>> gradients = SampleGradients(words);
    REQUIRE(!gradients.empty());
    for (const auto& [x, y] : gradients) {
      for (const u32 gradient : {x, y}) {
        CHECK(graph.DependsOn(gradient, tri_clamp));
        CHECK(graph.DependsOn(gradient, size));
        // The LOD is that of the longer gradient.
        CHECK(graph.DependsOn(gradient, gradient_h));
        CHECK(graph.DependsOn(gradient, gradient_v));
      }
    }
    for (const auto& [x, y] : SampleGradients(host)) {
      CHECK_FALSE(host_graph.DependsOn(x, {host_graph.Named("xe_var_tfetch_gradients_v")}));
      CHECK_FALSE(host_graph.DependsOn(x, Size2DFields(host_graph)));
    }
  }
}

REX_TEST_CASE("texture_tri_clamp scales the gradients of every fetch dimension", "[gpu][texture]") {
  using rex::xenos::FetchOpDimension;
  struct Case {
    FetchOpDimension dimension;
    bool use_register_gradients;
    u32 queries;
  };
  // 3D and stacked textures query each image, and cube maps take the gradients within the faces.
  const Case cases[] = {
      {FetchOpDimension::k1D, false, 2},          {FetchOpDimension::k1D, true, 0},
      {FetchOpDimension::k3DOrStacked, false, 4}, {FetchOpDimension::k3DOrStacked, true, 0},
      {FetchOpDimension::kCube, false, 0},        {FetchOpDimension::kCube, true, 0},
  };
  for (const Case& c : cases) {
    CAPTURE(std::to_underlying(c.dimension), c.use_register_gradients);
    TriClampUcodeOptions options;
    options.dimension = c.dimension;
    options.use_computed_lod = true;
    options.use_register_gradients = c.use_register_gradients;
    const std::vector<u32> host = TranslateTriClamp(options, false);
    const std::vector<u32> words = TranslateTriClamp(options, true);
    CHECK(CountOp(words, spv::OpImageQueryLod) == CountOp(host, spv::OpImageQueryLod) + c.queries);
    const SPIRVValueGraph graph(words);
    const std::set<u32> tri_clamp = TriClampFields(graph);
    REQUIRE(tri_clamp.size() == 1);
    const std::vector<std::pair<u32, u32>> gradients = SampleGradients(words);
    REQUIRE(!gradients.empty());
    for (const auto& [x, y] : gradients) {
      CHECK(graph.DependsOn(x, tri_clamp));
      CHECK(graph.DependsOn(y, tri_clamp));
    }
  }
}

REX_TEST_CASE("getCompTexLOD translates the same with texture_tri_clamp", "[gpu][texture]") {
  for (const auto dimension :
       {rex::xenos::FetchOpDimension::k2D, rex::xenos::FetchOpDimension::k3DOrStacked,
        rex::xenos::FetchOpDimension::kCube}) {
    CAPTURE(std::to_underlying(dimension));
    TriClampUcodeOptions options;
    options.dimension = dimension;
    options.use_computed_lod = true;
    options.opcode = rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD;
    const std::vector<u32> host = TranslateTriClamp(options, false);
    CHECK(TranslateTriClamp(options, true) == host);
    CHECK((CountOp(host, spv::OpImageQueryLod) == 0) ==
          (dimension == rex::xenos::FetchOpDimension::kCube));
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
    count += (words[i] & 0xFFFFu) == spv::OpMemberDecorate && words[i + 3] == decoration;
    i += word_count;
  }
  return count;
}

}  // namespace

REX_TEST_CASE("A SPIR-V memexport shader translates without store support",
              "[gpu][shader][memexport]") {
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
      CHECK(CountMemberDecorations(words, spv::DecorationNonWritable) == 1);
      CHECK(CheckPhis(words).undominated_incoming == 0);
    }
  }
}

REX_TEST_CASE("A SPIR-V memexport vertex shader as compute skips its position export",
              "[gpu][shader][memexport]") {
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
    if (opcode == spv::OpEntryPoint) {
      execution_model = words[i + 1];
    } else if (opcode == spv::OpVariable && words[i + 3] == spv::StorageClassOutput) {
      ++output_variables;
    }
    i += word_count;
  }
  CHECK(execution_model == spv::ExecutionModelGLCompute);
  CHECK(output_variables == 0);
  CHECK(CheckPhis(words).undominated_incoming == 0);
}
