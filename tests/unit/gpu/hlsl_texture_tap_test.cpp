/**
 * @file        tests/unit/gpu/hlsl_texture_tap_test.cpp
 * @brief       The tap functions of the reference header against the shader code steps they are
 * generated from.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstddef>
#include <deque>
#include <format>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_block_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_gamma_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

namespace {

namespace fetch = rex::gpu::fetch;
using Emitter = rex::gpu::HLSLShaderTranslator::ALUCodeEmitter;
using Value = Emitter::Value;

/** The text of the function of the reference header with a signature, to its closing brace. */
std::string GetFunction(std::string_view signature) {
  const std::string_view header = rex::xenos::GetReferenceShaderHeader();
  const std::string start = std::string(signature) + "\n{\n";
  const size_t begin = header.find(start);
  REQUIRE(begin != std::string_view::npos);
  const size_t end = header.find("\n}\n", begin);
  REQUIRE(end != std::string_view::npos);
  return std::string(header.substr(begin, end + 3 - begin));
}

/**
 * True when no line of the body of a function, other than the statements the code emitter writes,
 * holds an operator.
 */
bool IsGlueFreeOfOperators(std::string_view function) {
  size_t start = function.find("{\n") + 2;
  while (start < function.size()) {
    const size_t end = function.find('\n', start);
    const std::string_view line = function.substr(start, end - start);
    start = end + 1;
    if (line.starts_with("\tuint t") || line.starts_with("\tbool t")) {
      continue;
    }
    const size_t assign = line.find(" = ");
    const std::string_view rest = line.substr(assign == std::string_view::npos ? 0 : assign + 3);
    if (rest.find_first_of("+-*/%&|^~!?=") != std::string_view::npos) {
      return false;
    }
    // The angle brackets of a shift or a compare. A texture type has none in a body.
    if (rest.find_first_of("<>") != std::string_view::npos) {
      return false;
    }
  }
  return true;
}

constexpr std::string_view kTapsParameters =
    "(uint coordinate, uint size, uint clampMode, out uint2 texel, out bool2 isBorder, out uint2 "
    "weight)";
constexpr std::string_view kBilinearSignature =
    "float4 rexFetchBilinear2D(Texture2D<uint4> texels, rexTextureFetch fetch, float2 texCoord, "
    "bool isUnnormalized)";

constexpr std::string_view kPointSignature =
    "float4 rexFetchPoint2D(Texture2D<uint4> texels, rexTextureFetch fetch, float2 texCoord, bool "
    "isUnnormalized)";

/** The decode classes that have a function in the header. */
struct DecodeFunction {
  fetch::TextureDecodeClass decode_class;
  std::string_view name;
  bool is_block = false;
};

constexpr DecodeFunction kDecodeFunctions[] = {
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
};

/** True for the classes whose component function calls the function of the 32nds rule. */
bool IsInterpolated(fetch::TextureDecodeClass decode_class) {
  return decode_class == fetch::TextureDecodeClass::kDXN ||
         decode_class == fetch::TextureDecodeClass::kDXT5A ||
         decode_class == fetch::TextureDecodeClass::kCTX1;
}

/** The gamma curve and the blend conversion as the calls of the reference header. */
struct GammaCalls {
  explicit GammaCalls(Emitter& emitter) : e(emitter) {}
  Value Byte(Value code) {
    const std::array<Value, 1> arguments = {code};
    return e.Call("rexGammaByte", arguments);
  }
  Emitter& e;
};
struct ConversionCalls {
  explicit ConversionCalls(Emitter& emitter) : e(emitter) {}
  Value Convert(Value blend, Value fraction_bits, Value width, Value sign, Value number_mode) {
    const std::array<Value, 5> arguments = {blend, fraction_bits, width, sign, number_mode};
    return e.Call("rexConvertBlend", arguments);
  }
  Emitter& e;
};

/** The values of a row of rexTextureFormatRows before the fields of the four components. */
constexpr rex::u32 kRowHeaderValues = 5;
/** The value of a row of rexTextureFormatRows after the fields, its gamma curve. */
constexpr rex::u32 kRowGammaCurve = kRowHeaderValues + 16;

}  // namespace

