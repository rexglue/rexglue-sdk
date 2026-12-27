/**
 * @file        shadergen/hlsl_translator_vertex.cpp
 * @brief       Vertex fetches of the HLSL back end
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

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_translator.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu {

namespace {

constexpr char kElementComponents[] = "xyzw";

std::string FormatFloatBits(f32 value) {
  return std::format("asfloat(0x{:08X}u)", std::bit_cast<u32>(value));
}

/** The dwords of one element of a vertex format. */
u32 GetElementDwordCount(xenos::VertexFormat format) {
  return static_cast<u32>(std::popcount(xenos::GetVertexFormatRequiredWords(format, 0b1111)));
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
 * @param precise The qualifier of the local that holds the value.
 * @param width The bits of the component with its sign.
 * @param is_signed The component is signed.
 * @param is_normalized The component is a fraction of its largest value.
 */
void AppendFixedToFloat(std::string& out, const std::string& raw, const std::string& result,
                        u32 width, bool is_signed, bool is_normalized, std::string_view precise) {
  out += "\t{\n";
  out += std::format("\t\tuint magnitude = {};\n",
                     is_signed ? std::format("(int){0} < 0 ? 0u - {0} : {0}", raw) : raw);
  if (width == 32) {
    out += std::format("\t\t{}float value = (float)(magnitude & ~(magnitude >> 24u));\n", precise);
    if (is_normalized) {
      out += std::format("\t\tvalue = magnitude >= 0x{:08X}u ? 1.0 : value * {};\n",
                         is_signed ? UINT32_C(0x7FFFFFFF) : UINT32_C(0xFFFFFFFF),
                         FormatFloatBits(is_signed ? 0x1.0p-31f : 0x1.0p-32f));
    }
  } else {
    out += std::format("\t\t{}float value = (float)magnitude;\n", precise);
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

/**
 * Returns the expression of the element from the dwords `word0` to `word3`, of the type
 * xenos::GetVertexInputType of the binding.
 */
std::string BuildVertexDwordExpression(const xenos::VertexInputBinding& binding) {
  const u32 count = xenos::GetVertexInputComponentCount(binding);
  const xenos::VertexInputClass type = xenos::GetVertexInputClass(binding);
  const std::string value_type = xenos::GetVertexInputType(binding);
  std::string value = "word0";
  if (!xenos::IsVertexInputPacked(binding)) {
    const bool is_signed = type == xenos::VertexInputClass::kSignedInteger ||
                           type == xenos::VertexInputClass::kSignedNormalized;
    const bool is_float_32 = type == xenos::VertexInputClass::kFloat &&
                             xenos::GetVertexInputComponentBits(binding) == 32;
    const std::array<u32, 4> widths = GetElementComponentWidths(binding);
    const std::array<u32, 4> packed_offsets = GetPackedComponentOffsets(binding.format);
    std::string components;
    for (u32 i = 0; i < count; ++i) {
      const u32 width = widths[i];
      const u32 offset =
          xenos::GetVertexInputComponentBits(binding) ? i * width : packed_offsets[i];
      const std::string word = std::format("word{}", offset / 32);
      const u32 shift = offset % 32;
      components += i ? ", " : "";
      if (width == 32) {
        components += is_signed ? std::format("asint({})", word) : word;
      } else if (is_signed) {
        components += std::format("(int)({} << {}u) >> {}", word, 32 - shift - width, 32 - width);
      } else {
        components += std::format("({} >> {}u) & 0x{:08X}u", word, shift, (u32{1} << width) - 1);
      }
    }
    if (is_float_32) {
      value = std::format("asfloat({})",
                          count == 1 ? components : std::format("uint{}({})", count, components));
    } else {
      value = count == 1 ? components : std::format("{}({})", value_type, components);
    }
  }
  return value;
}

}  // namespace

void HLSLShaderTranslator::ProcessVertexFetchInstruction(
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
    full_fetch_ = {};
    full_fetch_.address = address;
    full_fetch_.node = static_cast<u32>(nodes_.size() - 1);
    const InstructionOperand& index = instr.operands[0];
    full_fetch_.reads_buffer =
        index.storage_index != 0 ||
        index.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
        index.components[0] != SwizzleSource::kX || vertex_index_written_ ||
        looped_fetches_.contains(address);
    full_fetch_.line = nodes_.back().lines.size();
    full_fetch_.indent = indent_;
    full_fetch_.is_predicated = instr.is_predicated;
    full_fetch_.predicate_condition = instr.predicate_condition;
    if (instr.attributes.has_data_format) {
      full_fetch_.is_bound = true;
      full_fetch_.offset = instr.attributes.offset;
      // The prefetch count field is 1 less than the count of dwords.
      full_fetch_.dword_count = std::max(GetElementDwordCount(instr.attributes.data_format),
                                         instr.attributes.prefetch_count + 1);
    }
  }
  TrackVertexIndexWrite(instr.result);
  // A fetch whose result nothing reads is not emitted.
  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }
  // Outside the dwords of its full fetch the console reads a mini fetch from its vertex cache. A
  // fetch that is not bound to a declaration carries no offset to check.
  if (instr.is_mini_fetch && instr.attributes.has_data_format && full_fetch_.is_bound) {
    const i32 first = instr.attributes.offset - full_fetch_.offset;
    const u32 count = GetElementDwordCount(instr.attributes.data_format);
    if (first < 0 || static_cast<u32>(first) + count > full_fetch_.dword_count) {
      Refuse(std::format(
          "the mini fetch at instruction {} reads outside the dwords its full fetch reads",
          address));
      return;
    }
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
    // The instruction swizzle alone picks the components of a format the instruction names.
    const u32 count = xenos::GetVertexInputComponentCount(*binding);
    if (binding->swizzle.compare(0, count, std::string_view("xyzw").substr(0, count)) != 0) {
      Refuse(
          std::format("the vertex fetch of {}{} names its format, and the swizzle '{}' of its "
                      "vertex input reorders the components",
                      stem, element->usage_index, binding->swizzle));
      return;
    }
  }

  std::string input;
  if (full_fetch_.reads_buffer) {
    reads_vertex_buffers_ = true;
    if (const xenos::SharedConstant* elements_constant =
            layout_.FindSharedConstant(xenos::kVertexElementsName)) {
      const u32 rows = std::min(elements_constant->count, u32{32});
      if (binding->location >= rows) {
        Refuse(std::format("the vertex input {}{} at location {} is past the {} rows of {}", stem,
                           element->usage_index, binding->location, rows,
                           xenos::kVertexElementsName));
        return;
      }
      vertex_buffer_inputs_ |= u32{1} << binding->location;
    }
    StoreVertexIndex(instr);
    input = std::format("{}(vertexIndex{})", AddVertexBufferFunction(*binding, address),
                        full_fetch_.address);
  } else {
    input_fetch_nodes_.emplace(full_fetch_.address, full_fetch_.node);
    const u32 key = (static_cast<u32>(element->usage) << 8) | element->usage_index;
    InputUse& use = inputs_used_[key];
    use.binding = binding;
    use.name = std::format("i{}{}", stem, element->usage_index);
    input = use.name;
  }

  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  std::string value = GetVertexElementValue(*binding, input, address, instr.attributes);
  if (!binding->wrapper.empty()) {
    value = ReplaceAll(ReplaceAll(ReplaceAll(binding->wrapper, "{value}", value), "{input}", input),
                       "{index}", std::to_string(element->usage_index));
  }
  StoreResult(instr.result, value);
  EndInstructionPredicate(instr.is_predicated);
  if (instr.result.storage_target == InstructionStorageTarget::kRegister) {
    ForgetCompareTaps(instr.result.storage_index, instr.result.GetUsedWriteMask());
  }
}

