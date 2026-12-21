/**
 * @file        tests/unit/gpu/texture_blend_code_test.cpp
 * @brief       The shader code steps of the blend of a bilinear texture fetch against console
 * results.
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
#include <ios>
#include <span>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "console_records.h"
#include "cpu_code_emitter.h"
#include "filter_records.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"

namespace {

using rex::u32;
using rex::u8;
using rex::test::ConsoleRecords;
using rex::test::CPUCodeEmitter;
using rex::test::FilterFetchType;
using rex::test::FilterTexture;
using rex::test::ReadConsoleRecords;
namespace fetch = rex::gpu::fetch;

/** The first columns of a record of the T-FILTER record files. The result follows them. */
enum Column : u8 { kKind, kTexture, kX, kY, kResult };

constexpr u32 kKindCount = static_cast<u32>(FilterFetchType::kCount);
/** Clamp to the last texel, the clamp mode of every record. */
constexpr u32 kClampMode = 2;

/** The texels, the border marks and the weights of the four taps of a record. */
struct Taps {
  std::array<u32, 4> words;
  std::array<u32, 4> is_border;
  std::array<u32, 4> weights;
};

Taps GetTaps(CPUCodeEmitter& e, const FilterTexture& texture, std::span<const u32> record) {
  const bool is_unnormalized = rex::test::IsFilterFetchUnnormalized(record[kKind]);
  const auto column =
      fetch::EmitLinearAxisTaps(e, record[kX], texture.width, kClampMode, is_unnormalized);
  const auto row =
      fetch::EmitLinearAxisTaps(e, record[kY], texture.height, kClampMode, is_unnormalized);
  const std::array<u32, 2> column_weights = {column.first_weight, column.second_weight};
  const std::array<u32, 2> row_weights = {row.first_weight, row.second_weight};
  const std::array<u32, 2> is_column_border = {column.first.is_border, column.second.is_border};
  const std::array<u32, 2> is_row_border = {row.first.is_border, row.second.is_border};
  Taps taps;
  taps.weights = fetch::EmitTapWeights<CPUCodeEmitter>(e, column_weights, row_weights);
  taps.is_border = fetch::EmitTapBorders<CPUCodeEmitter>(e, is_column_border, is_row_border);
  const std::array column_taps = {column.first, column.second};
  const std::array row_taps = {row.first, row.second};
  for (size_t tap = 0; tap < 4; ++tap) {
    const auto& column_tap = column_taps[tap & 1];
    const auto& row_tap = row_taps[tap >> 1];
    taps.words[tap] = texture.texels[size_t{row_tap.index} * texture.width + column_tap.index];
  }
  return taps;
}

/**
 * Scores a T-FILTER record file by the word of its `kind` column.
 *
 * @param fetch_record Returns the four result words of a record from its taps.
 */
template <typename FetchRecord>
void ScoreRecords(std::string_view name, std::string_view columns, size_t result_count,
                  const FetchRecord& fetch_record) {
  const ConsoleRecords records = ReadConsoleRecords(name);
  REQUIRE(records.issue == "T-FILTER");
  REQUIRE(records.columns == columns);
  const std::vector<FilterTexture> textures = rex::test::ReadFilterTextures();
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  std::array<u32, kKindCount> matched = {};
  std::array<u32, kKindCount> total = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    REQUIRE(record[kKind] < kKindCount);
    REQUIRE(record[kTexture] < textures.size());
    const FilterTexture& texture = textures[record[kTexture]];
    const std::array<u32, 4> result =
        fetch_record(msb_emitter, GetTaps(msb_emitter, texture, record));
    bool is_match =
        result == fetch_record(firstbit_emitter, GetTaps(firstbit_emitter, texture, record));
    for (size_t component = 0; component < 4; ++component) {
      is_match &= result[component] == record[kResult + component % result_count];
    }
    if (!is_match) {
      UNSCOPED_INFO(name << " record " << i << std::hex << " gives " << result[0] << ' '
                         << result[1] << ' ' << result[2] << ' ' << result[3]);
    }
    matched[record[kKind]] += static_cast<u32>(is_match);
    ++total[record[kKind]];
  }
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
  for (u32 kind = 0; kind < kKindCount; ++kind) {
    CAPTURE(kind);
    CHECK(matched[kind] == total[kind]);
  }
  CHECK(total[static_cast<u32>(FilterFetchType::kTwoTexels)] != 0);
  CHECK(total[static_cast<u32>(FilterFetchType::kRandom)] != 0);
  if (result_count == 4) {
    CHECK(total[static_cast<u32>(FilterFetchType::kRow)] != 0);
    CHECK(total[static_cast<u32>(FilterFetchType::kTwoByTwo)] != 0);
    CHECK(total[static_cast<u32>(FilterFetchType::kRandomNormalized)] != 0);
  }
}

}  // namespace

