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
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "border_size_records.h"
#include "console_records.h"
#include "cpu_code_emitter.h"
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
rex::test::LinearAxisTaps GetBorderSizeTaps(CPUCodeEmitter& e,
                                            const rex::test::BorderSizeFetch& record, size_t axis) {
  fetch::TexelCoordinateCodeEmitter coordinates(e);
  fetch::TapIndexCodeEmitter indices(e);
  const bool is_layer_axis = axis == 2;
  const bool is_volume = record.dimension == 3;
  const bool has_border = axis == 0 || (is_layer_axis ? is_volume : record.dimension != 1);
  const u32 border_size = has_border ? record.border_size : 0;
  const u32 mode = record.clamp_modes[axis];
  const u32 size = is_layer_axis && !is_volume ? record.sizes[axis]
                                               : fetch::TextureLODCodeEmitter(e).LevelSize(
                                                     record.sizes[axis], record.level);
  const auto coordinate = coordinates.Coordinate(record.coordinate[axis], size, mode, false);
  if ((is_layer_axis ? record.is_layer_linear : record.is_linear) == 0) {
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

/** The result of a fetch of T-BORDERSIZE by the steps. */
std::array<u32, 4> Fetch(CPUCodeEmitter& e, const rex::test::BorderSizeFetch& record) {
  const auto column = GetBorderSizeTaps(e, record, 0);
  const auto row = GetBorderSizeTaps(e, record, 1);
  const auto layer = GetBorderSizeTaps(e, record, 2);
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
  std::array<rex::test::TapBlender::Taps, 2> taps;
  for (size_t i = 0; i < taps.size(); ++i) {
    taps[i].weights = fetch::EmitTapWeights<CPUCodeEmitter>(e, column_weights, row_weights);
    for (size_t tap = 0; tap < 4; ++tap) {
      taps[i].is_border[tap] = is_border[tap] | layers[i].is_border;
      taps[i].texels[tap] = {record.GetTexel(columns[tap & 1].index, rows[tap >> 1].index,
                                             layers[i].index, record.level),
                             0, 0, 0};
    }
  }
  const size_t layer_count = has_two_layers ? 2 : 1;
  const std::array<u32, 4> zero = {};
  return rex::test::BlendLayers(
      e, fetch::kTextureFormatRows[static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8)],
      std::span(taps).first(layer_count), std::span(layer_weights).first(layer_count), zero, zero,
      0, rex::test::kBorderSizeColor, 0);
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
