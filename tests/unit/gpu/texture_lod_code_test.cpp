#include "rex_test.h"

#include <array>
#include <cstddef>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "lod_records.h"
#include "shadergen/texture_anisotropy_code.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/texture_lod_code.h"

namespace {

using rex::u32;
using rex::test::ConsoleRecords;
using rex::test::CPUCodeEmitter;
using rex::test::LODFetch;
using rex::test::LODTexture;
using rex::test::ReadConsoleRecords;
namespace fetch = rex::gpu::fetch;
using LOD = fetch::TextureLODCodeEmitter<CPUCodeEmitter>;
using Coordinates = fetch::TexelCoordinateCodeEmitter<CPUCodeEmitter>;
using AnisotropicTaps = fetch::AnisotropicTapCodeEmitter<CPUCodeEmitter>;
using Blender = fetch::TapBlendCodeEmitter<CPUCodeEmitter>;

/** What a fetch reads. */
struct Level {
  LOD::MipLevel levels;
  bool is_linear = false;
  u32 tap_count = 1;
  u32 ratio = 0;
  bool is_horizontal = true;
};

u32 GetField(CPUCodeEmitter& e, const LODFetch& item, const fetch::TextureFetchField& field) {
  return fetch::EmitTextureFetchField(e, item.constant[field.word], field);
}

/** The length of a gradient with the steps. */
u32 GetLength(CPUCodeEmitter& e, std::span<const u32> gradient, std::span<const u32> sizes) {
  LOD lod(e);
  std::vector<u32> logs;
  logs.reserve(gradient.size());
  for (size_t axis = 0; axis < gradient.size(); ++axis) {
    logs.push_back(lod.GradientLog(gradient[axis]) + lod.WholeLog(sizes[axis]));
  }
  return lod.Length(logs);
}

Level GetLevel(CPUCodeEmitter& e, const LODFetch& item, const LODTexture& texture) {
  LOD lod(e);
  const std::array<u32, 2> sizes = {texture.width, texture.height};
  Level result;
  u32 level = 0;
  const u32 aniso_filter = item.filters[3];
  if (item.has_computed_lod) {
    const std::span<const u32, 2> horizontal = std::span(item.horizontal).first<2>();
    const std::span<const u32, 2> vertical = std::span(item.vertical).first<2>();
    const auto computed =
        lod.ComputedLevel(GetLength(e, horizontal, sizes), GetLength(e, vertical, sizes));
    const u32 size_log = lod.WholeLog(sizes[0]) + lod.WholeLog(sizes[1]);
    const u32 area_log = lod.AreaLog(horizontal, vertical, size_log);
    result.ratio =
        lod.Ratio(computed.level, area_log, GetField(e, item, fetch::kTextureAnisoBiasField));
    result.is_horizontal = computed.is_horizontal != 0;
    level = lod.AnisotropicLevel(computed.level, result.ratio, aniso_filter);
  }
  if (item.has_register_lod) {
    level += lod.RegisterLevel(item.register_lod);
  }
  const u32 biased =
      lod.BiasedLevel(level, GetField(e, item, fetch::kTextureLODBiasField), item.lod_bias);
  const u32 is_minified = lod.IsMinified(biased);
  const u32 limited = lod.LimitedLevel(biased, GetField(e, item, fetch::kTextureMipLimitFields[0]),
                                       GetField(e, item, fetch::kTextureMipLimitFields[1]), sizes,
                                       static_cast<u32>(texture.levels.size()),
                                       GetField(e, item, fetch::kTextureBasePageField) != 0);
  result.levels = lod.MipLevels(limited, item.filters[2],
                                GetField(e, item, fetch::kTextureTrilinearThresholdField));
  result.is_linear = item.filters[is_minified] == 1;
  if (item.has_computed_lod) {
    result.tap_count = AnisotropicTaps(e).Count(
        result.ratio, aniso_filter, GetField(e, item, fetch::kTextureAnisoWalkFields[is_minified]));
  }
  return result;
}

/** The normalized part and the texel part of the coordinate of one axis. */
struct AxisCoordinate {
  Coordinates::NormalizedCoordinate normalized;
  u32 texels = 0;
};

AxisCoordinate GetAxisCoordinate(CPUCodeEmitter& e, const LODFetch& item, size_t axis) {
  Coordinates coordinates(e);
  const u32 bits = item.coordinate[axis];
  if (item.is_unnormalized &&
      coordinates.CountsTexels(GetField(e, item, fetch::kTextureClampModeFields[axis]))) {
    return {{0, 0}, coordinates.TexelCount(bits)};
  }
  return {coordinates.Normalized(bits), 0};
}

std::array<u32, 4> GetWeights(CPUCodeEmitter& e, const LODFetch& item, const LODTexture& texture) {
  LOD lod(e);
  Coordinates coordinates(e);
  const Level level = GetLevel(e, item, texture);
  const std::array<u32, 2> sizes = {texture.width, texture.height};
  std::array<u32, 4> result = {0, 0, 0, lod.LevelBits(level.levels.second_weight)};
  for (size_t axis = 0; axis < 2 && level.is_linear; ++axis) {
    const u32 size = lod.LevelSize(sizes[axis], level.levels.first);
    const u32 clamp_mode = GetField(e, item, fetch::kTextureClampModeFields[axis]);
    const AxisCoordinate axis_coordinate = GetAxisCoordinate(e, item, axis);
    const u32 offset = coordinates.TexelOffset(item.offset[axis], size, clamp_mode);
    const auto coordinate = coordinates.AtLevel(axis_coordinate.normalized,
                                                axis_coordinate.texels + offset, size, clamp_mode);
    result[axis] = lod.LevelBits(coordinates.LinearWeight(coordinate, size, clamp_mode));
  }
  return result;
}

/** The taps of one mip level for the blend steps. */
Blender::Taps GetTaps(CPUCodeEmitter& e, const LODFetch& item, const LODTexture& texture, u32 level,
                      bool is_linear, std::span<const Coordinates::NormalizedCoordinate, 2> places,
                      std::span<const u32, 2> texels) {
  LOD lod(e);
  Coordinates coordinates(e);
  fetch::TapIndexCodeEmitter<CPUCodeEmitter> indices(e);
  const std::array<u32, 2> sizes = {texture.width, texture.height};
  std::array<std::array<u32, 2>, 2> index = {};
  std::array<std::array<u32, 2>, 2> weight = {};
  std::array<std::array<u32, 2>, 2> is_border = {};
  for (size_t axis = 0; axis < 2; ++axis) {
    const u32 size = lod.LevelSize(sizes[axis], level);
    const u32 clamp_mode = GetField(e, item, fetch::kTextureClampModeFields[axis]);
    const u32 offset = coordinates.TexelOffset(item.offset[axis], size, clamp_mode);
    const auto coordinate =
        coordinates.AtLevel(places[axis], texels[axis] + offset, size, clamp_mode);
    if (is_linear) {
      const auto taps = coordinates.LinearTaps(coordinate, size, clamp_mode);
      const auto first = indices.Index(taps.first, size, clamp_mode, true);
      const auto second = indices.Index(taps.second, size, clamp_mode, true);
      index[axis] = {first.index, second.index};
      is_border[axis] = {first.is_border, second.is_border};
      weight[axis] = {taps.first_weight, taps.second_weight};
    } else {
      const auto tap = indices.Index(coordinates.PointTap(coordinate), size, clamp_mode, false);
      index[axis] = {tap.index, tap.index};
      is_border[axis] = {tap.is_border, tap.is_border};
      weight[axis] = {64, 0};
    }
  }
  Blender::Taps taps;
  taps.weights = fetch::EmitTapWeights<CPUCodeEmitter>(e, weight[0], weight[1]);
  taps.is_border = fetch::EmitTapBorders<CPUCodeEmitter>(e, is_border[0], is_border[1]);
  for (size_t tap = 0; tap < 4; ++tap) {
    const size_t texel = size_t{index[1][tap >> 1]} * texture.GetWidth(level) + index[0][tap & 1];
    taps.texels[tap] = {};
    for (u32 word = 0; word < texture.texel_words; ++word) {
      taps.texels[tap][word] = texture.levels.at(level).at(texel * texture.texel_words + word);
    }
  }
  return taps;
}

/** Runs the steps of a tfetch2D, before the exponent bias and the swizzle. */
std::array<u32, 4> Fetch(CPUCodeEmitter& e, const LODFetch& item, const LODTexture& texture) {
  const Level level = GetLevel(e, item, texture);
  const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[texture.format];
  AnisotropicTaps anisotropic_taps(e);
  fetch::LevelBlendCodeEmitter<CPUCodeEmitter> levels(e);
  fetch::TexelDecodeCodeEmitter<CPUCodeEmitter> decoder(e);
  Blender blender(e);
  const u32 gamma_curve = static_cast<u32>(row.gamma_curve);
  std::array<u32, 4> signs;
  std::array<Blender::ChannelField, 4> fields;
  for (size_t i = 0; i < 4; ++i) {
    const auto& channel = row.components[i];
    signs[i] = GetField(e, item, fetch::kTextureSignFields[i]);
    fields[i] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  const fetch::TextureDecodeClass level_class = Blender::GetLevelClass(row.decode_class);
  const fetch::LevelBlendRule rule = Blender::GetLevelRule(row.decode_class);
  const auto lanes = blender.GetLanes(level_class, fields, signs, 0, 0);

  const std::array<u32, 3>& gradient = level.is_horizontal ? item.horizontal : item.vertical;
  std::array<AnisotropicTaps::TapLine, 2> lines;
  std::array<u32, 2> texels = {};
  for (size_t axis = 0; axis < 2; ++axis) {
    const AxisCoordinate coordinate = GetAxisCoordinate(e, item, axis);
    lines[axis] =
        anisotropic_taps.Line(coordinate.normalized, gradient[axis], level.ratio, level.tap_count);
    texels[axis] = coordinate.texels;
  }
  const u32 weight_bits = anisotropic_taps.WeightBits(level.tap_count);
  const u32 is_blended = level.levels.second_weight != 0;
  const u32 is_sum = is_blended | static_cast<u32>(level.tap_count > 1);
  std::array<std::array<u32, 4>, 4> sums = {};
  for (u32 tap = 0; tap < level.tap_count; ++tap) {
    const std::array<Coordinates::NormalizedCoordinate, 2> places = {
        anisotropic_taps.Tap(lines[0], tap, level.tap_count),
        anisotropic_taps.Tap(lines[1], tap, level.tap_count)};
    const u32 tap_weight = anisotropic_taps.Weight(tap, level.tap_count, weight_bits);
    for (u32 i = 0; i <= is_blended; ++i) {
      const Blender::Taps taps =
          GetTaps(e, item, texture, level.levels.first + i, level.is_linear, places, texels);
      const u32 level_weight = i ? level.levels.second_weight : 64 - level.levels.second_weight;
      for (u32 component = 0; component < 4; ++component) {
        std::array<u32, 4> offsets;
        offsets.fill(decoder.GetComponentOffset(row.decode_class, component, 0));
        std::array<u32, 4> channels = {};
        if (rule == fetch::LevelBlendRule::kLane) {
          channels = blender.GetChannels(row.decode_class, taps, offsets, fields[component]);
        }
        const auto operands = blender.LevelComponent(
            level_class, taps, channels, offsets, fields[component], gamma_curve, component,
            blender.GetSource(component, row.sign_components[component], fields, signs), lanes, 0);
        const std::array<u32, 4> blend =
            levels.Bytes(operands.words, taps.weights, operands.is_signed);
        sums[component] =
            levels.AddLevel(sums[component], blend, operands.bits,
                            {level_weight * tap_weight, weight_bits, is_sum}, {64, 0});
      }
    }
  }
  std::array<u32, 4> result;
  for (u32 component = 0; component < 4; ++component) {
    result[component] = blender.LevelResult(
        rule, static_cast<u32>(row.decode_class), sums[component], fields[component], gamma_curve,
        blender.GetSource(component, row.sign_components[component], fields, signs), lanes, is_sum,
        0);
  }
  return result;
}

/** Runs every record of a fixture and checks every result component. */
void CheckFetches(std::string_view name, std::string_view issue = "T-LOD") {
  const std::vector<LODTexture> textures = rex::test::ReadLODTextures(issue);
  const std::vector<LODFetch> fetches = rex::test::ReadLODFetches(name);
  std::string report;
  size_t matched = 0;
  size_t reported = 0;
  bool is_misused = false;
  for (size_t i = 0; i < fetches.size(); ++i) {
    CPUCodeEmitter e((i & 1) != 0);
    const LODFetch& item = fetches[i];
    const LODTexture& texture = textures[item.texture];
    const std::array<u32, 4> result =
        item.is_weights ? GetWeights(e, item, texture) : Fetch(e, item, texture);
    is_misused |= e.IsMisused();
    matched += result == item.result;
    if (result != item.result && reported < 16) {
      ++reported;
      report += std::format(
          "{} record {} texture {} expected {:08X} {:08X} {:08X} {:08X} steps {:08X} {:08X} "
          "{:08X} {:08X}\n",
          name, i, item.texture, item.result[0], item.result[1], item.result[2], item.result[3],
          result[0], result[1], result[2], result[3]);
    }
  }
  INFO(report);
  CHECK(!fetches.empty());
  CHECK(matched == fetches.size());
  CHECK(!is_misused);
}

/** Checks the level of every getCompTexLOD of a fixture. */
void CheckComputedLevels(std::string_view name) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns == "width,height,depth,h_x,h_y,h_z,v_x,v_y,v_z,level");
  size_t matched = 0;
  bool is_misused = false;
  for (size_t i = 0; i < records.count; ++i) {
    CPUCodeEmitter e((i & 1) != 0);
    LOD lod(e);
    const std::span<const u32> record = records.GetRecord(i);
    const size_t axis_count = record[2] ? 3 : 2;
    const std::span<const u32> sizes = record.first(axis_count);
    const auto level = lod.ComputedLevel(GetLength(e, record.subspan(3, axis_count), sizes),
                                         GetLength(e, record.subspan(6, axis_count), sizes));
    matched += lod.LevelBits(level.level) == record[9];
    is_misused |= e.IsMisused();
  }
  CHECK(records.count != 0);
  CHECK(matched == records.count);
  CHECK(!is_misused);
}

