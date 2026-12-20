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

#include <format>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

namespace rex::gpu {

namespace {

constexpr u32 kWordCount = sizeof(xenos::TextureFetch) / sizeof(u32);

/** The bits of one field in a dword of the fetch constant. */
struct Field {
  u32 word;
  u32 offset;
  u32 width;
};

/** One function of the header. The function reads one of its fields, or the one that `index`
 * selects. */
struct Row {
  std::string_view function;
  /** What the function returns, and what `index` selects when it has more than one field. */
  std::string_view comment;
  bool is_signed;
  std::vector<Field> fields;
};

const std::vector<Row>& GetRows() {
  static const std::vector<Row> kRows = {
      {"rexGetTextureSign",
       "The sign mode of component index (0 to 3 for x to w), before the swizzle.",
       false,
       {{0, 2, 2}, {0, 4, 2}, {0, 6, 2}, {0, 8, 2}}},
      {"rexGetTextureClampMode",
       "The clamp mode of the axis index (0 to 2 for x to z).",
       false,
       {{0, 10, 3}, {0, 13, 3}, {0, 16, 3}}},
      {"rexGetTextureFormat", "The texture format number.", false, {{1, 0, 6}}},
      {"rexGetTextureNumberMode",
       "0 for fraction results and 1 for integer results.",
       false,
       {{3, 0, 1}}},
      {"rexGetTextureSwizzle",
       "The selector of component index (0 to 3 for x to w). 0 to 3 pick a stored component, 4 is "
       "the constant 0 and 5 is the constant 1.",
       false,
       {{3, 1, 3}, {3, 4, 3}, {3, 7, 3}, {3, 10, 3}}},
      {"rexGetTextureExponentBias", "The exponent bias, a signed value.", true, {{3, 13, 6}}},
      {"rexGetTextureFilter",
       "The filter index. 0 is the magnification filter, 1 the minification filter, 2 the mip "
       "filter and 3 the anisotropy filter.",
       false,
       {{3, 19, 2}, {3, 21, 2}, {3, 23, 2}, {3, 25, 3}}},
      {"rexGetTextureVolumeFilter",
       "The volume filter index. 0 is the magnification filter and 1 the minification filter.",
       false,
       {{4, 0, 1}, {4, 1, 1}}},
      {"rexGetTextureMipLimit",
       "The mip limit index. 0 is the lowest mip level and 1 the highest.",
       false,
       {{4, 2, 4}, {4, 6, 4}}},
      {"rexGetTextureLODBias", "The LOD bias in 32nds, a signed value.", true, {{4, 12, 10}}},
      {"rexGetTextureGradientBias",
       "The gradient exponent bias index, a signed value. 0 is the horizontal gradient and 1 the "
       "vertical gradient.",
       true,
       {{4, 22, 5}, {4, 27, 5}}},
      {"rexGetTextureBorder",
       "The border field index. 0 is the border color and 1 is 1 when the alpha of the border is "
       "forced to 1.",
       false,
       {{5, 0, 2}, {5, 2, 1}}},
      {"rexGetTextureDimension",
       "The data dimension. 0 is 1D, 1 is 2D or stacked, 2 is 3D and 3 is a cube.",
       false,
       {{5, 9, 2}}},
  };
  return kRows;
}

/** The expression that reads a field, with `offset` as the text of the first bit. */
std::string GetFieldExpression(const Field& field, std::string_view offset, bool is_signed) {
  return std::format("{}(fetch.words[{}], {}, {}u)",
                     is_signed ? "rexExtractSignedBits" : "rexExtractBits", field.word, offset,
                     field.width);
}

/** The body of the function of a row. */
std::string GetRowExpression(const Row& row) {
  const std::vector<Field>& fields = row.fields;
  if (fields.size() == 1) {
    return GetFieldExpression(fields[0], std::format("{}u", fields[0].offset), row.is_signed);
  }
  const u32 stride = fields[1].offset - fields[0].offset;
  bool is_uniform = true;
  for (size_t i = 0; i < fields.size(); ++i) {
    is_uniform &= fields[i].word == fields[0].word && fields[i].width == fields[0].width &&
                  fields[i].offset == fields[0].offset + i * stride;
  }
  if (is_uniform) {
    return GetFieldExpression(fields[0], std::format("{}u + index * {}u", fields[0].offset, stride),
                              row.is_signed);
  }
  std::string expression;
  for (size_t i = 0; i < fields.size(); ++i) {
    const std::string field =
        GetFieldExpression(fields[i], std::format("{}u", fields[i].offset), row.is_signed);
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
  for (const Row& row : GetRows()) {
    out += std::format("\n// {}\n{} {}(rexTextureFetch fetch{})\n{{\n    return {};\n}}\n",
                       row.comment, row.is_signed ? "int" : "uint", row.function,
                       row.fields.size() > 1 ? ", uint index" : "", GetRowExpression(row));
    if (row.function == "rexGetTextureDimension") {
      out +=
          "\n// The width, the height and the depth or the layer count of the texture, each plus 1."
          "\nuint3 rexGetTextureSize(rexTextureFetch fetch)\n"
          "{\n"
          "    uint dimension = rexGetTextureDimension(fetch);\n"
          "    uint size = fetch.words[2];\n"
          "    if (dimension == 0u)\n"
          "    {\n"
          "        return uint3(rexExtractBits(size, 0u, 24u) + 1u, 1u, 1u);\n"
          "    }\n"
          "    if (dimension == 2u)\n"
          "    {\n"
          "        return uint3(rexExtractBits(size, 0u, 11u) + 1u, rexExtractBits(size, 11u, 11u) "
          "+ 1u, rexExtractBits(size, 22u, 10u) + 1u);\n"
          "    }\n"
          "    return uint3(rexExtractBits(size, 0u, 13u) + 1u, rexExtractBits(size, 13u, 13u) + "
          "1u, rexExtractBits(size, 26u, 6u) + 1u);\n"
          "}\n";
    }
  }
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
