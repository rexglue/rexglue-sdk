/**
 * @file        xenos/shader/hlsl_translator_fetch.cpp
 * @brief       Vertex and texture fetches of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>

#include "xenos/shader/hlsl_translator.h"

namespace rex::gpu {

namespace {

std::string ReplaceAll(std::string text, std::string_view from, const std::string& to) {
  size_t position = 0;
  while ((position = text.find(from, position)) != std::string::npos) {
    text.replace(position, from.size(), to);
    position += to.size();
  }
  return text;
}

}  // namespace

void HlslShaderTranslator::ProcessVertexFetchInstruction(
    const ParsedVertexFetchInstruction& instr) {
  const u32 address = instruction_address_++;
  // A mini fetch reads another part of the vertex the full fetch before it addresses. The container
  // gives it a vertex element of its own, so it binds to its usage's host input like a full fetch.
  const auto elements = container_.GetVertexElements();
  const auto element = std::find_if(
      elements.begin(), elements.end(),
      [&](const xenos::ShaderVertexElement& candidate) { return candidate.address == address; });
  if (element == elements.end()) {
    Refuse(std::format("the vertex fetch at instruction {} has no vertex element", address));
    return;
  }
  // A fetch whose result nothing reads is not emitted.
  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }
  std::string_view semantic;
  std::string_view stem;
  xenos::GetUsageNames(element->usage, semantic, stem);
  const xenos::VertexInputBinding* binding =
      layout_.FindVertexInput(hash_, element->usage, element->usage_index);
  if (!binding) {
    Refuse(std::format("the layout has no vertex input for {}{}", stem, element->usage_index));
    return;
  }

  if (auto checked = xenos::CheckVertexInput(*binding); !checked) {
    Refuse(std::format("the vertex input {}{} of the layout: {}", stem, element->usage_index,
                       checked.error().message));
    return;
  }

  const u32 key = (static_cast<u32>(element->usage) << 8) | element->usage_index;
  InputUse& use = inputs_used_[key];
  use.binding = binding;
  use.name = std::format("i{}{}", stem, element->usage_index);

  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  std::string value = GetVertexElementValue(*binding, use.name, address, instr.attributes);
  if (!binding->wrapper.empty()) {
    value = ReplaceAll(ReplaceAll(binding->wrapper, "{value}", value), "{index}",
                       std::to_string(element->usage_index));
  }
  StoreResult(instr.result, value);
  EndInstructionPredicate(instr.is_predicated);
  if (instr.result.storage_target == InstructionStorageTarget::kRegister) {
    ForgetCompareTaps(instr.result.storage_index, instr.result.GetUsedWriteMask());
  }
}

std::string HlslShaderTranslator::GetVertexElementValue(
    const xenos::VertexInputBinding& binding, const std::string& input, u32 address,
    const ParsedVertexFetchInstruction::Attributes& attributes) {
  const u32 count = xenos::GetVertexInputComponentCount(binding);
  const u32 bits = xenos::GetVertexInputComponentBits(binding);
  const std::string float_type = count == 1 ? "float" : std::format("float{}", count);
  const auto number = [](double value) { return std::format("{:.9e}", value); };

  std::string converted = input;
  const xenos::VertexInputClass type = xenos::GetVertexInputClass(binding);
  if (type == xenos::VertexInputClass::kUnsignedInteger ||
      type == xenos::VertexInputClass::kSignedInteger ||
      type == xenos::VertexInputClass::kSignedNormalized) {
    converted = std::format("(({}){})", float_type, input);
  }
  if (type == xenos::VertexInputClass::kSignedNormalized) {
    if (attributes.signed_rf_mode == xenos::SignedRepeatingFractionMode::kZeroClampMinusOne) {
      const double scale = 1.0 / static_cast<double>((u64{1} << (bits - 1)) - 1);
      converted = std::format("({} * {})", converted, number(static_cast<f32>(scale)));
      if (bits < 32) {
        converted = std::format("max({}, -1.0)", converted);
      }
    } else {
      const double zero = 1.0 / static_cast<double>((u64{1} << bits) - 1);
      converted = std::format("({} * {} + {})", converted, number(static_cast<f32>(2.0 * zero)),
                              number(static_cast<f32>(zero)));
    }
  }
  if (attributes.exp_adjust) {
    converted = std::format("({} * {})", converted, number(std::ldexp(1.0, attributes.exp_adjust)));
  }

  const std::string selectors = xenos::GetVertexInputSelectors(binding);
  if (count == 4 && selectors == "xyzw") {
    return converted;
  }
  const std::string element = std::format("element{}", address);
  Line(std::format("const {} {} = {};", float_type, element, converted));
  std::string components;
  for (const char selector : selectors) {
    components += components.empty() ? "" : ", ";
    components += selector == '0'   ? "0.0"
                  : selector == '1' ? "1.0"
                                    : std::format("{}.{}", element, selector);
  }
  return std::format("float4({})", components);
}

void HlslShaderTranslator::ForgetCompareTaps(u32 register_index, u32 component_mask) {
  if (compare_taps_.empty()) {
    return;
  }
  for (u32 i = 0; i < 4; ++i) {
    if (component_mask & (1u << i)) {
      compare_taps_.erase(register_index * 4 + i);
    }
  }
}

void HlslShaderTranslator::ForgetAllCompareTaps() {
  compare_taps_.clear();
}

void HlslShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  ++instruction_address_;
  // setTexLOD writes the LOD register, which a later fetch with UseRegisterLOD reads, as in Xenia.
  if (instr.opcode == xenos::ucode::FetchOpcode::kSetTextureLOD) {
    uses_register_lod_ = true;
    BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
    Line(std::format("tfetchLOD = {};", GetOperandComponent(instr.operands[0], 0)));
    EndInstructionPredicate(instr.is_predicated);
    return;
  }
  const bool is_fetch = instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch;
  const bool is_weights = instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights;
  if (!is_fetch && !is_weights) {
    Refuse(std::format("texture fetch operation {}", instr.opcode_name));
    return;
  }
  const auto& attributes = instr.attributes;
  if (attributes.unnormalized_coordinates) {
    Refuse("texture fetch with unnormalized coordinates");
    return;
  }
  if (attributes.use_register_gradients) {
    Refuse("texture fetch with register gradients");
    return;
  }
  const u32 slot_count = layout_.descriptor_table_bytes / 4;
  if (instr.operands[1].storage_index >= slot_count) {
    Refuse(std::format(
        "texture fetch from fetch constant {}, the descriptor tables hold slots 0 to {}",
        instr.operands[1].storage_index, slot_count - 1));
    return;
  }

  // A 1D texture is a 2D texture of height 1, as Xenia binds it, so it reads the 2D table.
  u32 dimension_index = 0;
  u32 coordinate_count = 2;
  bool is_1d = false;
  switch (instr.dimension) {
    case xenos::FetchOpDimension::k1D:
      is_1d = true;
      coordinate_count = 1;
      break;
    case xenos::FetchOpDimension::k2D:
      break;
    case xenos::FetchOpDimension::k3DOrStacked:
      dimension_index = 1;
      coordinate_count = 3;
      break;
    case xenos::FetchOpDimension::kCube:
      dimension_index = 2;
      coordinate_count = 3;
      if (is_weights) {
        Refuse("getWeights on a cube texture");
        return;
      }
      break;
  }

  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }

  const std::string name = GetSamplerName(instr.operands[1].storage_index);
  samplers_used_[instr.operands[1].storage_index].dimensions[dimension_index] = true;
  std::string coordinate = GetOperand(instr.operands[0], coordinate_count);
  if (is_1d) {
    coordinate = std::format("float2({}, 0.0)", coordinate);
  }
  const std::string resource = std::format("{}_Texture{}DescriptorIndex", name,
                                           dimension_index == 0   ? "2D"
                                           : dimension_index == 1 ? "3D"
                                                                  : "Cube");
  const std::string sampler = std::format("{}_SamplerDescriptorIndex", name);

  // The LOD, as Xenia chooses it. A pixel shader that asks for the computed LOD gets it, with the
  // LOD register and the instruction's bias added as a bias. Any other fetch samples at an explicit
  // LOD of the register and the bias. The bias of the fetch constant is the host sampler's.
  const bool computed_lod = attributes.use_computed_lod && is_pixel_;
  std::string lod;
  if (attributes.use_register_lod) {
    lod = "tfetchLOD";
  }
  if (attributes.lod_bias != 0.0f) {
    lod += (lod.empty() ? "" : " + ") + FormatFloat(attributes.lod_bias);
  }
  std::string lod_suffix;
  if (is_fetch && !computed_lod) {
    lod_suffix = "Lod";
    if (lod.empty()) {
      lod = "0.0";
    }
  } else if (is_fetch && !lod.empty()) {
    lod_suffix = "Bias";
  }
  const std::string lod_argument = lod_suffix.empty() ? "" : ", " + lod;
  uses_register_lod_ |= attributes.use_register_lod && !lod_suffix.empty();

  std::string expression;
  if (dimension_index == 2) {
    uses_cube_ = true;
    expression = std::format("tfetchCube{}({}, {}, {}, cubeMapData{})", lod_suffix, resource,
                             sampler, coordinate, lod_argument);
  } else {
    const char* function = is_fetch ? (dimension_index == 0 ? "tfetch2D" : "tfetch3D")
                                    : (dimension_index == 0 ? "getWeights2D" : "getWeights3D");
    std::string offset =
        dimension_index == 0
            ? std::format("float2({}, {})", FormatFloat(attributes.offset_x),
                          FormatFloat(is_1d ? 0.0f : attributes.offset_y))
            : std::format("float3({}, {}, {})", FormatFloat(attributes.offset_x),
                          FormatFloat(attributes.offset_y), FormatFloat(attributes.offset_z));
    expression = std::format("{}{}({}, {}, {}, {}{})", function, lod_suffix, resource, sampler,
                             coordinate, offset, lod_argument);
    // A 1D texture has weights along x only.
    if (is_1d && is_weights) {
      expression = std::format("float4({}.x, 0.0, 0.0, 0.0)", expression);
    }
  }

  // A fetch from the sampler of a compare rule keeps its coordinate. The coordinate is saved before
  // the fetch, because the shader can write the fetched value over the register it came from.
  u32 rule_index = 0;
  bool is_tap = false;
  if (is_fetch && dimension_index == 0 && !is_1d && !instr.is_predicated && !exec_is_predicated_ &&
      attributes.offset_x == 0.0f && attributes.offset_y == 0.0f &&
      instr.result.storage_target == InstructionStorageTarget::kRegister) {
    for (; rule_index < layout_.compare_fetch.size(); ++rule_index) {
      if (compare_rule_active_[rule_index] &&
          layout_.compare_fetch[rule_index].register_index == instr.result.storage_index) {
        break;
      }
    }
    bool stores_value = false;
    for (u32 i = 0; i < 4; ++i) {
      stores_value |= (instr.result.GetUsedWriteMask() & (1u << i)) &&
                      instr.result.components[i] == SwizzleSource::kX;
    }
    if (rule_index < layout_.compare_fetch.size() && stores_value) {
      if (compare_tap_counts_[rule_index] >= kMaxCompareTaps) {
        ++report_.compare_fetch_skipped[rule_index];
      } else {
        is_tap = true;
        Line(std::format("compareUV{}[{}] = {};", rule_index, compare_tap_counts_[rule_index],
                         coordinate));
      }
    }
  }

  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, expression);
  EndInstructionPredicate(instr.is_predicated);

  if (instr.result.storage_target == InstructionStorageTarget::kRegister) {
    ForgetCompareTaps(instr.result.storage_index, instr.result.GetUsedWriteMask());
    if (is_tap) {
      for (u32 i = 0; i < 4; ++i) {
        if ((instr.result.GetUsedWriteMask() & (1u << i)) &&
            instr.result.components[i] == SwizzleSource::kX) {
          compare_taps_[instr.result.storage_index * 4 + i] = {
              rule_index, compare_tap_counts_[rule_index], resource, exec_condition_};
        }
      }
      ++compare_tap_counts_[rule_index];
    }
  }
}

bool HlslShaderTranslator::TryEmitCompareFetch(const ParsedALUInstruction& instr) {
  if (compare_taps_.empty()) {
    return false;
  }
  const InstructionResult& result = instr.vector_and_constant_result;
  const InstructionOperand& tap_operand = instr.vector_operands[0];
  const InstructionOperand& ref_operand = instr.vector_operands[1];
  const auto is_plain_register = [](const InstructionOperand& operand) {
    return operand.storage_source == InstructionStorageSource::kRegister &&
           operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute &&
           !operand.is_negated && !operand.is_absolute_value;
  };
  if (result.storage_target != InstructionStorageTarget::kRegister ||
      result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      !is_plain_register(tap_operand) || result.storage_index == tap_operand.storage_index) {
    return false;
  }
  if (ref_operand.storage_source == InstructionStorageSource::kRegister &&
      (ref_operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
       result.storage_index == ref_operand.storage_index)) {
    return false;
  }

  // The compare is per component, so the components of the result that something reads decide
  // which components of the operands it needs.
  const u32 mask = layout_.trim_output ? GetLiveMask(result) : result.GetUsedWriteMask();
  u32 needed = 0;
  for (u32 i = 0; i < 4; ++i) {
    if ((mask & (1u << i)) && result.components[i] >= SwizzleSource::kX &&
        result.components[i] <= SwizzleSource::kW) {
      needed |=
          1u << (static_cast<u32>(result.components[i]) - static_cast<u32>(SwizzleSource::kX));
    }
  }
  if (!needed) {
    return false;
  }
  std::array<const CompareTap*, 4> taps = {};
  u32 rule_index = 0;
  bool first = true;
  for (u32 c = 0; c < 4; ++c) {
    if (!(needed & (1u << c))) {
      continue;
    }
    const SwizzleSource source = tap_operand.GetComponent(c);
    if (static_cast<u32>(source) > 3) {
      return false;
    }
    const auto found = compare_taps_.find(tap_operand.storage_index * 4 + static_cast<u32>(source));
    if (found == compare_taps_.end() || (!first && found->second.rule != rule_index)) {
      return false;
    }
    // A tap fetched under a bool constant test holds only in blocks under the same test.
    if (found->second.condition.is_bool && !(found->second.condition == exec_condition_)) {
      return false;
    }
    first = false;
    rule_index = found->second.rule;
    taps[c] = &found->second;
  }

  const xenos::CompareFetchRule& rule = layout_.compare_fetch[rule_index];
  std::string components[4];
  for (u32 c = 0; c < 4; ++c) {
    if (!taps[c]) {
      components[c] = "0.0";
      continue;
    }
    // The tap register stays read, so the fetch that wrote it and its saved coordinate stay.
    (void)GetOperandComponent(tap_operand, c);
    std::string call = ReplaceAll(rule.function, "{texture}", taps[c]->texture);
    call = ReplaceAll(call, "{uv}", std::format("compareUV{}[{}]", rule_index, taps[c]->index));
    call = ReplaceAll(call, "{ref}", GetOperandComponent(ref_operand, c));
    components[c] = std::move(call);
    ++report_.compare_fetch[rule_index];
  }
  Line(std::format("v = float4({}, {}, {}, {});", components[0], components[1], components[2],
                   components[3]));
  return true;
}

}  // namespace rex::gpu
