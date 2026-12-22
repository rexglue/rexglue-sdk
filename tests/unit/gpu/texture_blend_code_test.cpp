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

#include <algorithm>
#include <array>
#include <cstddef>
#include <ios>
#include <span>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "blend_records.h"
#include "console_records.h"
#include "cpu_code_emitter.h"
#include "filter_records.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::u32;
using rex::u8;
using rex::test::BlendFetch;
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
  /** The first stored word of the texel of each tap. */
  std::array<u32, 4> words;
  /** The second stored word of a 64 bit texel of each tap, 0 for a 32 bit texel. */
  std::array<u32, 4> second_words;
  /** True for a texture of 64 bit texels. */
  bool is_wide;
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
  taps.is_wide = texture.texel_words == 2;
  taps.weights = fetch::EmitTapWeights<CPUCodeEmitter>(e, column_weights, row_weights);
  taps.is_border = fetch::EmitTapBorders<CPUCodeEmitter>(e, is_column_border, is_row_border);
  const std::array column_taps = {column.first, column.second};
  const std::array row_taps = {row.first, row.second};
  for (size_t tap = 0; tap < 4; ++tap) {
    const auto& column_tap = column_taps[tap & 1];
    const auto& row_tap = row_taps[tap >> 1];
    const size_t texel = size_t{row_tap.index} * texture.width + column_tap.index;
    taps.words[tap] = texture.texels[texel * texture.texel_words];
    taps.second_words[tap] =
        texture.texel_words == 2 ? texture.texels[texel * texture.texel_words + 1] : 0;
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
  if (name == "T-FILTER.8888.txt") {
    CHECK(total[static_cast<u32>(FilterFetchType::kRow)] != 0);
    CHECK(total[static_cast<u32>(FilterFetchType::kTwoByTwo)] != 0);
  }
}

/**
 * The filtered fetch of an 8 by 8 8_8_8_8 texture at unnormalized coordinates, after the blend
 * and before the exponent bias and the swizzle.
 */
std::array<u32, 4> FetchBilinear8x8(CPUCodeEmitter& e, std::span<const u32> texels, u32 x, u32 y,
                                    u32 clamp_mode, u32 border_color, u32 force_alpha) {
  const auto column = fetch::EmitLinearAxisTaps(e, x, 8, clamp_mode, true);
  const auto row = fetch::EmitLinearAxisTaps(e, y, 8, clamp_mode, true);
  const std::array<u32, 2> column_weights = {column.first_weight, column.second_weight};
  const std::array<u32, 2> row_weights = {row.first_weight, row.second_weight};
  const std::array<u32, 2> is_column_border = {column.first.is_border, column.second.is_border};
  const std::array<u32, 2> is_row_border = {row.first.is_border, row.second.is_border};
  const std::array<u32, 4> weights =
      fetch::EmitTapWeights<CPUCodeEmitter>(e, column_weights, row_weights);
  const std::array<u32, 4> is_border =
      fetch::EmitTapBorders<CPUCodeEmitter>(e, is_column_border, is_row_border);
  const std::array column_taps = {column.first, column.second};
  const std::array row_taps = {row.first, row.second};
  std::array<u32, 4> words;
  for (size_t tap = 0; tap < 4; ++tap) {
    words[tap] = texels[size_t{row_taps[tap >> 1].index} * 8 + column_taps[tap & 1].index];
  }
  return fetch::Blend8CodeEmitter(e).BlendTexels(words, is_border, weights, 12, border_color,
                                                 force_alpha);
}

