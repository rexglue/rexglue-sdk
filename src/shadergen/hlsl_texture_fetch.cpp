/**
 * @file        shadergen/hlsl_texture_fetch.cpp
 * @brief       The HLSL functions that read the fields of a texture fetch constant
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen/hlsl_texture_fetch.h"

#include <array>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "xenos/shader/texture_fetch_field.h"

namespace rex::gpu {

namespace {

constexpr u32 kWordCount = sizeof(xenos::TextureFetch) / sizeof(u32);

/** The dwords of the `rexTextureFetch` parameter of a function. */
constexpr std::array<std::string_view, kWordCount> kWords = {"fetch.words[0]", "fetch.words[1]",
                                                             "fetch.words[2]", "fetch.words[3]",
                                                             "fetch.words[4]", "fetch.words[5]"};

/** One function of the header. The function reads one of its fields, or the one that `index`
 * selects. */
struct Row {
  std::string_view function;
  /** What the function returns, and what `index` selects when it has more than one field. */
  std::string_view comment;
  std::span<const fetch::TextureFetchField> fields;
};

constexpr Row kRows[] = {
    {"rexGetTextureSign",
     "The sign mode of component index (0 to 3 for x to w), before the swizzle.",
     fetch::kTextureSignFields},
    {"rexGetTextureClampMode", "The clamp mode of the axis index (0 to 2 for x to z).",
     fetch::kTextureClampModeFields},
    {"rexGetTextureFormat", "The texture format number.", {&fetch::kTextureFormatField, 1}},
    {"rexGetTextureNumberMode",
     "0 for fraction results and 1 for integer results.",
     {&fetch::kTextureNumberModeField, 1}},
    {"rexGetTextureSwizzle",
     "The selector of component index (0 to 3 for x to w). 0 to 3 pick a stored component, 4 is "
     "the constant 0 and 5 is the constant 1.",
     fetch::kTextureSwizzleFields},
    {"rexGetTextureExponentBias",
     "The exponent bias, a signed value.",
     {&fetch::kTextureExponentBiasField, 1}},
    {"rexGetTextureFilter",
     "The filter index. 0 is the magnification filter, 1 the minification filter, 2 the mip "
     "filter and 3 the anisotropy filter.",
     fetch::kTextureFilterFields},
    {"rexGetTextureVolumeFilter",
     "The volume filter index. 0 is the magnification filter and 1 the minification filter.",
     fetch::kTextureVolumeFilterFields},
    {"rexGetTextureMipLimit", "The mip limit index. 0 is the lowest mip level and 1 the highest.",
     fetch::kTextureMipLimitFields},
    {"rexGetTextureLODBias",
     "The LOD bias in 32nds, a signed value.",
     {&fetch::kTextureLODBiasField, 1}},
    {"rexGetTextureGradientBias",
     "The gradient exponent bias index, a signed value. 0 is the horizontal gradient and 1 the "
     "vertical gradient.",
     fetch::kTextureGradientBiasFields},
    {"rexGetTextureBorder",
     "The border field index. 0 is the border color and 1 is 1 when the alpha of the border is "
     "forced to 1.",
     fetch::kTextureBorderFields},
    {"rexGetTextureDimension",
     "The data dimension. 0 is 1D, 1 is 2D or stacked, 2 is 3D and 3 is a cube.",
     {&fetch::kTextureDimensionField, 1}},
};

/** The expression that reads a field, with `offset` as the text of the first bit. */
std::string GetFieldExpression(const fetch::TextureFetchField& field, std::string_view offset) {
  return std::format("{}(fetch.words[{}], {}, {}u)",
                     field.is_signed ? "rexExtractSignedBits" : "rexExtractBits", field.word,
                     offset, field.width);
}

