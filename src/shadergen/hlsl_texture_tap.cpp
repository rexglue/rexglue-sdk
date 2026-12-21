#include "shadergen/hlsl_texture_tap.h"

#include <array>
#include <deque>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_block_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_gamma_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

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

/** The values of a row of rexTextureFormatRows, in the order RenderFormatRows writes them. */
enum RowValue : u8 {
  kRowDecodeClass,
  kRowUnitShiftX,
  kRowUnitShiftY,
  kRowPositionShift,
  kRowPositionFlip,
  kRowComponents,
  kRowGammaCurve = kRowComponents + 4 * 4,
  kRowValueCount,
};

/**
 * A decode class that has a function in the header, and the name of the function. A block class
 * takes the texel in its block as position.
 */
struct DecodeFunction {
  fetch::TextureDecodeClass decode_class;
  std::string_view name;
  bool is_block = false;
};

constexpr std::array<DecodeFunction, 18> kDecodeFunctions = {{
    {fetch::TextureDecodeClass::kFixed, "rexDecodeTexelFixed"},
    {fetch::TextureDecodeClass::kFixedQuotient, "rexDecodeTexelFixedQuotient"},
    {fetch::TextureDecodeClass::kFixed16, "rexDecodeTexelFixed16"},
    {fetch::TextureDecodeClass::kFixed24, "rexDecodeTexelFixed24"},
    {fetch::TextureDecodeClass::kFixed32, "rexDecodeTexelFixed32"},
    {fetch::TextureDecodeClass::kExpand, "rexDecodeTexelExpand"},
    {fetch::TextureDecodeClass::kFloat16, "rexDecodeTexelFloat16"},
    {fetch::TextureDecodeClass::kFloat32, "rexDecodeTexelFloat32"},
    {fetch::TextureDecodeClass::kDepthFloat, "rexDecodeTexelDepthFloat"},
    {fetch::TextureDecodeClass::kMPEG, "rexDecodeTexelMPEG"},
    {fetch::TextureDecodeClass::kVideo, "rexDecodeTexelVideo"},
    {fetch::TextureDecodeClass::kDXT1, "rexDecodeTexelDXT1", true},
    {fetch::TextureDecodeClass::kDXT3, "rexDecodeTexelDXT3", true},
    {fetch::TextureDecodeClass::kDXT5, "rexDecodeTexelDXT5", true},
    {fetch::TextureDecodeClass::kDXN, "rexDecodeTexelDXN", true},
    {fetch::TextureDecodeClass::kDXT3A, "rexDecodeTexelDXT3A", true},
    {fetch::TextureDecodeClass::kDXT5A, "rexDecodeTexelDXT5A", true},
    {fetch::TextureDecodeClass::kCTX1, "rexDecodeTexelCTX1", true},
}};

std::string RenderFormatRows() {
  std::string out = std::format("\nstatic const uint rexTextureFormatRows[{}][{}] =\n{{\n",
                                fetch::kTextureFormatRows.size(), static_cast<u32>(kRowValueCount));
  std::string_view separator;
  for (const fetch::TextureFormatRow& row : fetch::kTextureFormatRows) {
    out += separator;
    separator = ",\n";
    out += std::format("\t{{ {}u, {}u, {}u, {}u, {}u", static_cast<u32>(row.decode_class),
                       row.unit_shift_x, row.unit_shift_y, row.position_shift, row.position_flip);
    for (const fetch::TextureFormatChannel& channel : row.components) {
      out += std::format(", {}u, {}u, {}u, {}u", channel.word, channel.offset, channel.width,
                         channel.grid);
    }
    out += std::format(", {}u }}", static_cast<u32>(row.gamma_curve));
  }
  out += "\n};\n";
  return out;
}

/** The function of the tap of a point fetch along one axis, for one form of the coordinate. */
std::string RenderPointTap(std::string_view name, bool is_unnormalized) {
  std::string lines;
  Emitter e(lines);
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  const auto coordinate = coordinates.Coordinate(Value("coordinate"), Value("size"),
                                                 Value("clampMode"), is_unnormalized);
  const Value tap = coordinates.PointTap(coordinate);
  const auto texel =
      fetch::TapIndexCodeEmitter(e).Index(tap, Value("size"), Value("clampMode"), false);
  return std::format(
      "\nvoid {}(uint coordinate, uint size, uint clampMode, out uint texel, out bool isBorder)\n"
      "{{\n"
      "{}"
      "\ttexel = {};\n"
      "\tisBorder = {};\n"
      "}}\n",
      name, lines, texel.index, texel.is_border);
}