/** The point fetch of an 8 by 8 8_8_8_8 texture at unnormalized coordinates, with no swizzle. */
std::array<u32, 4> FetchPoint8x8(CPUCodeEmitter& e, std::span<const u32> texels, u32 x, u32 y,
                                 u32 clamp_mode, u32 border_color, u32 force_alpha) {
  std::array<u32, 2> indices;
  std::array<u32, 2> is_borders;
  const std::array<u32, 2> coordinates = {x, y};
  for (size_t axis = 0; axis < 2; ++axis) {
    fetch::TexelCoordinateCodeEmitter coordinate_emitter(e);
    const auto coordinate = coordinate_emitter.Coordinate(coordinates[axis], 8, clamp_mode, true);
    const u32 tap = coordinate_emitter.PointTap(coordinate);
    const auto texel = fetch::TapIndexCodeEmitter(e).Index(tap, 8, clamp_mode, false);
    indices[axis] = texel.index;
    is_borders[axis] = texel.is_border;
  }
  const fetch::TextureFormatRow& row =
      fetch::kTextureFormatRows[static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8)];
  using Decoder = fetch::TexelDecodeCodeEmitter<CPUCodeEmitter>;
  std::array<Decoder::ChannelField, 4> fields;
  for (size_t component = 0; component < 4; ++component) {
    const fetch::TextureFormatChannel& channel = row.components[component];
    fields[component] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  const std::array<u32, 4> words = {texels[size_t{indices[1]} * 8 + indices[0]], 0, 0, 0};
  const std::array<u32, 4> signs = {0, 0, 0, 0};
  Decoder decoder(e);
  const std::array<u32, 4> decoded = decoder.Decode(row.decode_class, words, fields,
                                                    static_cast<u32>(row.gamma_curve), 0, signs, 0);
  const u32 is_border = e.Logical(rex::gpu::alu::BoolOp::kOr, is_borders[0], is_borders[1]);
  const std::array<u32, 4> swizzle = {0, 1, 2, 3};
  return decoder.Result(decoded, is_border, border_color, force_alpha, 0, swizzle);
}

using Blender = fetch::BilinearBlendCodeEmitter<CPUCodeEmitter>;