REX_TEST_CASE("The reference header holds the tap functions generated from the axis steps",
              "[gpu]") {
  for (const bool is_unnormalized : {false, true}) {
    CAPTURE(is_unnormalized);
    std::string lines;
    Emitter e(lines);
    const auto taps = fetch::EmitLinearAxisTaps(e, Value("coordinate"), Value("size"),
                                                Value("clampMode"), is_unnormalized);
    const std::string signature = std::format(
        "void {}{}", is_unnormalized ? "rexGetBilinearTapsUnnormalized" : "rexGetBilinearTaps",
        kTapsParameters);
    const std::string function = GetFunction(signature);
    CHECK(function == std::format("{}\n{{\n{}\ttexel = uint2({}, {});\n\tisBorder = bool2({}, "
                                  "{});\n\tweight = uint2({}, {});\n}}\n",
                                  signature, lines, taps.first.index, taps.second.index,
                                  taps.first.is_border, taps.second.is_border, taps.first_weight,
                                  taps.second_weight));
    CHECK(IsGlueFreeOfOperators(function));
    CHECK(!lines.empty());
  }
}

REX_TEST_CASE("The reference header holds the blend functions generated from the blend steps",
              "[gpu]") {
  const std::array<Value, 4> operands = {"operand.x", "operand.y", "operand.z", "operand.w"};
  const std::array<Value, 4> words = {"word.x", "word.y", "word.z", "word.w"};
  const std::array<Value, 4> weights = {"weight.x", "weight.y", "weight.z", "weight.w"};
  const auto check = [](std::string_view signature, const std::string& lines, Value result) {
    CAPTURE(signature);
    CHECK(GetFunction(signature) ==
          std::format("{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result));
  };
  const auto check_lanes = [&check](std::string_view signature, const auto& emit) {
    std::string lines;
    Emitter e(lines);
    fetch::LaneBlendCodeEmitter<Emitter, GammaCalls, ConversionCalls> lanes(e);
    const Value result = emit(lanes);
    check(signature, lines, result);
  };
  check_lanes(
      "uint rexConvertBlend(uint blend, uint fractionBits, uint width, uint sign, uint "
      "numberMode)",
      [](auto& lanes) {
        return lanes.Convert(Value("blend"), Value("fractionBits"), Value("width"), Value("sign"),
                             Value("numberMode"));
      });
  check_lanes("uint rexGetLane8Operand(uint channel, uint width, uint sign, uint numberMode)",
              [](auto& lanes) {
                return lanes.Lane8Operand(Value("channel"), Value("width"), Value("sign"),
                                          Value("numberMode"));
              });
  check_lanes(
      "uint rexBlendLane8(uint4 operand, uint4 weight, uint component, uint width, uint sign, "
      "uint numberMode)",
      [&](auto& lanes) {
        return lanes.Lane8(operands, weights, Value("component"), Value("width"), Value("sign"),
                           Value("numberMode"));
      });
  check_lanes("uint rexGetLane16Operand(uint code, uint width, uint sign, uint numberMode)",
              [](auto& lanes) {
                return lanes.Lane16Operand(Value("code"), Value("width"), Value("sign"),
                                           Value("numberMode"));
              });
  check_lanes(
      "uint rexBlendLane16(uint4 operand, uint4 weight, uint component, uint width, uint sign, "
      "uint numberMode)",
      [&](auto& lanes) {
        return lanes.Lane16(operands, weights, Value("component"), Value("width"), Value("sign"),
                            Value("numberMode"));
      });
  check_lanes(
      "uint rexBlendLane32(uint4 operand, uint4 weight, uint width, uint sign, uint integerBits, "
      "uint numberMode)",
      [&](auto& lanes) {
        return lanes.Lane32(operands, weights, Value("width"), Value("sign"), Value("integerBits"),
                            Value("numberMode"));
      });
  {
    std::string lines;
    Emitter e(lines);
    const Value result = fetch::CodeBlendCodeEmitter(e).Blend(operands, weights, 12);
    check("uint rexBlendCode(uint4 operand, uint4 weight)", lines, result);
  }
  {
    std::string lines;
    Emitter e(lines);
    const Value result = fetch::ByteBlendCodeEmitter(e).Blend(words, weights, 12);
    check("uint rexBlendBytes(uint4 word, uint4 weight)", lines, result);
  }
}

REX_TEST_CASE(
    "The reference header holds a blend function for each decode class, which calls the component "
    "blend function of the class four times",
    "[gpu]") {
  const std::string_view header = rex::xenos::GetReferenceShaderHeader();
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const std::string_view suffix = decode.name.substr(std::string_view("rexDecodeTexel").size());
    const std::string component = std::format(
        "uint rexBlendComponent{}(uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint4 "
        "positionOffset, bool4 isBorder, uint4 weight, uint word, uint offset, uint width, uint "
        "grid, uint wWidth, uint gammaCurve, uint component, uint source, uint sign, bool "
        "isSingle, "
        "uint gammaLanes, uint borderColor, uint fullBorder, uint "
        "numberMode)",
        suffix);
    const std::string texel = std::format(
        "uint4 rexBlendTexel{}(uint4 texel0, uint4 texel1, uint4 texel2, uint4 texel3, uint "
        "format, uint4 position, bool4 isBorder, uint4 weight, uint4 sign, uint numberMode, uint "
        "borderColor, uint forceAlpha)",
        suffix);
    CHECK(header.find(component + "\n{\n") != std::string_view::npos);
    const std::string function = GetFunction(texel);
    CHECK(IsGlueFreeOfOperators(function));
    size_t calls = 0;
    const std::string call =
        std::format("rexBlendComponent{}(texel0, texel1, texel2, texel3, ", suffix);
    for (size_t at = function.find(call); at != std::string::npos;
         at = function.find(call, at + 1)) {
      ++calls;
    }
    CHECK(calls == 4);
  }
}

REX_TEST_CASE(
    "The bilinear fetch function of the reference header loads the four taps and calls the blend "
    "function of the class of the format, with no arithmetic of its own",
    "[gpu]") {
  const std::string function = GetFunction(kBilinearSignature);
  CHECK(IsGlueFreeOfOperators(function));
  const auto count = [&function](std::string_view text) {
    size_t found = 0;
    for (size_t at = function.find(text); at != std::string::npos;
         at = function.find(text, at + 1)) {
      ++found;
    }
    return found;
  };
  CHECK(count(".Load(") == 4);
  for (int tap = 0; tap < 4; ++tap) {
    CHECK(count(std::format("\tuint4 texel{} = texels.Load(int3(t", tap)) == 1);
  }
  CHECK(count("\tuint4 value = uint4(0u, 0u, 0u, 0u);\n\tswitch (rexTextureFormatRows[t") == 1);
  CHECK(count("\tcase ") == std::size(kDecodeFunctions));
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const std::string_view suffix = decode.name.substr(std::string_view("rexDecodeTexel").size());
    CHECK(count(std::format("\tcase {}u:\n\t\tvalue = rexBlendTexel{}(texel0, texel1, texel2, "
                            "texel3, t",
                            static_cast<rex::u32>(decode.decode_class), suffix)) == 1);
  }
  CHECK(count("\t\trexGetBilinearTapsUnnormalized(asuint(texCoord.x), t") == 1);
  CHECK(count("\t\trexGetBilinearTapsUnnormalized(asuint(texCoord.y), t") == 1);
  CHECK(count("\t\trexGetBilinearTaps(asuint(texCoord.x), t") == 1);
  CHECK(count("\t\trexGetBilinearTaps(asuint(texCoord.y), t") == 1);
  CHECK(count("\treturn asfloat(uint4(t") == 1);
}

