/**
 * @file        tests/unit/gpu/texture_tap_code_test.cpp
 * @brief       The shader code steps of the texel coordinate and the taps of a texture fetch
 * against console results.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <ios>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "blend_records.h"
#include "border_size_records.h"
#include "console_records.h"
#include "cpu_code_emitter.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"
#include "texture_blend_steps.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/texture_lod_code.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::ConsoleRecords;
using rex::test::CPUCodeEmitter;
using rex::test::ReadConsoleRecords;
namespace fetch = rex::gpu::fetch;

/** The columns of a record of the T-UNNORM fixtures. */
enum Column : u8 { kUnnormalized, kMode, kX, kSize, kFirst, kStep, kValue, kColumnCount };

constexpr u32 kModeCount = 8;

/** The word of a texel of the 32_FLOAT axis of a record, 0 for the border color. */
u32 GetTexel(std::span<const u32> record,
             const fetch::TapIndexCodeEmitter<CPUCodeEmitter>::TapTexel& tap) {
  if (tap.is_border) {
    return 0;
  }
  return std::bit_cast<u32>(static_cast<f32>(record[kFirst] + tap.index * record[kStep]));
}

/** The result word of the fetch of a record by the steps. */
u32 Fetch(CPUCodeEmitter& e, std::span<const u32> record, bool is_linear) {
  const u32 size = record[kSize];
  const u32 mode = record[kMode];
  if (!is_linear) {
    fetch::TexelCoordinateCodeEmitter coordinates(e);
    const auto coordinate =
        coordinates.Coordinate(record[kX], size, mode, record[kUnnormalized] != 0);
    const auto tap =
        fetch::TapIndexCodeEmitter(e).Index(coordinates.PointTap(coordinate), size, mode, false);
    return GetTexel(record, tap);
  }
  const auto axis =
      rex::test::GetLinearAxisTaps(e, record[kX], size, mode, record[kUnnormalized] != 0);
  const std::array<u32, 4> first = {GetTexel(record, axis.first), 0, 0, 0};
  const std::array<u32, 4> second = {GetTexel(record, axis.second), 0, 0, 0};
  const rex::test::TapBlender::Taps taps = {
      {first, second, first, second}, {}, {axis.first_weight * 64, axis.second_weight * 64, 0, 0}};
  const std::array<u32, 4> zero = {};
  return rex::test::BlendTaps(
      e, fetch::kTextureFormatRows[static_cast<u32>(rex::xenos::TextureFormat::k_32_FLOAT)], taps,
      zero, zero, 0)[0];
}

/**
 * Scores a T-UNNORM fixture, for each coordinate form and each clamp mode. Every clamp mode holds
 * infinite or NaN coordinates.
 */
void ScoreRecords(std::string_view name, bool is_linear) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.issue == "T-UNNORM");
  REQUIRE(records.columns == "unnorm,mode,x,size,first,step,value");
  CPUCodeEmitter e;
  u32 matched[2][kModeCount] = {};
  u32 total[2][kModeCount] = {};
  u32 non_finite[kModeCount] = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[kUnnormalized] < 2);
    REQUIRE(record[kMode] < kModeCount);
    const u32 value = Fetch(e, record, is_linear);
    const bool is_match = value == record[kValue];
    if (!is_match) {
      UNSCOPED_INFO(name << " record " << i << std::hex << " x " << record[kX] << " gives " << value
                         << " console " << record[kValue]);
    }
    matched[record[kUnnormalized]][record[kMode]] += static_cast<u32>(is_match);
    ++total[record[kUnnormalized]][record[kMode]];
    non_finite[record[kMode]] += static_cast<u32>((record[kX] & 0x7F800000) == 0x7F800000);
  }
  CHECK(!e.IsMisused());
  for (u32 mode = 0; mode < kModeCount; ++mode) {
    CAPTURE(mode);
    CHECK(non_finite[mode] != 0);
    for (u32 form = 0; form < 2; ++form) {
      CAPTURE(form);
      CHECK(total[form][mode] != 0);
      CHECK(matched[form][mode] == total[form][mode]);
    }
  }
}