/** Checks every gradient component of every quad of a fixture. */
void CheckGradients(std::string_view name) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.columns ==
          "cube,left_x,left_y,right_x,right_y,below_x,below_y,dudx,dudy,dvdx,dvdy");
  size_t matched = 0;
  bool is_misused = false;
  for (size_t i = 0; i < records.count; ++i) {
    CPUCodeEmitter e((i & 1) != 0);
    fetch::QuadGradientCodeEmitter<CPUCodeEmitter> gradients(e);
    const std::span<const u32> record = records.GetRecord(i);
    std::array<u32, 6> pixels;
    for (size_t k = 0; k < 6; ++k) {
      pixels[k] = record[0] ? gradients.LimitFaceCoordinate(record[1 + k]) : record[1 + k];
    }
    const u32 operand_mask = record[0] ? UINT32_C(0xFFFFFFFF) : UINT32_C(0xFFFFFF80);
    const std::array<u32, 4> result = {gradients.Difference(pixels[2], pixels[0], operand_mask),
                                       gradients.Difference(pixels[4], pixels[0], operand_mask),
                                       gradients.Difference(pixels[3], pixels[1], operand_mask),
                                       gradients.Difference(pixels[5], pixels[1], operand_mask)};
    matched += result == std::array<u32, 4>{record[7], record[8], record[9], record[10]};
    is_misused |= e.IsMisused();
  }
  CHECK(records.count != 0);
  CHECK(matched == records.count);
  CHECK(!is_misused);
}

}  // namespace