/** The body of the function of a row. */
std::string GetRowExpression(const Row& row) {
  const std::span<const fetch::TextureFetchField> fields = row.fields;
  if (fields.size() == 1) {
    return GetFieldExpression(fields[0], std::format("{}u", fields[0].offset));
  }
  const u32 stride = fields[1].offset - fields[0].offset;
  bool is_uniform = true;
  for (size_t i = 0; i < fields.size(); ++i) {
    is_uniform &= fields[i].word == fields[0].word && fields[i].width == fields[0].width &&
                  fields[i].offset == fields[0].offset + i * stride;
  }
  if (is_uniform) {
    return GetFieldExpression(fields[0],
                              std::format("{}u + index * {}u", fields[0].offset, stride));
  }
  std::string expression;
  for (size_t i = 0; i < fields.size(); ++i) {
    const std::string field = GetFieldExpression(fields[i], std::format("{}u", fields[i].offset));
    expression += i + 1 < fields.size() ? std::format("index == {}u ? {} : ", i, field) : field;
  }
  return expression;
}

}  // namespace

std::string RenderTextureFetchFunctions() {
  std::string out =
      "\n#ifndef REXGLUE_SHADER_TEXTURE_FETCH\n#define REXGLUE_SHADER_TEXTURE_FETCH\n";
  out += std::format(
      "\nstruct rexTextureFetch\n{{\n    uint words[{}];\n}};\n"
      "\nrexTextureFetch rexMakeTextureFetch(",
      kWordCount);
  for (u32 i = 0; i < kWordCount; ++i) {
    out += std::format("{}uint word{}", i ? ", " : "", i);
  }
  out += ")\n{\n    rexTextureFetch fetch;\n";
  for (u32 i = 0; i < kWordCount; ++i) {
    out += std::format("    fetch.words[{0}] = word{0};\n", i);
  }
  out += "    return fetch;\n}\n\n#define REX_TEXTURE_FETCH(slot) rexMakeTextureFetch(";
  for (u32 i = 0; i < kWordCount; ++i) {
    out += std::format("{}REX_TEXTURE_FETCH_WORD((slot), {}u)", i ? ", " : "", i);
  }
  out += ")\n";
  out +=
      "\nuint rexExtractBits(uint value, uint offset, uint width)\n"
      "{\n"
      "    return (value >> offset) & ((1u << width) - 1u);\n"
      "}\n"
      "\nint rexExtractSignedBits(uint value, uint offset, uint width)\n"
      "{\n"
      "    return ((int)(value << (32u - offset - width))) >> (32u - width);\n"
      "}\n";
  for (const Row& row : kRows) {
    out += std::format("\n// {}\n{} {}(rexTextureFetch fetch{})\n{{\n    return {};\n}}\n",
                       row.comment, row.fields[0].is_signed ? "int" : "uint", row.function,
                       row.fields.size() > 1 ? ", uint index" : "", GetRowExpression(row));
    if (row.function == "rexGetTextureDimension") {
      const auto size = [](const fetch::TextureFetchField& field) {
        return std::format("rexExtractBits(size, {}u, {}u) + 1u", field.offset, field.width);
      };
      out += std::format(
          "\n// The width, the height and the depth or the layer count of the texture, each plus 1."
          "\nuint3 rexGetTextureSize(rexTextureFetch fetch)\n"
          "{{\n"
          "    uint dimension = rexGetTextureDimension(fetch);\n"
          "    uint size = fetch.words[{}];\n"
          "    if (dimension == 0u)\n"
          "    {{\n"
          "        return uint3({}, 1u, 1u);\n"
          "    }}\n"
          "    if (dimension == 2u)\n"
          "    {{\n"
          "        return uint3({}, {}, {});\n"
          "    }}\n"
          "    return uint3({}, {}, {});\n"
          "}}\n",
          fetch::kTextureSize1DField.word, size(fetch::kTextureSize1DField),
          size(fetch::kTextureSize3DFields[0]), size(fetch::kTextureSize3DFields[1]),
          size(fetch::kTextureSize3DFields[2]), size(fetch::kTextureSize2DFields[0]),
          size(fetch::kTextureSize2DFields[1]), size(fetch::kTextureSize2DFields[2]));
    }
  }
  out += "\n#endif\n";
  return out;
}

