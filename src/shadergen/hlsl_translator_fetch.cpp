/**
 * @file        shadergen/hlsl_translator_fetch.cpp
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
#include <bit>
#include <cmath>
#include <format>
#include <utility>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_translator.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu {

namespace {

constexpr char kElementComponents[] = "xyzw";

std::string FormatFloatBits(f32 value) {
  return std::format("asfloat(0x{:08X}u)", std::bit_cast<u32>(value));
}

/** The bits of each component of a fixed point vertex format, in component order. */
std::array<u32, 4> GetElementComponentWidths(const xenos::VertexInputBinding& binding) {
  switch (binding.format) {
    case xenos::VertexFormat::k_2_10_10_10:
      return {10, 10, 10, 2};
    case xenos::VertexFormat::k_10_11_11:
      return {11, 11, 10, 0};
    case xenos::VertexFormat::k_11_11_10:
      return {10, 11, 11, 0};
    default:
      break;
  }
  const u32 bits = xenos::GetVertexInputComponentBits(binding);
  return {bits, bits, bits, bits};
}

/** The first bit of each component of a packed vertex format in its 32 bit word. */
std::array<u32, 4> GetPackedComponentOffsets(xenos::VertexFormat format) {
  switch (format) {
    case xenos::VertexFormat::k_10_11_11:
      return {0, 11, 22, 0};
    case xenos::VertexFormat::k_11_11_10:
      return {0, 10, 21, 0};
    default:
      return {0, 10, 20, 30};
  }
}

/**
 * Appends the statements that convert one fixed point component by the steps of
 * fetch::FixedToFloat.
 *
 * @param out Receives the statements, in a block of their own.
 * @param raw The `uint` expression of the component, sign extended when signed.
 * @param result The `float` variable that receives the value.
 * @param width The bits of the component with its sign.
 * @param is_signed The component is signed.
 * @param is_normalized The component is a fraction of its largest value.
 */
