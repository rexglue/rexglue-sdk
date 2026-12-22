#include "shadergen/hlsl_texture_tap.h"

#include <algorithm>
#include <array>
#include <deque>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_texture_fetch.h"
#include "shadergen/texture_anisotropy_code.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_block_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_gamma_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/texture_lod_code.h"

namespace rex::gpu {

namespace {

using Emitter = HLSLShaderTranslator::ALUCodeEmitter;
using Value = Emitter::Value;

/** The values of a row of rexTextureFormatRows, in the order RenderFormatRows writes them. */
enum RowValue : u8 {
  kRowDecodeClass,
  kRowUnitShiftX,
  kRowUnitShiftY,
  kRowPositionShift,
  kRowPositionFlip,
  kRowComponents,
  kRowGammaCurve = kRowComponents + 4 * 4,
  kRowSources,
  kRowValueCount,
};

/**
 * A decode class and the suffix of its functions. A block class takes the texel in its block as
 * position.
 */
struct DecodeFunction {
  fetch::TextureDecodeClass decode_class;
  std::string_view name;
  bool is_block = false;
};

constexpr std::array<DecodeFunction, 18> kDecodeFunctions = {{
    {fetch::TextureDecodeClass::kFixed, "Fixed"},
    {fetch::TextureDecodeClass::kFixedQuotient, "FixedQuotient"},
    {fetch::TextureDecodeClass::kFixed16, "Fixed16"},
    {fetch::TextureDecodeClass::kFixed24, "Fixed24"},
    {fetch::TextureDecodeClass::kFixed32, "Fixed32"},
    {fetch::TextureDecodeClass::kExpand, "Expand"},
    {fetch::TextureDecodeClass::kFloat16, "Float16"},
    {fetch::TextureDecodeClass::kFloat32, "Float32"},
    {fetch::TextureDecodeClass::kDepthFloat, "DepthFloat"},
    {fetch::TextureDecodeClass::kMPEG, "MPEG"},
    {fetch::TextureDecodeClass::kVideo, "Video"},
    {fetch::TextureDecodeClass::kDXT1, "DXT1", true},
    {fetch::TextureDecodeClass::kDXT3, "DXT3", true},
    {fetch::TextureDecodeClass::kDXT5, "DXT5", true},
    {fetch::TextureDecodeClass::kDXN, "DXN", true},
    {fetch::TextureDecodeClass::kDXT3A, "DXT3A", true},
    {fetch::TextureDecodeClass::kDXT5A, "DXT5A", true},
    {fetch::TextureDecodeClass::kCTX1, "CTX1", true},
}};

/** Evaluates the steps of TapBlendCodeEmitter::GetSource for the constants of a row. */
class RowCodeEmitter {
 public:
  using Value = u32;

  static Value Constant(u32 value) { return value; }
  static Value Compare(alu::IntCompare op, Value a, Value b) {
    switch (op) {
      case alu::IntCompare::kEqual:
        return a == b;
      case alu::IntCompare::kNotEqual:
        return a != b;
      case alu::IntCompare::kLess:
        return a < b;
      case alu::IntCompare::kGreater:
        return a > b;
      case alu::IntCompare::kSignedGreaterEqual:
        return static_cast<i32>(a) >= static_cast<i32>(b);
    }
    return 0;
  }
  static Value Select(Value condition, Value if_true, Value if_false) {
    return condition ? if_true : if_false;
  }
  static Value Logical(alu::BoolOp op, Value a, Value b) {
    return op == alu::BoolOp::kAnd ? a & b : a | b;
  }
};

/** The bit of the sources of a row that marks a component whose scale follows the sign of z. */
constexpr u32 kFirstScaleBit = 8;
/** The bit of the sources of a row that marks a format of one channel. */
constexpr u32 kSingleBit = 12;

/**
 * The result of GetSource for the four components of a format. Bits 2 i and 2 i + 1 hold the source
 * of component i, bit kFirstScaleBit + i its scale mark, and bit kSingleBit the single mark.
 */
u32 GetRowSources(const fetch::TextureFormatRow& row) {
  using Blender = fetch::TapBlendCodeEmitter<RowCodeEmitter>;
  std::array<Blender::ChannelField, 4> fields;
  for (size_t i = 0; i < fields.size(); ++i) {
    const fetch::TextureFormatChannel& channel = row.components[i];
    fields[i] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  // Each sign is the number of its component, so the scale sign names the component it comes from.
  constexpr std::array<u32, 4> kComponents = {0, 1, 2, 3};
  RowCodeEmitter e;
  Blender blender(e);
  u32 sources = 0;
  for (u32 i = 0; i < 4; ++i) {
    const Blender::Source source =
        blender.GetSource(i, row.sign_components[i], fields, kComponents);
    sources |= source.index << (i * 2);
    sources |= static_cast<u32>(source.scale_sign == 2) << (kFirstScaleBit + i);
    sources |= source.is_single << kSingleBit;
  }
  return sources;
}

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
    out += std::format(", {}u, {}u }}", static_cast<u32>(row.gamma_curve), GetRowSources(row));
  }
  out += "\n};\n";
  return out;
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
  Value Lane8Result(Value blend, Value lane_bits, Value width, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {blend, lane_bits, width, sign, number_mode};
    return e_.Call("rexGetLane8Result", arguments);
  }
  Value Lane16Operand(Value code, Value width, Value sign, Value number_mode) {
    const std::array<Value, 4> arguments = {code, width, sign, number_mode};
    return e_.Call("rexGetLane16Operand", arguments);
  }
  Value Lane16Result(Value sum, Value lane_bits, Value width, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {sum, lane_bits, width, sign, number_mode};
    return e_.Call("rexGetLane16Result", arguments);
  }
  Value Lane32Result(Value whole, Value sixteenths, Value width, Value sign, Value integer_bits,
                     Value number_mode) {
    const std::array<Value, 6> arguments = {whole, sixteenths,   width,
                                            sign,  integer_bits, number_mode};
    return e_.Call("rexGetLane32Result", arguments);
  }

