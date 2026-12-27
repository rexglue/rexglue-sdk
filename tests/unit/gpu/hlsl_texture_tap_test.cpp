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

#include "cpu_code_emitter.h"
#include "reference_shader.h"
#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_gamma_code.h"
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
  const std::string_view header = rex::test::GetReferenceShaderText();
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

/** The decode classes and the suffixes of their functions in the header. */
struct DecodeFunction {
  fetch::TextureDecodeClass decode_class;
  std::string_view name;
  bool is_block = false;
};

constexpr DecodeFunction kDecodeFunctions[] = {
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
};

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
/** The values of a row of rexTextureFormatRows after the fields. */
constexpr rex::u32 kRowGammaCurve = kRowHeaderValues + 16;
constexpr rex::u32 kRowSources = kRowGammaCurve + 1;

}  // namespace

REX_TEST_CASE("The reference header holds the blend functions generated from the blend steps",
              "[gpu]") {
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
  check_lanes("uint rexGetLane16Operand(uint code, uint width, uint sign, uint numberMode)",
              [](auto& lanes) {
                return lanes.Lane16Operand(Value("code"), Value("width"), Value("sign"),
                                           Value("numberMode"));
              });
  check_lanes(
      "uint rexGetLane8Result(uint blend, uint laneBits, uint width, uint sign, uint numberMode)",
      [](auto& lanes) {
        return lanes.Lane8Result(Value("blend"), Value("laneBits"), Value("width"), Value("sign"),
                                 Value("numberMode"));
      });
  check_lanes(
      "uint rexGetLane16Result(uint sum, uint laneBits, uint width, uint sign, uint numberMode)",
      [](auto& lanes) {
        return lanes.Lane16Result(Value("sum"), Value("laneBits"), Value("width"), Value("sign"),
                                  Value("numberMode"));
      });
  check_lanes(
      "uint rexGetLane32Result(uint whole, uint sixteenths, uint width, uint sign, uint "
      "integerBits, uint numberMode)",
      [](auto& lanes) {
        return lanes.Lane32Result(Value("whole"), Value("sixteenths"), Value("width"),
                                  Value("sign"), Value("integerBits"), Value("numberMode"));
      });
}