REX_TEST_CASE("T-LOD the level steps give the console's getCompTexLOD result", "[gpu]") {
  CheckComputedLevels("T-LOD.computed.txt");
}

REX_TEST_CASE("T-LODSMALL the level steps give the console's level of small gradients", "[gpu]") {
  CheckComputedLevels("T-LODSMALL.txt");
}

REX_TEST_CASE("T-LOD-PIXEL the level steps give the console's level of a pixel fetch", "[gpu]") {
  CheckComputedLevels("T-LOD-PIXEL.txt");
}

REX_TEST_CASE("T-LOD the gradient steps give the console's getGradients result", "[gpu]") {
  CheckGradients("T-LOD.gradients.txt");
}

REX_TEST_CASE("T-QUADCUT both coordinates of a gradient are cut to the bits of the larger one",
              "[gpu]") {
  CheckGradients("T-QUADCUT.txt");
}

REX_TEST_CASE("T-CUBEGRAD the gradient steps take the exact difference of two cube coordinates",
              "[gpu]") {
  CheckGradients("T-CUBEGRAD.txt");
}

REX_TEST_CASE("The quad read steps give the corners of a quad from the differences of its pixels",
              "[gpu]") {
  using QuadRead = fetch::QuadReadCodeEmitter<CPUCodeEmitter>;
  constexpr std::array<u32, 12> kPatterns = {
      0x7F800001, 0xFFFFFFFF, 0x7FC12345, 0x7F800000, 0xFF800000, 0x00000001,
      0x807FFFFF, 0x00000000, 0x80000000, 0x3F800000, 0xBF7FFFFF, 0x0000FFFF,
  };
  // The difference as a fine derivative gives it, a float32 of whole numbers.
  const auto derive = [](u32 first, u32 second) {
    return static_cast<u32>(
        static_cast<rex::i32>(static_cast<rex::f32>(second) - static_cast<rex::f32>(first)));
  };
  size_t matched = 0;
  size_t count = 0;
  bool is_misused = false;
  for (u32 quad = 0; quad < 12 * 12 * 12; ++quad) {
    // The pixels in the order top left, top right, bottom left and bottom right.
    const std::array<u32, 4> bits = {kPatterns[quad % 12], kPatterns[quad / 12 % 12],
                                     kPatterns[quad / 144], kPatterns[(quad * 5 + 7) % 12]};
    for (u32 start = 0; start < 4; ++start) {
      for (u32 own = 0; own < 4; ++own) {
        CPUCodeEmitter e;
        QuadRead read(e);
        const std::array<u32, 2> starts = {start & 1, start >> 1};
        const u32 is_left = read.IsFirst(starts[0] ^ (own & 1), derive(starts[0], starts[0] ^ 1));
        const u32 is_upper = read.IsFirst(starts[1] ^ (own >> 1), derive(starts[1], starts[1] ^ 1));
        std::array<std::array<u32, 2>, 3> corners = {};
        for (size_t half = 0; half < 2; ++half) {
          std::array<u32, 4> values = {};
          for (size_t pixel = 0; pixel < 4; ++pixel) {
            values[pixel] = read.Halves(bits[pixel])[half];
          }
          const u32 row_start = own & 2;
          const u32 column_start = own & 1;
          // The value of the other pixel in the row, as the two pixels of this column find it.
          const auto get_row = [&](u32 pixel) {
            const u32 first = pixel & 2;
            return read.Other(values[pixel], derive(values[first], values[first + 1]), is_left);
          };
          QuadRead::Pixels pixels = {};
          pixels.own = values[own];
          pixels.row = get_row(own);
          pixels.column = read.Other(
              pixels.own, derive(values[column_start], values[column_start + 2]), is_upper);
          pixels.diagonal = read.Other(
              pixels.row, derive(get_row(column_start), get_row(column_start + 2)), is_upper);
          CHECK(pixels.row == values[row_start + (column_start ^ 1)]);
          corners[0][half] = read.Corner(pixels, is_left, is_upper, false, false);
          corners[1][half] = read.Corner(pixels, is_left, is_upper, true, false);
          corners[2][half] = read.Corner(pixels, is_left, is_upper, false, true);
        }
        for (size_t corner = 0; corner < 3; ++corner) {
          matched += read.Join(corners[corner][0], corners[corner][1]) == bits[corner];
          ++count;
        }
        is_misused |= e.IsMisused();
      }
    }
  }
  CHECK(matched == count);
  CHECK(!is_misused);
}