void HLSLShaderTranslator::StoreVertexIndex(const ParsedVertexFetchInstruction& instr) {
  if (full_fetch_.stores_index) {
    return;
  }
  full_fetch_.stores_index = true;
  vertex_index_locals_.insert(full_fetch_.address);
  std::string index = GetOperandComponent(instr.operands[0], 0);
  if (instr.attributes.is_index_rounded) {
    index += " + 0.5";
  }
  const std::string store =
      std::format("vertexIndex{} = rexVertexIndex({});", full_fetch_.address, index);
  const u32 indent = full_fetch_.indent;
  std::vector<OutputLine> lines;
  if (full_fetch_.is_predicated) {
    lines = {{indent, std::format("if ({})", GetPredicateTest(full_fetch_.predicate_condition))},
             {indent, "{"},
             {indent + 1, store},
             {indent, "}"}};
  } else {
    lines = {{indent, store}};
  }
  CfNode& node = nodes_[full_fetch_.node];
  node.lines.insert(node.lines.begin() + static_cast<std::ptrdiff_t>(full_fetch_.line),
                    lines.begin(), lines.end());
  if (node.is_end && node.end_at >= full_fetch_.line) {
    node.end_at += lines.size();
  }
}

std::string HLSLShaderTranslator::AddVertexBufferFunction(const xenos::VertexInputBinding& binding,
                                                          u32 address) {
  if (vertex_buffer_functions_.empty()) {
    vertex_buffer_functions_ +=
        std::format("#ifndef __spirv__\nByteAddressBuffer {}[] : register(t0, space9);\n#endif\n\n",
                    kVertexBufferHeap);
    vertex_buffer_functions_ +=
        "uint rexVertexIndex(float value)\n"
        "{\n"
        "\tconst float index = floor(value);\n"
        "\treturn index > 0.0 ? (uint)min(index, 4294967040.0) : 0u;\n"
        "}\n\n";
    vertex_buffer_functions_ += std::format(
        "uint rexLoadVertexDword(uint4 row, uint offset)\n"
        "{{\n"
        "\tconst uint size = (row.z >> 2u) & 0x00FFFFFFu;\n"
        "\tconst uint last = max(size, 1u) - 1u;\n"
        "\tif (offset > last)\n"
        "\t{{\n"
        "\t\tif (size == 0u || (row.z & 0x04000000u) != 0u)\n"
        "\t\t{{\n"
        "\t\t\treturn 0u;\n"
        "\t\t}}\n"
        "\t\toffset = last;\n"
        "\t}}\n"
        "#ifdef __spirv__\n"
        "\tconst uint64_t base = (uint64_t(row.y) << 32) | uint64_t(row.x);\n"
        "\treturn vk::RawBufferLoad<uint>(base + uint64_t(offset) * 4, 4);\n"
        "#else\n"
        "\treturn {}[row.x].Load(row.y + offset * 4u);\n"
        "#endif\n"
        "}}\n\n",
        kVertexBufferHeap);
  }

  const std::string value_type = xenos::GetVertexInputType(binding);
  const std::string name = std::format("rexVertexBufferElement{}", address);
  std::string body = std::format(
      "#ifdef __spirv__\n"
      "\tconst uint4 row = {0}({1});\n"
      "#else\n"
      "\tconst uint4 row = {0}[{1}];\n"
      "#endif\n"
      "\tconst uint offset = index * (row.w & 0xFFFFu) + (row.w >> 16u);\n",
      xenos::kVertexElementsName, binding.location);
  for (u32 i = 0; i < GetElementDwordCount(binding.format); ++i) {
    body += std::format("\tconst uint word{} = rexLoadVertexDword(row, offset{});\n", i,
                        i ? std::format(" + {}u", i) : std::string());
  }

  const std::string value = BuildVertexDwordExpression(binding);
  body += std::format("\treturn {};\n", value);
  vertex_buffer_functions_ +=
      std::format("{} {}(uint index)\n{{\n{}}}\n\n", value_type, name, body);
  return name;
}