REX_TEST_CASE("The reference header holds the point tap functions generated from the axis steps",
              "[gpu]") {
  for (const bool is_unnormalized : {false, true}) {
    CAPTURE(is_unnormalized);
    std::string lines;
    Emitter e(lines);
    fetch::TexelCoordinateCodeEmitter coordinates(e);
    const auto coordinate = coordinates.Coordinate(Value("coordinate"), Value("size"),
                                                   Value("clampMode"), is_unnormalized);
    const Value tap = coordinates.PointTap(coordinate);
    const auto texel =
        fetch::TapIndexCodeEmitter(e).Index(tap, Value("size"), Value("clampMode"), false);
    const std::string signature = std::format(
        "void {}(uint coordinate, uint size, uint clampMode, out uint texel, out bool isBorder)",
        is_unnormalized ? "rexGetPointTapUnnormalized" : "rexGetPointTap");
    const std::string function = GetFunction(signature);
    CHECK(function == std::format("{}\n{{\n{}\ttexel = {};\n\tisBorder = {};\n}}\n", signature,
                                  lines, texel.index, texel.is_border));
    CHECK(IsGlueFreeOfOperators(function));
  }
}

REX_TEST_CASE("The reference header holds a row of values for each texture format", "[gpu]") {
  const std::string_view header = rex::xenos::GetReferenceShaderHeader();
  std::string table =
      std::format("\nstatic const uint rexTextureFormatRows[64][{}] =\n{{\n", kRowGammaCurve + 1);
  for (size_t format = 0; format < fetch::kTextureFormatRows.size(); ++format) {
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    table += std::format("\t{{ {}u, {}u, {}u, {}u, {}u", static_cast<rex::u32>(row.decode_class),
                         row.unit_shift_x, row.unit_shift_y, row.position_shift, row.position_flip);
    for (const fetch::TextureFormatChannel& field : row.components) {
      table +=
          std::format(", {}u, {}u, {}u, {}u", field.word, field.offset, field.width, field.grid);
    }
    table += std::format(", {}u", static_cast<rex::u32>(row.gamma_curve));
    table += format + 1 < fetch::kTextureFormatRows.size() ? " },\n" : " }\n";
  }
  table += "};\n";
  CHECK(header.find(table) != std::string_view::npos);
}

