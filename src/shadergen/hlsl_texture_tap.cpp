#include "shadergen/hlsl_texture_tap.h"

#include <algorithm>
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

/** The blends of TapBlendCodeEmitter as calls of the functions RenderBlendFunctions writes. */
class BlendCalls {
 public:
  explicit BlendCalls(Emitter& emitter) : e_(emitter) {}

  Value Lane8Operand(Value channel, Value width, Value sign, Value number_mode) {
    const std::array<Value, 4> arguments = {channel, width, sign, number_mode};
    return e_.Call("rexGetLane8Operand", arguments);
  }
  Value Lane8(std::span<const Value> operands, std::span<const Value> weights, Value component,
              Value width, Value sign, Value number_mode) {
    const std::string operand = GetVector(operands);
    const std::string weight = GetVector(weights);
    const std::array<Value, 6> arguments = {operand, weight, component, width, sign, number_mode};
    return e_.Call("rexBlendLane8", arguments);
  }
  Value Lane16Operand(Value code, Value width, Value sign, Value number_mode) {
    const std::array<Value, 4> arguments = {code, width, sign, number_mode};
    return e_.Call("rexGetLane16Operand", arguments);
  }
  Value Lane16(std::span<const Value> operands, std::span<const Value> weights, Value component,
               Value width, Value sign, Value number_mode) {
    const std::string operand = GetVector(operands);
    const std::string weight = GetVector(weights);
    const std::array<Value, 6> arguments = {operand, weight, component, width, sign, number_mode};
    return e_.Call("rexBlendLane16", arguments);
  }
  Value Lane32(std::span<const Value> operands, std::span<const Value> weights, Value width,
               Value sign, Value integer_bits, Value number_mode) {
    const std::string operand = GetVector(operands);
    const std::string weight = GetVector(weights);
    const std::array<Value, 6> arguments = {operand, weight,       width,
                                            sign,    integer_bits, number_mode};
    return e_.Call("rexBlendLane32", arguments);
  }
  Value Sum(std::span<const Value> operands, std::span<const Value> weights) {
    const std::string operand = GetVector(operands);
    const std::string weight = GetVector(weights);
    const std::array<Value, 2> arguments = {operand, weight};
    return e_.Call("rexBlendSum", arguments);
  }
  Value Bytes(std::span<const Value> words, std::span<const Value> weights) {
    const std::string word = GetVector(words);
    const std::string weight = GetVector(weights);
    const std::array<Value, 2> arguments = {word, weight};
    return e_.Call("rexBlendBytes", arguments);
  }

 private:
  /** A uint4 of the values, with 0 for the taps that a point fetch has not. */
  static std::string GetVector(std::span<const Value> values) {
    std::array<Value, 4> components = {"0u", "0u", "0u", "0u"};
    std::ranges::copy(values, components.begin());
    return std::format("uint4({}, {}, {}, {})", components[0], components[1], components[2],
                       components[3]);
  }

  Emitter& e_;
};

/** The conversion of a blend as a call of the function RenderBlendFunctions writes. */
class ConversionCalls {
 public:
  explicit ConversionCalls(Emitter& emitter) : e_(emitter) {}

  Value Convert(Value blend, Value fraction_bits, Value width, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {blend, fraction_bits, width, sign, number_mode};
    return e_.Call("rexConvertBlend", arguments);
  }

 private:
  Emitter& e_;
};