std::string HLSLShaderTranslator::BuildVertexElementBody(const xenos::VertexInputBinding& binding,
                                                         i32 exp_adjust, std::string_view precise) {
  const u32 count = xenos::GetVertexInputComponentCount(binding);
  const xenos::VertexInputClass type = xenos::GetVertexInputClass(binding);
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
      body += std::format("\t{}float {};\n", precise, result);
      AppendFixedToFloat(body, component(i), result, widths[i], is_signed, is_normalized, precise);
      if (exp_adjust) {
        body += std::format("\t{} *= {};\n", result, FormatFloatBits(std::ldexp(1.0f, exp_adjust)));
      }
      results += i ? ", " : "";
      results += result;
    }
    body += std::format("\treturn {};\n",
                        count == 1 ? results : std::format("{}({})", float_type, results));
  }
  return body;
}

std::string HLSLShaderTranslator::AddVertexElementFunction(const xenos::VertexInputBinding& binding,
                                                           u32 address, i32 exp_adjust) {
  const u32 count = xenos::GetVertexInputComponentCount(binding);
  const std::string name = std::format("rexVertexElement{}", address);
  const std::string float_type = count == 1 ? "float" : std::format("float{}", count);
  const std::string body =
      BuildVertexElementBody(binding, exp_adjust, declares_precise_floats_ ? "precise " : "");
  vertex_functions_ += std::format("{} {}({} input)\n{{\n{}}}\n\n", float_type, name,
                                   xenos::GetVertexInputType(binding), body);
  return name;
}