/** The blend of a bilinear fetch of a format by BilinearBlendCodeEmitter. */
std::array<u32, 4> BlendFormat(CPUCodeEmitter& e, u32 format, const Blender::Taps& taps,
                               std::span<const u32, 4> positions, std::span<const u32, 4> signs,
                               u32 number_mode, u32 border_color = 0, u32 force_alpha = 0) {
  const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
  std::array<Blender::ChannelField, 4> fields;
  for (size_t component = 0; component < 4; ++component) {
    const fetch::TextureFormatChannel& channel = row.components[component];
    fields[component] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  return Blender(e).Blend(row.decode_class, taps, positions, fields,
                          static_cast<u32>(row.gamma_curve), signs, number_mode, border_color,
                          force_alpha);
}

/** The point decode of a texel or of the unit that holds it. */
std::array<u32, 4> DecodeFormat(CPUCodeEmitter& e, u32 format, const std::array<u32, 4>& words,
                                u32 position, std::span<const u32, 4> signs, u32 number_mode) {
  using Decoder = fetch::TexelDecodeCodeEmitter<CPUCodeEmitter>;
  const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
  std::array<Decoder::ChannelField, 4> fields;
  for (size_t component = 0; component < 4; ++component) {
    const fetch::TextureFormatChannel& channel = row.components[component];
    fields[component] = {channel.word, channel.offset, channel.width, channel.grid};
  }
  return Decoder(e).Decode(row.decode_class, words, fields, static_cast<u32>(row.gamma_curve),
                           position, signs, number_mode);
}

/**
 * Returns a function that blends the taps of a T-FILTER record by BilinearBlendCodeEmitter, in
 * sign mode 0, for the format of a texture of 32 bit texels or the one of 64 bit texels.
 */
auto MakeFormatBlend(rex::xenos::TextureFormat format, rex::xenos::TextureFormat wide_format) {
  return [format, wide_format](CPUCodeEmitter& e, const Taps& taps) {
    Blender::Taps blend_taps;
    for (size_t tap = 0; tap < 4; ++tap) {
      blend_taps.texels[tap] = {taps.words[tap], taps.second_words[tap], 0, 0};
    }
    blend_taps.is_border = taps.is_border;
    blend_taps.weights = taps.weights;
    const std::array<u32, 4> zero = {};
    return BlendFormat(e, static_cast<u32>(taps.is_wide ? wide_format : format), blend_taps, zero,
                       zero, 0);
  };
}

/** The result of a T-BLEND fetch by the tap, the decode and the blend steps. */
std::array<u32, 4> FetchBlendRecord(CPUCodeEmitter& e, const BlendFetch& record,
                                    std::span<const u32> words) {
  constexpr u32 kSize = rex::test::kBlendTextureSize;
  const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[record.format];
  const u32 units_per_row = kSize >> row.unit_shift_x;
  const size_t unit_words = words.size() / (size_t{units_per_row} * (kSize >> row.unit_shift_y));
  REQUIRE(unit_words != 0);
  REQUIRE(unit_words <= 4);
  const auto read_unit = [&](u32 column, u32 line) {
    const size_t unit =
        size_t{line >> row.unit_shift_y} * units_per_row + (column >> row.unit_shift_x);
    std::array<u32, 4> texel = {};
    std::copy_n(words.begin() + static_cast<std::ptrdiff_t>(unit * unit_words), unit_words,
                texel.begin());
    return texel;
  };
  // The textures have no format whose unit is a row of texels, so the position is the texel in
  // the block, and 0 in the other formats.
  const auto get_position = [&row](u32 column, u32 line) {
    return row.unit_shift_y ? (line & 3) * 4 + (column & 3) : 0;
  };
  if (!record.is_linear) {
    std::array<u32, 2> indices;
    const std::array<u32, 2> coordinates = {record.x, record.y};
    for (size_t axis = 0; axis < 2; ++axis) {
      fetch::TexelCoordinateCodeEmitter coordinate_emitter(e);
      const auto coordinate =
          coordinate_emitter.Coordinate(coordinates[axis], kSize, record.clamp_mode, true);
      const u32 tap = coordinate_emitter.PointTap(coordinate);
      const auto texel = fetch::TapIndexCodeEmitter(e).Index(tap, kSize, record.clamp_mode, false);
      REQUIRE(!texel.is_border);
      indices[axis] = texel.index;
    }
    return DecodeFormat(e, record.format, read_unit(indices[0], indices[1]),
                        get_position(indices[0], indices[1]), record.signs, record.number_mode);
  }
  const auto column = fetch::EmitLinearAxisTaps(e, record.x, kSize, record.clamp_mode, true);
  const auto line = fetch::EmitLinearAxisTaps(e, record.y, kSize, record.clamp_mode, true);
  const std::array<u32, 2> column_weights = {column.first_weight, column.second_weight};
  const std::array<u32, 2> line_weights = {line.first_weight, line.second_weight};
  const std::array<u32, 2> is_column_border = {column.first.is_border, column.second.is_border};
  const std::array<u32, 2> is_line_border = {line.first.is_border, line.second.is_border};
  const std::array columns = {column.first.index, column.second.index};
  const std::array lines = {line.first.index, line.second.index};
  Blender::Taps taps;
  taps.weights = fetch::EmitTapWeights<CPUCodeEmitter>(e, column_weights, line_weights);
  taps.is_border = fetch::EmitTapBorders<CPUCodeEmitter>(e, is_column_border, is_line_border);
  std::array<u32, 4> positions;
  for (size_t tap = 0; tap < 4; ++tap) {
    taps.texels[tap] = read_unit(columns[tap & 1], lines[tap >> 1]);
    positions[tap] = get_position(columns[tap & 1], lines[tap >> 1]);
  }
  return BlendFormat(e, record.format, taps, positions, record.signs, record.number_mode,
                     record.border_color, record.force_alpha);
}

/** Scores the bilinear or the point fetches of a T-BLEND fixture. */
void ScoreBlendRecords(std::string_view issue, bool is_linear) {
  const ConsoleRecords records = rex::test::ReadBlendRecords(issue);
  const std::vector<std::vector<u32>> textures = rex::test::ReadBlendTextures(records);
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  std::array<size_t, 64> matched = {};
  std::array<size_t, 64> total = {};
  for (size_t i = 0; i < records.count; ++i) {
    const BlendFetch record = rex::test::GetBlendFetch(records.GetRecord(i));
    if (record.is_linear != is_linear) {
      continue;
    }
    REQUIRE(record.texture < textures.size());
    const std::vector<u32>& words = textures[record.texture];
    const std::array<u32, 4> result = FetchBlendRecord(msb_emitter, record, words);
    const bool is_match =
        result == record.result && result == FetchBlendRecord(firstbit_emitter, record, words);
    if (!is_match) {
      UNSCOPED_INFO(issue << " record " << i << " format " << record.format << std::hex << " gives "
                          << result[0] << ' ' << result[1] << ' ' << result[2] << ' ' << result[3]);
    }
    matched[record.format] += is_match;
    ++total[record.format];
  }
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
  CHECK(std::ranges::count_if(total, [](size_t count) { return count != 0; }) > 1);
  CHECK(matched == total);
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
    "The 16 bit blend steps give the console's bilinear fetches of 16_16 and 16_16_16_16 textures "
    "(T-FILTER)",
    "[gpu]") {
  ScoreRecords("T-FILTER.16.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               [](CPUCodeEmitter& e, const Taps& taps) {
                 // Components x to w read the channels at bits 0 and 16 of the first word and then
                 // of the second, or of the first word again for a 32 bit texel.
                 std::array<u32, 4> result;
                 for (u32 component = 0; component < 4; ++component) {
                   std::array<u32, 4> channels;
                   for (size_t tap = 0; tap < 4; ++tap) {
                     const u32 word =
                         component >= 2 && taps.is_wide ? taps.second_words[tap] : taps.words[tap];
                     const u32 channel = (word >> ((component & 1) * 16)) & 0xFFFF;
                     channels[tap] = e.Select(taps.is_border[tap], 0, channel);
                   }
                   const bool is_odd = (component & 1) != 0;
                   fetch::Split16CodeEmitter blend(e);
                   const u32 lane_bits = is_odd ? 8 : 4;
                   const u32 cut =
                       blend.Blend(channels, taps.weights, 12, is_odd ? 11 : 8, lane_bits);
                   result[component] = blend.Convert(cut, lane_bits);
                 }
                 return result;
               });
}

