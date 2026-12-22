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
#include "xenos/shader/texture_lod_code.h"

namespace {

namespace fetch = rex::gpu::fetch;
using Emitter = rex::gpu::HLSLShaderTranslator::ALUCodeEmitter;
using Value = Emitter::Value;
using Blender = fetch::TapBlendCodeEmitter<Emitter>;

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

/** True for the block classes whose channels all take the 16 bit blend. */
bool IsInterpolated(fetch::TextureDecodeClass decode_class) {
  return decode_class == fetch::TextureDecodeClass::kDXN ||
         decode_class == fetch::TextureDecodeClass::kDXT5A ||
         decode_class == fetch::TextureDecodeClass::kCTX1;
}

/** The signature of the function that gives one component of a point fetch of a decode class. */
std::string GetComponentSignature(const DecodeFunction& decode) {
  const std::string_view suffix = decode.name.substr(std::string_view("rexDecodeTexel").size());
  return std::format(
      "uint rexDecodeComponent{}(uint4 texel, uint positionOffset, uint word, uint offset, uint "
      "width, uint grid, uint gammaCurve, uint component, uint source, uint sign, bool isSingle, "
      "uint scaleSign, uint gammaLanes, uint signedBits, uint numberMode)",
      suffix);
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
  check_lanes("uint rexBlendSum(uint4 operand, uint4 weight)",
              [&](auto& lanes) { return lanes.Sum(operands, weights); });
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
        "grid, uint gammaCurve, uint component, uint source, uint sign, bool isSingle, "
        "uint scaleSign, uint gammaLanes, uint signedBits, uint borderColor, uint fullBorder, uint "
        "packedBorder, uint numberMode)",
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
}

REX_TEST_CASE(
    "The reference header holds a texel decode function for each decode class, which calls the "
    "component function of the class four times",
    "[gpu]") {
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const std::string function = GetFunction(std::format(
        "uint4 {}(uint4 texel, uint format, uint position, uint4 sign, uint numberMode)",
        decode.name));
    CHECK(IsGlueFreeOfOperators(function));
    const std::string call =
        std::format("rexDecodeComponent{}(texel, ",
                    decode.name.substr(std::string_view("rexDecodeTexel").size()));
    size_t calls = 0;
    for (size_t at = function.find(call); at != std::string::npos;
         at = function.find(call, at + 1)) {
      ++calls;
    }
    CHECK(calls == 4);
  }
}

REX_TEST_CASE(
    "The component decode functions of the reference header call the gamma curve functions and "
    "hold no copy of a curve",
    "[gpu]") {
  // Constants that only the byte curve and the unit curve use.
  constexpr std::array<std::string_view, 2> kCurveConstants = {"0x000000C0u", "0x00000FF0u"};
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const std::string function = GetFunction(GetComponentSignature(decode));
    CHECK(IsGlueFreeOfOperators(function));
    for (const std::string_view constant : kCurveConstants) {
      CAPTURE(constant);
      CHECK(function.find(constant) == std::string::npos);
    }
    // The operand function of the 8 bit path holds the curve of the video formats, and the EXPAND
    // and the MPEG formats have curves of their own.
    const bool has_gamma = decode.decode_class != fetch::TextureDecodeClass::kExpand &&
                           decode.decode_class != fetch::TextureDecodeClass::kMPEG &&
                           decode.decode_class != fetch::TextureDecodeClass::kVideo;
    CHECK((function.find(" = rexGamma") != std::string::npos) == has_gamma);
  }
}

