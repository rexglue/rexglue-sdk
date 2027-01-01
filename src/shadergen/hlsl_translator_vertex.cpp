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
#include <span>
#include <vector>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_translator.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu {

namespace {

constexpr char kElementComponents[] = "xyzw";

// rexDecodeVertexInput converts these without its switch over the format. It selects the float
// half by number, so every float format here is above every fixed point format.
constexpr std::array<xenos::VertexFormat, 3> kShortFixedFormats = {
    xenos::VertexFormat::k_8_8_8_8, xenos::VertexFormat::k_16_16,
    xenos::VertexFormat::k_16_16_16_16};
constexpr std::array<xenos::VertexFormat, 4> kShortFloatFormats = {
    xenos::VertexFormat::k_32_FLOAT, xenos::VertexFormat::k_32_32_FLOAT,
    xenos::VertexFormat::k_32_32_32_FLOAT, xenos::VertexFormat::k_32_32_32_32_FLOAT};
static_assert(std::ranges::max(kShortFixedFormats) < std::ranges::min(kShortFloatFormats));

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

/** Returns the preprocessor condition that holds when a shader converts one of the formats. */
std::string BuildVertexFormatCondition(std::span<const xenos::VertexFormat> formats) {
  std::string condition = "!defined(REX_VERTEX_FORMATS)";
  for (const xenos::VertexFormat format : formats) {
    condition += std::format(" || defined(REX_VERTEX_FORMAT_{})", static_cast<u32>(format));
  }
  return condition;
}

/** Returns the lines that define the macro when a shader converts one of the formats. */
std::string BuildVertexFormatMacro(std::string_view macro,
                                   std::span<const xenos::VertexFormat> formats) {
  return std::format("#if {}\n#define {}\n#endif\n", BuildVertexFormatCondition(formats), macro);
}

/** Returns the statements that set `components` for the formats with fewer than 4 components. */
std::string BuildVertexComponentCounts(std::span<const xenos::VertexFormat> formats) {
  std::string out;
  for (const xenos::VertexFormat format : formats) {
    xenos::VertexInputBinding binding;
    binding.format = format;
    const u32 count = xenos::GetVertexInputComponentCount(binding);
    if (count < 4) {
      out += std::format("#if {}\n        components = format == {}u ? {}u : components;\n#endif\n",
                         BuildVertexFormatCondition({&format, 1}), static_cast<u32>(format), count);
    }
  }
  return out;
}

/** Returns the block of rexDecodeVertexInput that sets `bits` for a float format. */
std::string BuildVertexFloatDecode() {
  return "    {\n" + BuildVertexComponentCounts(kShortFloatFormats) +
         R"(        const uint4 low = select((order & 1u) != 0u, words.yyyy, words.xxxx);
        const uint4 high = select((order & 1u) != 0u, words.wwww, words.zzzz);
        bits = select((order & 2u) != 0u, high, low);
    }
)";
}

/**
 * Returns the block of rexDecodeVertexInput that sets `bits` for a fixed point format. It gives the
 * values of fetch::FixedToFloat from the signed field.
 */