REX_TEST_CASE("The 16 bit blend steps give the point decode of 16 bit channels for equal taps",
              "[gpu]") {
  CPUCodeEmitter e;
  const std::array<u32, 4> weights = {1000, 1500, 96, 1500};
  for (u32 channel = 0; channel < 0x10000; channel += 0x101) {
    for (const u32 low : {0u, 1u, 0x7Fu, 0x80u, 0xFEu}) {
      const u32 code = (channel & 0xFF00) | low;
      CAPTURE(code);
      const std::array<u32, 4> equal = {code, code, code, code};
      fetch::TexelDecodeCodeEmitter decoder(e);
      const u32 fraction = decoder.FixedWide(code, 16, 0, 0);
      const u32 integer = decoder.FixedWide(code, 16, 0, 1);
      for (const u32 lane_bits : {4u, 8u}) {
        fetch::Split16CodeEmitter blend(e);
        const u32 cut = blend.Blend(equal, weights, 12, lane_bits == 8 ? 11 : 8, lane_bits);
        CHECK(blend.Convert(cut, lane_bits) == fraction);
        CHECK(blend.ConvertInteger(cut, lane_bits) == integer);
      }
    }
  }
  CHECK(!e.IsMisused());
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

REX_TEST_CASE(
    "The 8 bit lane blend steps give the console's bilinear fetches of 8_8_8_8 textures (T-FILTER)",
    "[gpu]") {
  ScoreRecords("T-FILTER.8888.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               [](CPUCodeEmitter& e, const Taps& taps) {
                 fetch::LaneBlendCodeEmitter lanes(e);
                 std::array<u32, 4> result;
                 for (u32 component = 0; component < 4; ++component) {
                   std::array<u32, 4> operands;
                   for (size_t tap = 0; tap < 4; ++tap) {
                     const u32 channel = (taps.words[tap] >> (component * 8)) & 0xFF;
                     const u32 operand = lanes.Lane8Operand(channel, 8, 0, 0);
                     operands[tap] = e.Select(taps.is_border[tap], 0, operand);
                   }
                   result[component] = lanes.Lane8(operands, taps.weights, component, 8, 0, 0);
                 }
                 return result;
               });
}

REX_TEST_CASE(
    "The 16 bit lane blend steps give the console's bilinear fetches of 16_16 and 16_16_16_16 "
    "textures (T-FILTER)",
    "[gpu]") {
  ScoreRecords("T-FILTER.16.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               [](CPUCodeEmitter& e, const Taps& taps) {
                 // Components x to w read the channels at bits 0 and 16 of the first word and then
                 // of the second, or of the first word again for a 32 bit texel.
                 fetch::LaneBlendCodeEmitter lanes(e);
                 std::array<u32, 4> result;
                 for (u32 component = 0; component < 4; ++component) {
                   std::array<u32, 4> operands;
                   for (size_t tap = 0; tap < 4; ++tap) {
                     const u32 word =
                         component >= 2 && taps.is_wide ? taps.second_words[tap] : taps.words[tap];
                     const u32 channel = (word >> ((component & 1) * 16)) & 0xFFFF;
                     const u32 operand = lanes.Lane16Operand(channel, 16, 0, 0);
                     operands[tap] = e.Select(taps.is_border[tap], 0, operand);
                   }
                   result[component] = lanes.Lane16(operands, taps.weights, component, 16, 0, 0);
                 }
                 return result;
               });
}