REX_TEST_CASE(
    "The reference header holds one function of each gamma curve, generated from the "
    "gamma steps",
    "[gpu]") {
  using Gamma = fetch::TextureGammaCodeEmitter<Emitter>;
  const auto check = [](std::string_view signature, const auto& emit) {
    CAPTURE(signature);
    std::string lines;
    Emitter e(lines);
    Gamma gamma(e);
    const Value result = emit(gamma);
    const std::string_view header = rex::xenos::GetReferenceShaderHeader();
    const std::string start = std::string(signature) + "\n{\n";
    CHECK(header.find(start) == header.rfind(start));
    CHECK(GetFunction(signature) ==
          std::format("{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result));
  };
  check("uint rexGammaByte(uint code)", [](Gamma& gamma) { return gamma.Byte(Value("code")); });
  check("uint rexGammaUnit(uint unit)", [](Gamma& gamma) { return gamma.Unit(Value("unit")); });
  check("uint rexGammaBytes(uint word)", [](Gamma& gamma) { return gamma.Bytes(Value("word")); });
  check("uint rexGammaUnits(uint word)", [](Gamma& gamma) { return gamma.Units(Value("word")); });
  check("uint rexGammaPairFraction(uint high, uint low)",
        [](Gamma& gamma) { return gamma.PairFraction(Value("high"), Value("low")); });
  check("uint rexGammaPairInteger(uint high, uint low)",
        [](Gamma& gamma) { return gamma.PairInteger(Value("high"), Value("low")); });
  check("uint rexGammaUnitFraction(uint value)",
        [](Gamma& gamma) { return gamma.UnitFraction(Value("value")); });
}

REX_TEST_CASE(
    "The reference header holds a texel decode function for each decode class, which calls the "
    "component function of the class four times",
    "[gpu]") {
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    std::string lines;
    Emitter e(lines);
    std::deque<std::string> names;
    const auto row_value = [&names](rex::u32 index) -> Value {
      return names.emplace_back(std::format("rexTextureFormatRows[format][{}]", index));
    };
    fetch::TexelDecodeCodeEmitter<Emitter> decoder(e);
    const Value position_offset =
        decoder.PositionOffset(Value("position"), row_value(3), row_value(4));
    const std::string component_function =
        std::format("rexDecodeComponent{}", decode.name.substr(14));
    constexpr std::array<std::string_view, 4> kSigns = {"sign.x", "sign.y", "sign.z", "sign.w"};
    std::array<std::string, 4> calls;
    for (rex::u32 component = 0; component < 4; ++component) {
      const rex::u32 first = kRowHeaderValues + component * 4;
      const Value offset =
          decoder.GetComponentOffset(decode.decode_class, component, position_offset);
      calls[component] =
          std::format("{}(texel, {}, {}, {}, {}, {}, {}, {}, {}, numberMode)", component_function,
                      row_value(first), row_value(first + 1), row_value(first + 2),
                      row_value(first + 3), row_value(kRowHeaderValues + 3 * 4 + 2),
                      row_value(kRowGammaCurve), offset, kSigns[component]);
    }
    const std::string signature = std::format(
        "uint4 {}(uint4 texel, uint format, uint position, uint4 sign, uint numberMode)",
        decode.name);
    const std::string function = GetFunction(signature);
    CHECK(function == std::format("{}\n{{\n{}\treturn uint4({}, {}, {}, {});\n}}\n", signature,
                                  lines, calls[0], calls[1], calls[2], calls[3]));
    CHECK(IsGlueFreeOfOperators(function));
  }
}

REX_TEST_CASE(
    "The component decode functions of the reference header call the gamma curve functions and "
    "hold no copy of a curve",
    "[gpu]") {
  // Constants that only the byte curve, the unit curve and the fraction of the unit curve use.
  constexpr std::array<std::string_view, 3> kCurveConstants = {"0x000000C0u", "0x00000FF0u",
                                                               "0x00000800u"};
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const std::string name = std::format("rexDecodeComponent{}", decode.name.substr(14));
    const std::string function = GetFunction(std::format(
        "uint {}(uint4 texel, uint word, uint offset, uint width, uint grid, uint wWidth, uint "
        "gammaCurve, uint positionOffset, uint sign, uint numberMode)",
        name));
    CHECK(IsGlueFreeOfOperators(function));
    for (const std::string_view constant : kCurveConstants) {
      CAPTURE(constant);
      CHECK(function.find(constant) == std::string::npos);
    }
    const bool has_gamma = decode.decode_class != fetch::TextureDecodeClass::kExpand &&
                           decode.decode_class != fetch::TextureDecodeClass::kDepthFloat;
    CHECK((function.find(" = rexGamma") != std::string::npos) == has_gamma);
  }
}