std::string HLSLShaderTranslator::GetVertexElementValue(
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

  xenos::VertexInputBinding selected = binding;
  if (attributes.has_data_format) {
    selected.swizzle = std::string("xyzw").substr(0, count) + std::string(4 - count, '0');
  }
  const std::string selectors = xenos::GetVertexInputSelectors(selected);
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
                  : count == 1      ? element
                                    : std::format("{}.{}", element, selector);
  }
  return std::format("float4({})", components);
}

std::string BuildVertexInputDecoder() {
  // The type word of a declaration: format in bits 0 to 5, signed in bit 8, integer in bit 9.
  constexpr u32 kSigned = 1u << 8;
  constexpr u32 kInteger = 1u << 9;
  constexpr u32 kFormatCount = 64;

  std::string functions;
  std::string cases;
  for (u32 format = 0; format < kFormatCount; ++format) {
    xenos::VertexInputBinding binding;
    binding.format = static_cast<xenos::VertexFormat>(format);
    if (xenos::GetVertexFormatName(binding.format).empty()) {
      continue;
    }
    const bool is_float = xenos::GetVertexInputClass(binding) == xenos::VertexInputClass::kFloat;
    const u32 count = xenos::GetVertexInputComponentCount(binding);
    // The upload swaps a vertex buffer by 32 bits, which leaves the first of two 16 bit
    // components in the high half.
    const bool swaps_halves = xenos::GetVertexInputComponentBits(binding) == 16;
    for (const u32 flags : {0u, kSigned, kInteger, kSigned | kInteger}) {
      cases += std::format("    case 0x{:03X}u:\n", format | flags);
      // A float format reads the same with any flag.
      if (is_float && flags != (kSigned | kInteger)) {
        continue;
      }
      binding.is_signed = !is_float && (flags & kSigned) != 0;
      binding.is_integer = !is_float && (flags & kInteger) != 0;
      const u32 key = format | flags;
      const std::string value_type = xenos::GetVertexInputType(binding);
      functions += std::format("{} rexUnpackElement{}(uint4 words)\n{{\n", value_type, key);
      const u32 dwords = GetElementDwordCount(binding.format);
      for (u32 i = 0; i < dwords; ++i) {
        functions += std::format("\tconst uint word{} = words.{};\n", i, kElementComponents[i]);
      }
      functions += std::format("\treturn {};\n}}\n\n", BuildVertexDwordExpression(binding));
      functions += std::format(
          "{} rexDecodeElement{}({} input)\n{{\n{}}}\n\n",
          count == 1 ? std::string("float") : std::format("float{}", count), key, value_type,
          HLSLShaderTranslator::BuildVertexElementBody(binding, 0, "precise "));
      cases += std::format(
          "        value.{} = rexDecodeElement{}(rexUnpackElement{}({}));\n        break;\n",
          std::string_view("xyzw").substr(0, count), key, key,
          swaps_halves ? "(words >> 16u) | (words << 16u)" : "words");
    }
  }

  return functions +
         "float rexSelectComponent(float4 value, uint selector)\n"
         "{\n"
         "\treturn selector < 4u ? value[selector] : (selector == 5u ? 1.0 : 0.0);\n"
         "}\n\n" +
         std::format(
             "float4 {}(uint type, uint4 words, float omitted_w)\n"
             "{{\n"
             "\tif (type == 0u)\n"
             "\t{{\n"
             "\t\treturn float4(0.0, 0.0, 0.0, omitted_w);\n"
             "\t}}\n"
             "\tfloat4 value = float4(0.0, 0.0, 0.0, 0.0);\n"
             "\tswitch (type & 0x33Fu)\n"
             "\t{{\n"
             "{}"
             "\t}}\n"
             "\tconst uint4 order = (type >> uint4(10u, 13u, 16u, 19u)) & 7u;\n"
             "\treturn float4(rexSelectComponent(value, order.x), rexSelectComponent(value, "
             "order.y),\n"
             "\t              rexSelectComponent(value, order.z), rexSelectComponent(value, "
             "order.w));\n"
             "}}\n",
             xenos::kVertexInputDecoderName, cases);
}

}  // namespace rex::gpu