/** The two taps of a fetch along one axis, twice the same tap for a point filter. */
rex::test::LinearAxisTaps GetAxisTaps(CPUCodeEmitter& e, u32 bits, u32 size, u32 mode,
                                      bool is_unnormalized, u32 border_size, bool is_linear,
                                      bool is_layer_axis, bool is_volume) {
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  fetch::TapIndexCodeEmitter indices(e);
  const auto coordinate = coordinates.Coordinate(bits, size, mode, is_unnormalized);
  if (!is_linear) {
    const auto tap = indices.InBorder(
        indices.Index(coordinates.PointTap(coordinate), size, mode, false), size, border_size);
    return {tap, tap, 64, 0};
  }
  const auto taps = is_layer_axis && !is_volume ? coordinates.StackLayerTaps(coordinate, size, mode)
                                                : coordinates.LinearTaps(coordinate, size, mode);
  const auto first =
      indices.InBorder(indices.Index(taps.first, size, mode, true), size, border_size);
  auto second = indices.InBorder(indices.Index(taps.second, size, mode, true), size, border_size);
  if (!is_layer_axis) {
    second = indices.NextInBorder(first, second, size, mode, border_size);
  }
  return {first, second, taps.first_weight, taps.second_weight};
}

/** The taps along x, y and the layers of a fetch of one mip level. */
using VolumeTaps = std::array<rex::test::LinearAxisTaps, 3>;

/**
 * The result of a fetch of one mip level by the blend steps, before the exponent bias and the
 * swizzle.
 *
 * @param read_texel Returns the stored words of the texel or of its unit at a column, a row and a
 *     layer.
 */
template <typename ReadTexel>
std::array<u32, 4> BlendAxisTaps(CPUCodeEmitter& e, const fetch::TextureFormatRow& row_format,
                                 const VolumeTaps& axes, const ReadTexel& read_texel,
                                 std::span<const u32, 4> signs, u32 number_mode, u32 border_color) {
  const auto& [column, row, layer] = axes;
  const std::array columns = {column.first, column.second};
  const std::array rows = {row.first, row.second};
  const std::array layers = {layer.first, layer.second};
  const std::array<u32, 2> column_weights = {column.first_weight, column.second_weight};
  const std::array<u32, 2> row_weights = {row.first_weight, row.second_weight};
  const std::array<u32, 2> is_column_border = {column.first.is_border, column.second.is_border};
  const std::array<u32, 2> is_row_border = {row.first.is_border, row.second.is_border};
  const std::array<u32, 4> is_border =
      fetch::EmitTapBorders<CPUCodeEmitter>(e, is_column_border, is_row_border);
  const bool has_two_layers =
      layer.first.index != layer.second.index || layer.first.is_border != layer.second.is_border;
  const std::array<u32, 2> layer_weights = {has_two_layers ? layer.first_weight : 64,
                                            layer.second_weight};
  std::array<u32, 4> positions;
  for (size_t tap = 0; tap < 4; ++tap) {
    // The texel in its block, and 0 in the formats of one texel for each unit.
    positions[tap] =
        row_format.unit_shift_y ? (rows[tap >> 1].index & 3) * 4 + (columns[tap & 1].index & 3) : 0;
  }
  std::array<rex::test::TapBlender::Taps, 2> taps;
  for (size_t i = 0; i < taps.size(); ++i) {
    taps[i].weights = fetch::EmitTapWeights<CPUCodeEmitter>(e, column_weights, row_weights);
    for (size_t tap = 0; tap < 4; ++tap) {
      taps[i].is_border[tap] = is_border[tap] | layers[i].is_border;
      taps[i].texels[tap] =
          read_texel(columns[tap & 1].index, rows[tap >> 1].index, layers[i].index);
    }
  }
  const size_t layer_count = has_two_layers ? 2 : 1;
  return rex::test::BlendLayers(e, row_format, std::span(taps).first(layer_count),
                                std::span(layer_weights).first(layer_count), positions, signs,
                                number_mode, border_color, 0);
}

/** The result of a fetch of T-BORDERSIZE by the steps. */
std::array<u32, 4> Fetch(CPUCodeEmitter& e, const rex::test::BorderSizeFetch& record) {
  const bool is_volume = record.dimension == 3;
  VolumeTaps axes;
  for (size_t axis = 0; axis < 3; ++axis) {
    const bool is_layer_axis = axis == 2;
    const bool has_border = axis == 0 || (is_layer_axis ? is_volume : record.dimension != 1);
    const u32 size = is_layer_axis && !is_volume ? record.sizes[axis]
                                                 : fetch::TextureLODCodeEmitter(e).LevelSize(
                                                       record.sizes[axis], record.level);
    const bool is_linear = (is_layer_axis ? record.is_layer_linear : record.is_linear) != 0;
    axes[axis] =
        GetAxisTaps(e, record.coordinate[axis], size, record.clamp_modes[axis], false,
                    has_border ? record.border_size : 0, is_linear, is_layer_axis, is_volume);
  }
  const std::array<u32, 4> zero = {};
  const auto read_texel = [&record](u32 column, u32 row, u32 layer) {
    return std::array<u32, 4>{record.GetTexel(column, row, layer, record.level), 0, 0, 0};
  };
  return BlendAxisTaps(
      e, fetch::kTextureFormatRows[static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8)], axes,
      read_texel, zero, 0, rex::test::kBorderSizeColor);
}