void AppendFixedToFloat(std::string& out, const std::string& raw, const std::string& result,
                        u32 width, bool is_signed, bool is_normalized) {
  out += "\t{\n";
  out += std::format("\t\tuint magnitude = {};\n",
                     is_signed ? std::format("(int){0} < 0 ? 0u - {0} : {0}", raw) : raw);
  if (width == 32) {
    out += "\t\tfloat value = (float)(magnitude & ~(magnitude >> 24u));\n";
    if (is_normalized) {
      out += std::format("\t\tvalue = magnitude >= 0x{:08X}u ? 1.0 : value * {};\n",
                         is_signed ? UINT32_C(0x7FFFFFFF) : UINT32_C(0xFFFFFFFF),
                         FormatFloatBits(is_signed ? 0x1.0p-31f : 0x1.0p-32f));
    }
  } else {
    out += "\t\tfloat value = (float)magnitude;\n";
    if (is_normalized) {
      const fetch::NormConstants constants = fetch::GetNormConstants(width - (is_signed ? 1 : 0));
      std::string quotient = std::format("value * {}", FormatFloatBits(constants.scale));
      if (constants.rest_mask) {
        quotient += std::format(" + asfloat(asuint(value) & 0x{:08X}u) * {}", constants.rest_mask,
                                FormatFloatBits(constants.rest_scale));
      }
      out += std::format("\t\tvalue = magnitude >= {}u ? 1.0 : {};\n",
                         static_cast<u32>(constants.max), quotient);
    }
  }
  out += std::format(
      "\t\t{} = {};\n", result,
      is_signed ? std::format("(int){} < 0 ? -value : value", raw) : std::string("value"));
  out += "\t}\n";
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
  has_vertex_fetch_ = true;
  if (!instr.is_mini_fetch) {
    fetch_follows_index_write_ = vertex_index_written_;
    full_fetch_node_ = static_cast<u32>(nodes_.size() - 1);
  }
  TrackVertexIndexWrite(instr.result);
  // A fetch whose result nothing reads is not emitted.
  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }
  const InstructionOperand& index = instr.operands[0];
  if (index.storage_index != 0 ||
      index.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      index.components[0] != SwizzleSource::kX) {
    Refuse("a vertex fetch with an index other than r0.x");
    return;
  }
  if (fetch_follows_index_write_) {
    Refuse("a vertex fetch after a write to r0.x");
    return;
  }
  vertex_fetch_nodes_.insert(full_fetch_node_);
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
  if (instr.attributes.has_data_format) {
    xenos::VertexInputBinding declared;
    declared.format = instr.attributes.data_format;
    declared.is_signed = instr.attributes.is_signed;
    declared.is_integer = instr.attributes.is_integer;
    const auto form = [](const xenos::VertexInputBinding& input) {
      std::string text(xenos::GetVertexFormatName(input.format));
      if (xenos::GetVertexInputClass(input) != xenos::VertexInputClass::kFloat) {
        text += input.is_signed ? " signed" : " unsigned";
        text += input.is_integer ? " integer" : " normalized";
      }
      return text;
    };
    const bool is_float = xenos::GetVertexInputClass(*binding) == xenos::VertexInputClass::kFloat;
    const bool same_flags =
        declared.is_signed == binding->is_signed && declared.is_integer == binding->is_integer;
    if (declared.format != binding->format || (!is_float && !same_flags)) {
      Refuse(
          std::format("the vertex fetch of {}{} reads {}, and its vertex input of the layout is {}",
                      stem, element->usage_index, form(declared), form(*binding)));
      return;
    }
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

std::string HlslShaderTranslator::AddVertexElementFunction(const xenos::VertexInputBinding& binding,
                                                           u32 address, i32 exp_adjust) {
  const u32 count = xenos::GetVertexInputComponentCount(binding);
  const xenos::VertexInputClass type = xenos::GetVertexInputClass(binding);
  const std::string name = std::format("rexVertexElement{}", address);
  const std::string float_type = count == 1 ? "float" : std::format("float{}", count);
  const std::string uint_type = count == 1 ? "uint" : std::format("uint{}", count);
  const auto component = [count](u32 index) {
    return count == 1 ? std::string("raw") : std::format("raw.{}", kElementComponents[index]);
  };

  std::string body;
  std::string results;
  if (type == xenos::VertexInputClass::kFloat) {
    if (xenos::GetVertexInputComponentBits(binding) == 16) {
      std::string decoded;
      for (u32 i = 0; i < count; ++i) {
        decoded +=
            std::format("{}rexFloat16DecodeBits(input.{})", i ? ", " : "", kElementComponents[i]);
      }
      body += std::format("\t{0} raw = {1};\n", uint_type,
                          count == 4 ? std::string("rexFloat16DecodeBits(input)")
                                     : std::format("{}({})", uint_type, decoded));
    } else {
      body += std::format("\t{} raw = asuint(input);\n", uint_type);
    }
    ALUCodeEmitter emitter(body);
    for (u32 i = 0; i < count; ++i) {
      const std::string bits = component(i);
      results += i ? ", " : "";
      results += exp_adjust ? fetch::EmitVertexExponentBias(emitter, bits, exp_adjust) : bits;
    }
    body += std::format("\treturn asfloat({});\n",
                        count == 1 ? results : std::format("{}({})", uint_type, results));
  } else {
    const bool is_signed = type == xenos::VertexInputClass::kSignedInteger ||
                           type == xenos::VertexInputClass::kSignedNormalized;
    const bool is_normalized = type == xenos::VertexInputClass::kUnsignedNormalized ||
                               type == xenos::VertexInputClass::kSignedNormalized;
    const std::array<u32, 4> widths = GetElementComponentWidths(binding);
    if (xenos::IsVertexInputPacked(binding)) {
      const std::array<u32, 4> offsets = GetPackedComponentOffsets(binding.format);
      std::string fields;
      for (u32 i = 0; i < count; ++i) {
        fields += i ? ", " : "";
        fields += is_signed ? std::format("(uint)((int)(input << {}u) >> {})",
                                          32 - offsets[i] - widths[i], 32 - widths[i])
                            : std::format("(input >> {}u) & 0x{:08X}u", offsets[i],
                                          (u32{1} << widths[i]) - 1);
      }
      body += std::format("\t{0} raw = {0}({1});\n", uint_type, fields);
    } else {
      body += std::format("\t{0} raw = ({0})input;\n", uint_type);
    }
    for (u32 i = 0; i < count; ++i) {
      const std::string result(1, kElementComponents[i]);
      body += std::format("\tfloat {};\n", result);
      AppendFixedToFloat(body, component(i), result, widths[i], is_signed, is_normalized);
      if (exp_adjust) {
        body += std::format("\t{} *= {};\n", result, FormatFloatBits(std::ldexp(1.0f, exp_adjust)));
      }
      results += i ? ", " : "";
      results += result;
    }
    body += std::format("\treturn {};\n",
                        count == 1 ? results : std::format("{}({})", float_type, results));
  }
  vertex_functions_ += std::format("{} {}({} input)\n{{\n{}}}\n\n", float_type, name,
                                   xenos::GetVertexInputType(binding), body);
  return name;
}

std::string HlslShaderTranslator::GetVertexElementValue(
    const xenos::VertexInputBinding& binding, const std::string& input, u32 address,
    const ParsedVertexFetchInstruction::Attributes& attributes) {
  const u32 count = xenos::GetVertexInputComponentCount(binding);
  const std::string float_type = count == 1 ? "float" : std::format("float{}", count);
  const xenos::VertexInputClass type = xenos::GetVertexInputClass(binding);
  const bool is_integer = type == xenos::VertexInputClass::kUnsignedInteger ||
                          type == xenos::VertexInputClass::kSignedInteger;
  const std::array<u32, 4> widths = GetElementComponentWidths(binding);

  const bool is_float_32 =
      type == xenos::VertexInputClass::kFloat && xenos::GetVertexInputComponentBits(binding) == 32;
  std::string converted;
  if (is_float_32 && !attributes.exp_adjust) {
    converted = input;
  } else if (is_integer && !xenos::IsVertexInputPacked(binding) && widths[0] < 32) {
    converted = std::format("(({}){})", float_type, input);
    if (attributes.exp_adjust) {
      converted = std::format("({} * {:.9e})", converted, std::ldexp(1.0, attributes.exp_adjust));
    }
  } else {
    converted = std::format(
        "{}({})", AddVertexElementFunction(binding, address, attributes.exp_adjust), input);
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
  TrackVertexIndexWrite(instr.result);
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
  const std::array<std::pair<const char*, bool>, 6> overrides = {{
      {"MagFilter", attributes.mag_filter != xenos::TextureFilter::kUseFetchConst},
      {"MinFilter", attributes.min_filter != xenos::TextureFilter::kUseFetchConst},
      {"MipFilter", attributes.mip_filter != xenos::TextureFilter::kUseFetchConst},
      {"AnisoFilter", attributes.aniso_filter != xenos::AnisoFilter::kUseFetchConst},
      {"VolMagFilter", attributes.vol_mag_filter != xenos::TextureFilter::kUseFetchConst},
      {"VolMinFilter", attributes.vol_min_filter != xenos::TextureFilter::kUseFetchConst},
  }};
  for (const auto& [name, is_set] : overrides) {
    if (is_set) {
      Refuse(std::format("texture fetch with the filter override {} in the instruction", name));
      return;
    }
  }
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
  // LOD of the register and the bias. A vertex shader fetch that asks for the computed LOD leaves
  // the register out. The bias of the fetch constant is the host sampler's.
  const bool computed_lod = attributes.use_computed_lod && is_pixel_;
  const bool reads_register_lod =
      attributes.use_register_lod && (computed_lod || !attributes.use_computed_lod);
  std::string lod;
  if (reads_register_lod) {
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
  uses_register_lod_ |= reads_register_lod && !lod_suffix.empty();

  static constexpr const char* kFetchFunctions[3] = {"tfetch2D", "tfetch3D", "tfetchCube"};
  const char* function = is_fetch               ? kFetchFunctions[dimension_index]
                         : dimension_index == 0 ? "getWeights2D"
                                                : "getWeights3D";
  std::string offset =
      dimension_index == 0
          ? std::format("float2({}, {})", FormatFloat(attributes.offset_x),
                        FormatFloat(is_1d ? 0.0f : attributes.offset_y))
          : std::format("float3({}, {}, {})", FormatFloat(attributes.offset_x),
                        FormatFloat(attributes.offset_y), FormatFloat(attributes.offset_z));
  if (dimension_index == 1) {
    reads_stacked_texture_mask_ = true;
    offset += std::format(", ({} & 0x{:08X}u) != 0u", kStackedTextureMask,
                          u32{1} << instr.operands[1].storage_index);
  }
  std::string expression = std::format("{}{}({}, {}, {}, {}{})", function, lod_suffix, resource,
                                       sampler, coordinate, offset, lod_argument);
  // A 1D texture has weights along x only.
  if (is_1d && is_weights) {
    expression = std::format("float4({}.x, 0.0, 0.0, 0.0)", expression);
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
