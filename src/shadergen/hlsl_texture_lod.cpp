#include "shadergen/hlsl_texture_lod.h"

#include <array>
#include <deque>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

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

/** The function of getCompTexLOD, for a volume with three axes and else a 1D or a 2D texture. */
std::string RenderComputedLOD(std::string_view name, std::string_view level_function,
                              size_t axis_count) {
  std::string lines;
  Emitter e(lines);
  std::vector<Value> sizes;
  if (axis_count == 3) {
    for (const fetch::TextureFetchField& field : fetch::kTextureSize3DFields) {
      sizes.push_back(EmitHLSLFetchSize(e, field));
    }
  } else {
    const std::array<Value, 3> fetch_sizes = EmitHLSLFetchSizes(e);
    sizes.assign(fetch_sizes.begin(), fetch_sizes.begin() + 2);
  }
  std::string logs;
  for (const Value size : sizes) {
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

/**
 * The function that reads the coordinates of three pixels of the quad of a pixel shader. The casts
 * and the derivatives are its only float operations.
 */
std::string RenderQuadRead() {
  using QuadRead = fetch::QuadReadCodeEmitter<Emitter>;
  static constexpr std::array<std::string_view, 3> kBits = {"bits.x", "bits.y", "bits.z"};
  static constexpr std::array<std::string_view, 2> kHalves = {"low", "high"};
  static constexpr std::string_view kAxes = "xyz";
  std::string lines;
  Emitter e(lines);
  QuadRead read(e);
  const auto get_vector = [](std::span<const Value, 3> values) {
    return std::format("uint3({}, {}, {})", values[0], values[1], values[2]);
  };

  std::array<std::array<Value, 3>, 2> halves;
  for (size_t axis = 0; axis < 3; ++axis) {
    const std::array<Value, 2> pair = read.Halves(kBits[axis]);
    halves[0][axis] = pair[0];
    halves[1][axis] = pair[1];
  }
  const Value one = e.Constant(1);
  const Value parity_x = e.Int(alu::IntOp::kAnd, Value("position.x"), one);
  const Value parity_y = e.Int(alu::IntOp::kAnd, Value("position.y"), one);
  std::string text = "\tuint2 position = uint2(pixel);\n" + lines;
  lines.clear();
  text += std::format(
      "\tuint columnDerivative = asuint(int(ddx_fine(float({}))));\n"
      "\tuint rowDerivative = asuint(int(ddy_fine(float({}))));\n",
      parity_x, parity_y);
  const Value is_left = read.IsFirst(parity_x, Value("columnDerivative"));
  const Value is_upper = read.IsFirst(parity_y, Value("rowDerivative"));

  // The corners in the order top left, top right and bottom left, with the halves of each axis.
  std::array<std::array<std::array<Value, 3>, 2>, 3> corners;
  std::deque<std::string> names;
  for (size_t half = 0; half < 2; ++half) {
    const std::string_view name = kHalves[half];
    const auto component = [&](std::string_view suffix, size_t axis) -> Value {
      return names.emplace_back(std::format("{}{}.{}", name, suffix, kAxes[axis]));
    };
    text += lines;
    lines.clear();
    text += std::format(
        "\tuint3 {0} = {1};\n"
        "\tuint3 {0}X = asuint(int3(ddx_fine(float3({0}))));\n"
        "\tuint3 {0}Y = asuint(int3(ddy_fine(float3({0}))));\n",
        name, get_vector(halves[half]));
    std::array<QuadRead::Pixels, 3> pixels;
    std::array<Value, 3> rows;
    for (size_t axis = 0; axis < 3; ++axis) {
      pixels[axis].own = component("", axis);
      rows[axis] = read.Other(pixels[axis].own, component("X", axis), is_left);
      pixels[axis].column = read.Other(pixels[axis].own, component("Y", axis), is_upper);
    }
    text += lines;
    lines.clear();
    text += std::format(
        "\tuint3 {0}Row = {1};\n"
        "\tuint3 {0}RowY = asuint(int3(ddy_fine(float3({0}Row))));\n",
        name, get_vector(rows));
    for (size_t axis = 0; axis < 3; ++axis) {
      pixels[axis].row = component("Row", axis);
      pixels[axis].diagonal = read.Other(pixels[axis].row, component("RowY", axis), is_upper);
      corners[0][half][axis] = read.Corner(pixels[axis], is_left, is_upper, false, false);
      corners[1][half][axis] = read.Corner(pixels[axis], is_left, is_upper, true, false);
      corners[2][half][axis] = read.Corner(pixels[axis], is_left, is_upper, false, true);
    }
  }
  std::array<std::string, 3> results;
  for (size_t corner = 0; corner < 3; ++corner) {
    std::array<Value, 3> bits;
    for (size_t axis = 0; axis < 3; ++axis) {
      bits[axis] = read.Join(corners[corner][0][axis], corners[corner][1][axis]);
    }
    results[corner] = get_vector(bits);
  }
  return std::format(
      "\nvoid rexReadQuad(uint3 bits, float2 pixel, out uint3 topLeft, out uint3 topRight, out "
      "uint3 bottomLeft)\n"
      "{{\n"
      "{}"
      "{}"
      "\ttopLeft = {};\n"
      "\ttopRight = {};\n"
      "\tbottomLeft = {};\n"
      "}}\n",
      text, lines, results[0], results[1], results[2]);
}

/** The gradients of a fetch and the function that takes them from the quad of a pixel shader. */
std::string RenderQuadGradients() {
  std::string lines;
  Emitter e(lines);
  fetch::QuadGradientCodeEmitter<Emitter> gradients(e);
  const Value horizontal = gradients.Difference(Value("topRight.z"), Value("topLeft.z"));
  const Value vertical = gradients.Difference(Value("bottomLeft.z"), Value("topLeft.z"));
  return std::format(
      "\nstruct rexGradients\n"
      "{{\n"
      "    uint3 horizontal;\n"
      "    uint3 vertical;\n"
      "}};\n"
      "\nrexGradients rexMakeGradients(uint3 horizontal, uint3 vertical)\n"
      "{{\n"
      "\trexGradients gradients;\n"
      "\tgradients.horizontal = horizontal;\n"
      "\tgradients.vertical = vertical;\n"
      "\treturn gradients;\n"
      "}}\n"
      "\nrexGradients rexGetQuadGradients(uint3 coordinate, float2 pixel, bool isCube)\n"
      "{{\n"
      "\tuint3 topLeft;\n"
      "\tuint3 topRight;\n"
      "\tuint3 bottomLeft;\n"
      "\trexReadQuad(coordinate, pixel, topLeft, topRight, bottomLeft);\n"
      "\tuint4 face = rexGetGradients(topLeft.xy, topRight.xy, bottomLeft.xy, isCube);\n"
      "{}"
      "\treturn rexMakeGradients(uint3(face.xz, {}), uint3(face.yw, {}));\n"
      "}}\n",
      lines, horizontal, vertical);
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
  static constexpr std::array<std::string_view, 2> kVolumeFilters = {"volumeFilters.x",
                                                                     "volumeFilters.y"};
  std::array<Value, 2> volume_filters;
  for (size_t i = 0; i < 2; ++i) {
    const Value field = EmitHLSLFetchField(e, fetch::kTextureVolumeFilterFields[i]);
    const Value use_field = e.Constant(3);
    const Value is_field = e.Compare(alu::IntCompare::kEqual, kVolumeFilters[i], use_field);
    volume_filters[i] = e.Select(is_field, field, kVolumeFilters[i]);
  }
  const std::array<Value, 3> fetch_sizes = EmitHLSLFetchSizes(e);
  const Value zero = e.Constant(0);
  const Value dimension = EmitHLSLFetchField(e, fetch::kTextureDimensionField);
  const Value dimension_3d = e.Constant(static_cast<u32>(xenos::DataDimension::k3D));
  const Value is_3d = e.Compare(alu::IntCompare::kEqual, dimension, dimension_3d);
  // The layers of a stacked texture have no part in the level.
  const Value depth = e.Select(is_3d, fetch_sizes[2], zero);
  const std::array<Value, 3> sizes = {fetch_sizes[0], fetch_sizes[1], depth};
  std::array<Value, 3> size_logs;
  for (size_t axis = 0; axis < 3; ++axis) {
    // The gradient of a coordinate that counts texels counts them too.
    const Value clamp_mode = EmitHLSLFetchField(e, fetch::kTextureClampModeFields[axis]);
    const Value counts_texels = Coordinates(e).CountsTexels(clamp_mode);
    const Value is_texels = e.Logical(alu::BoolOp::kAnd, Value("isUnnormalized"), counts_texels);
    const Value size_log = CallOne(e, "rexGetWholeLog", sizes[axis]);
    size_logs[axis] = e.Select(is_texels, zero, size_log);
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
  const Value base_page = EmitHLSLFetchField(e, fetch::kTextureBasePageField);
  const Value has_base = e.Compare(alu::IntCompare::kNotEqual, base_page, zero);
  const Value limited =
      lod.LimitedLevel(biased, lowest, highest, sizes, Value("levelCount"), has_base);
  const Value threshold = EmitHLSLFetchField(e, fetch::kTextureTrilinearThresholdField);
  const auto levels = lod.MipLevels(limited, filters[2], threshold);
  const Value filter = e.Select(is_minified, filters[1], filters[0]);
  const Value linear = e.Constant(1);
  const Value is_linear = e.Compare(alu::IntCompare::kEqual, filter, linear);
  const Value volume_filter = e.Select(is_minified, volume_filters[1], volume_filters[0]);
  const Value is_layer_linear = e.Compare(alu::IntCompare::kEqual, volume_filter, linear);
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
      "    // True for a blend of two layers of a stacked or a 3D texture.\n"
      "    bool isLayerLinear;\n"
      "    // The anisotropic taps, 1 for none.\n"
      "    uint tapCount;\n"
      "    // The logarithm of the length ratio of the footprint in 64ths.\n"
      "    uint ratio;\n"
      "    // True when the horizontal gradient is the longer one.\n"
      "    bool isHorizontal;\n"
      "}};\n"
      "\nrexTextureLevel rexGetTextureLevel(rexTextureFetch fetch, uint levelCount, bool "
      "isUnnormalized, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, uint3 gradientH, "
      "uint3 gradientV, bool hasRegisterLOD, uint registerLOD, uint instructionBias)\n"
      "{{\n"
      "{0}"
      "\tuint computed = 0u;\n"
      "\tuint ratio = 0u;\n"
      "\tbool isHorizontal = true;\n"
      "\tif (hasComputedLOD)\n"
      "\t{{\n"
      "\t\tuint3 sizeLog = uint3({1}, {2}, {3});\n"
      "\t\tif ({4})\n"
      "\t\t{{\n"
      "\t\t\tcomputed = rexGetComputedLevel3D(gradientH, gradientV, sizeLog, isHorizontal);\n"
      "\t\t}}\n"
      "\t\telse\n"
      "\t\t{{\n"
      "\t\t\tcomputed = rexGetComputedLevel2D(gradientH.xy, gradientV.xy, sizeLog.xy, "
      "isHorizontal);\n"
      "\t\t\tif ({5})\n"
      "\t\t\t{{\n"
      "\t\t\t\tratio = rexGetAnisotropyRatio(gradientH.xy, gradientV.xy, sizeLog.xy, computed, "
      "{6});\n"
      "\t\t\t}}\n"
      "\t\t}}\n"
      "{7}"
      "\tcomputed = {8};\n"
      "\t}}\n"
      "\tif (hasRegisterLOD)\n"
      "\t{{\n"
      "{9}"
      "\tcomputed = {10};\n"
      "\t}}\n"
      "{11}"
      "\trexTextureLevel level;\n"
      "\tlevel.first = {12};\n"
      "\tlevel.secondWeight = {13};\n"
      "\tlevel.isLinear = {14};\n"
      "\tlevel.isLayerLinear = {15};\n"
      "\tlevel.tapCount = {16};\n"
      "\tlevel.ratio = ratio;\n"
      "\tlevel.isHorizontal = isHorizontal;\n"
      "\treturn level;\n"
      "}}\n",
      field_lines, size_logs[0], size_logs[1], size_logs[2], is_3d, has_ratio, aniso_bias,
      computed_lines, anisotropic, register_lines, sum, lines, levels.first, levels.second_weight,
      is_linear, is_layer_linear, tap_count);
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

/** The coordinate that a getWeights function takes. */
enum class WeightForm : u8 {
  /** A 1D or a 2D texture. */
  k2D,
  /** A stacked or a 3D texture. */
  k3D,
  /** The face coordinates of a cube map. */
  kCube,
};

/** The function of getWeights for one form of the coordinate. */
std::string RenderWeights(std::string_view name, WeightForm form) {
  static constexpr std::string_view kAxes = "xyz";
  // A fetch of a cube map limits the coordinate to the face under every clamp mode.
  constexpr u32 kFaceClampMode = 4;
  const size_t axis_count = form == WeightForm::k3D ? 3 : 2;
  std::string lines;
  Emitter e(lines);
  LOD lod(e);
  Coordinates coordinates(e);
  // The mip level fields and the size limit the level.
  const Value level_count = e.Constant(16);
  const std::array<Value, 3> sizes = EmitHLSLFetchSizes(e);
  std::array<Value, 3> clamp_modes;
  for (size_t axis = 0; axis < axis_count; ++axis) {
    clamp_modes[axis] = EmitHLSLFetchField(e, fetch::kTextureClampModeFields[axis]);
  }
  const Value dimension = EmitHLSLFetchField(e, fetch::kTextureDimensionField);
  const Value dimension_3d = e.Constant(static_cast<u32>(xenos::DataDimension::k3D));
  const Value is_3d = e.Compare(alu::IntCompare::kEqual, dimension, dimension_3d);
  const std::string field_lines = lines;
  lines.clear();

  const Value zero = e.Constant(0);
  std::string axes;
  std::array<Value, 3> weights = {zero, zero, zero};
  std::deque<std::string> names;
  for (size_t axis = 0; axis < axis_count; ++axis) {
    const Value level_size = lod.LevelSize(sizes[axis], Value("level.first"));
    const Value size = axis == 2 ? e.Select(is_3d, level_size, sizes[axis]) : level_size;
    axes += lines;
    lines.clear();
    axes += std::format(
        "\tuint2 normalized{0};\n"
        "\tuint texelCount{0};\n"
        "\trexGetNormalizedCoordinate(asuint(texCoord.{1}), {2}, isUnnormalized, normalized{0}, "
        "texelCount{0});\n",
        axis, kAxes[axis], clamp_modes[axis]);
    Value clamp_mode = clamp_modes[axis];
    if (form == WeightForm::kCube) {
      const Coordinates::NormalizedCoordinate any_normalized = {
          names.emplace_back(std::format("normalized{}.x", axis)),
          names.emplace_back(std::format("normalized{}.y", axis))};
      const auto normalized = coordinates.FromFaceStart(any_normalized);
      axes += std::format("{}\tnormalized{}.x = {};\n", lines, axis, normalized.whole);
      lines.clear();
      clamp_mode = e.Constant(kFaceClampMode);
    }
    axes += std::format(
        "\tbool isNegative{0};\n"
        "\tuint coordinate{0} = rexGetLevelCoordinate(normalized{0}, texelCount{0}, offset.{1}, "
        "{2}, {3}, isNegative{0});\n",
        axis, kAxes[axis], size, clamp_mode);
    const Coordinates::TexelCoordinate coordinate = {
        names.emplace_back(std::format("coordinate{}", axis)),
        names.emplace_back(std::format("isNegative{}", axis))};
    const Value any_weight = coordinates.LinearWeight(coordinate, size, clamp_mode);
    const Value is_linear = axis == 2 ? Value("level.isLayerLinear") : Value("level.isLinear");
    const Value weight = e.Select(is_linear, any_weight, zero);
    weights[axis] = CallOne(e, "rexGetLevelBits", weight);
    axes += lines;
    lines.clear();
  }
  const Value level_weight = CallOne(e, "rexGetLevelBits", Value("level.secondWeight"));
  const bool is_3d_form = form == WeightForm::k3D;
  return std::format(
      "\nfloat4 {0}(rexTextureFetch fetch, float{1} texCoord, bool isUnnormalized, uint{1} offset, "
      "uint4 filters, {2}bool hasComputedLOD, uint{1} gradientH, uint{1} gradientV, bool "
      "hasRegisterLOD, uint registerLOD, uint instructionBias)\n"
      "{{\n"
      "{3}"
      "\trexTextureLevel level = rexGetTextureLevel(fetch, {4}, isUnnormalized, filters, {5}, "
      "hasComputedLOD, {6}, {7}, hasRegisterLOD, registerLOD, instructionBias);\n"
      "{8}"
      "{9}"
      "\treturn asfloat(uint4({10}, {11}, {12}, {13}));\n"
      "}}\n",
      name, axis_count, is_3d_form ? "uint2 volumeFilters, " : "", field_lines, level_count,
      is_3d_form ? "volumeFilters" : "uint2(0u, 0u)",
      is_3d_form ? "gradientH" : "uint3(gradientH, 0u)",
      is_3d_form ? "gradientV" : "uint3(gradientV, 0u)", axes, lines, weights[0], weights[1],
      weights[2], level_weight);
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
  out += RenderComputedLOD("rexGetComputedLOD2D", "rexGetComputedLevel2D", 2);
  out += RenderComputedLOD("rexGetComputedLOD3D", "rexGetComputedLevel3D", 3);
  out += RenderGradients();
  out += RenderQuadRead();
  out += RenderQuadGradients();
  out += RenderAnisotropyRatio();
  out += RenderTextureLevel();
  out += RenderCoordinate();
  out += RenderLevelCoordinate();
  out += RenderWeights("rexGetWeights2D", WeightForm::k2D);
  out += RenderWeights("rexGetWeights3D", WeightForm::k3D);
  out += RenderWeights("rexGetWeightsCube", WeightForm::kCube);
  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