/** The texels of each side of the textures of the T-BORDERPOINT and T-BORDERSIGN fetches. */
constexpr u32 kBorderTextureSize = 8;
/** The layers of their stacked and 3D textures. */
constexpr u32 kBorderTextureLayers = 4;

/**
 * Reads the `texture` lines of T-BORDERSIGN, the guest memory bytes of one texture for each format
 * and dimension, and applies the endian swap of the format.
 */
std::vector<std::vector<u32>> ReadBorderTextures(const ConsoleRecords& records) {
  using rex::xenos::Endian;
  std::vector<std::vector<u32>> textures = rex::test::ReadBlendTextures(records);
  REQUIRE(textures.size() == 18);
  for (size_t i = 0; i < textures.size(); ++i) {
    // The textures of the formats 18 and 20 follow those of 6 and 7.
    const Endian endian = i / 3 == 2 || i / 3 == 3 ? Endian::k8in16 : Endian::k8in32;
    for (u32& word : textures[i]) {
      // The first byte of a word of the file is its highest byte.
      const u32 stored = std::byteswap(word);
      rex::xenos::CopySwapBlock(endian, &word, &stored, sizeof(stored));
    }
  }
  return textures;
}

/**
 * The result of a fetch of T-BORDERPOINT or T-BORDERSIGN by the steps.
 *
 * @param words The words of the texture of the record, empty for a fetch that reads no texel.
 */
std::array<u32, 4> FetchBorderRecord(CPUCodeEmitter& e, std::span<const u32> record,
                                     std::span<const u32> words) {
  const u32 setup = record[0];
  const u32 format = setup & 63;
  const u32 dimension = (setup >> 6) & 3;
  const std::array<u32, 4> signs = {(setup >> 8) & 3, (setup >> 10) & 3, (setup >> 12) & 3,
                                    (setup >> 14) & 3};
  const bool is_linear = ((setup >> 19) & 1) != 0;
  const fetch::TextureFormatRow& row_format = fetch::kTextureFormatRows[format];
  /** Clamp to the border color, the clamp mode of every record. */
  constexpr u32 kClampBorder = 6;
  VolumeTaps axes = {};
  // A 2D texture has one layer, which no fetch of it leaves.
  axes[2].first_weight = 64;
  for (size_t axis = 0; axis < (dimension == 0 ? 2u : 3u); ++axis) {
    const u32 quantized = (record[1] >> (axis * 10)) & 1023;
    const f32 coordinate = static_cast<f32>(quantized) / 32.0f - 2.0f;
    const bool is_layer_axis = axis == 2;
    axes[axis] = GetAxisTaps(e, std::bit_cast<u32>(coordinate),
                             is_layer_axis ? kBorderTextureLayers : kBorderTextureSize,
                             kClampBorder, true, 0, is_linear, is_layer_axis, dimension == 2);
  }
  const u32 layers = dimension == 0 ? 1 : kBorderTextureLayers;
  const u32 units_per_row = kBorderTextureSize >> row_format.unit_shift_x;
  const u32 rows_per_layer = kBorderTextureSize >> row_format.unit_shift_y;
  const size_t unit_words = words.size() / (size_t{layers} * rows_per_layer * units_per_row);
  const auto read_texel = [&](u32 column, u32 row, u32 layer) {
    std::array<u32, 4> texel = {};
    if (!words.empty()) {
      const size_t unit =
          (size_t{layer} * rows_per_layer + (row >> row_format.unit_shift_y)) * units_per_row +
          (column >> row_format.unit_shift_x);
      std::copy_n(words.begin() + static_cast<std::ptrdiff_t>(unit * unit_words), unit_words,
                  texel.begin());
    }
    return texel;
  };
  const std::array<u32, 4> blended =
      BlendAxisTaps(e, row_format, axes, read_texel, signs, (setup >> 16) & 1, (setup >> 17) & 3);
  const std::array<u32, 4> swizzle = {0, 1, 2, 3};
  return fetch::TexelDecodeCodeEmitter(e).Finish(blended, 0, swizzle);
}