REX_TEST_CASE("The reference header holds a row of values for each texture format", "[gpu]") {
  const std::string_view header = rex::test::GetReferenceShaderText();
  std::string table =
      std::format("\nREX_TABLE uint rexTextureFormatRows[64][{}] =\n{{\n", kRowSources + 1);
  for (size_t format = 0; format < fetch::kTextureFormatRows.size(); ++format) {
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    table += std::format("\t{{ {}u, {}u, {}u, {}u, {}u", static_cast<rex::u32>(row.decode_class),
                         row.unit_shift_x, row.unit_shift_y, row.position_shift, row.position_flip);
    for (const fetch::TextureFormatChannel& field : row.components) {
      table +=
          std::format(", {}u, {}u, {}u, {}u", field.word, field.offset, field.width, field.grid);
    }
    table += std::format(", {}u", static_cast<rex::u32>(row.gamma_curve));
    // The sources of the four components, for signs that hold the number of their component.
    rex::test::CPUCodeEmitter e;
    fetch::TapBlendCodeEmitter<rex::test::CPUCodeEmitter> blender(e);
    std::array<decltype(blender)::ChannelField, 4> fields;
    for (size_t i = 0; i < fields.size(); ++i) {
      const fetch::TextureFormatChannel& field = row.components[i];
      fields[i] = {field.word, field.offset, field.width, field.grid};
    }
    constexpr std::array<rex::u32, 4> kSigns = {0, 1, 2, 3};
    rex::u32 sources = 0;
    for (rex::u32 i = 0; i < 4; ++i) {
      const auto source = blender.GetSource(i, row.sign_components[i], fields, kSigns);
      sources |= rex::u32{row.sign_components[i]} << (i * 2) |
                 (source.scale_sign == 2 ? 256u << i : 0u) | (source.is_single != 0 ? 4096u : 0u);
    }
    table += std::format(", {}u", sources);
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
    const std::string_view header = rex::test::GetReferenceShaderText();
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
        "void rexReadQuad(uint3 bits, float2 pixel, REX_OUT(uint3) topLeft, REX_OUT(uint3) "
        "topRight, "
        "REX_OUT(uint3) bottomLeft)",
        "rexGradients rexGetQuadGradients(uint3 coordinate, float2 pixel, bool isCube)",
        "rexTextureLevel rexGetTextureLevel(rexTextureFetch fetch, uint levelCount, bool "
        "isUnnormalized, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, uint3 gradientH, "
        "uint3 gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)",
        "float4 rexGetWeights2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, bool "
        "hasTexelGradients, uint2 "
        "offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 gradientV, bool "
        "hasRegisterLOD, uint registerLOD, uint instructionBias)",
        "float4 rexGetWeights3D(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, bool "
        "hasTexelGradients, uint3 "
        "offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, uint3 gradientH, uint3 "
        "gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)",
        "float4 rexGetWeightsCube(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, "
        "bool hasTexelGradients, "
        "uint2 offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 gradientV, bool "
        "hasRegisterLOD, uint registerLOD, uint instructionBias)",
        "float4 rexFetch2D(uint textureIndex, rexTextureFetch fetch, float2 texCoord, bool "
        "isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 "
        "gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)",
        "float4 rexFetch3D(uint textureIndex, rexTextureFetch fetch, float3 texCoord, bool "
        "isUnnormalized, uint3 offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, "
        "uint3 gradientH, uint3 gradientV, bool hasRegisterLOD, uint registerLOD, uint "
        "instructionBias)"}) {
    CAPTURE(signature);
    CHECK(IsGlueFreeOfOperators(GetFunction(signature)));
  }
  std::string function = GetFunction(
      "uint4 rexGetFetchBits(uint view, uint textureIndex, uint word0, uint word1, uint word2, "
      "uint word3, uint word4, uint word5, uint texCoordX, uint texCoordY, uint texCoordZ, uint "
      "unnormalized, uint offsetX, uint offsetY, uint offsetZ, uint magFilter, uint minFilter, "
      "uint mipFilter, uint anisoFilter, uint volumeMagFilter, uint volumeMinFilter, uint "
      "computedLOD, uint gradientHX, uint gradientHY, uint gradientHZ, uint gradientVX, uint "
      "gradientVY, uint gradientVZ, uint usesRegisterLOD, uint registerLOD, uint "
      "instructionBias)");
  CHECK(rex::test::GetReferenceShaderText().find("REX_NOINLINE\nvoid rexFetchBits(") !=
        std::string_view::npos);
  const auto count = [&function](std::string_view text) {
    size_t found = 0;
    for (size_t at = function.find(text); at != std::string::npos;
         at = function.find(text, at + 1)) {
      ++found;
    }
    return found;
  };
  CHECK(count(" = rexLoadUnit(view, textureIndex, ") == 4);
  size_t level_class_count = 0;
  for (const DecodeFunction& decode : kDecodeFunctions) {
    CAPTURE(decode.name);
    const bool is_level_class = Blender::GetLevelClass(decode.decode_class) == decode.decode_class;
    level_class_count += is_level_class;
    // One switch selects the operands and one the conversion, and one the channels of a block.
    CHECK(count(std::format("\tcase {}u:\n", static_cast<rex::u32>(decode.decode_class))) ==
          (decode.is_block ? 3 : 2));
    CHECK(count(std::format("\t\tchannel = rexGetLevelChannels{}(texel0, ", decode.name)) ==
          decode.is_block);
    CHECK(count(std::format("\tuint4 operand = rexGetLevelComponent{}(isSigned, ", decode.name)) ==
          is_level_class);
  }
  CHECK(count(" = rexAddLevel(") == level_class_count);
  for (const std::string_view rule : {"Lane", "Word", "Float", "Packed"}) {
    CAPTURE(rule);
    CHECK(count(std::format("\tvalue[component] = rexConvertLevel{}(sums[component], ", rule)) ==
          1);
  }
  // One loop counts the taps, one the mip levels, one the layers and the others the components.
  constexpr std::string_view kLoop = "\tREX_LOOP for (uint ";
  CHECK(count(kLoop) == 3 + level_class_count + 4);
  for (size_t at = function.find(kLoop); at != std::string::npos; at = function.find(kLoop)) {
    function.erase(at, function.find('\n', at) + 1 - at);
  }
  CHECK(IsGlueFreeOfOperators(function));
}