/** The gamma curves of TextureGammaCodeEmitter as calls of the functions RenderGammaFunctions
 * writes. */
class GammaCalls {
 public:
  explicit GammaCalls(Emitter& emitter) : e_(emitter) {}

  Value Byte(Value code) { return CallOne("rexGammaByte", code); }
  Value Unit(Value unit) { return CallOne("rexGammaUnit", unit); }
  Value Bytes(Value word) { return CallOne("rexGammaBytes", word); }
  Value Units(Value word) { return CallOne("rexGammaUnits", word); }
  Value PairFraction(Value high, Value low) { return CallTwo("rexGammaPairFraction", high, low); }
  Value PairInteger(Value high, Value low) { return CallTwo("rexGammaPairInteger", high, low); }
  Value UnitFraction(Value linear) { return CallOne("rexGammaUnitFraction", linear); }

 private:
  Value CallOne(std::string_view function, Value argument) {
    const std::array<Value, 1> arguments = {argument};
    return e_.Call(function, arguments);
  }
  Value CallTwo(std::string_view function, Value first, Value second) {
    const std::array<Value, 2> arguments = {first, second};
    return e_.Call(function, arguments);
  }

  Emitter& e_;
};

/** The 8 bit rule and the 32nds rule as calls of the functions RenderRuleFunctions writes. */
class RuleCalls {
 public:
  explicit RuleCalls(Emitter& emitter) : e_(emitter) {}

  Value Fixed(Value channel, Value width, Value grid, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {channel, width, grid, sign, number_mode};
    return e_.Call("rexDecodeFixed", arguments);
  }
  Value Interpolated(Value value, Value sign, Value number_mode) {
    const std::array<Value, 3> arguments = {value, sign, number_mode};
    return e_.Call("rexDecodeInterpolated", arguments);
  }

 private:
  Emitter& e_;
};

