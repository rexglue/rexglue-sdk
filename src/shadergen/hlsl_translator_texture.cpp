/**
 * @file        shadergen/hlsl_translator_texture.cpp
 * @brief       Texture fetches of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <format>
#include <utility>

#include "shadergen/hlsl_translator.h"

namespace rex::gpu {

namespace {

/** The names of the instructions that read one data dimension. */
struct FetchForm {
  /** The end of the names of the functions of the reference header. */
  std::string_view function;
  /** The table of the descriptor index, its number in the shared block and the end of its name. */
  u32 table;
  std::string_view index_name;
  u32 axis_count;
  /** What follows the coordinate in a vector of three gradients. */
  std::string_view padding;
};

FetchForm GetFetchForm(xenos::FetchOpDimension dimension) {
  switch (dimension) {
    case xenos::FetchOpDimension::k1D:
      return {"1D", 0, "Texture2DDescriptorIndex", 1, ", 0.0, 0.0"};
    case xenos::FetchOpDimension::k2D:
      return {"2D", 0, "Texture2DDescriptorIndex", 2, ", 0.0"};
    case xenos::FetchOpDimension::k3DOrStacked:
      return {"3D", 1, "Texture3DDescriptorIndex", 3, ""};
    case xenos::FetchOpDimension::kCube:
      return {"Cube", 2, "TextureCubeDescriptorIndex", 3, ""};
  }
  return {};
}

}  // namespace

void HLSLShaderTranslator::ForgetCompareTaps(u32 register_index, u32 component_mask) {
  if (compare_taps_.empty()) {
    return;
  }
  for (u32 i = 0; i < 4; ++i) {
    if (component_mask & (1u << i)) {
      compare_taps_.erase(register_index * 4 + i);
    }
  }
}

void HLSLShaderTranslator::ForgetAllCompareTaps() {
  compare_taps_.clear();
}

void HLSLShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  ++instruction_address_;
  TrackVertexIndexWrite(instr.result);
  using xenos::ucode::FetchOpcode;
  // The console keeps these registers for each vertex or pixel, and later fetches read them.
  const auto set_register = [&](const std::string& line) {
    BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
    Line(line);
    EndInstructionPredicate(instr.is_predicated);
  };
  switch (instr.opcode) {
    case FetchOpcode::kSetTextureLOD:
      uses_register_lod_ = true;
      set_register(
          std::format("tfetchLOD = asuint({});", GetOperandComponent(instr.operands[0], 0)));
      return;
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      uses_register_gradients_ = true;
      set_register(std::format("{} = asuint({});",
                               instr.opcode == FetchOpcode::kSetTextureGradientsHorz
                                   ? "tfetchGradientH"
                                   : "tfetchGradientV",
                               GetOperand(instr.operands[0], 3)));
      return;
    case FetchOpcode::kGetTextureGradients:
      EmitTextureGradients(instr);
      return;
    case FetchOpcode::kTextureFetch:
    case FetchOpcode::kGetTextureWeights:
    case FetchOpcode::kGetTextureComputedLOD:
      break;
    default:
      Refuse(std::format("texture fetch operation {}", instr.opcode_name));
      return;
  }
  const bool is_fetch = instr.opcode == FetchOpcode::kTextureFetch;
  const auto& attributes = instr.attributes;
  if (instr.opcode == FetchOpcode::kGetTextureComputedLOD && !attributes.use_computed_lod) {
    Refuse("getCompTexLOD without the computed LOD");
    return;
  }
  const FetchForm form = GetFetchForm(instr.dimension);
  const u32 fetch_constant = instr.operands[1].storage_index;
  const u32 slot_count = layout_.descriptor_table_bytes / 4;
  if (fetch_constant >= slot_count) {
    Refuse(std::format(
        "texture fetch from fetch constant {}, the descriptor tables hold slots 0 to {}",
        fetch_constant, slot_count - 1));
    return;
  }
  reads_texture_fetch_constants_ = true;
  const u32 fetch_slot_count = xenos::GetTextureFetchSlotCount(layout_);
  if (layout_.FindSharedConstant(xenos::kTextureFetchConstantsName) &&
      fetch_constant >= fetch_slot_count) {
    Refuse(
        std::format("texture fetch from fetch constant {}, the shared constant {} holds {} slots",
                    fetch_constant, xenos::kTextureFetchConstantsName, fetch_slot_count));
    return;
  }

  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }

  uses_texture_functions_ = true;
  const std::string coordinate = GetOperand(instr.operands[0], form.axis_count);
  std::string gradients = "rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u))";
  std::string quad_gradients;
  if (attributes.use_computed_lod && attributes.use_register_gradients) {
    uses_register_gradients_ = true;
    gradients = "rexMakeGradients(tfetchGradientH, tfetchGradientV)";
  } else if (attributes.use_computed_lod && is_pixel_) {
    gradients = "fetchGradients";
    quad_gradients = std::format(
        "rexGradients fetchGradients = rexGetQuadGradients(asuint(float3({}{})), iPos.xy, {});",
        coordinate, form.padding, instr.dimension == xenos::FetchOpDimension::kCube);
  }
  const std::string fetch = std::format("REX_TEXTURE_FETCH({})", fetch_constant);
  std::string resource;
  std::string expression;
  if (instr.opcode == FetchOpcode::kGetTextureComputedLOD) {
    expression = std::format("getCompTexLOD{}({}, {})", form.function, fetch, gradients);
  } else {
    const std::string arguments = GetFetchArguments(instr, fetch, coordinate, gradients);
    if (is_fetch) {
      const std::string name = GetSamplerName(fetch_constant);
      samplers_used_[fetch_constant].dimensions[form.table] = true;
      resource = std::format("{}_{}", name, form.index_name);
      expression = std::format("tfetch{}({}, {}_SamplerDescriptorIndex, {})", form.function,
                               resource, name, arguments);
    } else {
      expression = std::format("getWeights{}({})", form.function, arguments);
    }
  }

  // A fetch from the sampler of a compare rule keeps its coordinate. The coordinate is saved before
  // the fetch, because the shader can write the fetched value over the register it came from.
  u32 rule_index = 0;
  bool is_tap = false;
  if (is_fetch && instr.dimension == xenos::FetchOpDimension::k2D &&
      !attributes.unnormalized_coordinates && !instr.is_predicated && !exec_is_predicated_ &&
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

  // Every pixel of the quad runs the derivatives, whatever its predicate is.
  if (!quad_gradients.empty()) {
    Line("{");
    ++indent_;
    Line(quad_gradients);
  }
  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, expression);
  EndInstructionPredicate(instr.is_predicated);
  if (!quad_gradients.empty()) {
    CloseBlock();
  }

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