REX_TEST_CASE(
    "The 8 bit lane blend steps give the point decode of channels of 1 to 8 bits for equal taps "
    "and for a tap of the full weight",
    "[gpu]") {
  CPUCodeEmitter e;
  const std::array<u32, 4> weights = {1000, 1500, 96, 1500};
  const std::array<u32, 4> full_weight = {4096, 0, 0, 0};
  fetch::LaneBlendCodeEmitter lanes(e);
  for (const u32 width : {1u, 4u, 5u, 6u, 8u}) {
    const u32 grid = width == 4 ? 8 : width;
    for (u32 sign = 0; sign < 3; ++sign) {
      for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
        for (u32 code = 0; code < u32{1} << width; ++code) {
          CAPTURE(width, sign, number_mode, code);
          const u32 operand = lanes.Lane8Operand(code, width, sign, number_mode);
          const u32 other = lanes.Lane8Operand(0, width, sign, number_mode);
          const std::array<u32, 4> equal = {operand, operand, operand, operand};
          const std::array<u32, 4> first = {operand, other, other, other};
          const u32 point =
              fetch::TexelDecodeCodeEmitter(e).Fixed(code, width, grid, sign, number_mode);
          for (u32 component = 0; component < 2; ++component) {
            CHECK(lanes.Lane8(equal, weights, component, width, sign, number_mode) == point);
            CHECK(lanes.Lane8(first, full_weight, component, width, sign, number_mode) == point);
          }
        }
      }
    }
  }
  // A blend below 0. -128 and 127 at half weight each is -1/2, which reads -65/16384.
  const std::array<u32, 2> taps = {UINT32_C(0xFFFFFF80), 127};
  const std::array<u32, 2> halves = {2048, 2048};
  CHECK(lanes.Lane8(taps, halves, 0, 8, 1, 0) == UINT32_C(0xBB820000));
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The 16 bit lane blend steps give the point decode of 16 bit channels for equal taps",
              "[gpu]") {
  CPUCodeEmitter e;
  const std::array<u32, 4> weights = {1000, 1500, 96, 1500};
  fetch::LaneBlendCodeEmitter lanes(e);
  for (u32 high = 0; high < 0x10000; high += 0x100) {
    for (const u32 low : {0u, 1u, 0x7Fu, 0x80u, 0xFFu}) {
      const u32 code = high | low;
      for (u32 sign = 0; sign < 3; ++sign) {
        for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
          CAPTURE(code, sign, number_mode);
          const u32 operand = lanes.Lane16Operand(code, 16, sign, number_mode);
          const std::array<u32, 4> equal = {operand, operand, operand, operand};
          const u32 point = fetch::TexelDecodeCodeEmitter(e).FixedWide(code, 16, sign, number_mode);
          CHECK(lanes.Lane16(equal, weights, 0, 16, sign, number_mode) == point);
          CHECK(lanes.Lane16(equal, weights, 1, 16, sign, number_mode) == point);
        }
      }
    }
  }
  CHECK(!e.IsMisused());
}

REX_TEST_CASE(
    "The 8 bit blend steps and the fetch constant swizzle give the console's bilinear fetches "
    "(T-FILTERSWZ)",
    "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-FILTERSWZ.txt");
  REQUIRE(records.issue == "T-FILTERSWZ");
  REQUIRE(records.columns == "fetch3,x,y,result_x,result_y,result_z,result_w");
  const std::vector<u32> texels = rex::test::ReadFilterTexture8x8(records);
  CPUCodeEmitter e;
  size_t matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const std::array<u32, 4> blended = FetchBilinear8x8(e, texels, record[1], record[2], 2, 0, 0);
    std::array<u32, 4> swizzle;
    for (u32 component = 0; component < 4; ++component) {
      swizzle[component] = (record[0] >> (1 + component * 3)) & 7;
    }
    const std::array<u32, 4> result = fetch::TexelDecodeCodeEmitter(e).Finish(blended, 0, swizzle);
    const bool is_match = std::equal(result.begin(), result.end(), record.begin() + 3);
    if (!is_match) {
      UNSCOPED_INFO("record " << i << std::hex << " gives " << result[0] << ' ' << result[1] << ' '
                              << result[2] << ' ' << result[3]);
    }
    matched += is_match;
  }
  CHECK(!e.IsMisused());
  CHECK(matched == records.count);
}

