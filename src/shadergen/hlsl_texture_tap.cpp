#include "shadergen/hlsl_texture_tap.h"

#include <array>
#include <format>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_fetch_field.h"

namespace rex::gpu {

namespace {

using Emitter = HLSLShaderTranslator::ALUCodeEmitter;
using Value = Emitter::Value;

/** The function of the two taps of one axis, for one form of the coordinate. */
std::string RenderBilinearTaps(std::string_view name, bool is_unnormalized) {
  std::string lines;
  Emitter e(lines);
  const auto taps = fetch::EmitLinearAxisTaps(e, Value("coordinate"), Value("size"),
                                              Value("clampMode"), is_unnormalized);
  return std::format(
      "\nvoid {}(uint coordinate, uint size, uint clampMode, out uint2 texel, out bool2 "
      "isBorder, out uint2 weight)\n"
      "{{\n"
      "{}"
      "\ttexel = uint2({}, {});\n"
      "\tisBorder = bool2({}, {});\n"
      "\tweight = uint2({}, {});\n"
      "}}\n",
      name, lines, taps.first.index, taps.second.index, taps.first.is_border, taps.second.is_border,
      taps.first_weight, taps.second_weight);
}

std::string RenderBlendBilinear8888() {
  std::string lines;
  Emitter e(lines);
  const std::array<Value, 4> words = {"texel.x", "texel.y", "texel.z", "texel.w"};
  const std::array<Value, 2> is_column_border = {"isColumnBorder.x", "isColumnBorder.y"};
  const std::array<Value, 2> is_row_border = {"isRowBorder.x", "isRowBorder.y"};
  const std::array<Value, 2> column_weights = {"columnWeight.x", "columnWeight.y"};
  const std::array<Value, 2> row_weights = {"rowWeight.x", "rowWeight.y"};
  const std::array<Value, 4> is_border =
      fetch::EmitTapBorders<Emitter>(e, is_column_border, is_row_border);
  const std::array<Value, 4> weights =
      fetch::EmitTapWeights<Emitter>(e, column_weights, row_weights);
  const std::array<Value, 4> result = fetch::Blend8CodeEmitter(e).BlendTexels(
      words, is_border, weights, 12, "borderColor", "forceAlpha");
  return std::format(
      "\nuint4 rexBlendBilinear8888(uint4 texel, bool2 isColumnBorder, bool2 isRowBorder, uint2 "
      "columnWeight, uint2 rowWeight, uint borderColor, uint forceAlpha)\n"
      "{{\n"
      "{}"
      "\treturn uint4({}, {}, {}, {});\n"
      "}}\n",
      lines, result[0], result[1], result[2], result[3]);
}

std::string RenderFetchBilinear2D8888() {
  std::string lines;
  Emitter e(lines);
  const auto read = [&e](const fetch::TextureFetchField& field) {
    static constexpr std::array<std::string_view, 6> kWords = {"fetch.words[0]", "fetch.words[1]",
                                                               "fetch.words[2]", "fetch.words[3]",
                                                               "fetch.words[4]", "fetch.words[5]"};
    return fetch::EmitTextureFetchField(e, kWords[field.word], field);
  };
  const Value width =
      fetch::EmitTextureFetchSize(e, Value("fetch.words[2]"), fetch::kTextureSize2DFields[0]);
  const Value height =
      fetch::EmitTextureFetchSize(e, Value("fetch.words[2]"), fetch::kTextureSize2DFields[1]);
  const Value column_clamp_mode = read(fetch::kTextureClampModeFields[0]);
  const Value row_clamp_mode = read(fetch::kTextureClampModeFields[1]);
  const Value border_color = read(fetch::kTextureBorderFields[0]);
  const Value force_alpha = read(fetch::kTextureBorderFields[1]);
  const auto taps = [&](std::string_view function) {
    return std::format(
        "\t\t{0}(asuint(texCoord.x), {1}, {2}, column, isColumnBorder, columnWeight);\n"
        "\t\t{0}(asuint(texCoord.y), {3}, {4}, row, isRowBorder, rowWeight);\n",
        function, width, column_clamp_mode, height, row_clamp_mode);
  };
  return std::format(
      "\nfloat4 rexFetchBilinear2D8888(Texture2D<uint4> texels, rexTextureFetch fetch, float2 "
      "texCoord, bool isUnnormalized)\n"
      "{{\n"
      "{}"
      "\tuint2 column;\n"
      "\tbool2 isColumnBorder;\n"
      "\tuint2 columnWeight;\n"
      "\tuint2 row;\n"
      "\tbool2 isRowBorder;\n"
      "\tuint2 rowWeight;\n"
      "\tif (isUnnormalized)\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "\telse\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "\tuint4 texel = uint4(texels.Load(int3(column.x, row.x, 0)).x, texels.Load(int3(column.y, "
      "row.x, 0)).x, texels.Load(int3(column.x, row.y, 0)).x, texels.Load(int3(column.y, row.y, "
      "0)).x);\n"
      "\treturn asfloat(rexBlendBilinear8888(texel, isColumnBorder, isRowBorder, columnWeight, "
      "rowWeight, {}, {}));\n"
      "}}\n",
      lines, taps("rexGetBilinearTapsUnnormalized"), taps("rexGetBilinearTaps"), border_color,
      force_alpha);
}

}  // namespace

std::string RenderTextureTapFunctions() {
  std::string out = "\n#ifndef REXGLUE_SHADER_TEXTURE_TAP\n#define REXGLUE_SHADER_TEXTURE_TAP\n";
  out += RenderBilinearTaps("rexGetBilinearTaps", false);
  out += RenderBilinearTaps("rexGetBilinearTapsUnnormalized", true);
  out += RenderBlendBilinear8888();
  out += RenderFetchBilinear2D8888();
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