std::string HLSLShaderTranslator::GetFetchArguments(const ParsedTextureFetchInstruction& instr,
                                                    const std::string& fetch,
                                                    const std::string& coordinate,
                                                    const std::string& gradients) {
  const auto& attributes = instr.attributes;
  // The fields of the instruction as it holds them, in halves of a texel and in 16ths of a level.
  const auto get_field = [](f32 value, f32 scale) {
    return static_cast<u32>(static_cast<i32>(value * scale));
  };
  const u32 offset_x = get_field(attributes.offset_x, 2.0f);
  const u32 offset_y = get_field(attributes.offset_y, 2.0f);
  std::string offset = std::format("{}u", offset_x);
  std::string volume_filters;
  if (instr.dimension == xenos::FetchOpDimension::k2D) {
    offset = std::format("uint2({}u, {}u)", offset_x, offset_y);
  } else if (instr.dimension != xenos::FetchOpDimension::k1D) {
    offset = std::format("uint3({}u, {}u, {}u)", offset_x, offset_y,
                         get_field(attributes.offset_z, 2.0f));
  }
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
    volume_filters = std::format(", uint2({}u, {}u)", static_cast<u32>(attributes.vol_mag_filter),
                                 static_cast<u32>(attributes.vol_min_filter));
  }
  uses_register_lod_ |= attributes.use_register_lod;
  return std::format(
      "{}, {}, {}, {}, uint4({}u, {}u, {}u, {}u){}, {}, {}, {}, {}, {}u", fetch, coordinate,
      attributes.unnormalized_coordinates, offset, static_cast<u32>(attributes.mag_filter),
      static_cast<u32>(attributes.min_filter), static_cast<u32>(attributes.mip_filter),
      static_cast<u32>(attributes.aniso_filter), volume_filters, attributes.use_computed_lod,
      gradients, attributes.use_register_lod, attributes.use_register_lod ? "tfetchLOD" : "0u",
      get_field(attributes.lod_bias, 16.0f));
}

void HLSLShaderTranslator::EmitTextureGradients(const ParsedTextureFetchInstruction& instr) {
  if (!is_pixel_) {
    Refuse("getGradients in a vertex shader");
    return;
  }
  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }
  uses_texture_functions_ = true;
  // Every pixel of the quad runs the derivatives, whatever its predicate is.
  Line("{");
  ++indent_;
  Line(std::format("float4 fetchGradients = getGradients({}, iPos.xy, {});",
                   GetOperand(instr.operands[0], 2),
                   instr.dimension == xenos::FetchOpDimension::kCube));
  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, "fetchGradients");
  EndInstructionPredicate(instr.is_predicated);
  CloseBlock();
  if (instr.result.storage_target == InstructionStorageTarget::kRegister) {
    ForgetCompareTaps(instr.result.storage_index, instr.result.GetUsedWriteMask());
  }
}

bool HLSLShaderTranslator::TryEmitCompareFetch(const ParsedALUInstruction& instr) {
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