REX_TEST_CASE(
    "The component decode function of a block class calls the blend functions of its data paths "
    "and "
    "holds no copy of the conversion",
    "[gpu]") {
  for (const DecodeFunction& decode : kDecodeFunctions) {
    if (!decode.is_block) {
      continue;
    }
    CAPTURE(decode.name);
    const std::string function = GetFunction(GetComponentSignature(decode));
    CHECK((function.find(" = rexBlendLane8(") != std::string::npos) ==
          !IsInterpolated(decode.decode_class));
    CHECK(function.find(" = rexBlendLane16(") != std::string::npos);
    CHECK(function.find("firstbithigh") == std::string::npos);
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

REX_TEST_CASE("The reference header holds the level functions generated from the level steps",
              "[gpu]") {
  const auto check = [](std::string_view signature, const auto& emit) {
    CAPTURE(signature);
    std::string lines;
    Emitter e(lines);
    fetch::TextureLODCodeEmitter<Emitter> lod(e);
    const Value result = emit(lod);
    CHECK(GetFunction(signature) ==
          std::format("{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result));
  };
  check("uint rexGetGradientLog(uint gradient)",
        [](auto& lod) { return lod.GradientLog(Value("gradient")); });
  check("uint rexGetWholeLog(uint number)",
        [](auto& lod) { return lod.WholeLog(Value("number")); });
  check("uint rexGetLevelBits(uint level)",
        [](auto& lod) { return lod.LevelBits(Value("level")); });
}

REX_TEST_CASE(
    "The level and fetch functions of the reference header hold no arithmetic of their own",
    "[gpu]") {
  for (const std::string_view signature :
       {"float rexGetComputedLOD2D(rexTextureFetch fetch, uint2 gradientH, uint2 gradientV)",
        "float rexGetComputedLOD3D(rexTextureFetch fetch, uint3 gradientH, uint3 gradientV)",
        "uint4 rexGetGradients(uint2 topLeft, uint2 topRight, uint2 bottomLeft, bool isCube)",
        "void rexReadQuad(uint3 bits, float2 pixel, out uint3 topLeft, out uint3 topRight, out "
        "uint3 bottomLeft)",
        "rexGradients rexGetQuadGradients(uint3 coordinate, float2 pixel, bool isCube)",
        "rexTextureLevel rexGetTextureLevel2D(rexTextureFetch fetch, uint levelCount, uint4 "
        "filters, bool hasComputedLOD, uint2 gradientH, uint2 gradientV, bool hasRegisterLOD, uint "
        "registerLOD, uint instructionBias)",
        "float4 rexGetWeights2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 "
        "offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 gradientV, bool "
        "hasRegisterLOD, uint registerLOD, uint instructionBias)"}) {
    CAPTURE(signature);
    CHECK(IsGlueFreeOfOperators(GetFunction(signature)));
  }
  std::string function = GetFunction(
      "float4 rexFetch2D(Texture2D<uint4> texels, rexTextureFetch fetch, float2 texCoord, bool "
      "isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 "
      "gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)");
  const auto count = [&function](std::string_view text) {
    size_t found = 0;
    for (size_t at = function.find(text); at != std::string::npos;
         at = function.find(text, at + 1)) {
      ++found;
    }
    return found;
  };
  CHECK(count(".Load(") == 4);
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const std::string_view suffix = decode.name.substr(std::string_view("rexDecodeTexel").size());
    // Two switches select the operands and the conversion, and one the channels of a block class.
    CHECK(count(std::format("\tcase {}u:\n", static_cast<rex::u32>(decode.decode_class))) ==
          (decode.is_block ? 3 : 2));
    CHECK(count(std::format("\t\trexGetLevelChannels{}(channels, ", suffix)) == decode.is_block);
    CHECK(count(std::format("\t\trexGetLevelTexel{}(texel, ", suffix)) ==
          (Blender::GetLevelClass(decode.decode_class) == decode.decode_class));
  }
  CHECK(count(" = rexAddLevel(") == 4);
  for (const std::string_view rule : {"Lane", "Word", "Float", "Packed"}) {
    CAPTURE(rule);
    CHECK(count(std::format("\t\tvalue = rexConvertLevelTexel{}(sums, ", rule)) == 1);
  }
  // The two loops count taps and mip levels.
  constexpr std::string_view kLoop = "\t[loop] for (uint ";
  CHECK(count(kLoop) == 2);
  for (size_t at = function.find(kLoop); at != std::string::npos; at = function.find(kLoop)) {
    function.erase(at, function.find('\n', at) + 1 - at);
  }
  CHECK(IsGlueFreeOfOperators(function));
}
