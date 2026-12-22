#include "shadergen/hlsl_texture_lod.h"

#include <array>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_texture_fetch.h"
#include "shadergen/texture_anisotropy_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_lod_code.h"

namespace rex::gpu {

namespace {

using Emitter = HLSLShaderTranslator::ALUCodeEmitter;
using Value = Emitter::Value;
using LOD = fetch::TextureLODCodeEmitter<Emitter>;
using Coordinates = fetch::TexelCoordinateCodeEmitter<Emitter>;

constexpr std::array<std::string_view, 3> kGradientsH = {"gradientH.x", "gradientH.y",
                                                         "gradientH.z"};
constexpr std::array<std::string_view, 3> kGradientsV = {"gradientV.x", "gradientV.y",
                                                         "gradientV.z"};
constexpr std::array<std::string_view, 3> kSizeLogs = {"sizeLog.x", "sizeLog.y", "sizeLog.z"};

/** A function whose body is the steps of `emit` and the return of their result. */
template <typename Emit>
std::string RenderFunction(std::string_view signature, const Emit& emit) {
  std::string lines;
  Emitter e(lines);
  const Value result = emit(e);
  return std::format("\n{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result);
}

Value CallOne(Emitter& e, std::string_view function, Value argument) {
  const std::array<Value, 1> arguments = {argument};
  return e.Call(function, arguments);
}

/** The logarithm of the length of a gradient of `axis_count` components in texels. */
Value EmitGradientLength(Emitter& e, std::span<const std::string_view, 3> gradient,
                         size_t axis_count) {
  std::array<Value, 3> logs;
  for (size_t axis = 0; axis < axis_count; ++axis) {
    const Value log = CallOne(e, "rexGetGradientLog", gradient[axis]);
    logs[axis] = e.Int(alu::IntOp::kAdd, log, kSizeLogs[axis]);
  }
  return LOD(e).Length(std::span<const Value>(logs).first(axis_count));
}

/** The function of the level of two gradients, without a bias and a limit. */
std::string RenderComputedLevel(std::string_view name, size_t axis_count) {
  std::string lines;
  Emitter e(lines);
  const Value horizontal = EmitGradientLength(e, kGradientsH, axis_count);
  const Value vertical = EmitGradientLength(e, kGradientsV, axis_count);
  const auto level = LOD(e).ComputedLevel(horizontal, vertical);
  return std::format(
      "\nuint {0}(uint{1} gradientH, uint{1} gradientV, uint{1} sizeLog, out bool isHorizontal)\n"
      "{{\n"
      "{2}"
      "\tisHorizontal = {3};\n"
      "\treturn {4};\n"
      "}}\n",
      name, axis_count, lines, level.is_horizontal, level.level);
}

/** The function of getCompTexLOD. */
std::string RenderComputedLOD(std::string_view name, std::string_view level_function,
                              std::span<const fetch::TextureFetchField> sizes) {
  std::string lines;
  Emitter e(lines);
  std::string logs;
  for (const fetch::TextureFetchField& field : sizes) {
    const Value size = EmitHLSLFetchSize(e, field);
    const Value log = CallOne(e, "rexGetWholeLog", size);
    logs += std::format("{}{}", logs.empty() ? "" : ", ", log);
  }
  const std::string size_lines = lines;
  lines.clear();
  const Value bits = CallOne(e, "rexGetLevelBits", Value("level"));
  return std::format(
      "\nfloat {0}(rexTextureFetch fetch, uint{1} gradientH, uint{1} gradientV)\n"
      "{{\n"
      "{2}"
      "\tbool isHorizontal;\n"
      "\tuint level = {3}(gradientH, gradientV, uint{1}({4}), isHorizontal);\n"
      "{5}"
      "\treturn asfloat({6});\n"
      "}}\n",
      name, sizes.size(), size_lines, level_function, logs, lines, bits);
}

/** The function of getGradients. */
std::string RenderGradients() {
  std::string lines;
  Emitter e(lines);
  fetch::QuadGradientCodeEmitter<Emitter> gradients(e);
  const auto get_coordinate = [&](std::string_view bits) {
    const Value limited = gradients.LimitFaceCoordinate(bits);
    return e.Select(Value("isCube"), limited, bits);
  };
  std::array<Value, 4> results;
  static constexpr std::array<std::array<std::string_view, 3>, 2> kPixels = {{
      {"topLeft.x", "topRight.x", "bottomLeft.x"},
      {"topLeft.y", "topRight.y", "bottomLeft.y"},
  }};
  for (size_t axis = 0; axis < 2; ++axis) {
    const Value start = get_coordinate(kPixels[axis][0]);
    const Value right = get_coordinate(kPixels[axis][1]);
    const Value below = get_coordinate(kPixels[axis][2]);
    results[axis * 2] = gradients.Difference(right, start);
    results[axis * 2 + 1] = gradients.Difference(below, start);
  }
  return std::format(
      "\nuint4 rexGetGradients(uint2 topLeft, uint2 topRight, uint2 bottomLeft, bool isCube)\n"
      "{{\n"
      "{}"
      "\treturn uint4({}, {}, {}, {});\n"
      "}}\n",
      lines, results[0], results[1], results[2], results[3]);
}

/** The function of the ratio of the footprint of two gradients. */
std::string RenderAnisotropyRatio() {
  return RenderFunction(
      "uint rexGetAnisotropyRatio(uint2 gradientH, uint2 gradientV, uint2 sizeLog, uint level, "
      "uint bias)",
      [](Emitter& e) {
        LOD lod(e);
        const std::array<Value, 2> horizontal = {kGradientsH[0], kGradientsH[1]};
        const std::array<Value, 2> vertical = {kGradientsV[0], kGradientsV[1]};
        const Value size_log = e.Int(alu::IntOp::kAdd, kSizeLogs[0], kSizeLogs[1]);
        const Value area_log = lod.AreaLog(horizontal, vertical, size_log);
        return lod.Ratio(Value("level"), area_log, Value("bias"));
      });
}

/** The function that selects the levels, the filter and the taps of a fetch. */
std::string RenderTextureLevel() {
  std::string lines;
  Emitter e(lines);
  LOD lod(e);

  // A filter of the instruction, or the field of the fetch constant that its last value selects.
  static constexpr std::array<std::string_view, 4> kFilters = {"filters.x", "filters.y",
                                                               "filters.z", "filters.w"};
  std::array<Value, 4> filters;
  for (size_t i = 0; i < 4; ++i) {
    const Value field = EmitHLSLFetchField(e, fetch::kTextureFilterFields[i]);
    const Value use_field = e.Constant(i < 3 ? 3 : 7);
    const Value is_field = e.Compare(alu::IntCompare::kEqual, kFilters[i], use_field);
    filters[i] = e.Select(is_field, field, kFilters[i]);
  }
  std::array<Value, 2> sizes;
  std::array<Value, 2> size_logs;
  for (size_t axis = 0; axis < 2; ++axis) {
    sizes[axis] = EmitHLSLFetchSize(e, fetch::kTextureSize2DFields[axis]);
    size_logs[axis] = CallOne(e, "rexGetWholeLog", sizes[axis]);
  }
  const Value aniso_bias = EmitHLSLFetchField(e, fetch::kTextureAnisoBiasField);
  const Value one = e.Constant(1);
  const Value has_ratio = e.Compare(alu::IntCompare::kGreater, filters[3], one);
  const std::string field_lines = lines;
  lines.clear();

  const Value anisotropic = lod.AnisotropicLevel(Value("computed"), Value("ratio"), filters[3]);
  const std::string computed_lines = lines;
  lines.clear();

  const Value register_level = lod.RegisterLevel(Value("registerLOD"));
  const Value sum = e.Int(alu::IntOp::kAdd, Value("computed"), register_level);
  const std::string register_lines = lines;
  lines.clear();

  const Value constant_bias = EmitHLSLFetchField(e, fetch::kTextureLODBiasField);
  const Value biased = lod.BiasedLevel(Value("computed"), constant_bias, Value("instructionBias"));
  const Value is_minified = lod.IsMinified(biased);
  const Value lowest = EmitHLSLFetchField(e, fetch::kTextureMipLimitFields[0]);
  const Value highest = EmitHLSLFetchField(e, fetch::kTextureMipLimitFields[1]);
  const Value limited = lod.LimitedLevel(biased, lowest, highest, sizes, Value("levelCount"));
  const Value threshold = EmitHLSLFetchField(e, fetch::kTextureTrilinearThresholdField);
  const auto levels = lod.MipLevels(limited, filters[2], threshold);
  const Value filter = e.Select(is_minified, filters[1], filters[0]);
  const Value linear = e.Constant(1);
  const Value is_linear = e.Compare(alu::IntCompare::kEqual, filter, linear);
  const Value magnified_walk = EmitHLSLFetchField(e, fetch::kTextureAnisoWalkFields[0]);
  const Value minified_walk = EmitHLSLFetchField(e, fetch::kTextureAnisoWalkFields[1]);
  const Value walk = e.Select(is_minified, minified_walk, magnified_walk);
  const Value tap_count =
      fetch::AnisotropicTapCodeEmitter<Emitter>(e).Count(Value("ratio"), filters[3], walk);

  return std::format(
      "\nstruct rexTextureLevel\n"
      "{{\n"
      "    // The first mip level.\n"
      "    uint first;\n"
      "    // The weight of the mip level after it in 64ths, 0 for a fetch of one level.\n"
      "    uint secondWeight;\n"
      "    bool isLinear;\n"
      "    // The anisotropic taps, 1 for none.\n"
      "    uint tapCount;\n"
      "    // The logarithm of the length ratio of the footprint in 64ths.\n"
      "    uint ratio;\n"
      "    // True when the horizontal gradient is the longer one.\n"
      "    bool isHorizontal;\n"
      "}};\n"
      "\nrexTextureLevel rexGetTextureLevel2D(rexTextureFetch fetch, uint levelCount, uint4 "
      "filters, bool hasComputedLOD, uint2 gradientH, uint2 gradientV, bool hasRegisterLOD, uint "
      "registerLOD, uint instructionBias)\n"
      "{{\n"
      "{0}"
      "\tuint computed = 0u;\n"
      "\tuint ratio = 0u;\n"
      "\tbool isHorizontal = true;\n"
      "\tif (hasComputedLOD)\n"
      "\t{{\n"
      "\t\tuint2 sizeLog = uint2({1}, {2});\n"
      "\t\tcomputed = rexGetComputedLevel2D(gradientH, gradientV, sizeLog, isHorizontal);\n"
      "\t\tif ({3})\n"
      "\t\t{{\n"
      "\t\t\tratio = rexGetAnisotropyRatio(gradientH, gradientV, sizeLog, computed, {4});\n"
      "\t\t}}\n"
      "{5}"
      "\tcomputed = {6};\n"
      "\t}}\n"
      "\tif (hasRegisterLOD)\n"
      "\t{{\n"
      "{7}"
      "\tcomputed = {8};\n"
      "\t}}\n"
      "{9}"
      "\trexTextureLevel level;\n"
      "\tlevel.first = {10};\n"
      "\tlevel.secondWeight = {11};\n"
      "\tlevel.isLinear = {12};\n"
      "\tlevel.tapCount = {13};\n"
      "\tlevel.ratio = ratio;\n"
      "\tlevel.isHorizontal = isHorizontal;\n"
      "\treturn level;\n"
      "}}\n",
      field_lines, size_logs[0], size_logs[1], has_ratio, aniso_bias, computed_lines, anisotropic,
      register_lines, sum, lines, levels.first, levels.second_weight, is_linear, tap_count);
}

/** The function that reads the coordinate of one axis for the functions of a mip level. */
std::string RenderCoordinate() {
  std::string lines;
  Emitter e(lines);
  Coordinates coordinates(e);
  const Value counts_texels = coordinates.CountsTexels(Value("clampMode"));
  const Value is_texels = e.Logical(alu::BoolOp::kAnd, Value("isUnnormalized"), counts_texels);
  const auto normalized = coordinates.Normalized(Value("coordinate"));
  const Value any_texels = coordinates.TexelCount(Value("coordinate"));
  const Value zero = e.Constant(0);
  const Value whole = e.Select(is_texels, zero, normalized.whole);
  const Value fraction = e.Select(is_texels, zero, normalized.fraction);
  const Value texels = e.Select(is_texels, any_texels, zero);
  return std::format(
      "\nvoid rexGetNormalizedCoordinate(uint coordinate, uint clampMode, bool isUnnormalized, out "
      "uint2 normalized, out uint texelCount)\n"
      "{{\n"
      "{}"
      "\tnormalized = uint2({}, {});\n"
      "\ttexelCount = {};\n"
      "}}\n",
      lines, whole, fraction, texels);
}

/** The function of the texel coordinate of one axis of a mip level. */
std::string RenderLevelCoordinate() {
  std::string lines;
  Emitter e(lines);
  Coordinates coordinates(e);
  const Value texel_offset =
      coordinates.TexelOffset(Value("offset"), Value("size"), Value("clampMode"));
  const Value texels = e.Int(alu::IntOp::kAdd, Value("texelCount"), texel_offset);
  const Coordinates::NormalizedCoordinate normalized = {Value("normalized.x"),
                                                        Value("normalized.y")};
  const auto coordinate =
      coordinates.AtLevel(normalized, texels, Value("size"), Value("clampMode"));
  return std::format(
      "\nuint rexGetLevelCoordinate(uint2 normalized, uint texelCount, uint offset, uint size, "
      "uint "
      "clampMode, out bool isNegative)\n"
      "{{\n"
      "{}"
      "\tisNegative = {};\n"
      "\treturn {};\n"
      "}}\n",
      lines, coordinate.is_negative, coordinate.magnitude);
}

/** The function of getWeights for a 2D texture. */
std::string RenderWeights() {
  static constexpr std::array<std::string_view, 2> kAxes = {"x", "y"};
  std::string lines;
  Emitter e(lines);
  LOD lod(e);
  Coordinates coordinates(e);
  // The mip level fields and the size limit the level.
  const Value level_count = e.Constant(16);
  std::array<Value, 2> sizes;
  std::array<Value, 2> clamp_modes;
  for (size_t axis = 0; axis < 2; ++axis) {
    sizes[axis] = EmitHLSLFetchSize(e, fetch::kTextureSize2DFields[axis]);
    clamp_modes[axis] = EmitHLSLFetchField(e, fetch::kTextureClampModeFields[axis]);
  }
  const std::string field_lines = lines;
  lines.clear();

  const Value zero = e.Constant(0);
  std::string axes;
  std::array<Value, 2> weights;
  for (size_t axis = 0; axis < 2; ++axis) {
    const Value size = lod.LevelSize(sizes[axis], Value("level.first"));
    axes += lines;
    axes += std::format(
        "\tuint2 normalized{0};\n"
        "\tuint texelCount{0};\n"
        "\trexGetNormalizedCoordinate(asuint(texCoord.{1}), {2}, isUnnormalized, normalized{0}, "
        "texelCount{0});\n"
        "\tbool isNegative{0};\n"
        "\tuint coordinate{0} = rexGetLevelCoordinate(normalized{0}, texelCount{0}, offset.{1}, "
        "{3}, "
        "{2}, isNegative{0});\n",
        axis, kAxes[axis], clamp_modes[axis], size);
    lines.clear();
    static constexpr std::array<std::array<std::string_view, 2>, 2> kCoordinates = {
        {{"coordinate0", "isNegative0"}, {"coordinate1", "isNegative1"}}};
    const Coordinates::TexelCoordinate coordinate = {kCoordinates[axis][0], kCoordinates[axis][1]};
    const Value any_weight = coordinates.LinearWeight(coordinate, size, clamp_modes[axis]);
    const Value weight = e.Select(Value("level.isLinear"), any_weight, zero);
    weights[axis] = CallOne(e, "rexGetLevelBits", weight);
    axes += lines;
    lines.clear();
  }
  const Value level_weight = CallOne(e, "rexGetLevelBits", Value("level.secondWeight"));
  return std::format(
      "\nfloat4 rexGetWeights2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 "
      "offset, uint4 filters, bool hasComputedLOD, uint2 gradientH, uint2 gradientV, bool "
      "hasRegisterLOD, uint registerLOD, uint instructionBias)\n"
      "{{\n"
      "{}"
      "\trexTextureLevel level = rexGetTextureLevel2D(fetch, {}, filters, hasComputedLOD, "
      "gradientH, "
      "gradientV, hasRegisterLOD, registerLOD, instructionBias);\n"
      "{}"
      "{}"
      "\treturn asfloat(uint4({}, {}, 0u, {}));\n"
      "}}\n",
      field_lines, level_count, axes, lines, weights[0], weights[1], level_weight);
}

}  // namespace

std::string RenderTextureLODFunctions() {
  std::string out = "\n#ifndef REXGLUE_SHADER_TEXTURE_LOD\n#define REXGLUE_SHADER_TEXTURE_LOD\n";
  out += RenderFunction("uint rexGetGradientLog(uint gradient)",
                        [](Emitter& e) { return LOD(e).GradientLog(Value("gradient")); });
  out += RenderFunction("uint rexGetWholeLog(uint number)",
                        [](Emitter& e) { return LOD(e).WholeLog(Value("number")); });
  out += RenderFunction("uint rexGetLevelBits(uint level)",
                        [](Emitter& e) { return LOD(e).LevelBits(Value("level")); });
  out += RenderComputedLevel("rexGetComputedLevel2D", 2);
  out += RenderComputedLevel("rexGetComputedLevel3D", 3);
  out += RenderComputedLOD("rexGetComputedLOD2D", "rexGetComputedLevel2D",
                           std::span(fetch::kTextureSize2DFields).first(2));
  out += RenderComputedLOD("rexGetComputedLOD3D", "rexGetComputedLevel3D",
                           fetch::kTextureSize3DFields);
  out += RenderGradients();
  out += RenderAnisotropyRatio();
  out += RenderTextureLevel();
  out += RenderCoordinate();
  out += RenderLevelCoordinate();
  out += RenderWeights();
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