REX_TEST_CASE(
    "The component decode function of a block class calls the function of its rule and holds no "
    "copy of the rule",
    "[gpu]") {
  for (const DecodeFunction& decode : kDecodeFunctions) {
    if (!decode.is_block) {
      continue;
    }
    CAPTURE(decode.name);
    const std::string name = std::format("rexDecodeComponent{}", decode.name.substr(14));
    const std::string function = GetFunction(std::format(
        "uint {}(uint4 texel, uint word, uint offset, uint width, uint grid, uint wWidth, uint "
        "gammaCurve, uint positionOffset, uint sign, uint numberMode)",
        name));
    CHECK((function.find(" = rexDecodeInterpolated(") != std::string::npos) ==
          IsInterpolated(decode.decode_class));
    CHECK((function.find(" = rexDecodeFixed(") != std::string::npos) ==
          !IsInterpolated(decode.decode_class));
    // The conversions of the linear value of the unit curve find a highest set bit, one for each
    // number mode, and the block steps find none.
    size_t bit_scans = 0;
    for (size_t at = function.find("firstbithigh"); at != std::string::npos;
         at = function.find("firstbithigh", at + 1)) {
      ++bit_scans;
    }
    CHECK(bit_scans == 2);
    CHECK(IsGlueFreeOfOperators(function));
  }
}

REX_TEST_CASE(
    "The point fetch function of the reference header loads one view element and calls the "
    "decode function of the class of the format, with no arithmetic of its own",
    "[gpu]") {
  const std::string function = GetFunction(kPointSignature);
  CHECK(IsGlueFreeOfOperators(function));
  const auto count = [&function](std::string_view text) {
    size_t found = 0;
    for (size_t at = function.find(text); at != std::string::npos;
         at = function.find(text, at + 1)) {
      ++found;
    }
    return found;
  };
  CHECK(count(".Load(") == 1);
  CHECK(count("\tuint4 texel = texels.Load(int3(t") == 1);
  CHECK(count("\tuint4 value = uint4(0u, 0u, 0u, 0u);\n\tswitch (rexTextureFormatRows[t") == 1);
  CHECK(count("\tcase ") == std::size(kDecodeFunctions));
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    CHECK(count(std::format("\tcase {}u:\n\t\tvalue = {}(texel, t",
                            static_cast<rex::u32>(decode.decode_class), decode.name)) == 1);
  }
  CHECK(count("\t\trexGetPointTapUnnormalized(asuint(texCoord.x), t") == 1);
  CHECK(count("\t\trexGetPointTapUnnormalized(asuint(texCoord.y), t") == 1);
  CHECK(count("\t\trexGetPointTap(asuint(texCoord.x), t") == 1);
  CHECK(count("\t\trexGetPointTap(asuint(texCoord.y), t") == 1);
  CHECK(count("\treturn asfloat(uint4(t") == 1);
}

REX_TEST_CASE(
    "The reference header holds one function for each channel rule of the block formats, generated "
    "from the decode steps",
    "[gpu]") {
  {
    std::string lines;
    Emitter e(lines);
    const Value result = fetch::TexelDecodeCodeEmitter(e).Fixed(
        Value("channel"), Value("width"), Value("grid"), Value("sign"), Value("numberMode"));
    const std::string signature =
        "uint rexDecodeFixed(uint channel, uint width, uint grid, uint sign, uint numberMode)";
    CHECK(GetFunction(signature) ==
          std::format("{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result));
  }
  {
    std::string lines;
    Emitter e(lines);
    const Value result = fetch::TexelDecodeCodeEmitter(e).Interpolated(
        Value("value"), Value("sign"), Value("numberMode"));
    const std::string signature =
        "uint rexDecodeInterpolated(uint value, uint sign, uint numberMode)";
    CHECK(GetFunction(signature) ==
          std::format("{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result));
  }
}