HLSLShaderTranslator::ALUCodeEmitter::Value EmitHLSLFetchField(
    HLSLShaderTranslator::ALUCodeEmitter& e, const fetch::TextureFetchField& field) {
  return fetch::EmitTextureFetchField(e, kWords[field.word], field);
}

HLSLShaderTranslator::ALUCodeEmitter::Value EmitHLSLFetchSize(
    HLSLShaderTranslator::ALUCodeEmitter& e, const fetch::TextureFetchField& field) {
  return fetch::EmitTextureFetchSize(e, kWords[field.word], field);
}

std::array<HLSLShaderTranslator::ALUCodeEmitter::Value, 3> EmitHLSLFetchSizes(
    HLSLShaderTranslator::ALUCodeEmitter& e) {
  using Value = HLSLShaderTranslator::ALUCodeEmitter::Value;
  const Value dimension = EmitHLSLFetchField(e, fetch::kTextureDimensionField);
  const auto is_dimension = [&e, &dimension](xenos::DataDimension expected) {
    const Value expected_value = e.Constant(static_cast<u32>(expected));
    return e.Compare(alu::IntCompare::kEqual, dimension, expected_value);
  };
  const Value is_1d = is_dimension(xenos::DataDimension::k1D);
  const Value is_2d = is_dimension(xenos::DataDimension::k2DOrStacked);
  const Value is_3d = is_dimension(xenos::DataDimension::k3D);
  const Value stacked = EmitHLSLFetchField(e, fetch::kTextureStackedField);
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value has_layers = e.Compare(alu::IntCompare::kNotEqual, stacked, zero);
  const Value is_stack = e.Logical(alu::BoolOp::kAnd, is_2d, has_layers);
  const Value width_1d = EmitHLSLFetchSize(e, fetch::kTextureSize1DField);
  std::array<Value, 3> sizes;
  for (size_t axis = 0; axis < 3; ++axis) {
    const Value size_2d = EmitHLSLFetchSize(e, fetch::kTextureSize2DFields[axis]);
    const Value size_3d = EmitHLSLFetchSize(e, fetch::kTextureSize3DFields[axis]);
    const Value flat_size = axis < 2 ? e.Select(is_1d, axis ? one : width_1d, size_2d)
                                     : e.Select(is_stack, size_2d, one);
    sizes[axis] = e.Select(is_3d, size_3d, flat_size);
  }
  return sizes;
}

HLSLTexelFields EmitHLSLTexelFields(HLSLShaderTranslator::ALUCodeEmitter& e) {
  // One step for each statement, so every compiler emits the steps in the same order.
  HLSLTexelFields fields;
  fields.sizes = EmitHLSLFetchSizes(e);
  for (size_t axis = 0; axis < 3; ++axis) {
    fields.clamp_modes[axis] = EmitHLSLFetchField(e, fetch::kTextureClampModeFields[axis]);
  }
  fields.format = EmitHLSLFetchField(e, fetch::kTextureFormatField);
  for (size_t component = 0; component < 4; ++component) {
    fields.signs[component] = EmitHLSLFetchField(e, fetch::kTextureSignFields[component]);
  }
  fields.number_mode = EmitHLSLFetchField(e, fetch::kTextureNumberModeField);
  for (size_t component = 0; component < 4; ++component) {
    fields.swizzle[component] = EmitHLSLFetchField(e, fetch::kTextureSwizzleFields[component]);
  }
  fields.exponent_bias = EmitHLSLFetchField(e, fetch::kTextureExponentBiasField);
  fields.border_color = EmitHLSLFetchField(e, fetch::kTextureBorderFields[0]);
  fields.force_alpha = EmitHLSLFetchField(e, fetch::kTextureBorderFields[1]);
  fields.border_size = EmitHLSLFetchField(e, fetch::kTextureBorderSizeField);
  return fields;
}

}  // namespace rex::gpu
