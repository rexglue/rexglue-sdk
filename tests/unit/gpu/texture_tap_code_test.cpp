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

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "shadergen/texture_tap_code.h"
#include "texture_blend_steps.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_format_row.h"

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

}  // namespace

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