std::string BuildVertexFixedDecode() {
  const fetch::NormConstants byte_signed = fetch::GetNormConstants(7);
  const fetch::NormConstants byte_unsigned = fetch::GetNormConstants(8);
  const fetch::NormConstants short_signed = fetch::GetNormConstants(15);
  const fetch::NormConstants short_unsigned = fetch::GetNormConstants(16);
  // The constant of the element's width and sign.
  const auto select_bits = [](u32 bs, u32 bu, u32 ss, u32 su) {
    return std::format(
        "isByte ? (isSigned ? 0x{:08X}u : 0x{:08X}u) : (isSigned ? 0x{:08X}u : 0x{:08X}u)", bs, bu,
        ss, su);
  };

  return "    {\n" + BuildVertexComponentCounts(kShortFixedFormats) +
         R"(        const bool isByte = format == 6u;
        const bool isSigned = (type & 0x100u) != 0u;
        const uint4 offset = order * (isByte ? 8u : 16u);
        const uint rest = isByte ? 24u : 16u;
        const uint4 raw = select((offset & 32u) != 0u, words.yyyy, words.xxxx) << (rest - (offset & 24u));
        const int4 field = isSigned ? (int4)raw >> rest : (int4)(raw >> rest);
        precise float4 number = (float4)field;
        if ((type & 0x200u) == 0u)
        {
)" +
         std::format("            const float scale = asfloat({});\n",
                     select_bits(std::bit_cast<u32>(byte_signed.scale),
                                 std::bit_cast<u32>(byte_unsigned.scale),
                                 std::bit_cast<u32>(short_signed.scale),
                                 std::bit_cast<u32>(short_unsigned.scale))) +
         std::format("            const float restScale = asfloat({});\n",
                     select_bits(std::bit_cast<u32>(byte_signed.rest_scale),
                                 std::bit_cast<u32>(byte_unsigned.rest_scale),
                                 std::bit_cast<u32>(short_signed.rest_scale),
                                 std::bit_cast<u32>(short_unsigned.rest_scale))) +
         std::format("            const uint restMask = {};\n",
                     select_bits(byte_signed.rest_mask, byte_unsigned.rest_mask,
                                 short_signed.rest_mask, short_unsigned.rest_mask)) +
         std::format(
             "            const float largest = isByte ? (isSigned ? {:.1f} : {:.1f})\n"
             "                                         : (isSigned ? {:.1f} : {:.1f});\n",
             byte_signed.max, byte_unsigned.max, short_signed.max, short_unsigned.max) +
         R"(            const bool4 isLargest = abs(number) >= largest;
            const float4 one = select(number < 0.0, (float4)(-1.0), (float4)(1.0));
            number = number * scale + asfloat(asuint(number) & restMask) * restScale;
            number = select(isLargest, one, number);
        }
        bits = asuint(number);
    }
)";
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
  constexpr u32 kFormatCount = 64;

  std::string constants;
  for (u32 bits = 0; bits <= 32; ++bits) {
    fetch::NormConstants norm;
    if (bits >= 1 && bits <= 16) {
      norm = fetch::GetNormConstants(bits);
    } else if (bits >= 31) {
      norm.scale = std::ldexp(1.0f, -static_cast<i32>(bits));
    }
    constants +=
        std::format("    uint3(0x{:08X}u, 0x{:08X}u, 0x{:08X}u),\n", std::bit_cast<u32>(norm.scale),
                    std::bit_cast<u32>(norm.rest_scale), norm.rest_mask);
  }

  std::vector<xenos::VertexFormat> short_formats(kShortFixedFormats.begin(),
                                                 kShortFixedFormats.end());
  short_formats.insert(short_formats.end(), kShortFloatFormats.begin(), kShortFloatFormats.end());
  // A bit for each of them, in one word for the numbers below 32 and one for the rest.
  std::array<u32, 2> short_bits = {};
  for (const xenos::VertexFormat format : short_formats) {
    short_bits[static_cast<u32>(format) / 32] |= 1u << (static_cast<u32>(format) % 32);
  }

  std::vector<xenos::VertexFormat> switch_formats;
  switch_formats.reserve(kFormatCount);
  std::string cases;
  for (u32 format = 0; format < kFormatCount; ++format) {
    xenos::VertexInputBinding binding;
    binding.format = static_cast<xenos::VertexFormat>(format);
    if (xenos::GetVertexFormatName(binding.format).empty() ||
        std::ranges::contains(short_formats, binding.format)) {
      continue;
    }
    switch_formats.push_back(binding.format);
    const bool is_float = xenos::GetVertexInputClass(binding) == xenos::VertexInputClass::kFloat;
    const u32 count = xenos::GetVertexInputComponentCount(binding);
    const std::array<u32, 4> widths = GetElementComponentWidths(binding);
    const std::array<u32, 4> packed_offsets = GetPackedComponentOffsets(binding.format);
    std::string raw;
    for (u32 i = 0; i < 4; ++i) {
      raw += i ? ", " : "";
      if (i >= count) {
        raw += "0u";
        continue;
      }
      const u32 offset =
          xenos::GetVertexInputComponentBits(binding) ? i * widths[i] : packed_offsets[i];
      const std::string word = std::format("words.{}", kElementComponents[offset / 32]);
      const u32 shift = offset % 32;
      if (widths[i] == 32) {
        raw += word;
      } else if (is_float) {
        raw += std::format("({} >> {}u) & 0xFFFFu", word, shift);
      } else {
        raw += std::format("{} << {}u", word, 32 - shift - widths[i]);
      }
    }
    cases += std::format(
        "#if !defined(REX_VERTEX_FORMATS) || defined(REX_VERTEX_FORMAT_{})\n"
        "    case {}u:\n        raw = uint4({});\n",
        format, format, raw);
    if (is_float) {
      if (widths[0] == 16) {
        cases += "        isHalf = true;\n";
      }
    } else {
      const u32 main_width = std::max(widths[0], widths[1]);
      cases += std::format("        mainWidth = {}u;\n", main_width);
      for (u32 i = 0; i < count; ++i) {
        if (widths[i] != main_width) {
          cases += std::format("        otherWidth = {}u;\n        isOther.{} = true;\n", widths[i],
                               kElementComponents[i]);
        }
      }
    }
    cases += "        break;\n#endif\n";
  }

  return BuildVertexFormatMacro("REX_DECODE_FIXED_VERTICES", kShortFixedFormats) +
         BuildVertexFormatMacro("REX_DECODE_FLOAT_VERTICES", kShortFloatFormats) +
         BuildVertexFormatMacro("REX_DECODE_SHORT_VERTICES", short_formats) +
         BuildVertexFormatMacro("REX_DECODE_SWITCH_VERTICES", switch_formats) +
         "\n#ifdef REX_DECODE_SWITCH_VERTICES\nREX_TABLE uint3 rexNormConstants[33] =\n{\n" +
         constants + "};\n#endif\n\n" +
         std::format("float4 {}(uint type, uint4 words)\n", xenos::kVertexInputDecoderName) +
         R"({
    if (type == 0u)
    {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    const uint format = type & 0x3Fu;
    const uint4 order = ((uint4)(type) >> uint4(10u, 13u, 16u, 19u)) & 7u;
    uint4 bits = uint4(0u, 0u, 0u, 0u);
    uint components = 4u;
#if defined(REX_DECODE_SHORT_VERTICES) && defined(REX_DECODE_SWITCH_VERTICES)
)" +
         std::format(
             "    REX_BRANCH if ((((format < 32u ? 0x{:08X}u : 0x{:08X}u) >> (format & 31u)) & 1u) "
             "!= 0u)\n",
             short_bits[0], short_bits[1]) +
         R"(    {