REX_TEST_CASE(
    "The 8 bit blend steps and the point decode give the console's fetches of a border with the "
    "force alpha bit (T-BORDERW)",
    "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-BORDERW.txt");
  REQUIRE(records.issue == "T-BORDERW");
  REQUIRE(records.columns == "color,bcw,linear,x,y,result_x,result_y,result_z,result_w");
  const std::vector<u32> texels = rex::test::ReadFilterTexture8x8(records);
  /** Clamp to the border color, the clamp mode of every record. */
  constexpr u32 kClampBorder = 6;
  CPUCodeEmitter e;
  std::array<size_t, 2> matched = {};
  std::array<size_t, 2> total = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 is_linear = record[2];
    REQUIRE(is_linear < 2);
    std::array<u32, 4> result;
    if (is_linear) {
      const std::array<u32, 4> blended =
          FetchBilinear8x8(e, texels, record[3], record[4], kClampBorder, record[0], record[1]);
      const std::array<u32, 4> swizzle = {0, 1, 2, 3};
      result = fetch::TexelDecodeCodeEmitter(e).Finish(blended, 0, swizzle);
    } else {
      result = FetchPoint8x8(e, texels, record[3], record[4], kClampBorder, record[0], record[1]);
    }
    const bool is_match = std::equal(result.begin(), result.end(), record.begin() + 5);
    if (!is_match) {
      UNSCOPED_INFO("record " << i << std::hex << " gives " << result[0] << ' ' << result[1] << ' '
                              << result[2] << ' ' << result[3]);
    }
    matched[is_linear] += is_match;
    ++total[is_linear];
  }
  CHECK(!e.IsMisused());
  CHECK(total[0] != 0);
  CHECK(total[1] != 0);
  CHECK(matched == total);
}