/** The function of one gamma curve of TextureGammaCodeEmitter. */
template <typename Emit>
std::string RenderGammaFunction(std::string_view signature, const Emit& emit) {
  std::string lines;
  Emitter e(lines);
  fetch::TextureGammaCodeEmitter<Emitter> gamma(e);
  const Value result = emit(gamma);
  return std::format("\n{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result);
}

/** The functions of the gamma curves that the component functions call. */
std::string RenderGammaFunctions() {
  using Gamma = fetch::TextureGammaCodeEmitter<Emitter>;
  std::string out;
  out += RenderGammaFunction("uint rexGammaByte(uint code)",
                             [](Gamma& gamma) { return gamma.Byte(Value("code")); });
  out += RenderGammaFunction("uint rexGammaUnit(uint unit)",
                             [](Gamma& gamma) { return gamma.Unit(Value("unit")); });
  out += RenderGammaFunction("uint rexGammaBytes(uint word)",
                             [](Gamma& gamma) { return gamma.Bytes(Value("word")); });
  out += RenderGammaFunction("uint rexGammaUnits(uint word)",
                             [](Gamma& gamma) { return gamma.Units(Value("word")); });
  out += RenderGammaFunction("uint rexGammaPairFraction(uint high, uint low)", [](Gamma& gamma) {
    return gamma.PairFraction(Value("high"), Value("low"));
  });
  out += RenderGammaFunction("uint rexGammaPairInteger(uint high, uint low)", [](Gamma& gamma) {
    return gamma.PairInteger(Value("high"), Value("low"));
  });
  out += RenderGammaFunction("uint rexGammaUnitFraction(uint value)",
                             [](Gamma& gamma) { return gamma.UnitFraction(Value("value")); });
  return out;
}

/** The functions of the 8 bit rule and the 32nds rule that the component functions of the block
 * classes call. */
std::string RenderRuleFunctions() {
  using Decoder = fetch::TexelDecodeCodeEmitter<Emitter>;
  std::string fixed_lines;
  Emitter fixed_emitter(fixed_lines);
  const Value fixed_result = Decoder(fixed_emitter)
                                 .Fixed(Value("channel"), Value("width"), Value("grid"),
                                        Value("sign"), Value("numberMode"));
  std::string interpolated_lines;
  Emitter interpolated_emitter(interpolated_lines);
  const Value interpolated_result =
      Decoder(interpolated_emitter)
          .Interpolated(Value("value"), Value("sign"), Value("numberMode"));
  return std::format(
      "\nuint rexDecodeFixed(uint channel, uint width, uint grid, uint sign, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n"
      "\nuint rexDecodeInterpolated(uint value, uint sign, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      fixed_lines, fixed_result, interpolated_lines, interpolated_result);
}

/** The name of the component function of a decode class, rexDecodeComponent and the class. */
std::string GetComponentFunctionName(const DecodeFunction& function) {
  constexpr std::string_view kTexelPrefix = "rexDecodeTexel";
  return std::format("rexDecodeComponent{}", function.name.substr(kTexelPrefix.size()));
}

/** The function that decodes one component of a texel of a format of a decode class. */
std::string RenderDecodeComponent(const DecodeFunction& function) {
  std::string lines;
  Emitter e(lines);
  using Decoder = fetch::TexelDecodeCodeEmitter<Emitter, GammaCalls, RuleCalls>;
  const std::array<Value, 4> words = {"texel.x", "texel.y", "texel.z", "texel.w"};
  const Decoder::ChannelField field = {Value("word"), Value("offset"), Value("width"),
                                       Value("grid")};
  const Value result = Decoder(e).DecodeComponent(
      function.decode_class, words, field, Value("wWidth"), Value("gammaCurve"),
      Value("positionOffset"), Value("sign"), Value("numberMode"));
  return std::format(
      "\nuint {}(uint4 texel, uint word, uint offset, uint width, uint grid, uint wWidth, uint "
      "gammaCurve, uint positionOffset, uint sign, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      GetComponentFunctionName(function), lines, result);
}

/**
 * The function that decodes one texel of a format of a decode class. It calls the component
 * function of the class for each component.
 */
std::string RenderDecodeTexel(const DecodeFunction& function) {
  std::string lines;
  Emitter e(lines);
  std::deque<std::string> names;
  const auto row_value = [&names](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[format][{}]", index));
  };
  using Decoder = fetch::TexelDecodeCodeEmitter<Emitter, GammaCalls>;
  Decoder decoder(e);
  const Value position_offset = decoder.PositionOffset(
      Value("position"), row_value(kRowPositionShift), row_value(kRowPositionFlip));
  const std::string component_function = GetComponentFunctionName(function);
  constexpr std::array<std::string_view, 4> kSigns = {"sign.x", "sign.y", "sign.z", "sign.w"};
  const Value w_width = row_value(kRowComponents + 3 * 4 + 2);
  const Value gamma_curve = row_value(kRowGammaCurve);
  std::array<std::string, 4> calls;
  for (u32 component = 0; component < 4; ++component) {
    const u32 first = kRowComponents + component * 4;
    const Value offset =
        decoder.GetComponentOffset(function.decode_class, component, position_offset);
    calls[component] =
        std::format("{}(texel, {}, {}, {}, {}, {}, {}, {}, {}, numberMode)", component_function,
                    row_value(first), row_value(first + 1), row_value(first + 2),
                    row_value(first + 3), w_width, gamma_curve, offset, kSigns[component]);
  }
  return std::format(
      "\nuint4 {}(uint4 texel, uint format, uint position, uint4 sign, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn uint4({}, {}, {}, {});\n"
      "}}\n",
      function.name, lines, calls[0], calls[1], calls[2], calls[3]);
}

std::string RenderFetchPoint2D() {
  std::string lines;
  Emitter e(lines);
  const auto read = [&e](const fetch::TextureFetchField& field) {
    static constexpr std::array<std::string_view, 6> kWords = {"fetch.words[0]", "fetch.words[1]",
                                                               "fetch.words[2]", "fetch.words[3]",
                                                               "fetch.words[4]", "fetch.words[5]"};
    return fetch::EmitTextureFetchField(e, kWords[field.word], field);
  };
  const auto read_all = [&read](std::span<const fetch::TextureFetchField, 4> fields) {
    const Value x = read(fields[0]);
    const Value y = read(fields[1]);
    const Value z = read(fields[2]);
    const Value w = read(fields[3]);
    return std::array<Value, 4>{x, y, z, w};
  };
  const Value width =
      fetch::EmitTextureFetchSize(e, Value("fetch.words[2]"), fetch::kTextureSize2DFields[0]);
  const Value height =
      fetch::EmitTextureFetchSize(e, Value("fetch.words[2]"), fetch::kTextureSize2DFields[1]);
  const Value column_clamp_mode = read(fetch::kTextureClampModeFields[0]);
  const Value row_clamp_mode = read(fetch::kTextureClampModeFields[1]);
  const Value format = read(fetch::kTextureFormatField);
  const std::array<Value, 4> signs = read_all(fetch::kTextureSignFields);
  const Value number_mode = read(fetch::kTextureNumberModeField);
  const std::array<Value, 4> swizzle = read_all(fetch::kTextureSwizzleFields);
  const Value exponent_bias = read(fetch::kTextureExponentBiasField);
  const Value border_color = read(fetch::kTextureBorderFields[0]);
  const Value force_alpha = read(fetch::kTextureBorderFields[1]);
  const std::string field_lines = lines;
  lines.clear();

  const auto taps = [&](std::string_view function) {
    return std::format(
        "\t\t{0}(asuint(texCoord.x), {1}, {2}, column, isColumnBorder);\n"
        "\t\t{0}(asuint(texCoord.y), {3}, {4}, row, isRowBorder);\n",
        function, width, column_clamp_mode, height, row_clamp_mode);
  };

  std::deque<std::string> names;
  const auto row_value = [&names, &format](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[{}][{}]", format, index));
  };
  fetch::TapIndexCodeEmitter<Emitter> tap_index(e);
  const auto column_unit = tap_index.Unit(Value("column"), row_value(kRowUnitShiftX));
  const auto row_unit = tap_index.Unit(Value("row"), row_value(kRowUnitShiftY));
  const Value block_texel =
      fetch::BlockDecodeCodeEmitter(e).Texel(column_unit.position, row_unit.position);
  const Value is_border =
      e.Logical(alu::BoolOp::kOr, Value("isColumnBorder"), Value("isRowBorder"));
  const std::string unit_lines = lines;
  lines.clear();

  std::string cases;
  for (const DecodeFunction& function : kDecodeFunctions) {
    const Value position = function.is_block ? block_texel : column_unit.position;
    cases += std::format(
        "\tcase {}u:\n"
        "\t\tvalue = {}(texel, {}, {}, uint4({}, {}, {}, {}), {});\n"
        "\t\tbreak;\n",
        static_cast<u32>(function.decode_class), function.name, format, position, signs[0],
        signs[1], signs[2], signs[3], number_mode);
  }

  const std::array<Value, 4> decoded = {"value.x", "value.y", "value.z", "value.w"};
  const std::array<Value, 4> result = fetch::TexelDecodeCodeEmitter(e).Result(
      decoded, is_border, border_color, force_alpha, exponent_bias, swizzle);
  return std::format(
      "\nfloat4 rexFetchPoint2D(Texture2D<uint4> texels, rexTextureFetch fetch, float2 texCoord, "
      "bool isUnnormalized)\n"
      "{{\n"
      "{}"
      "\tuint column;\n"
      "\tbool isColumnBorder;\n"
      "\tuint row;\n"
      "\tbool isRowBorder;\n"
      "\tif (isUnnormalized)\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "\telse\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "{}"
      "\tuint4 texel = texels.Load(int3({}, {}, 0));\n"
      "\tuint4 value = uint4(0u, 0u, 0u, 0u);\n"
      "\tswitch ({})\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "{}"
      "\treturn asfloat(uint4({}, {}, {}, {}));\n"
      "}}\n",
      field_lines, taps("rexGetPointTapUnnormalized"), taps("rexGetPointTap"), unit_lines,
      column_unit.index, row_unit.index, row_value(kRowDecodeClass), cases, lines, result[0],
      result[1], result[2], result[3]);
}

}  // namespace

std::string RenderTextureTapFunctions() {
  std::string out = "\n#ifndef REXGLUE_SHADER_TEXTURE_TAP\n#define REXGLUE_SHADER_TEXTURE_TAP\n";
  out += RenderBilinearTaps("rexGetBilinearTaps", false);
  out += RenderBilinearTaps("rexGetBilinearTapsUnnormalized", true);
  out += RenderBlendBilinear8888();
  out += RenderFetchBilinear2D8888();
  out += RenderFormatRows();
  out += RenderPointTap("rexGetPointTap", false);
  out += RenderPointTap("rexGetPointTapUnnormalized", true);
  out += RenderGammaFunctions();
  out += RenderRuleFunctions();
  for (const DecodeFunction& function : kDecodeFunctions) {
    out += RenderDecodeComponent(function);
    out += RenderDecodeTexel(function);
  }
  out += RenderFetchPoint2D();
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
