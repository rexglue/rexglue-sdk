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
#include "shadergen/hlsl_texture_fetch.h"
#include "shadergen/texture_anisotropy_code.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_block_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_gamma_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/texture_lod_code.h"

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

 private:
  Value CallOne(std::string_view function, Value argument) {
    const std::array<Value, 1> arguments = {argument};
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
  Value Lane8Result(Value blend, Value lane_bits, Value width, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {blend, lane_bits, width, sign, number_mode};
    return e_.Call("rexGetLane8Result", arguments);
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
  Value Lane16Result(Value sum, Value lane_bits, Value width, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {sum, lane_bits, width, sign, number_mode};
    return e_.Call("rexGetLane16Result", arguments);
  }
  Value Lane32(std::span<const Value> operands, std::span<const Value> weights, Value width,
               Value sign, Value integer_bits, Value number_mode) {
    const std::string operand = GetVector(operands);
    const std::string weight = GetVector(weights);
    const std::array<Value, 6> arguments = {operand, weight,       width,
                                            sign,    integer_bits, number_mode};
    return e_.Call("rexBlendLane32", arguments);
  }
  Value Lane32Result(Value whole, Value sixteenths, Value width, Value sign, Value integer_bits,
                     Value number_mode) {
    const std::array<Value, 6> arguments = {whole, sixteenths,   width,
                                            sign,  integer_bits, number_mode};
    return e_.Call("rexGetLane32Result", arguments);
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
  out += RenderBlendFunction(
      "uint rexGetLane8Result(uint blend, uint laneBits, uint width, uint sign, uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane8Result(Value("blend"), Value("laneBits"), Value("width"),
                                    Value("sign"), Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexGetLane16Result(uint sum, uint laneBits, uint width, uint sign, uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane16Result(Value("sum"), Value("laneBits"), Value("width"), Value("sign"),
                                     Value("numberMode"));
      });
  out += RenderBlendFunction(
      "uint rexGetLane32Result(uint whole, uint sixteenths, uint width, uint sign, uint "
      "integerBits, uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane32Result(Value("whole"), Value("sixteenths"), Value("width"),
                                     Value("sign"), Value("integerBits"), Value("numberMode"));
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

/** The components of the `sign` parameter of a function. */
std::array<Value, 4> GetSigns() {
  return {"sign.x", "sign.y", "sign.z", "sign.w"};
}

/** The constructor of a vector of four values. */
std::string GetVector4(std::string_view type, std::span<const Value, 4> values) {
  return std::format("{}({}, {}, {}, {})", type, values[0], values[1], values[2], values[3]);
}

/** The components of the parameters `texel0` to `texel3` of a function. */
constexpr std::array<std::array<Value, 4>, 4> kTexels = {{
    {"texel0.x", "texel0.y", "texel0.z", "texel0.w"},
    {"texel1.x", "texel1.y", "texel1.z", "texel1.w"},
    {"texel2.x", "texel2.y", "texel2.z", "texel2.w"},
    {"texel3.x", "texel3.y", "texel3.z", "texel3.w"},
}};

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
    taps.texels = kTexels;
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
  const Value gamma_curve = row_value(kRowGammaCurve);
  using Blender = TapBlender<TapCount>;
  Blender blender(e);
  const std::array<Value, 4> signs = GetSigns();
  std::array<typename Blender::ChannelField, 4> fields;
  for (u32 component = 0; component < 4; ++component) {
    const u32 first = kRowComponents + component * 4;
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

/** The emitter of the functions of a mip level. */
using LevelBlender = TapBlender<4>;

/** A conversion of the byte blends, and the suffix of its functions. */
struct LevelRule {
  fetch::LevelBlendRule rule;
  std::string_view name;
};

constexpr std::array<LevelRule, 4> kLevelRules = {{
    {fetch::LevelBlendRule::kLane, "Lane"},
    {fetch::LevelBlendRule::kWord, "Word"},
    {fetch::LevelBlendRule::kFloat, "Float"},
    {fetch::LevelBlendRule::kPacked, "Packed"},
}};

/** True for a decode class that has operand functions of a mip level. */
constexpr bool HasLevelFunction(const DecodeFunction& function) {
  return LevelBlender::GetLevelClass(function.decode_class) == function.decode_class;
}

/** The case labels of the decode classes that a condition selects. */
template <typename Condition>
std::string GetCaseLabels(const Condition& condition) {
  std::string labels;
  for (const DecodeFunction& function : kDecodeFunctions) {
    if (condition(function.decode_class)) {
      labels += std::format("\tcase {}u:\n", static_cast<u32>(function.decode_class));
    }
  }
  return labels;
}

/** The fields of a component in the row of `format`, whose names `names` holds. */
LevelBlender::ChannelField GetRowField(std::deque<std::string>& names, u32 component) {
  const auto row_value = [&](u32 index) -> Value {
    return names.emplace_back(
        std::format("rexTextureFormatRows[format][{}]", kRowComponents + component * 4 + index));
  };
  return {row_value(0), row_value(1), row_value(2), row_value(3)};
}

/** The functions that give the channels of the taps of a block class. */
std::string RenderLevelChannels(const DecodeFunction& function) {
  static constexpr std::array<Value, 4> kOffsets = {"positionOffset.x", "positionOffset.y",
                                                    "positionOffset.z", "positionOffset.w"};
  static constexpr std::array<Value, 4> kPositions = {"position.x", "position.y", "position.z",
                                                      "position.w"};
  std::string lines;
  Emitter e(lines);
  LevelBlender::Taps taps;
  taps.texels = kTexels;
  const LevelBlender::ChannelField field = {Value("0u"), Value("0u"), Value("width"), Value("0u")};
  const std::array<Value, 4> channels =
      LevelBlender(e).GetChannels(function.decode_class, taps, kOffsets, field);
  const std::string component_function =
      GetClassFunctionName("rexGetLevelComponentChannels", function);
  std::string out = std::format(
      "\nuint4 {}(uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint4 positionOffset, "
      "uint width)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      component_function, lines, GetVector4("uint4", channels));

  std::string texel_lines;
  Emitter texel_emitter(texel_lines);
  fetch::TexelDecodeCodeEmitter decoder(texel_emitter);
  std::deque<std::string> names;
  std::string statements;
  for (u32 component = 0; component < 4; ++component) {
    std::array<Value, 4> offsets;
    for (size_t tap = 0; tap < 4; ++tap) {
      offsets[tap] = decoder.GetComponentOffset(function.decode_class, component, kPositions[tap]);
    }
    statements += std::format("\tchannels[{}] = {}(texel0, texel1, texel2, texel3, {}, {});\n",
                              component, component_function, GetVector4("uint4", offsets),
                              GetRowField(names, component).width);
  }
  out += std::format(
      "\nvoid {}(inout uint4 channels[4], uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, "
      "uint format, uint4 position)\n"
      "{{\n"
      "{}"
      "{}"
      "}}\n",
      GetClassFunctionName("rexGetLevelChannels", function), texel_lines, statements);
  return out;
}

/**
 * The function that gives the operands of one component of a mip level for a decode class. A block
 * class takes the result of its channel function, and the other classes take the texels.
 */
std::string RenderLevelComponent(const DecodeFunction& function) {
  static constexpr std::array<Value, 4> kChannels = {"channel.x", "channel.y", "channel.z",
                                                     "channel.w"};
  static constexpr std::array<Value, 4> kOffsets = {"positionOffset.x", "positionOffset.y",
                                                    "positionOffset.z", "positionOffset.w"};
  std::string lines;
  Emitter e(lines);
  LevelBlender blender(e);
  LevelBlender::Taps taps;
  taps.texels = kTexels;
  taps.is_border = {"isBorder.x", "isBorder.y", "isBorder.z", "isBorder.w"};
  const LevelBlender::ChannelField field = {Value("word"), Value("offset"), Value("width"),
                                            Value("grid")};
  const LevelBlender::Source source = {Value("source"), Value("sign"), Value("isSingle"),
                                       Value("scaleSign")};
  const LevelBlender::Lanes lanes = {Value("gammaLanes"), Value("borderColor"), Value("fullBorder"),
                                     Value("signedBits"), Value("packedBorder")};
  std::array<Value, 4> channels = kChannels;
  if (!function.is_block &&
      LevelBlender::GetLevelRule(function.decode_class) == fetch::LevelBlendRule::kLane) {
    channels = blender.GetChannels(function.decode_class, taps, kOffsets, field);
  }
  const LevelBlender::LevelOperands operands = blender.LevelComponent(
      function.decode_class, taps, channels, kOffsets, field, Value("gammaCurve"),
      Value("component"), source, lanes, Value("numberMode"));
  return std::format(
      "\nuint4 {}(out bool isSigned, out uint3 laneBits, {}bool4 isBorder, uint word, uint offset, "
      "uint width, uint grid, uint gammaCurve, uint component, uint source, uint sign, bool "
      "isSingle, uint scaleSign, uint gammaLanes, uint signedBits, uint borderColor, uint "
      "fullBorder, uint packedBorder, uint numberMode)\n"
      "{{\n"
      "{}"
      "\tisSigned = {};\n"
      "\tlaneBits = uint3({}, {}, {});\n"
      "\treturn {};\n"
      "}}\n",
      GetClassFunctionName("rexGetLevelComponent", function),
      function.is_block
          ? "uint4 channel, "
          : "uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint4 positionOffset, ",
      lines, operands.is_signed, operands.bits.blended, operands.bits.single, operands.bits.tap,
      GetVector4("uint4", operands.words));
}

/** The function that gives the operands of the four components of a mip level. */
std::string RenderLevelTexel(const DecodeFunction& function) {
  std::string lines;
  Emitter e(lines);
  std::deque<std::string> names;
  const auto row_value = [&names](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[format][{}]", index));
  };
  fetch::TexelDecodeCodeEmitter decoder(e);
  std::array<Value, 4> positions = {"position.x", "position.y", "position.z", "position.w"};
  if (!function.is_block) {
    for (Value& position : positions) {
      position = decoder.PositionOffset(position, row_value(kRowPositionShift),
                                        row_value(kRowPositionFlip));
    }
  }
  LevelBlender blender(e);
  const std::array<Value, 4> signs = GetSigns();
  std::array<LevelBlender::ChannelField, 4> fields;
  for (u32 component = 0; component < 4; ++component) {
    fields[component] = GetRowField(names, component);
  }
  const LevelBlender::Lanes lanes = blender.GetLanes(function.decode_class, fields, signs,
                                                     Value("borderColor"), Value("forceAlpha"));
  std::string statements;
  std::array<Value, 4> channel_signs;
  std::array<Value, 4> scale_signs;
  for (u32 component = 0; component < 4; ++component) {
    std::string tap_arguments = std::format("channels[{}]", component);
    if (!function.is_block) {
      std::array<Value, 4> offsets;
      for (size_t tap = 0; tap < 4; ++tap) {
        offsets[tap] = decoder.GetComponentOffset(function.decode_class, component, positions[tap]);
      }
      tap_arguments =
          std::format("texel0, texel1, texel2, texel3, {}", GetVector4("uint4", offsets));
    }
    const LevelBlender::Source source =
        blender.GetSource(function.decode_class, component, fields, signs);
    channel_signs[component] = source.sign;
    scale_signs[component] = source.scale_sign;
    const LevelBlender::ChannelField& field = fields[component];
    statements += std::format(
        "\ttexel.operands[{0}] = {1}(texel.isSigned[{0}], texel.laneBits[{0}], {2}, isBorder, {3}, "
        "{4}, {5}, {6}, {7}, {0}u, {8}, {9}, {10}, {11}, {12}, {13}, {14}, {15}, {16}, "
        "numberMode);\n",
        component, GetClassFunctionName("rexGetLevelComponent", function), tap_arguments,
        field.word, field.offset, field.width, field.grid, row_value(kRowGammaCurve), source.index,
        source.sign, source.is_single, source.scale_sign, lanes.gamma, lanes.signed_bits,
        lanes.border, lanes.full_border, lanes.packed_border);
  }
  return std::format(
      "\nvoid {}(inout rexLevelTexel texel, {}, uint format, uint4 position, bool4 isBorder, uint4 "
      "sign, uint numberMode, uint borderColor, uint forceAlpha)\n"
      "{{\n"
      "{}"
      "{}"
      "\ttexel.signs = {};\n"
      "\ttexel.scaleSigns = {};\n"
      "}}\n",
      GetClassFunctionName("rexGetLevelTexel", function),
      function.is_block ? "uint4 channels[4]"
                        : "uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3",
      lines, statements, GetVector4("uint4", channel_signs), GetVector4("uint4", scale_signs));
}

/** The struct of the operands of a mip level and the function that adds a level to a tap. */
std::string RenderLevelSum() {
  static constexpr std::array<Value, 4> kOperands = {"operand.x", "operand.y", "operand.z",
                                                     "operand.w"};
  static constexpr std::array<Value, 4> kWeights = {"weight.x", "weight.y", "weight.z", "weight.w"};
  static constexpr std::array<Value, 4> kSums = {"sum.x", "sum.y", "sum.z", "sum.w"};
  std::string lines;
  Emitter e(lines);
  fetch::LevelBlendCodeEmitter<Emitter> blends(e);
  const std::array<Value, 4> bytes = blends.Bytes(kOperands, kWeights, Value("isSigned"));
  const fetch::LaneBits<Value> bits = {Value("laneBits.x"), Value("laneBits.y"),
                                       Value("laneBits.z")};
  const std::array<Value, 4> sums =
      blends.AddLevel(kSums, bytes, bits, Value("levelWeight"), Value("isBlended"));
  return std::format(
      "\nstruct rexLevelTexel\n"
      "{{\n"
      "    // The operand of each tap, for each component.\n"
      "    uint4 operands[4];\n"
      "    bool isSigned[4];\n"
      "    // The fraction bits of a blended level, of a single level and of a tap.\n"
      "    uint3 laneBits[4];\n"
      "    // The sign mode of each component and the one that selects its scale.\n"
      "    uint4 signs;\n"
      "    uint4 scaleSigns;\n"
      "}};\n"
      "\nuint4 rexAddLevel(uint4 sum, uint4 operand, uint4 weight, bool isSigned, uint3 laneBits, "
      "uint levelWeight, bool isBlended)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      lines, GetVector4("uint4", sums));
}

/** The function that adds a tap to the byte blends of a component. */
std::string RenderTapSum() {
  static constexpr std::array<Value, 4> kSums = {"sum.x", "sum.y", "sum.z", "sum.w"};
  static constexpr std::array<Value, 4> kBytes = {"bytes.x", "bytes.y", "bytes.z", "bytes.w"};
  std::string lines;
  Emitter e(lines);
  const std::array<Value, 4> sums = fetch::LevelBlendCodeEmitter<Emitter>(e).AddTap(
      kSums, kBytes, Value("tapBits"), Value("tapWeight"));
  return std::format(
      "\nuint4 rexAddTap(uint4 sum, uint4 bytes, uint tapBits, uint tapWeight)\n"
      "{{\n"
      "{}"
      "\treturn uint4({}, {}, {}, {});\n"
      "}}\n",
      lines, sums[0], sums[1], sums[2], sums[3]);
}

/** The functions that convert the byte blends of the decode classes of one rule. */
std::string RenderLevelResult(const LevelRule& level_rule) {
  static constexpr std::array<Value, 4> kSums = {"sum.x", "sum.y", "sum.z", "sum.w"};
  using Blender = TapBlender<1>;
  std::string lines;
  Emitter e(lines);
  const Blender::ChannelField field = {Value("word"), Value("offset"), Value("width"),
                                       Value("grid")};
  const Blender::Source source = {Value("0u"), Value("sign"), Value("false"), Value("scaleSign")};
  const Blender::Lanes lanes = {Value("gammaLanes"), Value("0u"), Value("0u"), Value("0u"),
                                Value("0u")};
  const std::array<Value, 4> bytes =
      fetch::LevelBlendCodeEmitter<Emitter>(e).Total(kSums, Value("weightBits"));
  const Value result = Blender(e).LevelResult(level_rule.rule, Value("decodeClass"), bytes, field,
                                              Value("gammaCurve"), source, lanes,
                                              Value("isBlended"), Value("numberMode"));
  std::string out = std::format(
      "\nuint rexConvertLevelComponent{}(uint4 sum, uint weightBits, bool isBlended, uint "
      "decodeClass, uint word, uint offset, uint width, uint grid, uint gammaCurve, uint sign, "
      "uint "
      "scaleSign, uint gammaLanes, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      level_rule.name, lines, result);

  std::string texel_lines;
  Emitter texel_emitter(texel_lines);
  const std::array<Value, 4> signs = GetSigns();
  const Value gamma_lanes = Blender(texel_emitter).GetGammaLanes(signs);
  std::deque<std::string> names;
  std::array<std::string, 4> calls;
  std::array<Value, 4> results;
  for (u32 component = 0; component < 4; ++component) {
    const LevelBlender::ChannelField row_field = GetRowField(names, component);
    calls[component] = std::format(
        "rexConvertLevelComponent{0}(sums[{1}], weightBits, isBlended, "
        "rexTextureFormatRows[format][{2}], {3}, {4}, {5}, {6}, rexTextureFormatRows[format][{7}], "
        "texel.signs[{1}], texel.scaleSigns[{1}], {8}, numberMode)",
        level_rule.name, component, static_cast<u32>(kRowDecodeClass), row_field.word,
        row_field.offset, row_field.width, row_field.grid, static_cast<u32>(kRowGammaCurve),
        gamma_lanes);
    results[component] = calls[component];
  }
  out += std::format(
      "\nuint4 rexConvertLevelTexel{}(uint4 sums[4], uint weightBits, bool isBlended, "
      "rexLevelTexel "
      "texel, uint format, uint4 sign, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      level_rule.name, texel_lines, GetVector4("uint4", results));
  return out;
}

/** The function of the line of the anisotropic taps along one axis. */
std::string RenderTapLine() {
  std::string lines;
  Emitter e(lines);
  using Taps = fetch::AnisotropicTapCodeEmitter<Emitter>;
  const Taps::NormalizedCoordinate coordinate = {Value("normalized.x"), Value("normalized.y")};
  const auto line = Taps(e).Line(coordinate, Value("gradient"), Value("ratio"), Value("tapCount"));
  return std::format(
      "\nvoid rexGetTapLine(uint2 normalized, uint gradient, uint ratio, uint tapCount, out uint2 "
      "first, out uint2 halfStep)\n"
      "{{\n"
      "{}"
      "\tfirst = uint2({}, {});\n"
      "\thalfStep = uint2({}, {});\n"
      "}}\n",
      lines, line.first.whole, line.first.fraction, line.half_step.whole, line.half_step.fraction);
}

/** The function of the coordinate of one anisotropic tap along one axis. */
std::string RenderTapCoordinate() {
  std::string lines;
  Emitter e(lines);
  using Taps = fetch::AnisotropicTapCodeEmitter<Emitter>;
  const Taps::TapLine line = {{Value("first.x"), Value("first.y")},
                              {Value("halfStep.x"), Value("halfStep.y")}};
  const auto coordinate = Taps(e).Tap(line, Value("tap"));
  return std::format(
      "\nuint2 rexGetTapCoordinate(uint2 first, uint2 halfStep, uint tap)\n"
      "{{\n"
      "{}"
      "\treturn uint2({}, {});\n"
      "}}\n",
      lines, coordinate.whole, coordinate.fraction);
}

/** The function of the texels that a point or a linear fetch reads along one axis of a level. */
std::string RenderLevelTaps() {
  using Coordinates = fetch::TexelCoordinateCodeEmitter<Emitter>;
  const Coordinates::TexelCoordinate coordinate = {Value("coordinate"), Value("isNegative")};
  std::string lines;
  Emitter e(lines);
  Coordinates coordinates(e);
  fetch::TapIndexCodeEmitter<Emitter> indices(e);
  const auto taps = coordinates.LinearTaps(coordinate, Value("size"), Value("clampMode"));
  const auto first = indices.Index(taps.first, Value("size"), Value("clampMode"), true);
  const auto second = indices.Index(taps.second, Value("size"), Value("clampMode"), true);
  const std::string linear_lines = lines;
  lines.clear();
  const Value tap = coordinates.PointTap(coordinate);
  const auto point = indices.Index(tap, Value("size"), Value("clampMode"), false);
  return std::format(
      "\nvoid rexGetLevelTaps(uint coordinate, bool isNegative, uint size, uint clampMode, bool "
      "isLinear, out uint2 texel, out bool2 isBorder, out uint2 weight)\n"
      "{{\n"
      "\tif (isLinear)\n"
      "\t{{\n"
      "{}"
      "\ttexel = uint2({}, {});\n"
      "\tisBorder = bool2({}, {});\n"
      "\tweight = uint2({}, {});\n"
      "\t}}\n"
      "\telse\n"
      "\t{{\n"
      "{}"
      "\ttexel = uint2({}, {});\n"
      "\tisBorder = bool2({}, {});\n"
      "\tweight = uint2(64u, 0u);\n"
      "\t}}\n"
      "}}\n",
      linear_lines, first.index, second.index, first.is_border, second.is_border, taps.first_weight,
      taps.second_weight, lines, point.index, point.index, point.is_border, point.is_border);
}

std::string RenderFetchPoint2D() {
  std::string lines;
  Emitter e(lines);
  const HLSLTexelFields fields = EmitHLSLTexelFields(e);
  const Value width = fields.sizes[0];
  const Value height = fields.sizes[1];
  const Value column_clamp_mode = fields.clamp_modes[0];
  const Value row_clamp_mode = fields.clamp_modes[1];
  const Value format = fields.format;
  const std::array<Value, 4>& signs = fields.signs;
  const Value number_mode = fields.number_mode;
  const Value border_color = fields.border_color;
  const Value force_alpha = fields.force_alpha;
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
      decoded, is_border, border_color, force_alpha, fields.exponent_bias, fields.swizzle);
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

/** What the four taps of a bilinear fetch read. */
struct BilinearTexels {
  std::array<fetch::TapIndexCodeEmitter<Emitter>::TapUnit, 2> columns;
  std::array<fetch::TapIndexCodeEmitter<Emitter>::TapUnit, 2> rows;
  /** The texel of each tap in its block. */
  std::array<Value, 4> block_texels;
  /** The column of each tap in its unit. */
  std::array<Value, 4> positions;
  std::array<Value, 4> weights;
  std::array<Value, 4> is_border;
};

/**
 * The texels of the two columns and the two rows that the variables `column`, `isColumnBorder`,
 * `columnWeight`, `row`, `isRowBorder` and `rowWeight` of a function hold.
 */
BilinearTexels EmitBilinearTexels(Emitter& e, Value unit_shift_x, Value unit_shift_y) {
  fetch::TapIndexCodeEmitter<Emitter> tap_index(e);
  BilinearTexels texels;
  texels.columns[0] = tap_index.Unit(Value("column.x"), unit_shift_x);
  texels.columns[1] = tap_index.Unit(Value("column.y"), unit_shift_x);
  texels.rows[0] = tap_index.Unit(Value("row.x"), unit_shift_y);
  texels.rows[1] = tap_index.Unit(Value("row.y"), unit_shift_y);
  for (size_t tap = 0; tap < 4; ++tap) {
    texels.positions[tap] = texels.columns[tap & 1].position;
    texels.block_texels[tap] = fetch::BlockDecodeCodeEmitter(e).Texel(
        texels.positions[tap], texels.rows[tap >> 1].position);
  }
  const std::array<Value, 2> column_weights = {"columnWeight.x", "columnWeight.y"};
  const std::array<Value, 2> row_weights = {"rowWeight.x", "rowWeight.y"};
  const std::array<Value, 2> is_column_border = {"isColumnBorder.x", "isColumnBorder.y"};
  const std::array<Value, 2> is_row_border = {"isRowBorder.x", "isRowBorder.y"};
  texels.weights = fetch::EmitTapWeights<Emitter>(e, column_weights, row_weights);
  texels.is_border = fetch::EmitTapBorders<Emitter>(e, is_column_border, is_row_border);
  return texels;
}

std::string RenderFetchBilinear2D() {
  std::string lines;
  Emitter e(lines);
  const HLSLTexelFields fields = EmitHLSLTexelFields(e);
  const Value width = fields.sizes[0];
  const Value height = fields.sizes[1];
  const Value column_clamp_mode = fields.clamp_modes[0];
  const Value row_clamp_mode = fields.clamp_modes[1];
  const Value format = fields.format;
  const std::array<Value, 4>& signs = fields.signs;
  const Value number_mode = fields.number_mode;
  const Value border_color = fields.border_color;
  const Value force_alpha = fields.force_alpha;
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
  const auto texels = EmitBilinearTexels(e, row_value(kRowUnitShiftX), row_value(kRowUnitShiftY));
  const std::array<Value, 4>& weights = texels.weights;
  const std::array<Value, 4>& is_border = texels.is_border;
  const std::string unit_lines = lines;
  lines.clear();

  std::string loads;
  for (size_t tap = 0; tap < 4; ++tap) {
    loads += std::format("\tuint4 texel{} = texels.Load(int3({}, {}, 0));\n", tap,
                         texels.columns[tap & 1].index, texels.rows[tap >> 1].index);
  }
  std::string cases;
  for (const DecodeFunction& function : kDecodeFunctions) {
    const std::array<Value, 4>& positions =
        function.is_block ? texels.block_texels : texels.positions;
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
      fetch::TexelDecodeCodeEmitter(e).Finish(blended, fields.exponent_bias, fields.swizzle);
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

/** The function that fetches a 2D texture with every step from the gradients to the result. */
std::string RenderFetch2D() {
  static constexpr std::array<std::string_view, 2> kNames = {"column", "row"};
  static constexpr std::array<std::string_view, 2> kAxes = {"x", "y"};
  std::string lines;
  Emitter e(lines);
  fetch::TextureLODCodeEmitter<Emitter> lod(e);
  fetch::AnisotropicTapCodeEmitter<Emitter> taps(e);
  const HLSLTexelFields fields = EmitHLSLTexelFields(e);
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value is_blended = e.Compare(alu::IntCompare::kNotEqual, Value("level.secondWeight"), zero);
  const Value two = e.Constant(2);
  const Value level_count = e.Select(is_blended, two, one);
  const Value whole_weight = e.Constant(64);
  const Value first_weight =
      e.Int(alu::IntOp::kSubtract, whole_weight, Value("level.secondWeight"));
  const Value weight_bits = taps.WeightBits(Value("level.tapCount"));
  const Value has_line = e.Compare(alu::IntCompare::kGreater, Value("level.tapCount"), one);
  std::string setup = lines;
  lines.clear();
  for (size_t axis = 0; axis < 2; ++axis) {
    setup += std::format(
        "\tuint2 {0}First;\n"
        "\tuint {0}Texels;\n"
        "\trexGetNormalizedCoordinate(asuint(texCoord.{1}), {2}, isUnnormalized, {0}First, "
        "{0}Texels);\n"
        "\tuint2 {0}HalfStep = uint2(0u, 0u);\n",
        kNames[axis], kAxes[axis], fields.clamp_modes[axis]);
  }
  const Value gradient_x =
      e.Select(Value("level.isHorizontal"), Value("gradientH.x"), Value("gradientV.x"));
  const Value gradient_y =
      e.Select(Value("level.isHorizontal"), Value("gradientH.y"), Value("gradientV.y"));
  const std::string line_lines = std::format(
      "\tif ({})\n"
      "\t{{\n"
      "{}"
      "\trexGetTapLine(columnFirst, {}, level.ratio, level.tapCount, columnFirst, "
      "columnHalfStep);\n"
      "\trexGetTapLine(rowFirst, {}, level.ratio, level.tapCount, rowFirst, rowHalfStep);\n"
      "\t}}\n",
      has_line, lines, gradient_x, gradient_y);
  lines.clear();

  const Value tap_weight = taps.Weight(Value("tap"), Value("level.tapCount"), weight_bits);
  const std::string tap_lines = lines;
  lines.clear();

  // The body of the loop over the mip levels.
  const Value mip_level = e.Int(alu::IntOp::kAdd, Value("level.first"), Value("i"));
  const Value is_first = e.Compare(alu::IntCompare::kEqual, Value("i"), zero);
  const Value level_weight = e.Select(is_first, first_weight, Value("level.secondWeight"));
  std::string level_lines;
  for (size_t axis = 0; axis < 2; ++axis) {
    const Value size = lod.LevelSize(fields.sizes[axis], mip_level);
    level_lines += lines;
    lines.clear();
    level_lines += std::format(
        "\tbool is{0}Negative;\n"
        "\tuint {1}Coordinate = rexGetLevelCoordinate({1}Tap, {1}Texels, offset.{2}, {3}, {4}, "
        "is{0}Negative);\n"
        "\tuint2 {1};\n"
        "\tbool2 is{0}Border;\n"
        "\tuint2 {1}Weight;\n"
        "\trexGetLevelTaps({1}Coordinate, is{0}Negative, {3}, {4}, level.isLinear, {1}, "
        "is{0}Border, {1}Weight);\n",
        axis ? "Row" : "Column", kNames[axis], kAxes[axis], size, fields.clamp_modes[axis]);
  }
  std::deque<std::string> names;
  const auto row_value = [&names, &fields](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[{}][{}]", fields.format, index));
  };
  const auto texels = EmitBilinearTexels(e, row_value(kRowUnitShiftX), row_value(kRowUnitShiftY));
  level_lines += lines;
  lines.clear();
  level_lines += std::format("\tuint4 texel0 = texels.Load(int3({}, {}, {}));\n",
                             texels.columns[0].index, texels.rows[0].index, mip_level);
  std::string loads;
  for (size_t tap = 1; tap < 4; ++tap) {
    level_lines += std::format("\tuint4 texel{} = uint4(0u, 0u, 0u, 0u);\n", tap);
    loads += std::format("\ttexel{} = texels.Load(int3({}, {}, {}));\n", tap,
                         texels.columns[tap & 1].index, texels.rows[tap >> 1].index, mip_level);
  }
  level_lines += std::format("\tif (level.isLinear)\n\t{{\n{}\t}}\n", loads);

  const std::string signs = GetVector4("uint4", fields.signs);
  std::string channel_cases;
  std::string operand_cases;
  for (const DecodeFunction& function : kDecodeFunctions) {
    if (function.is_block) {
      channel_cases += std::format(
          "\tcase {}u:\n"
          "\t\t{}(channels, texel0, texel1, texel2, texel3, {}, {});\n"
          "\t\tbreak;\n",
          static_cast<u32>(function.decode_class),
          GetClassFunctionName("rexGetLevelChannels", function), fields.format,
          GetVector4("uint4", texels.block_texels));
    }
    if (HasLevelFunction(function)) {
      operand_cases += std::format(
          "{}"
          "\t\t{}(texel, {}, {}, {}, {}, {}, {}, {}, {});\n"
          "\t\tbreak;\n",
          GetCaseLabels([&](fetch::TextureDecodeClass decode_class) {
            return LevelBlender::GetLevelClass(decode_class) == function.decode_class;
          }),
          GetClassFunctionName("rexGetLevelTexel", function),
          function.is_block ? "channels" : "texel0, texel1, texel2, texel3", fields.format,
          GetVector4("uint4", texels.positions), GetVector4("bool4", texels.is_border), signs,
          fields.number_mode, fields.border_color, fields.force_alpha);
    }
  }
  std::string sum_lines;
  for (u32 component = 0; component < 4; ++component) {
    sum_lines += std::format(
        "\tbytes[{0}] = rexAddLevel(bytes[{0}], texel.operands[{0}], {1}, texel.isSigned[{0}], "
        "texel.laneBits[{0}], {2}, {3});\n",
        component, GetVector4("uint4", texels.weights), level_weight, is_blended);
  }
  std::string convert_cases;
  for (const LevelRule& level_rule : kLevelRules) {
    convert_cases += std::format(
        "{}"
        "\t\tvalue = rexConvertLevelTexel{}(sums, {}, {}, texel, {}, {}, {});\n"
        "\t\tbreak;\n",
        GetCaseLabels([&](fetch::TextureDecodeClass decode_class) {
          return LevelBlender::GetLevelRule(decode_class) == level_rule.rule;
        }),
        level_rule.name, weight_bits, is_blended, fields.format, signs, fields.number_mode);
  }

  // A fetch of one texel returns the border color as it is, and a blend its bits in the format.
  const Value one_tap_border = e.Select(has_line, zero, one);
  const Value one_level_border = e.Select(is_blended, zero, one_tap_border);
  const Value point_border = e.Select(Value("level.isLinear"), zero, one_level_border);
  const Value is_point = e.Compare(alu::IntCompare::kNotEqual, point_border, zero);
  const Value is_border = e.Logical(alu::BoolOp::kAnd, is_point, Value("isBorder"));
  const std::array<Value, 4> decoded = {"value.x", "value.y", "value.z", "value.w"};
  const std::array<Value, 4> result = fetch::TexelDecodeCodeEmitter(e).Result(
      decoded, is_border, fields.border_color, fields.force_alpha, fields.exponent_bias,
      fields.swizzle);
  return std::format(
      "\nfloat4 rexFetch2D(Texture2D<uint4> texels, rexTextureFetch fetch, float2 texCoord, bool "
      "isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 "
      "gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)\n"
      "{{\n"
      "\tuint viewWidth;\n"
      "\tuint viewHeight;\n"
      "\tuint levelCount;\n"
      "\ttexels.GetDimensions(0u, viewWidth, viewHeight, levelCount);\n"
      "\trexTextureLevel level = rexGetTextureLevel2D(fetch, levelCount, filters, hasComputedLOD, "
      "gradientH, gradientV, hasRegisterLOD, registerLOD, instructionBias);\n"
      "{0}"
      "{1}"
      "\tuint4 sums[4] = {{ uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), "
      "uint4(0u, 0u, 0u, 0u) }};\n"
      "\tbool isBorder = false;\n"
      "\trexLevelTexel texel = (rexLevelTexel)0;\n"
      "\t[loop] for (uint tap = 0u; tap < level.tapCount; ++tap)\n"
      "\t{{\n"
      "{2}"
      "\tuint2 columnTap = rexGetTapCoordinate(columnFirst, columnHalfStep, tap);\n"
      "\tuint2 rowTap = rexGetTapCoordinate(rowFirst, rowHalfStep, tap);\n"
      "\tuint4 bytes[4] = {{ uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), "
      "uint4(0u, 0u, 0u, 0u) }};\n"
      "\t[loop] for (uint i = 0u; i < {3}; ++i)\n"
      "\t{{\n"
      "{4}"
      "\tisBorder = {5};\n"
      "\tuint4 channels[4] = {{ uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, "
      "0u), uint4(0u, 0u, 0u, 0u) }};\n"
      "\tswitch ({6})\n"
      "\t{{\n"
      "{7}"
      "\t}}\n"
      "\tswitch ({6})\n"
      "\t{{\n"
      "{12}"
      "\t}}\n"
      "{13}"
      "\t}}\n"
      "\tsums[0] = rexAddTap(sums[0], bytes[0], texel.laneBits[0].z, {8});\n"
      "\tsums[1] = rexAddTap(sums[1], bytes[1], texel.laneBits[1].z, {8});\n"
      "\tsums[2] = rexAddTap(sums[2], bytes[2], texel.laneBits[2].z, {8});\n"
      "\tsums[3] = rexAddTap(sums[3], bytes[3], texel.laneBits[3].z, {8});\n"
      "\t}}\n"
      "\tuint4 value = uint4(0u, 0u, 0u, 0u);\n"
      "\tswitch ({6})\n"
      "\t{{\n"
      "{9}"
      "\t}}\n"
      "{10}"
      "\treturn asfloat({11});\n"
      "}}\n",
      setup, line_lines, tap_lines, level_count, level_lines, texels.is_border[0],
      row_value(kRowDecodeClass), channel_cases, tap_weight, convert_cases, lines,
      GetVector4("uint4", result), operand_cases, sum_lines);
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
  out += RenderLevelSum();
  for (const DecodeFunction& function : kDecodeFunctions) {
    if (function.is_block) {
      out += RenderLevelChannels(function);
    }
    if (HasLevelFunction(function)) {
      out += RenderLevelComponent(function);
      out += RenderLevelTexel(function);
    }
  }
  for (const LevelRule& level_rule : kLevelRules) {
    out += RenderLevelResult(level_rule);
  }
  out += RenderTapSum();
  out += RenderTapLine();
  out += RenderTapCoordinate();
  out += RenderLevelTaps();
  out += RenderFetch2D();
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