REX_TEST_CASE(
    "The bilinear blend steps give the console's fetches of 8_8_8_8, 32_FLOAT, 16_16_FLOAT and "
    "16_16_16_16_FLOAT textures (T-FILTER)",
    "[gpu]") {
  using rex::xenos::TextureFormat;
  ScoreRecords("T-FILTER.8888.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               MakeFormatBlend(TextureFormat::k_8_8_8_8, TextureFormat::k_8_8_8_8));
  ScoreRecords("T-FILTER.32_FLOAT.txt", "kind,texture,x,y,value", 1,
               MakeFormatBlend(TextureFormat::k_32_FLOAT, TextureFormat::k_32_FLOAT));
  ScoreRecords("T-FILTER.half.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               MakeFormatBlend(TextureFormat::k_16_16_FLOAT, TextureFormat::k_16_16_16_16_FLOAT));
}

REX_TEST_CASE(
    "The bilinear blend steps give the console's fetches of the video formats in the unsigned and "
    "the gamma sign mode (T-VIDEOFILT)",
    "[gpu]") {
  const ConsoleRecords records = ReadConsoleRecords("T-VIDEOFILT.txt");
  REQUIRE(records.issue == "T-VIDEOFILT");
  REQUIRE(records.columns == "format,sign,w0,t0,w1,t1,w,result_x,result_y,result_z,result_w");
  /** The columns of a record. */
  enum VideoColumn : u8 {
    kFormat,
    kSign,
    kFirstWord,
    kFirst,
    kSecondWord,
    kSecond,
    kWeight,
    kVideoResult
  };
  CPUCodeEmitter e;
  std::array<std::array<size_t, 4>, 2> matched = {};
  std::array<std::array<size_t, 4>, 2> total = {};
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 format = record[kFormat];
    REQUIRE((format == static_cast<u32>(rex::xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP) ||
             format == static_cast<u32>(rex::xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP)));
    REQUIRE(record[kSign] < 4);
    REQUIRE(record[kWeight] <= 64);
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    // The fetch is along x, so the taps of the second row have the weight 0.
    Blender::Taps taps;
    taps.texels = {{{record[kFirstWord], 0, 0, 0},
                    {record[kSecondWord], 0, 0, 0},
                    {record[kFirstWord], 0, 0, 0},
                    {record[kSecondWord], 0, 0, 0}}};
    taps.is_border = {0, 0, 0, 0};
    taps.weights = {(64 - record[kWeight]) * 64, record[kWeight] * 64, 0, 0};
    fetch::TexelDecodeCodeEmitter decoder(e);
    const u32 first =
        decoder.PositionOffset(record[kFirst] & 1, row.position_shift, row.position_flip);
    const u32 second =
        decoder.PositionOffset(record[kSecond] & 1, row.position_shift, row.position_flip);
    const std::array<u32, 4> positions = {first, second, first, second};
    const std::array<u32, 4> signs = {record[kSign], record[kSign], record[kSign], record[kSign]};
    const std::array<u32, 4> result = BlendFormat(e, format, taps, positions, signs, 0);
    const bool is_match = std::equal(result.begin(), result.end(), record.begin() + kVideoResult);
    if (!is_match) {
      UNSCOPED_INFO("record " << i << std::hex << " gives " << result[0] << ' ' << result[1] << ' '
                              << result[2] << ' ' << result[3]);
    }
    const size_t format_index = format & 1;
    matched[format_index][record[kSign]] += is_match;
    ++total[format_index][record[kSign]];
  }
  CHECK(!e.IsMisused());
  for (size_t format_index = 0; format_index < 2; ++format_index) {
    CHECK(total[format_index][0] != 0);
    CHECK(total[format_index][3] != 0);
  }
  CHECK(matched == total);
}

REX_TEST_CASE(
    "The bilinear blend steps give the console's fetches of 16_16 and 16_16_16_16 textures "
    "(T-FILTER)",
    "[gpu]") {
  using rex::xenos::TextureFormat;
  ScoreRecords("T-FILTER.16.txt", "kind,texture,x,y,result_x,result_y,result_z,result_w", 4,
               MakeFormatBlend(TextureFormat::k_16_16, TextureFormat::k_16_16_16_16));
}

REX_TEST_CASE("The bilinear blend steps give the console's fetches of gamma textures (T-GAMMAFILT)",
              "[gpu]") {
  CPUCodeEmitter e;
  std::array<size_t, 64> matched = {};
  std::array<size_t, 64> total = {};
  for (const bool is_wide : {false, true}) {
    const std::string_view name = is_wide ? "T-GAMMAFILT.64.txt" : "T-GAMMAFILT.txt";
    const ConsoleRecords records = ReadConsoleRecords(name);
    REQUIRE(records.issue == "T-GAMMAFILT");
    REQUIRE(records.columns == (is_wide ? "setup,t00,t00b,t10,t10b,t01,t01b,t11,t11b,x,y,z,w"
                                        : "setup,t00,t10,t01,t11,x,y,z,w"));
    const size_t texel_words = is_wide ? 2 : 1;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      const u32 format = record[0] & 0xFF;
      const u32 kx = (record[0] >> 8) & 0xFF;
      const u32 ky = (record[0] >> 16) & 0xFF;
      const u32 mask = record[0] >> 24;
      REQUIRE(format < 64);
      REQUIRE(kx <= 64);
      REQUIRE(ky <= 64);
      REQUIRE(mask != 0);
      REQUIRE(mask < 16);
      Blender::Taps taps;
      for (size_t tap = 0; tap < 4; ++tap) {
        const size_t column = 1 + tap * texel_words;
        taps.texels[tap] = {record[column], is_wide ? record[column + 1] : 0, 0, 0};
      }
      taps.is_border = {0, 0, 0, 0};
      taps.weights = {(64 - kx) * (64 - ky), kx * (64 - ky), (64 - kx) * ky, kx * ky};
      const std::array<u32, 4> positions = {};
      const std::array<u32, 4> signs = {3, 3, 3, 3};
      const std::array<u32, 4> result = BlendFormat(e, format, taps, positions, signs, 0);
      const size_t first_result = 1 + 4 * texel_words;
      bool is_match = true;
      for (u32 component = 0; component < 4; ++component) {
        if (mask & (1 << component)) {
          is_match &= result[component] == record[first_result + component];
        }
      }
      if (!is_match) {
        UNSCOPED_INFO(name << " record " << i << std::hex << " gives " << result[0] << ' '
                           << result[1] << ' ' << result[2] << ' ' << result[3]);
      }
      matched[format] += is_match;
      ++total[format];
    }
  }
  CHECK(!e.IsMisused());
  using rex::xenos::TextureFormat;
  for (const TextureFormat format :
       {TextureFormat::k_8, TextureFormat::k_8_8_8_8, TextureFormat::k_2_10_10_10,
        TextureFormat::k_16, TextureFormat::k_16_16, TextureFormat::k_16_16_16_16,
        TextureFormat::k_8_8_8_8_AS_16_16_16_16}) {
    CAPTURE(static_cast<u32>(format));
    CHECK(total[static_cast<u32>(format)] != 0);
  }
  CHECK(matched == total);
}

