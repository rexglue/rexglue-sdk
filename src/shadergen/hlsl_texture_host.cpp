/**
 * @file        shadergen/hlsl_texture_host.cpp
 * @brief       The HLSL functions of the steps of a texture fetch that a host sampler reads
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen/hlsl_texture_host.h"

#include <array>
#include <format>
#include <string_view>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_border_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_host_coordinate_code.h"
#include "xenos/shader/texture_host_value_code.h"
#include "xenos/shader/texture_lod_code.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu {

namespace {

using Emitter = HLSLShaderTranslator::ALUCodeEmitter;
using Value = Emitter::Value;
using Coordinates = fetch::HostCoordinateCodeEmitter<Emitter>;
using Values = fetch::HostValueCodeEmitter<Emitter>;

/** Writes a function whose body is the statements of the steps and the return of their result. */
template <typename Emit>
std::string RenderFunction(std::string_view signature, const Emit& emit,
                           std::string_view float_type = "precise float") {
  std::string lines;
  Emitter e(lines, float_type);
  const std::string result(emit(e));
  return std::format("\n{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result);
}

/** The function of the direction that a cube map reads a face coordinate at. */
std::string RenderCubeDirection() {
  std::string lines;
  Emitter e(lines, "float");
  const auto direction = Coordinates(e).CubeDirection("s", "t", "face");
  return std::format(
      "\nfloat3 rexHostCubeDirection(float s, float t, uint face)\n{{\n{}\treturn float3({}, {}, "
      "{});\n}}\n",
      lines, direction[0], direction[1], direction[2]);
}

/** The function of the texel and the border mark of one layer of a stacked texture. */
std::string RenderLayerTap() {
  std::string lines;
  Emitter e(lines);
  fetch::TapIndexCodeEmitter<Emitter> taps(e);
  const auto tap = taps.Index("tap", "size", "clampMode", false);
  return std::format(
      "\nuint rexHostLayerTap(uint tap, uint size, uint clampMode, REX_OUT(bool) isBorder)\n{{\n{}"
      "\tisBorder = {};\n\treturn {};\n}}\n",
      lines, tap.is_border, tap.index);
}

/** The function of the border color of a fetch constant. */
std::string RenderBorderColor() {
  std::string lines;
  Emitter e(lines);
  std::array<Value, 4> bits;
  for (u32 component = 0; component < 4; ++component) {
    bits[component] =
        fetch::EmitBorderColorBits(e, Value("borderColor"), Value("forceAlpha"), component);
  }
  return std::format(
      "\nfloat4 rexHostBorderColor(uint borderColor, uint forceAlpha)\n{{\n{}"
      "\treturn asfloat(uint4({}, {}, {}, {}));\n}}\n",
      lines, bits[0], bits[1], bits[2], bits[3]);
}

}  // namespace

std::string RenderTextureHostFunctions() {
  std::string out = "\n#ifndef REXGLUE_SHADER_TEXTURE_HOST\n#define REXGLUE_SHADER_TEXTURE_HOST\n";
  out += RenderFunction("float rexHostCutTexels(float texels, float size)",
                        [](Emitter& e) { return Coordinates(e).CutTexels("texels", "size"); });
  out += RenderFunction("float rexHostFetchCoordinate(float cut, float size)",
                        [](Emitter& e) { return Coordinates(e).FetchCoordinate("cut", "size"); });
  out += RenderFunction("float rexHostWeightsCoordinate(float cut, float size)",
                        [](Emitter& e) { return Coordinates(e).WeightsCoordinate("cut", "size"); });
  out += RenderFunction("bool rexHostCountsTexels(uint clampMode)", [](Emitter& e) {
    return fetch::TexelCoordinateCodeEmitter<Emitter>(e).CountsTexels("clampMode");
  });
  out += RenderFunction(
      "float rexHostUnnormalizedTexels(float coordinate, float size, bool countsTexels)",
      [](Emitter& e) {
        return Coordinates(e).UnnormalizedTexels("coordinate", "size", "countsTexels");
      },
      "float");
  out += RenderFunction(
      "float rexHostHalfwayClamp(float coordinate, float size, uint clampMode)",
      [](Emitter& e) { return Coordinates(e).HalfwayClamp("coordinate", "size", "clampMode"); });
  out += RenderFunction(
      "uint rexHostLockedSize(uint size, uint lowest, uint highest)",
      [](Emitter& e) { return Coordinates(e).LockedSize("size", "lowest", "highest"); });
  out += RenderCubeDirection();
  out += RenderFunction("uint rexHostCubeFace(uint bits)", [](Emitter& e) {
    return fetch::TexelCoordinateCodeEmitter<Emitter>(e).Face("bits");
  });
  out += RenderLayerTap();
  out += RenderBorderColor();
  out += RenderFunction("uint rexHostRegisterLevel(uint bits)", [](Emitter& e) {
    return fetch::TextureLODCodeEmitter<Emitter>(e).RegisterLevel("bits");
  });
  out +=
      RenderFunction("uint rexHostBiasedLevel(uint level, uint constantBias, uint instructionBias)",
                     [](Emitter& e) {
                       return fetch::TextureLODCodeEmitter<Emitter>(e).BiasedLevel(
                           "level", "constantBias", "instructionBias");
                     });
  out += RenderFunction("float rexHostBiased(float value)",
                        [](Emitter& e) { return Values(e).BiasedUnit("value"); });
  out += RenderFunction("float rexHostGamma(float value)", [](Emitter& e) {
    Values values(e);
    const Value linear = values.GammaLinear("value");
    return values.GammaUnit(linear);
  });
  out += RenderFunction("uint rexHostExponentBias(uint bits, uint bias)", [](Emitter& e) {
    return fetch::EmitTextureExponentBias(e, Value("bits"), Value("bias"));
  });
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