REX_TEST_CASE("T-LOD the level steps give the console's getWeights result at a mip level",
              "[gpu]") {
  CheckFetches("T-LOD.weights.txt");
}

REX_TEST_CASE("T-LOD the biases, the limits and the mip filter select the console's mip levels",
              "[gpu]") {
  CheckFetches("T-LOD.level.txt");
}

REX_TEST_CASE("T-LOD a fetch reads the console's texels at a mip level", "[gpu]") {
  CheckFetches("T-LOD.sample.txt");
}

REX_TEST_CASE("T-LOD the blend steps give the console's blend of two mip levels", "[gpu]") {
  CheckFetches("T-LOD.blend.txt");
}

REX_TEST_CASE("T-LOD the anisotropic taps give the console's result", "[gpu]") {
  CheckFetches("T-LOD.taps.txt");
}

REX_TEST_CASE("T-LOD the distances of the anisotropic taps are cut as the console cuts them",
              "[gpu]") {
  CheckFetches("T-LOD.tapcut.txt");
}

REX_TEST_CASE("T-LODCHAIN the anisotropic taps on a mip chain give the console's result", "[gpu]") {
  CheckFetches("T-LODCHAIN.txt", "T-LODCHAIN");
}

REX_TEST_CASE("A texture with no base address reads no mip level 0 when it has another", "[gpu]") {
  CPUCodeEmitter e;
  LOD lod(e);
  const std::array<u32, 2> sizes = {32, 16};
  // The level is 0. The arguments after it are the lowest and the highest level field.
  CHECK(lod.LimitedLevel(0, 0, 5, sizes, 6, 1) == 0);
  CHECK(lod.LimitedLevel(0, 0, 5, sizes, 6, 0) == 64);
  CHECK(lod.LimitedLevel(0, 2, 5, sizes, 6, 0) == 128);
  CHECK(lod.LimitedLevel(0, 0, 0, sizes, 6, 0) == 0);
  CHECK(lod.LimitedLevel(0, 0, 5, sizes, 1, 0) == 0);
  CHECK(!e.IsMisused());
}