/** The function of one blend of TapBlendCodeEmitter. */
template <typename Emit>
std::string RenderBlendFunction(std::string_view signature, const Emit& emit) {
  std::string lines;
  Emitter e(lines);
  const Value result = emit(e);
  return std::format("\n{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result);
}

/** The functions of the blends that the blend functions of the decode classes call. */
std::string RenderBlendFunctions() {
  static constexpr std::array<Value, 4> kOperands = {"operand.x", "operand.y", "operand.z",
                                                     "operand.w"};
  static constexpr std::array<Value, 4> kWords = {"word.x", "word.y", "word.z", "word.w"};
  static constexpr std::array<Value, 4> kWeights = {"weight.x", "weight.y", "weight.z", "weight.w"};
  static constexpr u32 kWeightBits = 12;
  using Lanes = fetch::LaneBlendCodeEmitter<Emitter, GammaCalls, ConversionCalls>;
  std::string out;
  out += RenderBlendFunction(
      "uint rexConvertBlend(uint blend, uint fractionBits, uint width, uint sign, uint "
      "numberMode)",
      [](Emitter& e) {
        return Lanes(e).Convert(Value("blend"), Value("fractionBits"), Value("width"),
                                Value("sign"), Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexGetLane8Operand(uint channel, uint width, uint sign, uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane8Operand(Value("channel"), Value("width"), Value("sign"),
                                     Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexBlendLane8(uint4 operand, uint4 weight, uint component, uint width, uint sign, "
      "uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane8(kOperands, kWeights, Value("component"), Value("width"),
                              Value("sign"), Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexGetLane16Operand(uint code, uint width, uint sign, uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane16Operand(Value("code"), Value("width"), Value("sign"),
                                      Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexBlendLane16(uint4 operand, uint4 weight, uint component, uint width, uint sign, "
      "uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane16(kOperands, kWeights, Value("component"), Value("width"),
                               Value("sign"), Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexBlendLane32(uint4 operand, uint4 weight, uint width, uint sign, uint integerBits, "
      "uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane32(kOperands, kWeights, Value("width"), Value("sign"),
                               Value("integerBits"), Value("numberMode"));
      });
  out += RenderBlendFunction("uint rexBlendSum(uint4 operand, uint4 weight)",
                             [](Emitter& e) { return Lanes(e).Sum(kOperands, kWeights); });
  out += RenderBlendFunction("uint rexBlendBytes(uint4 word, uint4 weight)", [](Emitter& e) {
    return fetch::ByteBlendCodeEmitter(e).Blend(kWords, kWeights, kWeightBits);
  });
  return out;
}

/** The name of a function of a decode class, a prefix and the class. */
std::string GetClassFunctionName(std::string_view prefix, const DecodeFunction& function) {
  constexpr std::string_view kTexelPrefix = "rexDecodeTexel";
  return std::format("{}{}", prefix, function.name.substr(kTexelPrefix.size()));
}

/** The emitter of the functions of a decode class for a number of taps. */
template <size_t TapCount>
using TapBlender = fetch::TapBlendCodeEmitter<Emitter, TapCount, GammaCalls, BlendCalls>;

/** The prefix of the function of one component of a decode class. */
template <size_t TapCount>
constexpr std::string_view kComponentPrefix =
    TapCount == 1 ? "rexDecodeComponent" : "rexBlendComponent";

/** The function that gives one component of the taps of a format of a decode class. */
template <size_t TapCount>
std::string RenderComponent(const DecodeFunction& function) {
  std::string lines;
  Emitter e(lines);
  using Blender = TapBlender<TapCount>;
  typename Blender::Taps taps;
  std::array<Value, TapCount> offsets;
  typename Blender::Lanes lanes = {.gamma = Value("gammaLanes"),
                                   .border = Value("0u"),
                                   .full_border = Value("0u"),
                                   .signed_bits = Value("signedBits"),
                                   .packed_border = Value("0u")};
  std::string_view tap_parameters;
  std::string_view border_parameters;
  if constexpr (TapCount == 1) {
    taps.texels[0] = {"texel.x", "texel.y", "texel.z", "texel.w"};
    taps.is_border = {"false"};
    taps.weights = {"4096u"};
    offsets = {"positionOffset"};
    tap_parameters = "uint4 texel, uint positionOffset, ";
  } else {
    static constexpr std::array<std::array<std::string_view, 4>, 4> kTexels = {{
        {"texel0.x", "texel0.y", "texel0.z", "texel0.w"},
        {"texel1.x", "texel1.y", "texel1.z", "texel1.w"},
        {"texel2.x", "texel2.y", "texel2.z", "texel2.w"},
        {"texel3.x", "texel3.y", "texel3.z", "texel3.w"},
    }};
    for (size_t tap = 0; tap < 4; ++tap) {
      taps.texels[tap] = kTexels[tap];
    }
    taps.is_border = {"isBorder.x", "isBorder.y", "isBorder.z", "isBorder.w"};
    taps.weights = {"weight.x", "weight.y", "weight.z", "weight.w"};
    offsets = {"positionOffset.x", "positionOffset.y", "positionOffset.z", "positionOffset.w"};
    lanes.border = Value("borderColor");
    lanes.full_border = Value("fullBorder");
    lanes.packed_border = Value("packedBorder");
    tap_parameters =
        "uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint4 positionOffset, bool4 "
        "isBorder, uint4 weight, ";
    border_parameters = "uint borderColor, uint fullBorder, uint packedBorder, ";
  }
  const typename Blender::ChannelField field = {Value("word"), Value("offset"), Value("width"),
                                                Value("grid")};
  const typename Blender::Source source = {Value("source"), Value("sign"), Value("isSingle"),
                                           Value("scaleSign")};
  const Value result =
      Blender(e).Component(function.decode_class, taps, offsets, field, Value("gammaCurve"),
                           Value("component"), source, lanes, Value("numberMode"));
  return std::format(
      "\nuint {}({}uint word, uint offset, uint width, uint grid, uint gammaCurve, uint component, "
      "uint source, uint sign, bool isSingle, uint scaleSign, uint gammaLanes, uint signedBits, "
      "{}uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      GetClassFunctionName(kComponentPrefix<TapCount>, function), tap_parameters, border_parameters,
      lines, result);
}

/**
 * The function that gives the four components of the taps of a format of a decode class. It calls
 * the component function of the class for each component.
 */
template <size_t TapCount>
std::string RenderTexel(const DecodeFunction& function) {
  std::string lines;
  Emitter e(lines);
  std::deque<std::string> names;
  const auto row_value = [&names](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[format][{}]", index));
  };
  fetch::TexelDecodeCodeEmitter decoder(e);
  std::array<Value, TapCount> positions;
  if constexpr (TapCount == 1) {
    positions = {"position"};
  } else {
    positions = {"position.x", "position.y", "position.z", "position.w"};
  }
  if (!function.is_block) {
    for (Value& position : positions) {
      position = decoder.PositionOffset(position, row_value(kRowPositionShift),
                                        row_value(kRowPositionFlip));
    }
  }
  const std::string component_function = GetClassFunctionName(kComponentPrefix<TapCount>, function);
  constexpr std::array<std::string_view, 4> kSigns = {"sign.x", "sign.y", "sign.z", "sign.w"};
  const Value gamma_curve = row_value(kRowGammaCurve);
  using Blender = TapBlender<TapCount>;
  Blender blender(e);
  std::array<Value, 4> signs;
  std::array<typename Blender::ChannelField, 4> fields;
  for (u32 component = 0; component < 4; ++component) {
    const u32 first = kRowComponents + component * 4;
    signs[component] = kSigns[component];
    fields[component] = {row_value(first), row_value(first + 1), row_value(first + 2),
                         row_value(first + 3)};
  }
  const typename Blender::Lanes lanes = blender.GetLanes(function.decode_class, fields, signs,
                                                         Value("borderColor"), Value("forceAlpha"));
  std::array<std::string, 4> calls;
  for (u32 component = 0; component < 4; ++component) {
    std::array<Value, TapCount> offsets;
    for (size_t tap = 0; tap < TapCount; ++tap) {
      offsets[tap] = decoder.GetComponentOffset(function.decode_class, component, positions[tap]);
    }
    std::string tap_arguments;
    std::string border_arguments;
    if constexpr (TapCount == 1) {
      tap_arguments = std::format("texel, {}", offsets[0]);
    } else {
      tap_arguments =
          std::format("texel0, texel1, texel2, texel3, uint4({}, {}, {}, {}), isBorder, weight",
                      offsets[0], offsets[1], offsets[2], offsets[3]);
      border_arguments =
          std::format("{}, {}, {}, ", lanes.border, lanes.full_border, lanes.packed_border);
    }
    const typename Blender::Source source =
        blender.GetSource(function.decode_class, component, fields, signs);
    const typename Blender::ChannelField& field = fields[component];
    calls[component] =
        std::format("{}({}, {}, {}, {}, {}, {}, {}u, {}, {}, {}, {}, {}, {}, {}numberMode)",
                    component_function, tap_arguments, field.word, field.offset, field.width,
                    field.grid, gamma_curve, component, source.index, source.sign, source.is_single,
                    source.scale_sign, lanes.gamma, lanes.signed_bits, border_arguments);
  }
  constexpr std::string_view kSignature =
      TapCount == 1
          ? "(uint4 texel, uint format, uint position, uint4 sign, uint numberMode)"
          : "(uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint format, uint4 position, "
            "bool4 isBorder, uint4 weight, uint4 sign, uint numberMode, uint borderColor, uint "
            "forceAlpha)";
  return std::format(
      "\nuint4 {}{}\n"
      "{{\n"
      "{}"
      "\treturn uint4({}, {}, {}, {});\n"
      "}}\n",
      GetClassFunctionName(TapCount == 1 ? "rexDecodeTexel" : "rexBlendTexel", function),
      kSignature, lines, calls[0], calls[1], calls[2], calls[3]);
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

std::string RenderFetchBilinear2D() {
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
        "\t\t{0}(asuint(texCoord.x), {1}, {2}, column, isColumnBorder, columnWeight);\n"
        "\t\t{0}(asuint(texCoord.y), {3}, {4}, row, isRowBorder, rowWeight);\n",
        function, width, column_clamp_mode, height, row_clamp_mode);
  };

  std::deque<std::string> names;
  const auto row_value = [&names, &format](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[{}][{}]", format, index));
  };
  fetch::TapIndexCodeEmitter<Emitter> tap_index(e);
  const Value unit_shift_x = row_value(kRowUnitShiftX);
  const Value unit_shift_y = row_value(kRowUnitShiftY);
  const auto first_column = tap_index.Unit(Value("column.x"), unit_shift_x);
  const auto second_column = tap_index.Unit(Value("column.y"), unit_shift_x);
  const auto first_row = tap_index.Unit(Value("row.x"), unit_shift_y);
  const auto second_row = tap_index.Unit(Value("row.y"), unit_shift_y);
  const std::array columns = {first_column, second_column};
  const std::array rows = {first_row, second_row};
  std::array<Value, 4> block_texels;
  std::array<Value, 4> unit_positions;
  for (size_t tap = 0; tap < 4; ++tap) {
    block_texels[tap] =
        fetch::BlockDecodeCodeEmitter(e).Texel(columns[tap & 1].position, rows[tap >> 1].position);
    unit_positions[tap] = columns[tap & 1].position;
  }
  const std::array<Value, 2> column_weights = {"columnWeight.x", "columnWeight.y"};
  const std::array<Value, 2> row_weights = {"rowWeight.x", "rowWeight.y"};
  const std::array<Value, 2> is_column_border = {"isColumnBorder.x", "isColumnBorder.y"};
  const std::array<Value, 2> is_row_border = {"isRowBorder.x", "isRowBorder.y"};
  const std::array<Value, 4> weights =
      fetch::EmitTapWeights<Emitter>(e, column_weights, row_weights);
  const std::array<Value, 4> is_border =
      fetch::EmitTapBorders<Emitter>(e, is_column_border, is_row_border);
  const std::string unit_lines = lines;
  lines.clear();

  std::string loads;
  for (size_t tap = 0; tap < 4; ++tap) {
    loads += std::format("\tuint4 texel{} = texels.Load(int3({}, {}, 0));\n", tap,
                         columns[tap & 1].index, rows[tap >> 1].index);
  }
  std::string cases;
  for (const DecodeFunction& function : kDecodeFunctions) {
    const std::array<Value, 4>& positions = function.is_block ? block_texels : unit_positions;
    cases += std::format(
        "\tcase {}u:\n"
        "\t\tvalue = {}(texel0, texel1, texel2, texel3, {}, uint4({}, {}, {}, {}), bool4({}, {}, "
        "{}, {}), uint4({}, {}, {}, {}), uint4({}, {}, {}, {}), {}, {}, {});\n"
        "\t\tbreak;\n",
        static_cast<u32>(function.decode_class), GetClassFunctionName("rexBlendTexel", function),
        format, positions[0], positions[1], positions[2], positions[3], is_border[0], is_border[1],
        is_border[2], is_border[3], weights[0], weights[1], weights[2], weights[3], signs[0],
        signs[1], signs[2], signs[3], number_mode, border_color, force_alpha);
  }

  const std::array<Value, 4> blended = {"value.x", "value.y", "value.z", "value.w"};
  const std::array<Value, 4> result =
      fetch::TexelDecodeCodeEmitter(e).Finish(blended, exponent_bias, swizzle);
  return std::format(
      "\nfloat4 rexFetchBilinear2D(Texture2D<uint4> texels, rexTextureFetch fetch, float2 "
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
      "{}"
      "{}"
      "\tuint4 value = uint4(0u, 0u, 0u, 0u);\n"
      "\tswitch ({})\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "{}"
      "\treturn asfloat(uint4({}, {}, {}, {}));\n"
      "}}\n",
      field_lines, taps("rexGetBilinearTapsUnnormalized"), taps("rexGetBilinearTaps"), unit_lines,
      loads, row_value(kRowDecodeClass), cases, lines, result[0], result[1], result[2], result[3]);
}

}  // namespace

std::string RenderTextureTapFunctions() {
  std::string out = "\n#ifndef REXGLUE_SHADER_TEXTURE_TAP\n#define REXGLUE_SHADER_TEXTURE_TAP\n";
  out += RenderBilinearTaps("rexGetBilinearTaps", false);
  out += RenderBilinearTaps("rexGetBilinearTapsUnnormalized", true);
  out += RenderFormatRows();
  out += RenderPointTap("rexGetPointTap", false);
  out += RenderPointTap("rexGetPointTapUnnormalized", true);
  out += RenderGammaFunctions();
  out += RenderBlendFunctions();
  for (const DecodeFunction& function : kDecodeFunctions) {
    out += RenderComponent<1>(function);
    out += RenderTexel<1>(function);
  }
  out += RenderFetchPoint2D();
  for (const DecodeFunction& function : kDecodeFunctions) {
    out += RenderComponent<4>(function);
    out += RenderTexel<4>(function);
  }
  out += RenderFetchBilinear2D();
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
