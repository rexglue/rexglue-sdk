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
  if (instr.is_mini_fetch) {
    Refuse("mini fetch");
    return;
  }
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

  const u32 key = (static_cast<u32>(element->usage) << 8) | element->usage_index;
  InputUse& use = inputs_used_[key];
  use.binding = binding;
  use.name = std::format("i{}{}", stem, element->usage_index);

  std::string value = use.name;
  if (!binding->wrapper.empty()) {
    value = ReplaceAll(ReplaceAll(binding->wrapper, "{value}", use.name), "{index}",
                       std::to_string(element->usage_index));
  } else if (binding->type.rfind("uint", 0) == 0 || binding->type.rfind("int", 0) == 0) {
    value = std::format("asfloat({})", use.name);
  }

  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, value);
  EndInstructionPredicate(instr.is_predicated);
}

void HlslShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  ++instruction_address_;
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
  if (attributes.use_register_lod) {
    Refuse("texture fetch with register LOD");
    return;
  }
  if (attributes.use_register_gradients) {
    Refuse("texture fetch with register gradients");
    return;
  }

  u32 dimension_index = 0;
  u32 coordinate_count = 2;
  switch (instr.dimension) {
    case xenos::FetchOpDimension::k1D:
      Refuse("1D texture fetch");
      return;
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
  const std::string coordinate = GetOperand(instr.operands[0], coordinate_count);
  const std::string resource = std::format("{}_Texture{}DescriptorIndex", name,
                                           dimension_index == 0   ? "2D"
                                           : dimension_index == 1 ? "3D"
                                                                  : "Cube");
  const std::string sampler = std::format("{}_SamplerDescriptorIndex", name);

  std::string expression;
  if (dimension_index == 2) {
    uses_cube_ = true;
    expression = std::format("tfetchCube({}, {}, {}, cubeMapData)", resource, sampler, coordinate);
  } else {
    const char* function = is_fetch ? (dimension_index == 0 ? "tfetch2D" : "tfetch3D")
                                    : (dimension_index == 0 ? "getWeights2D" : "getWeights3D");
    const std::string offset =
        dimension_index == 0
            ? std::format("float2({}, {})", FormatFloat(attributes.offset_x),
                          FormatFloat(attributes.offset_y))
            : std::format("float3({}, {}, {})", FormatFloat(attributes.offset_x),
                          FormatFloat(attributes.offset_y), FormatFloat(attributes.offset_z));
    expression = std::format("{}({}, {}, {}, {})", function, resource, sampler, coordinate, offset);
  }

  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, expression);
  EndInstructionPredicate(instr.is_predicated);
}

}  // namespace rex::gpu