 private:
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

/** The functions of the blends that the functions of the decode classes call. */
std::string RenderBlendFunctions() {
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
      "uint rexGetLane16Operand(uint code, uint width, uint sign, uint numberMode)",
      [](Emitter& e) {
        return Lanes(e).Lane16Operand(Value("code"), Value("width"), Value("sign"),
                                      Value("numberMode"));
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
  return out;
}

/** The name of a function of a decode class, a prefix and the class. */
std::string GetClassFunctionName(std::string_view prefix, const DecodeFunction& function) {
  return std::format("{}{}", prefix, function.name);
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

/** The emitter of the functions of a mip level. */
using LevelBlender = fetch::TapBlendCodeEmitter<Emitter, GammaCalls, BlendCalls>;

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

/** The function that gives the channels of the taps of a block class for one component. */
std::string RenderLevelChannels(const DecodeFunction& function) {
  static constexpr std::array<Value, 4> kOffsets = {"positionOffset.x", "positionOffset.y",
                                                    "positionOffset.z", "positionOffset.w"};
  std::string lines;
  Emitter e(lines);
  LevelBlender::Taps taps;
  taps.texels = kTexels;
  const LevelBlender::ChannelField field = {Value("0u"), Value("0u"), Value("width"), Value("0u")};
  const std::array<Value, 4> channels =
      LevelBlender(e).GetChannels(function.decode_class, taps, kOffsets, field);
  return std::format(
      "\nuint4 {}(uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint4 positionOffset, "
      "uint width)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      GetClassFunctionName("rexGetLevelChannels", function), lines, GetVector4("uint4", channels));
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

/** The function that adds a level or a layer to a component of a tap. */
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
      blends.AddLevel(kSums, bytes, bits, {Value("levelWeight"), Value("isLevelBlended")},
                      {Value("layerWeight"), Value("isLayerBlended")});
  return std::format(
      "\nuint4 rexAddLevel(uint4 sum, uint4 operand, uint4 weight, bool isSigned, uint3 laneBits, "
      "uint levelWeight, bool isLevelBlended, uint layerWeight, bool isLayerBlended)\n"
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

/** The function that converts the byte blends of the decode classes of one rule. */
std::string RenderLevelResult(const LevelRule& level_rule) {
  static constexpr std::array<Value, 4> kSums = {"sum.x", "sum.y", "sum.z", "sum.w"};
  std::string lines;
  Emitter e(lines);
  const LevelBlender::ChannelField field = {Value("word"), Value("offset"), Value("width"),
                                            Value("grid")};
  const LevelBlender::Source source = {Value("0u"), Value("sign"), Value("false"),
                                       Value("scaleSign")};
  const LevelBlender::Lanes lanes = {Value("gammaLanes"), Value("0u"), Value("0u"), Value("0u"),
                                     Value("0u")};
  const std::array<Value, 4> bytes =
      fetch::LevelBlendCodeEmitter<Emitter>(e).Total(kSums, Value("weightBits"));
  const Value result = LevelBlender(e).LevelResult(level_rule.rule, Value("decodeClass"), bytes,
                                                   field, Value("gammaCurve"), source, lanes,
                                                   Value("isBlended"), Value("numberMode"));
  return std::format(
      "\nuint rexConvertLevel{}(uint4 sum, uint weightBits, bool isBlended, uint decodeClass, uint "
      "word, uint offset, uint width, uint grid, uint gammaCurve, uint sign, uint scaleSign, uint "
      "gammaLanes, uint numberMode)\n"
      "{{\n"
      "{}"
      "\treturn {};\n"
      "}}\n",
      level_rule.name, lines, result);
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
  const Coordinates::TexelCoordinate any_coordinate = {Value("anyCoordinate"),
                                                       Value("isBelowAxis")};
  const Value face_coordinate = coordinates.LimitToFace(any_coordinate, Value("size"));
  const std::string face_lines = lines;
  lines.clear();
  const Value tap = coordinates.PointTap(coordinate);
  const auto point = indices.Index(tap, Value("size"), Value("clampMode"), false);
  return std::format(
      "\nvoid rexGetLevelTaps(uint anyCoordinate, bool isBelowAxis, uint size, uint clampMode, "
      "bool "
      "isLinear, bool isFace, out uint2 texel, out bool2 isBorder, out uint2 weight)\n"
      "{{\n"
      "\tuint coordinate = anyCoordinate;\n"
      "\tbool isNegative = isBelowAxis;\n"
      "\tif (isFace)\n"
      "\t{{\n"
      "{}"
      "\tcoordinate = {};\n"
      "\tisNegative = false;\n"
      "\t}}\n"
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
      face_lines, face_coordinate, linear_lines, first.index, second.index, first.is_border,
      second.is_border, taps.first_weight, taps.second_weight, lines, point.index, point.index,
      point.is_border, point.is_border);
}

/** The function of the layers that a fetch of a stacked or a 3D texture reads. */
std::string RenderLayerTaps() {
  using Coordinates = fetch::TexelCoordinateCodeEmitter<Emitter>;
  using TapIndex = fetch::TapIndexCodeEmitter<Emitter>;
  const Coordinates::TexelCoordinate coordinate = {Value("coordinate"), Value("isNegative")};
  std::string lines;
  Emitter e(lines);
  Coordinates coordinates(e);
  TapIndex indices(e);
  const auto get_taps = [&lines](const Coordinates::LinearTap& taps) {
    std::string text = std::format("{}\ttap = uint2({}, {});\n\tweight = uint2({}, {});\n", lines,
                                   taps.first, taps.second, taps.first_weight, taps.second_weight);
    lines.clear();
    return text;
  };
  const std::string stack_lines =
      get_taps(coordinates.StackLayerTaps(coordinate, Value("size"), Value("clampMode")));
  const std::string volume_lines =
      get_taps(coordinates.LinearTaps(coordinate, Value("size"), Value("clampMode")));

  const TapIndex::TapTexel first =
      indices.Index(Value("tap.x"), Value("size"), Value("clampMode"), true);
  const TapIndex::TapTexel second =
      indices.Index(Value("tap.y"), Value("size"), Value("clampMode"), true);
  const Value is_other_index = e.Compare(alu::IntCompare::kNotEqual, first.index, second.index);
  // Two neighbor taps outside the texture are on the same side of it.
  const Value one = e.Constant(1);
  const Value zero = e.Constant(0);
  const Value first_border = e.Select(first.is_border, one, zero);
  const Value second_border = e.Select(second.is_border, one, zero);
  const Value is_other_border = e.Compare(alu::IntCompare::kNotEqual, first_border, second_border);
  const Value is_blended = e.Logical(alu::BoolOp::kOr, is_other_index, is_other_border);
  const std::string index_lines = lines;
  lines.clear();
  const Value tap = coordinates.PointTap(coordinate);
  const TapIndex::TapTexel point = indices.Index(tap, Value("size"), Value("clampMode"), false);
  return std::format(
      "\n// The two layers count as one when both taps read the same layer or the border.\n"
      "void rexGetLayerTaps(uint coordinate, bool isNegative, uint size, uint clampMode, bool "
      "isLinear, bool isVolume, out uint2 layer, out bool2 isBorder, out uint2 weight, out bool "
      "isBlended)\n"
      "{{\n"
      "\tisBlended = false;\n"
      "\tweight = uint2(64u, 0u);\n"
      "\tif (isLinear)\n"
      "\t{{\n"
      "\tuint2 tap;\n"
      "\tif (isVolume)\n"
      "\t{{\n"
      "{0}"
      "\t}}\n"
      "\telse\n"
      "\t{{\n"
      "{1}"
      "\t}}\n"
      "{2}"
      "\tlayer = uint2({3}, {4});\n"
      "\tisBorder = bool2({5}, {6});\n"
      "\tisBlended = {7};\n"
      "\t}}\n"
      "\telse\n"
      "\t{{\n"
      "{8}"
      "\tlayer = uint2({9}, {9});\n"
      "\tisBorder = bool2({10}, {10});\n"
      "\t}}\n"
      "\tif (!isBlended)\n"
      "\t{{\n"
      "\tweight = uint2(64u, 0u);\n"
      "\t}}\n"
      "}}\n",
      volume_lines, stack_lines, index_lines, first.index, second.index, first.is_border,
      second.is_border, is_blended, lines, point.index, point.is_border);
}

/** A table of views and the form of its texel address. */
struct ViewTable {
  std::string_view heap;
  /** Variables that GetDimensions gives beside the level count. */
  std::string_view size_arguments;
  bool has_layers = true;
};

/** The table of each value of the parameter `view`, which is the data dimension of the fetch. */
constexpr std::array<ViewTable, 4> kViewTables = {{
    {"g_Texture2DDescriptorHeap", "width, height", false},
    {"g_Texture2DArrayDescriptorHeap", "width, height, depth"},
    {"g_Texture3DDescriptorHeap", "width, height, depth"},
    {"g_TextureCubeDescriptorHeap", "width, height, depth"},
}};

/** The functions that read a view of any table. */
std::string RenderViewReads() {
  std::string counts;
  std::string loads;
  for (size_t view = 0; view < kViewTables.size(); ++view) {
    const ViewTable& table = kViewTables[view];
    counts += std::format(
        "\tcase {}u:\n"
        "\t\t{}[textureIndex].GetDimensions(0u, {}, levelCount);\n"
        "\t\tbreak;\n",
        view, table.heap, table.size_arguments);
    loads += std::format(
        "\tcase {}u:\n"
        "\t\ttexel = {}[textureIndex].Load({});\n"
        "\t\tbreak;\n",
        view, table.heap, table.has_layers ? "int4(unit, mip)" : "int3(unit.xy, mip)");
  }
  return std::format(
      "\n// view selects the table. 0 is a 1D or a 2D texture, 1 a stacked texture, 2 a 3D texture "
      "and 3 a\n"
      "// cube map.\n"
      "uint rexGetLevelCount(uint view, uint textureIndex)\n"
      "{{\n"
      "\tuint width;\n"
      "\tuint height;\n"
      "\tuint depth;\n"
      "\tuint levelCount = 1u;\n"
      "\tswitch (view)\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "\treturn levelCount;\n"
      "}}\n"
      "\nuint4 rexLoadUnit(uint view, uint textureIndex, uint3 unit, uint mip)\n"
      "{{\n"
      "\tuint4 texel = uint4(0u, 0u, 0u, 0u);\n"
      "\tswitch (view)\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "\treturn texel;\n"
      "}}\n",
      counts, loads);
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

/** A loop over the four components, to its opening brace. */
constexpr std::string_view kComponentLoop =
    "\t[loop] for (uint component = 0u; component < 4u; ++component)\n"
    "\t{\n";

/** The variables of a component of kComponentLoop. */
constexpr std::string_view kComponentVariables =
    "\tuint word = componentFields[component].x;\n"
    "\tuint fieldOffset = componentFields[component].y;\n"
    "\tuint width = componentFields[component].z;\n"
    "\tuint grid = componentFields[component].w;\n"
    "\tuint source = componentSources[component].x;\n"
    "\tuint sign = componentSources[component].y;\n"
    "\tuint scaleSign = componentSources[component].z;\n";

/** Four vectors of zeros for an array. */
constexpr std::string_view kZeroVectors =
    "{ uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u), uint4(0u, 0u, 0u, 0u) "
    "}";

/** The arrays that kComponentVariables reads, from the row of the format. */
std::string RenderComponentArrays(Emitter& e, std::string& lines, const HLSLTexelFields& fields,
                                  std::span<const LevelBlender::ChannelField, 4> channel_fields,
                                  Value sources) {
  const Value two_bits = e.Constant(3);
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value sign_offset = e.Constant(fetch::kTextureSignFields[0].offset);
  const Value signs = e.Int(alu::IntOp::kShiftRight, Value("fetch.words[0]"), sign_offset);
  std::string out =
      "\tuint4 componentFields[4];\n"
      "\tuint3 componentSources[4];\n";
  for (u32 component = 0; component < 4; ++component) {
    const Value source_offset = e.Constant(component * 2);
    const Value source_bits = e.Int(alu::IntOp::kShiftRight, sources, source_offset);
    const Value source = e.Int(alu::IntOp::kAnd, source_bits, two_bits);
    const Value sign_shift = e.Int(alu::IntOp::kShiftLeft, source, one);
    const Value sign_bits = e.Int(alu::IntOp::kShiftRight, signs, sign_shift);
    const Value sign = e.Int(alu::IntOp::kAnd, sign_bits, two_bits);
    const Value scale_mask = e.Constant(u32{1} << (kFirstScaleBit + component));
    const Value scale_bit = e.Int(alu::IntOp::kAnd, sources, scale_mask);
    const Value has_scale = e.Compare(alu::IntCompare::kNotEqual, scale_bit, zero);
    const Value scale_sign = e.Select(has_scale, fields.signs[2], sign);
    const LevelBlender::ChannelField& field = channel_fields[component];
    out += lines;
    lines.clear();
    out += std::format(
        "\tcomponentFields[{0}] = uint4({1}, {2}, {3}, {4});\n"
        "\tcomponentSources[{0}] = uint3({5}, {6}, {7});\n",
        component, field.word, field.offset, field.width, field.grid, source, sign, scale_sign);
  }
  return out;
}

/**
 * The functions that fetch a texture with every step from the gradients to the result.
 * rexFetchBits holds the steps, and rexFetch2D and rexFetch3D pass it the scalars of their
 * parameters.
 */
std::string RenderFetch() {
  static constexpr std::array<std::string_view, 3> kNames = {"column", "row", "layer"};
  static constexpr std::array<std::string_view, 3> kAxes = {"X", "Y", "Z"};
  // A fetch of a cube map limits the coordinate to the face under every clamp mode.
  constexpr u32 kFaceClampMode = 4;
  std::string lines;
  Emitter e(lines);
  fetch::TextureLODCodeEmitter<Emitter> lod(e);
  fetch::AnisotropicTapCodeEmitter<Emitter> taps(e);
  LevelBlender blender(e);
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);
  const Value two = e.Constant(2);
  const Value is_unnormalized = e.Compare(alu::IntCompare::kNotEqual, Value("unnormalized"), zero);
  const Value has_computed_lod = e.Compare(alu::IntCompare::kNotEqual, Value("computedLOD"), zero);
  const Value has_register_lod =
      e.Compare(alu::IntCompare::kNotEqual, Value("usesRegisterLOD"), zero);
  std::string setup = lines;
  lines.clear();
  setup += std::format(
      "\trexTextureFetch fetch = rexMakeTextureFetch(word0, word1, word2, word3, word4, word5);\n"
      "\tuint levelCount = rexGetLevelCount(view, textureIndex);\n"
      "\trexTextureLevel level = rexGetTextureLevel(fetch, levelCount, {}, uint4(magFilter, "
      "minFilter, mipFilter, anisoFilter), uint2(volumeMagFilter, volumeMinFilter), {}, "
      "uint3(gradientHX, gradientHY, gradientHZ), uint3(gradientVX, gradientVY, gradientVZ), {}, "
      "registerLOD, instructionBias);\n",
      is_unnormalized, has_computed_lod, has_register_lod);

  const HLSLTexelFields fields = EmitHLSLTexelFields(e);
  const Value is_blended = e.Compare(alu::IntCompare::kNotEqual, Value("level.secondWeight"), zero);
  const Value level_count = e.Select(is_blended, two, one);
  const Value whole_weight = e.Constant(64);
  const Value first_weight =
      e.Int(alu::IntOp::kSubtract, whole_weight, Value("level.secondWeight"));
  const Value weight_bits = taps.WeightBits(Value("level.tapCount"));
  const Value has_line = e.Compare(alu::IntCompare::kGreater, Value("level.tapCount"), one);

  std::deque<std::string> names;
  const auto row_value = [&names, &fields](u32 index) -> Value {
    return names.emplace_back(std::format("rexTextureFormatRows[{}][{}]", fields.format, index));
  };
  const Value decode_class = row_value(kRowDecodeClass);
  const Value gamma_curve = row_value(kRowGammaCurve);
  std::array<LevelBlender::ChannelField, 4> channel_fields;
  for (u32 component = 0; component < 4; ++component) {
    const u32 first = kRowComponents + component * 4;
    channel_fields[component] = {row_value(first), row_value(first + 1), row_value(first + 2),
                                 row_value(first + 3)};
  }
  const Value single_mask = e.Constant(u32{1} << kSingleBit);
  const Value single_bit = e.Int(alu::IntOp::kAnd, row_value(kRowSources), single_mask);
  const Value is_single = e.Compare(alu::IntCompare::kNotEqual, single_bit, zero);
  LevelBlender::Lanes lanes =
      blender.GetLanes(fetch::TextureDecodeClass::kFixed, channel_fields, fields.signs,
                       fields.border_color, fields.force_alpha);
  const Value dimension = EmitHLSLFetchField(e, fetch::kTextureDimensionField);
  const Value dimension_1d = e.Constant(static_cast<u32>(xenos::DataDimension::k1D));
  const Value is_1d = e.Compare(alu::IntCompare::kEqual, dimension, dimension_1d);
  const Value is_block = e.Compare(alu::IntCompare::kNotEqual, row_value(kRowUnitShiftY), zero);
  const Value is_block_1d = e.Logical(alu::BoolOp::kAnd, is_1d, is_block);
  const auto is_view = [&e](xenos::DataDimension expected) {
    const Value view_value = e.Constant(static_cast<u32>(expected));
    return e.Compare(alu::IntCompare::kEqual, Value("view"), view_value);
  };
  const Value is_cube = is_view(xenos::DataDimension::kCube);
  const Value is_volume = is_view(xenos::DataDimension::k3D);
  const Value is_stack = is_view(xenos::DataDimension::k2DOrStacked);
  const Value has_layers = e.Logical(alu::BoolOp::kOr, is_volume, is_stack);
  const Value face_clamp_mode = e.Constant(kFaceClampMode);
  std::array<Value, 3> coordinate_modes = fields.clamp_modes;
  for (size_t axis = 0; axis < 2; ++axis) {
    coordinate_modes[axis] = e.Select(is_cube, face_clamp_mode, fields.clamp_modes[axis]);
  }
  const auto is_class = [&e, &decode_class](fetch::TextureDecodeClass expected) {
    const Value class_value = e.Constant(static_cast<u32>(expected));
    return e.Compare(alu::IntCompare::kEqual, decode_class, class_value);
  };
  // The classes with blocks of 16 bytes.
  const Value is_dxt3 = is_class(fetch::TextureDecodeClass::kDXT3);
  const Value is_dxt5 = is_class(fetch::TextureDecodeClass::kDXT5);
  const Value is_dxn = is_class(fetch::TextureDecodeClass::kDXN);
  const Value is_dxt3_or_dxt5 = e.Logical(alu::BoolOp::kOr, is_dxt3, is_dxt5);
  const Value is_wide_block = e.Logical(alu::BoolOp::kOr, is_dxt3_or_dxt5, is_dxn);
  const Value is_quotient = is_class(fetch::TextureDecodeClass::kFixedQuotient);
  setup += lines;
  lines.clear();
  // Only the quotient class reads these two lanes.
  const LevelBlender::Lanes packed_lanes =
      blender.GetLanes(fetch::TextureDecodeClass::kFixedQuotient, channel_fields, fields.signs,
                       fields.border_color, fields.force_alpha);
  setup += std::format(
      "\tuint signedBits = 0u;\n"
      "\tuint packedBorder = 0u;\n"
      "\tif ({})\n"
      "\t{{\n"
      "{}"
      "\tsignedBits = {};\n"
      "\tpackedBorder = {};\n"
      "\t}}\n",
      is_quotient, lines, packed_lanes.signed_bits, packed_lanes.packed_border);
  lines.clear();
  lanes.signed_bits = Value("signedBits");
  lanes.packed_border = Value("packedBorder");
  setup += RenderComponentArrays(e, lines, fields, channel_fields, row_value(kRowSources));

  fetch::TexelCoordinateCodeEmitter<Emitter> coordinates(e);
  std::string face_lines;
  for (size_t axis = 0; axis < 3; ++axis) {
    setup += std::format(
        "\tuint2 {0}First;\n"
        "\tuint {0}Texels;\n"
        "\trexGetNormalizedCoordinate(texCoord{1}, {2}, {3}, {0}First, {0}Texels);\n",
        kNames[axis], kAxes[axis], fields.clamp_modes[axis], is_unnormalized);
    if (axis < 2) {
      setup += std::format("\tuint2 {0}HalfStep = uint2(0u, 0u);\n", kNames[axis]);
      const std::string whole = std::format("{}First.x", kNames[axis]);
      const std::string fraction = std::format("{}First.y", kNames[axis]);
      const auto from_start = coordinates.FromFaceStart({Value(whole), Value(fraction)});
      face_lines += std::format("{}\t{} = {};\n", lines, whole, from_start.whole);
      lines.clear();
    }
  }
  const Value face = coordinates.Face(Value("texCoordZ"));
  setup += std::format(
      "\tuint face = 0u;\n"
      "\tif ({})\n"
      "\t{{\n"
      "{}"
      "{}"
      "\tface = {};\n"
      "\t}}\n",
      is_cube, face_lines, lines, face);
  lines.clear();
  const Value gradient_x =
      e.Select(Value("level.isHorizontal"), Value("gradientHX"), Value("gradientVX"));
  const Value gradient_y =
      e.Select(Value("level.isHorizontal"), Value("gradientHY"), Value("gradientVY"));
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
        "\tuint {1}Coordinate = rexGetLevelCoordinate({1}Tap, {1}Texels, offset{2}, {3}, {4}, "
        "is{0}Negative);\n"
        "\tuint2 {1};\n"
        "\tbool2 is{0}Border;\n"
        "\tuint2 {1}Weight;\n"
        "\trexGetLevelTaps({1}Coordinate, is{0}Negative, {3}, {5}, level.isLinear, {6}, {1}, "
        "is{0}Border, {1}Weight);\n",
        axis ? "Row" : "Column", kNames[axis], kAxes[axis], size, coordinate_modes[axis],
        fields.clamp_modes[axis], is_cube);
  }
  const Value level_depth = lod.LevelSize(fields.sizes[2], mip_level);
  const Value depth = e.Select(is_volume, level_depth, fields.sizes[2]);
  level_lines += std::format(
      "\tuint2 layer = uint2(face, face);\n"
      "\tbool2 isLayerBorder = bool2(false, false);\n"
      "\tuint2 layerWeight = uint2(64u, 0u);\n"
      "\tif ({0})\n"
      "\t{{\n"
      "{1}"
      "\tbool isLayerNegative;\n"
      "\tuint layerCoordinate = rexGetLevelCoordinate(layerFirst, layerTexels, offsetZ, {2}, {3}, "
      "isLayerNegative);\n"
      "\trexGetLayerTaps(layerCoordinate, isLayerNegative, {2}, {3}, level.isLayerLinear, {4}, "
      "layer, isLayerBorder, layerWeight, isLayerBlended);\n"
      "\t}}\n",
      has_layers, lines, depth, coordinate_modes[2], is_volume);
  lines.clear();
  const Value layer_count = e.Select(Value("isLayerBlended"), two, one);
  const auto texels = EmitBilinearTexels(e, row_value(kRowUnitShiftX), row_value(kRowUnitShiftY));
  fetch::TexelDecodeCodeEmitter decoder(e);
  std::array<Value, 4> positions;
  for (size_t tap = 0; tap < 4; ++tap) {
    positions[tap] = decoder.PositionOffset(texels.positions[tap], row_value(kRowPositionShift),
                                            row_value(kRowPositionFlip));
  }
  level_lines += lines;
  lines.clear();
  level_lines += std::format("\tuint2 unit = uint2({}, {});\n", texels.columns[0].index,
                             texels.columns[1].index);
  fetch::TapIndexCodeEmitter<Emitter> tap_index(e);
  const Value first_block = tap_index.BlockIndex1D(Value("column.x"), is_wide_block);
  const Value second_block = tap_index.BlockIndex1D(Value("column.y"), is_wide_block);
  level_lines += std::format("\tif ({})\n\t{{\n{}\tunit = uint2({}, {});\n\t}}\n", is_block_1d,
                             lines, first_block, second_block);
  lines.clear();

  // The body of the loop over the layers.
  const Value is_first_layer = e.Compare(alu::IntCompare::kEqual, Value("j"), zero);
  const Value slice = e.Select(is_first_layer, Value("layer.x"), Value("layer.y"));
  const Value is_slice_border =
      e.Select(is_first_layer, Value("isLayerBorder.x"), Value("isLayerBorder.y"));
  const Value slice_weight =
      e.Select(is_first_layer, Value("layerWeight.x"), Value("layerWeight.y"));
  std::array<Value, 4> is_tap_border;
  for (size_t tap = 0; tap < 4; ++tap) {
    is_tap_border[tap] = e.Logical(alu::BoolOp::kOr, texels.is_border[tap], is_slice_border);
  }
  std::string layer_lines = lines;
  lines.clear();
  static constexpr std::array<std::string_view, 2> kUnits = {"unit.x", "unit.y"};
  std::string loads;
  for (size_t tap = 0; tap < 4; ++tap) {
    const std::string load =
        std::format("rexLoadUnit(view, textureIndex, uint3({}, {}, {}), {})", kUnits[tap & 1],
                    texels.rows[tap >> 1].index, slice, mip_level);
    if (tap == 0) {
      layer_lines += std::format("\tuint4 texel0 = {};\n", load);
    } else {
      layer_lines += std::format("\tuint4 texel{} = uint4(0u, 0u, 0u, 0u);\n", tap);
      loads += std::format("\ttexel{} = {};\n", tap, load);
    }
  }
  layer_lines += std::format("\tif (level.isLinear)\n\t{{\n{}\t}}\n", loads);

  std::string level_cases;
  for (const DecodeFunction& function : kDecodeFunctions) {
    if (!HasLevelFunction(function)) {
      continue;
    }
    const auto is_in_case = [&function](fetch::TextureDecodeClass other) {
      return LevelBlender::GetLevelClass(other) == function.decode_class;
    };
    std::array<Value, 4> offsets;
    for (size_t tap = 0; tap < 4; ++tap) {
      offsets[tap] =
          decoder.GetComponentOffset(function.decode_class, Value("component"),
                                     function.is_block ? texels.block_texels[tap] : positions[tap]);
    }
    std::string operand_lines = lines;
    lines.clear();
    std::string tap_arguments = "channel";
    if (function.is_block) {
      // The classes of a case differ in the function of the channels.
      std::string channel_cases;
      for (const DecodeFunction& block : kDecodeFunctions) {
        if (block.is_block && is_in_case(block.decode_class)) {
          channel_cases += std::format(
              "\tcase {}u:\n"
              "\t\tchannel = {}(texel0, texel1, texel2, texel3, {}, width);\n"
              "\t\tbreak;\n",
              static_cast<u32>(block.decode_class),
              GetClassFunctionName("rexGetLevelChannels", block), GetVector4("uint4", offsets));
        }
      }
      operand_lines += std::format(
          "\tuint4 channel = uint4(0u, 0u, 0u, 0u);\n"
          "\tswitch ({})\n"
          "\t{{\n"
          "{}"
          "\t}}\n",
          decode_class, channel_cases);
    } else {
      tap_arguments =
          std::format("texel0, texel1, texel2, texel3, {}", GetVector4("uint4", offsets));
    }
    level_cases += std::format(
        "{}"
        "{}"
        "{}"
        "{}"
        "\tbool isSigned;\n"
        "\tuint3 bits;\n"
        "\tuint4 operand = {}(isSigned, bits, {}, {}, word, fieldOffset, width, grid, {}, "
        "component, source, sign, {}, scaleSign, {}, {}, {}, {}, {}, {});\n"
        "\tbytes[component] = rexAddLevel(bytes[component], operand, {}, isSigned, bits, {}, "
        "{}, {}, isLayerBlended);\n"
        "\tlaneBits[component] = bits;\n"
        "\t}}\n"
        "\t\tbreak;\n",
        GetCaseLabels(is_in_case), kComponentLoop, kComponentVariables, operand_lines,
        GetClassFunctionName("rexGetLevelComponent", function), tap_arguments,
        GetVector4("bool4", is_tap_border), gamma_curve, is_single, lanes.gamma, lanes.signed_bits,
        lanes.border, lanes.full_border, lanes.packed_border, fields.number_mode,
        GetVector4("uint4", texels.weights), level_weight, is_blended, slice_weight);
  }

  const Value has_blend = e.Logical(alu::BoolOp::kOr, is_blended, Value("isLayerBlended"));
  const std::string blend_lines = lines;
  lines.clear();
  std::string convert_cases;
  for (const LevelRule& level_rule : kLevelRules) {
    convert_cases += std::format(
        "{}"
        "{}"
        "{}"
        "\tvalue[component] = rexConvertLevel{}(sums[component], {}, {}, {}, word, fieldOffset, "
        "width, grid, {}, sign, scaleSign, {}, {});\n"
        "\t}}\n"
        "\t\tbreak;\n",
        GetCaseLabels([&](fetch::TextureDecodeClass other) {
          return LevelBlender::GetLevelRule(other) == level_rule.rule;
        }),
        kComponentLoop, kComponentVariables, level_rule.name, weight_bits, has_blend, decode_class,
        gamma_curve, lanes.gamma, fields.number_mode);
  }

  // A fetch of one texel returns the border color as it is, and a blend its bits in the format.
  const Value one_tap_border = e.Select(has_line, zero, one);
  const Value one_level_border = e.Select(has_blend, zero, one_tap_border);
  const Value point_border = e.Select(Value("level.isLinear"), zero, one_level_border);
  const Value is_point = e.Compare(alu::IntCompare::kNotEqual, point_border, zero);
  const Value is_border = e.Logical(alu::BoolOp::kAnd, is_point, Value("isBorder"));
  const std::array<Value, 4> decoded = {"value[0]", "value[1]", "value[2]", "value[3]"};
  const std::array<Value, 4> result =
      decoder.Result(decoded, is_border, fields.border_color, fields.force_alpha,
                     fields.exponent_bias, fields.swizzle);
  const std::string result_lines = lines;
  lines.clear();
  std::string out = std::format(
      "\n// DXC compiles this function once for all its calls. Its parameters are scalars because "
      "a\n"
      "// call in DXIL takes no vector and no struct.\n"
      "[noinline]\n"
      "void rexFetchBits(uint view, uint textureIndex, uint word0, uint word1, uint word2, uint "
      "word3, uint word4, uint word5, uint texCoordX, uint texCoordY, uint texCoordZ, uint "
      "unnormalized, uint offsetX, uint offsetY, uint offsetZ, uint magFilter, uint minFilter, "
      "uint mipFilter, uint anisoFilter, uint volumeMagFilter, uint volumeMinFilter, uint "
      "computedLOD, uint gradientHX, uint gradientHY, uint gradientHZ, uint gradientVX, uint "
      "gradientVY, uint gradientVZ, uint usesRegisterLOD, uint registerLOD, uint instructionBias, "
      "out uint x, out "
      "uint y, out uint z, out uint w)\n"
      "{{\n"
      "{0}"
      "{1}"
      "\tuint4 sums[4] = {2};\n"
      "\tuint3 laneBits[4] = {{ uint3(0u, 0u, 0u), uint3(0u, 0u, 0u), uint3(0u, 0u, 0u), uint3(0u, "
      "0u, 0u) }};\n"
      "\tbool isBorder = false;\n"
      "\tbool isLayerBlended = false;\n"
      "\t[loop] for (uint tap = 0u; tap < level.tapCount; ++tap)\n"
      "\t{{\n"
      "{3}"
      "\tuint2 columnTap = rexGetTapCoordinate(columnFirst, columnHalfStep, tap);\n"
      "\tuint2 rowTap = rexGetTapCoordinate(rowFirst, rowHalfStep, tap);\n"
      "\tuint4 bytes[4] = {2};\n"
      "\t[loop] for (uint i = 0u; i < {4}; ++i)\n"
      "\t{{\n"
      "{5}"
      "\t[loop] for (uint j = 0u; j < {6}; ++j)\n"
      "\t{{\n"
      "{7}"
      "\tisBorder = {8};\n"
      "\tswitch ({9})\n"
      "\t{{\n"
      "{10}"
      "\t}}\n"
      "\t}}\n"
      "\t}}\n",
      setup, line_lines, kZeroVectors, tap_lines, level_count, level_lines, layer_count,
      layer_lines, is_tap_border[0], decode_class, level_cases);
  out += std::format(
      "{}"
      "\tsums[component] = rexAddTap(sums[component], bytes[component], laneBits[component].z, "
      "{});\n"
      "\t}}\n"
      "\t}}\n"
      "{}"
      "\tuint value[4] = {{ 0u, 0u, 0u, 0u }};\n"
      "\tswitch ({})\n"
      "\t{{\n"
      "{}"
      "\t}}\n"
      "{}"
      "\tx = {};\n"
      "\ty = {};\n"
      "\tz = {};\n"
      "\tw = {};\n"
      "}}\n",
      kComponentLoop, tap_weight, blend_lines, decode_class, convert_cases, result_lines, result[0],
      result[1], result[2], result[3]);

  const Value unnormalized = e.Select(Value("isUnnormalized"), one, zero);
  const Value computed_lod = e.Select(Value("hasComputedLOD"), one, zero);
  const Value uses_register_lod = e.Select(Value("hasRegisterLOD"), one, zero);
  const std::string flag_lines = lines;
  lines.clear();
  const Value dimension_value = EmitHLSLFetchField(e, fetch::kTextureDimensionField);
  struct Form {
    std::string_view name;
    u32 axis_count;
    std::string_view volume_parameter;
    std::string_view view;
    std::string_view coordinate_z;
    std::string_view offset_z;
    std::string_view volume_filters;
    std::string_view gradient_hz;
    std::string_view gradient_vz;
    std::string_view lines;
  };
  const std::array<Form, 2> forms = {{
      {"rexFetch2D", 2, "", "0u", "0u", "0u", "0u, 0u", "0u", "0u", ""},
      {"rexFetch3D", 3, "uint2 volumeFilters, ", dimension_value, "asuint(texCoord.z)", "offset.z",
       "volumeFilters.x, volumeFilters.y", "gradientH.z", "gradientV.z", lines},
  }};
  for (const Form& form : forms) {
    out += std::format(
        "\nfloat4 {0}(uint textureIndex, rexTextureFetch fetch, float{1} texCoord, bool "
        "isUnnormalized, uint{1} offset, uint4 filters, {2}bool hasComputedLOD, uint{1} gradientH, "
        "uint{1} gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)\n"
        "{{\n"
        "{3}"
        "{4}"
        "\tuint x;\n"
        "\tuint y;\n"
        "\tuint z;\n"
        "\tuint w;\n",
        form.name, form.axis_count, form.volume_parameter, flag_lines, form.lines);
    out += std::format(
        "\trexFetchBits({0}, textureIndex, fetch.words[0], fetch.words[1], fetch.words[2], "
        "fetch.words[3], fetch.words[4], fetch.words[5], asuint(texCoord.x), asuint(texCoord.y), "
        "{1}, {2}, offset.x, offset.y, {3}, filters.x, filters.y, filters.z, filters.w, {4}, {5}, "
        "gradientH.x, gradientH.y, {6}, gradientV.x, gradientV.y, {7}, {8}, registerLOD, "
        "instructionBias, x, y, z, w);\n"
        "\treturn asfloat(uint4(x, y, z, w));\n"
        "}}\n",
        form.view, form.coordinate_z, unnormalized, form.offset_z, form.volume_filters,
        computed_lod, form.gradient_hz, form.gradient_vz, uses_register_lod);
  }
  return out;
}

}  // namespace

std::string RenderTextureTapFunctions() {
  std::string out = "\n#ifndef REXGLUE_SHADER_TEXTURE_TAP\n#define REXGLUE_SHADER_TEXTURE_TAP\n";
  out += RenderFormatRows();
  out += RenderGammaFunctions();
  out += RenderBlendFunctions();
  out += RenderLevelSum();
  for (const DecodeFunction& function : kDecodeFunctions) {
    if (function.is_block) {
      out += RenderLevelChannels(function);
    }
    if (HasLevelFunction(function)) {
      out += RenderLevelComponent(function);
    }
  }
  for (const LevelRule& level_rule : kLevelRules) {
    out += RenderLevelResult(level_rule);
  }
  out += RenderTapSum();
  out += RenderTapLine();
  out += RenderTapCoordinate();
  out += RenderLevelTaps();
  out += RenderLayerTaps();
  out += RenderViewReads();
  out += RenderFetch();
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