/** Scores every record of T-BORDERPOINT or T-BORDERSIGN, by format. */
void ScoreBorderRecords(std::string_view issue) {
  const ConsoleRecords records = ReadConsoleRecords(std::string(issue) + ".txt");
  REQUIRE(records.issue == issue);
  REQUIRE(records.columns == "setup,position,result_x,result_y,result_z,result_w");
  const bool has_textures = issue == "T-BORDERSIGN";
  const std::vector<std::vector<u32>> textures =
      has_textures ? ReadBorderTextures(records) : std::vector<std::vector<u32>>{};
  constexpr std::array<u32, 6> kFormats = {6, 7, 18, 20, 25, 32};
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  std::array<size_t, 6> matched = {};
  std::array<size_t, 6> total = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const auto format = std::ranges::find(kFormats, record[0] & 63);
    REQUIRE(format != kFormats.end());
    const size_t format_index = static_cast<size_t>(format - kFormats.begin());
    std::span<const u32> words;
    if (has_textures) {
      words = textures[format_index * 3 + ((record[0] >> 6) & 3)];
    }
    const std::array<u32, 4> result = FetchBorderRecord(msb_emitter, record, words);
    const bool is_match = std::equal(result.begin(), result.end(), record.begin() + 2) &&
                          result == FetchBorderRecord(firstbit_emitter, record, words);
    if (!is_match) {
      UNSCOPED_INFO(issue << " record " << i << std::hex << " setup " << record[0] << " position "
                          << record[1] << " gives " << result[0] << ' ' << result[1] << ' '
                          << result[2] << ' ' << result[3]);
    }
    matched[format_index] += static_cast<size_t>(is_match);
    ++total[format_index];
  }
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
  CHECK(std::ranges::count(total, size_t{0}) == 0);
  CHECK(matched == total);
}

}  // namespace

REX_TEST_CASE(
    "T-BORDERSIZE the tap steps read the border that a texture with the border size bit holds",
    "[gpu]") {
  const std::vector<rex::test::BorderSizeFetch> records = rex::test::ReadBorderSizeFetches();
  CPUCodeEmitter e;
  std::array<size_t, 2> matched = {};
  std::array<size_t, 2> total = {};
  for (size_t i = 0; i < records.size(); ++i) {
    const std::array<u32, 4> result = Fetch(e, records[i]);
    const bool is_match = result == records[i].result;
    if (!is_match) {
      UNSCOPED_INFO("record " << i << std::hex << " gives " << result[0] << ' ' << result[1] << ' '
                              << result[2] << ' ' << result[3]);
    }
    matched[records[i].border_size] += static_cast<size_t>(is_match);
    ++total[records[i].border_size];
  }
  CHECK(!e.IsMisused());
  CHECK(total[0] != 0);
  CHECK(total[1] != 0);
  CHECK(matched == total);
}

REX_TEST_CASE(
    "T-BORDERPOINT the tap and blend steps give the console's point fetches of border texels in "
    "every sign and number mode",
    "[gpu]") {
  ScoreBorderRecords("T-BORDERPOINT");
}

REX_TEST_CASE(
    "T-BORDERSIGN the tap and blend steps give the console's blends of border texels in every "
    "sign and number mode",
    "[gpu]") {
  ScoreBorderRecords("T-BORDERSIGN");
}

REX_TEST_CASE(
    "The texel coordinate and tap steps give the console's point fetches in every clamp mode "
    "(T-UNNORM)",
    "[gpu]") {
  ScoreRecords("T-UNNORM.point.txt", false);
}

REX_TEST_CASE(
    "The texel coordinate, tap and byte blend steps give the console's linear fetches in every "
    "clamp mode (T-UNNORM)",
    "[gpu]") {
  ScoreRecords("T-UNNORM.linear.txt", true);
}

REX_TEST_CASE("T-DXT1D the block steps give the console's fetches of 1D block textures", "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-DXT1D.txt");
  REQUIRE(records.issue == "T-DXT1D");
  REQUIRE(records.columns == "format,width,texel_x,x,y,z,w");
  CPUCodeEmitter e;
  size_t matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 is_wide = record[0] == static_cast<u32>(rex::xenos::TextureFormat::k_DXT4_5) ? 1 : 0;
    const u32 color = 1000 + fetch::TapIndexCodeEmitter(e).BlockIndex1D(record[2], is_wide);
    const std::array<u32, 4> words = {color, 0, is_wide ? color : 0, 0};
    const std::array<u32, 4> signs = {};
    const std::array<u32, 4> result =
        rex::test::DecodeTexel(e, fetch::kTextureFormatRows[record[0]], words, 0, signs, 0);
    matched += std::equal(result.begin(), result.end(), record.begin() + 3);
  }
  CHECK(!e.IsMisused());
  CHECK(records.count != 0);
  CHECK(matched == records.count);
}