REX_TEST_CASE(
    "The 8 bit blend steps give the console's bilinear fetches of 8_8_8_8 textures (T-FILTER)",
    "[gpu]") {
  ScoreRecords("T-FILTER.8888.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               [](CPUCodeEmitter& e, const Taps& taps) {
                 return fetch::Blend8CodeEmitter(e).BlendTexels(taps.words, taps.is_border,
                                                                taps.weights, 12, 0, 0);
               });
}

REX_TEST_CASE(
    "The byte blend steps give the console's bilinear fetches of 32_FLOAT textures (T-FILTER)",
    "[gpu]") {
  ScoreRecords("T-FILTER.32_FLOAT.txt", "kind,texture,x,y,value", 1,
               [](CPUCodeEmitter& e, const Taps& taps) {
                 std::array<u32, 4> words;
                 for (size_t tap = 0; tap < 4; ++tap) {
                   words[tap] = e.Select(taps.is_border[tap], 0, taps.words[tap]);
                 }
                 const u32 word = fetch::ByteBlendCodeEmitter(e).Blend(words, taps.weights, 12);
                 return std::array<u32, 4>{word, word, word, word};
               });
}

REX_TEST_CASE(
    "The 8 bit lane steps give the console's bilinear fetches of 8_8_8_8 textures (T-FILTER)",
    "[gpu]") {
  ScoreRecords("T-FILTER.8888.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               [](CPUCodeEmitter& e, const Taps& taps) {
                 std::array<u32, 4> result;
                 for (u32 component = 0; component < 4; ++component) {
                   std::array<u32, 4> channels;
                   for (size_t tap = 0; tap < 4; ++tap) {
                     const u32 border = fetch::EmitBorderColor8(e, 0, 0, component);
                     const u32 channel = (taps.words[tap] >> (component * 8)) & 0xFF;
                     channels[tap] = e.Select(taps.is_border[tap], border, channel);
                   }
                   const u32 fraction_bits = component ? 8 : 4;
                   result[component] = fetch::Blend8CodeEmitter(e).Lane(channels, taps.weights, 12,
                                                                        fraction_bits, 0, 0);
                 }
                 return result;
               });
}

REX_TEST_CASE(
    "The 8 bit lane steps give the point decode of signed and biased channels for equal taps and "
    "for a tap of the full weight",
    "[gpu]") {
  CPUCodeEmitter e;
  const std::array<u32, 4> weights = {1000, 1500, 96, 1500};
  const std::array<u32, 4> full_weight = {4096, 0, 0, 0};
  for (u32 sign = 1; sign < 3; ++sign) {
    for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
      for (u32 code = 0; code < 256; ++code) {
        CAPTURE(sign, number_mode, code);
        const u32 value =
            sign == 1 ? static_cast<u32>(static_cast<rex::i32>(code << 24) >> 24) : code - 128;
        const std::array<u32, 4> equal = {value, value, value, value};
        const std::array<u32, 4> first = {value, 0x7F, UINT32_C(0xFFFFFF80), 3};
        const u32 point = fetch::TexelDecodeCodeEmitter(e).Fixed(code, 8, 8, sign, number_mode);
        for (const u32 fraction_bits : {4u, 8u}) {
          fetch::Blend8CodeEmitter blend(e);
          CHECK(blend.Lane(equal, weights, 12, fraction_bits, sign, number_mode) == point);
          CHECK(blend.Lane(first, full_weight, 12, fraction_bits, sign, number_mode) == point);
        }
      }
    }
  }
  // A blend below 0: -128 and 127 at half weight each is -1/2, which reads -65/16384.
  const std::array<u32, 2> taps = {UINT32_C(0xFFFFFF80), 127};
  const std::array<u32, 2> halves = {2048, 2048};
  CHECK(fetch::Blend8CodeEmitter(e).Lane(taps, halves, 12, 4, 1, 0) == UINT32_C(0xBB820000));
  CHECK(!e.IsMisused());
}