REX_TEST_CASE(
    "T-BLEND8 the bilinear blend steps give the console's fetches of channels of up to 8 bits",
    "[gpu]") {
  ScoreBlendRecords("T-BLEND8", true);
}

REX_TEST_CASE(
    "T-BLEND16 the bilinear blend steps give the console's fetches of channels of up to 16 bits "
    "and of interpolated blocks",
    "[gpu]") {
  ScoreBlendRecords("T-BLEND16", true);
}

REX_TEST_CASE(
    "T-BLEND32 the bilinear blend steps give the console's fetches of channels of 24 and 32 bits "
    "and of the EXPAND formats",
    "[gpu]") {
  ScoreBlendRecords("T-BLEND32", true);
}

REX_TEST_CASE(
    "T-BLENDPACK the bilinear blend steps give the console's fetches of the packed 10 and 11 bit "
    "channels",
    "[gpu]") {
  ScoreBlendRecords("T-BLENDPACK", true);
}

REX_TEST_CASE("T-BLENDFLOAT the bilinear blend steps give the console's fetches of float channels",
              "[gpu]") {
  ScoreBlendRecords("T-BLENDFLOAT", true);
}

REX_TEST_CASE(
    "T-BLEND8 and T-BLEND16 the decode steps give the console's point fetches of the block formats "
    "in the gamma sign mode",
    "[gpu]") {
  ScoreBlendRecords("T-BLEND8", false);
  ScoreBlendRecords("T-BLEND16", false);
}

REX_TEST_CASE(
    "The bilinear blend steps give the point decode for four taps of one texel and for a tap of "
    "the "
    "full weight in every mode where the blend and the point decode share a rule",
    "[gpu]") {
  CPUCodeEmitter e;
  u32 state = 0x2545F491;
  const auto next = [&state] {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  };
  size_t format_count = 0;
  for (u32 format = 0; format < 64; ++format) {
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
    if (row.components[0].width == 0) {
      continue;
    }
    ++format_count;
    CAPTURE(format);
    using enum fetch::TextureDecodeClass;
    const fetch::TextureDecodeClass decode_class = row.decode_class;
    const bool is_block = decode_class == kDXT1 || decode_class == kDXT3 || decode_class == kDXT5 ||
                          decode_class == kDXN || decode_class == kDXT3A ||
                          decode_class == kDXT5A || decode_class == kCTX1;
    std::array<Blender::ChannelField, 4> fields;
    for (size_t component = 0; component < 4; ++component) {
      const fetch::TextureFormatChannel& channel = row.components[component];
      fields[component] = {channel.word, channel.offset, channel.width, channel.grid};
    }
    for (u32 sign = 0; sign < 4; ++sign) {
      for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
        if (rex::test::HasOwnPointRule(row, sign, number_mode)) {
          continue;
        }
        for (u32 sample = 0; sample < 32; ++sample) {
          CAPTURE(sign, number_mode, sample);
          const std::array<u32, 4> words = {next(), next(), next(), next()};
          const u32 position = is_block ? next() & 15
                                        : fetch::TexelDecodeCodeEmitter(e).PositionOffset(
                                              next() & ((u32{1} << row.unit_shift_x) - 1),
                                              row.position_shift, row.position_flip);
          const std::array<u32, 4> signs = {sign, sign, sign, sign};
          const std::array<u32, 4> point = fetch::TexelDecodeCodeEmitter(e).Decode(
              decode_class, words, fields, static_cast<u32>(row.gamma_curve), position, signs,
              number_mode);
          const std::array<u32, 4> positions = {position, position, position, position};

          Blender::Taps equal;
          equal.texels = {words, words, words, words};
          equal.is_border = {0, 0, 0, 0};
          const u32 first = next() % 4097;
          const u32 second = next() % (4097 - first);
          const u32 third = next() % (4097 - first - second);
          equal.weights = {first, second, third, 4096 - first - second - third};
          CHECK(BlendFormat(e, format, equal, positions, signs, number_mode) == point);

          Blender::Taps full;
          full.texels[0] = words;
          for (size_t tap = 1; tap < 4; ++tap) {
            full.texels[tap] = {next(), next(), next(), next()};
          }
          full.is_border = {0, 0, 0, 0};
          full.weights = {4096, 0, 0, 0};
          CHECK(BlendFormat(e, format, full, positions, signs, number_mode) == point);
        }
      }
    }
  }
  CHECK(format_count > 50);
  CHECK(!e.IsMisused());
}