#endif
#if defined(REX_DECODE_FIXED_VERTICES) && defined(REX_DECODE_FLOAT_VERTICES)
)" +
         std::format("    REX_BRANCH if (format >= {}u)\n",
                     static_cast<u32>(std::ranges::min(kShortFloatFormats))) +
         R"(#endif
#ifdef REX_DECODE_FLOAT_VERTICES
)" + BuildVertexFloatDecode() +
         R"(#endif
#if defined(REX_DECODE_FIXED_VERTICES) && defined(REX_DECODE_FLOAT_VERTICES)
    else
#endif
#ifdef REX_DECODE_FIXED_VERTICES
)" + BuildVertexFixedDecode() +
         R"(#endif
#if defined(REX_DECODE_SHORT_VERTICES) && defined(REX_DECODE_SWITCH_VERTICES)
    }
    else
#endif
#ifdef REX_DECODE_SWITCH_VERTICES
    {
        uint4 raw = uint4(0u, 0u, 0u, 0u);
        uint mainWidth = 0u;
        uint otherWidth = 32u;
        bool4 isOther = bool4(false, false, false, false);
        bool isHalf = false;
        switch (format)
        {
)" + cases +
         R"(        }
        uint4 converted = raw;
        if (mainWidth != 0u)
        {
            const uint isSigned = (type >> 8u) & 1u;
            const uint4 width = select(isOther, uint4(otherWidth, otherWidth, otherWidth, otherWidth),
                                       uint4(mainWidth, mainWidth, mainWidth, mainWidth));
            const uint4 negative = raw & (isSigned << 31u);
            const uint4 value =
                isSigned != 0u ? (uint4)((int4)raw >> (32u - width)) : raw >> (32u - width);
            const uint4 magnitude = select(negative != 0u, uint4(0u, 0u, 0u, 0u) - value, value);
            precise float4 number = (float4)(magnitude & ~(magnitude >> 24u));
            if ((type & 0x200u) == 0u)
            {
                const uint3 mainNorm = rexNormConstants[mainWidth - isSigned];
                const uint3 otherNorm = rexNormConstants[otherWidth - isSigned];
                const float4 scale = asfloat(select(isOther, otherNorm.xxxx, mainNorm.xxxx));
                const float4 restScale = asfloat(select(isOther, otherNorm.yyyy, mainNorm.yyyy));
                const uint4 restMask = select(isOther, otherNorm.zzzz, mainNorm.zzzz);
                const uint4 largest = (uint4)(0xFFFFFFFFu) >> (32u + isSigned - width);
                number = number * scale + asfloat(asuint(number) & restMask) * restScale;
                number = select(magnitude >= largest, float4(1.0, 1.0, 1.0, 1.0), number);
            }
            converted = asuint(number) | negative;
        }
        else if (isHalf)
        {
            converted = rexFloat16DecodeBits(raw);
        }
        const uint4 low = select((order & 1u) != 0u, converted.yyyy, converted.xxxx);
        const uint4 high = select((order & 1u) != 0u, converted.wwww, converted.zzzz);
        bits = select((order & 2u) != 0u, high, low);
    }
#endif
    return asfloat(select(order == 5u, uint4(0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u),
                          select(order >= components, uint4(0u, 0u, 0u, 0u), bits)));
}
)";
}

}  // namespace rex::gpu
