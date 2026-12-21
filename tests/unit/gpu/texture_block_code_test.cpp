/**
 * @file        tests/unit/gpu/texture_block_code_test.cpp
 * @brief       The shader code steps of the texel decode of the block formats against console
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
#include <bit>
#include <cmath>
#include <cstddef>
#include <ios>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "cpu_code_emitter.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "shadergen/texture_block_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"
#include "texel_fetch_records.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::u32;
using rex::u64;
using rex::test::CPUCodeEmitter;
using rex::test::TexelFetchRecord;
using rex::xenos::TextureFormat;
namespace fetch = rex::gpu::fetch;
using Decoder = fetch::TexelDecodeCodeEmitter<CPUCodeEmitter>;

/** The result of the fetch of a texel of a block by the steps, from its fetch constant fields. */
std::array<u32, 4> Fetch(CPUCodeEmitter& e, const TexelFetchRecord& record) {
  const auto read = [&e, &record](const fetch::TextureFetchField& field) {
    return fetch::EmitTextureFetchField(e, record.fetch[field.word], field);
  };
  const auto read_all = [&read](const std::array<fetch::TextureFetchField, 4>& fields) {
    return std::array<u32, 4>{read(fields[0]), read(fields[1]), read(fields[2]), read(fields[3])};
  };
  const u32 format = read(fetch::kTextureFormatField);
  const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[format];
  fetch::TapIndexCodeEmitter tap_index(e);
  const auto column_unit = tap_index.Unit(record.texel_x, row.unit_shift_x);
  const auto row_unit = tap_index.Unit(record.texel_y, row.unit_shift_y);
  const u32 texel = fetch::BlockDecodeCodeEmitter(e).Texel(column_unit.position, row_unit.position);
  Decoder decoder(e);
  std::array<Decoder::ChannelField, 4> fields;
  for (size_t component = 0; component < 4; ++component) {
    const fetch::TextureFormatChannel& field = row.components[component];
    fields[component] = {field.word, field.offset, field.width, field.grid};
  }
  const u32 position_offset = decoder.PositionOffset(texel, row.position_shift, row.position_flip);
  const std::array<u32, 4> signs = read_all(fetch::kTextureSignFields);
  const std::array<u32, 4> decoded =
      decoder.Decode(row.decode_class, record.words, fields, static_cast<u32>(row.gamma_curve),
                     position_offset, signs, read(fetch::kTextureNumberModeField));
  const std::array<u32, 4> swizzle = read_all(fetch::kTextureSwizzleFields);
  return decoder.Result(decoded, false, read(fetch::kTextureBorderFields[0]),
                        read(fetch::kTextureBorderFields[1]),
                        read(fetch::kTextureExponentBiasField), swizzle);
}

/** What a fixture was scored on. */
struct Score {
  size_t records = 0;
  size_t components = 0;
  /** The records of each format. */
  std::array<size_t, 64> by_format = {};
  /** The records with each sign mode in component x. */
  std::array<size_t, 4> by_sign = {};
  /** The records of each texel of a block. */
  std::array<size_t, 16> by_texel = {};
};

/**
 * Scores every component that a fixture holds, on an emitter of each rule for the highest bit of
 * 0.
 */
Score ScoreRecords(std::string_view name, std::string_view issue) {
  const std::vector<TexelFetchRecord> records = rex::test::ReadTexelFetchRecords(name, issue);
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  Score score;
  size_t matched = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    const TexelFetchRecord& record = records[i];
    const std::array<u32, 4> result = Fetch(msb_emitter, record);
    const bool is_same = result == Fetch(firstbit_emitter, record);
    for (u32 component = 0; component < 4; ++component) {
      if (!(record.mask & (u32{1} << component))) {
        continue;
      }
      const bool is_match = is_same && result[component] == record.result[component];
      if (!is_match) {
        UNSCOPED_INFO(name << " record " << i << " format " << record.GetFormat() << " component "
                           << component << std::hex << " gives " << result[component] << " console "
                           << record.result[component]);
      }
      matched += is_match;
      ++score.components;
    }
    ++score.records;
    ++score.by_format[record.GetFormat()];
    ++score.by_sign[record.GetSign(0)];
    ++score.by_texel[(record.texel_y & 3) * 4 + (record.texel_x & 3)];
  }
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
  CHECK(matched == score.components);
  return score;
}

size_t CountFormats(const Score& score) {
  size_t count = 0;
  for (const size_t records : score.by_format) {
    count += records != 0;
  }
  return count;
}

/** True when the fixture holds every texel of rows 0 and 1 of a block. */
bool HasFirstTwoRows(const Score& score) {
  for (u32 texel = 0; texel < 8; ++texel) {
    if (!score.by_texel[texel]) {
      return false;
    }
  }
  return true;
}

/**
 * The fetch of a texel of a block, by default in sign mode 0 and fraction number mode.
 *
 * @param signs The sign fields of components x to w, 2 bits each from bit 0.
 */
std::array<u32, 4> FetchTexel(TextureFormat format, const std::array<u32, 4>& words, u32 texel,
                              u32 signs = 0, u32 number_mode = 0,
                              bool zero_highest_bit_32 = false) {
  CPUCodeEmitter e(zero_highest_bit_32);
  TexelFetchRecord record;
  record.fetch[0] = signs << 2 | rex::test::kClampToEdgeWord;
  record.fetch[1] = static_cast<u32>(format);
  record.fetch[3] = rex::test::kIdentitySwizzleWord | number_mode;
  record.texel_x = texel & 3;
  record.texel_y = texel >> 2;
  record.words = words;
  const std::array<u32, 4> result = Fetch(e, record);
  CHECK(!e.IsMisused());
  return result;
}

/** Sets the field of texel t of the 64 bits of a half that start at word first_word. */
void SetField(std::array<u32, 4>& words, u32 first_word, u32 first_bit, u32 bits, u32 texel,
              u32 value) {
  u64 half = u64{words[first_word]} | u64{words[first_word + 1]} << 32;
  const u32 shift = first_bit + texel * bits;
  const u64 mask = ((u64{1} << bits) - 1) << shift;
  half = (half & ~mask) | (u64{value} << shift);
  words[first_word] = static_cast<u32>(half);
  words[first_word + 1] = static_cast<u32>(half >> 32);
}

/** XeGammaToLinear10 of texture_load.hlsli, a 10 bit code to 16ths of a 255th. */
u32 LoadGammaToLinear10(u32 gamma) {
  if (gamma < 384) {
    return gamma < 256 ? gamma : gamma * 2 - 255;
  }
  return (gamma < 768 ? gamma * 4 - 1020 : gamma * 8 - 4080) & 0xFFF;
}

/** XeLinearToUNorm16 of texture_load.hlsli, 16ths of a 255th to a UNORM16 value. */
u32 LoadLinearToUNorm16(u32 linear) {
  const u32 fraction = std::min((linear * 257 + (linear >= 2048 ? 16 : 8)) >> 4, u32{65536});
  return fraction - (fraction > 32768 ? 1 : 0);
}

/**
 * The run-time result of a component of a block format in the gamma sign mode. The load shader
 * (texture_load_blocks.hlsli) writes the linear value to a UNORM8 or UNORM16 texture, and the
 * fetch converts the texture value with a field of 8 (GetTextureConversionBits).
 */
u32 RunTimeGamma(TextureFormat format, u32 channel, u32 number_mode) {
  rex::f32 value;
  bool is_point_sampled = true;
  switch (format) {
    case TextureFormat::k_DXT1:
    case TextureFormat::k_DXT2_3:
    case TextureFormat::k_DXT4_5:
      // XeGammaBytesToLinear.
      value = static_cast<rex::f32>((LoadGammaToLinear10(channel << 2) + 8) >> 4) / 255.0f;
      break;
    case TextureFormat::k_DXT3A_AS_1_1_1_1:
      value = static_cast<rex::f32>(channel * 255) / 255.0f;
      break;
    case TextureFormat::k_DXT1_AS_16_16_16_16:
    case TextureFormat::k_DXT2_3_AS_16_16_16_16:
    case TextureFormat::k_DXT4_5_AS_16_16_16_16:
      // XeExpandComponent.
      value =
          static_cast<rex::f32>(LoadLinearToUNorm16(LoadGammaToLinear10(channel << 2))) / 65535.0f;
      is_point_sampled = false;
      break;
    default: {
      // XePackComponent, of a value in 32nds.
      const u32 interpolated = format == TextureFormat::k_DXT3A ? channel * 32 : channel;
      value = static_cast<rex::f32>(LoadLinearToUNorm16(LoadGammaToLinear10(interpolated >> 3))) /
              65535.0f;
      is_point_sampled = false;
      break;
    }
  }
  const rex::f32 result = number_mode ? rex::gpu::ConvertTextureInteger(value, 8, is_point_sampled)
                                      : rex::gpu::ConvertTextureFraction(value, 8, 7, false);
  return std::bit_cast<u32>(result);
}

}  // namespace

REX_TEST_CASE("T-DXT1 the block steps give the console's DXT color channels", "[gpu]") {
  const Score score = ScoreRecords("T-DXT1.txt", "T-DXT1");
  CHECK(CountFormats(score) == 6);
  CHECK(HasFirstTwoRows(score));
}

REX_TEST_CASE("T-DXT3A the block steps give the console's 4 bit alpha values", "[gpu]") {
  const Score score = ScoreRecords("T-DXT3A.txt", "T-DXT3A");
  CHECK(CountFormats(score) == 4);
  CHECK(HasFirstTwoRows(score));
}

REX_TEST_CASE("T-DXT5A the block steps give the console's DXT4_5 alpha", "[gpu]") {
  const Score score = ScoreRecords("T-DXT5A.txt", "T-DXT5A");
  CHECK(CountFormats(score) == 2);
  CHECK(HasFirstTwoRows(score));
}

REX_TEST_CASE(
    "T-DXN the block steps give the console's interpolated DXN, DXT5A and CTX1 channels in sign "
    "modes 0 and 1",
    "[gpu]") {
  const Score score = ScoreRecords("T-DXN.txt", "T-DXN");
  CHECK(CountFormats(score) == 3);
  CHECK(score.by_sign[0] != 0);
  CHECK(score.by_sign[1] != 0);
  CHECK(HasFirstTwoRows(score));
}

REX_TEST_CASE("Every texel of a block reads the index or value of its own field", "[gpu]") {
  struct Layout {
    TextureFormat format;
    /** The words of a block whose indices are all 0. */
    std::array<u32, 4> words;
    u32 first_word;
    u32 first_bit;
    u32 bits;
  };
  // Endpoints that give a distinct value at every index.
  const std::array<Layout, 6> layouts = {{
      {TextureFormat::k_DXT1, {0x0841F81F, 0, 0, 0}, 0, 32, 2},
      {TextureFormat::k_DXT2_3, {0, 0, 0xF81F0841, 0}, 0, 0, 4},
      {TextureFormat::k_DXT4_5, {0x0000F010, 0, 0xF81F0841, 0}, 0, 16, 3},
      {TextureFormat::k_DXT3A, {0, 0, 0, 0}, 0, 0, 4},
      {TextureFormat::k_DXN, {0, 0, 0x000010F0, 0}, 2, 16, 3},
      {TextureFormat::k_CTX1, {0x10F0F010, 0, 0, 0}, 0, 32, 2},
  }};
  for (const Layout& layout : layouts) {
    for (u32 value = 0; value < (u32{1} << layout.bits); ++value) {
      std::array<u32, 4> at_texel_0 = layout.words;
      SetField(at_texel_0, layout.first_word, layout.first_bit, layout.bits, 0, value);
      const std::array<u32, 4> expected = FetchTexel(layout.format, at_texel_0, 0);
      if (value) {
        CHECK(expected != FetchTexel(layout.format, layout.words, 0));
      }
      for (u32 texel = 1; texel < 16; ++texel) {
        CAPTURE(layout.format, value, texel);
        std::array<u32, 4> words = layout.words;
        SetField(words, layout.first_word, layout.first_bit, layout.bits, texel, value);
        CHECK(FetchTexel(layout.format, words, texel) == expected);
        if (value) {
          // The other texels keep index 0.
          const u32 other = (texel + 1) & 15;
          CHECK(FetchTexel(layout.format, words, other) == FetchTexel(layout.format, words, 0));
        }
      }
    }
  }
}

REX_TEST_CASE(
    "Integer mode of an interpolated channel reads the UNORM16 or SNORM16 value of its fraction "
    "times 255 or 127",
    "[gpu]") {
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  size_t differences = 0;
  for (u32 value = 0; value <= 255 * 32; ++value) {
    const u32 unsigned_fraction = Decoder(msb_emitter).Interpolated(value, 0, 0);
    const u32 unsigned_number =
        static_cast<u32>(std::bit_cast<rex::f32>(unsigned_fraction) * 65536.0f);
    const u32 unorm = unsigned_number - (unsigned_number > 32768 ? 1 : 0);
    const rex::f32 unorm_value = static_cast<rex::f32>(unorm) / 65535.0f;
    const u32 unsigned_expected = std::bit_cast<u32>(unorm_value * 255.0f);

    const rex::f32 signed_fraction =
        std::bit_cast<rex::f32>(Decoder(msb_emitter).Interpolated(value, 1, 0));
    const u32 signed_number =
        std::min(static_cast<u32>(std::abs(signed_fraction) * 16384.0f), u32{16384});
    const u32 snorm_magnitude = 2 * signed_number - (signed_number > 8192 ? 1 : 0);
    const rex::f32 snorm = static_cast<rex::f32>(snorm_magnitude) / 32767.0f;
    const rex::f32 snorm_value = std::max(signed_fraction < 0 ? -snorm : snorm, -1.0f);
    const rex::f32 signed_product = snorm_value * 127.0f;
    const u32 signed_expected = std::bit_cast<u32>(signed_product);

    for (CPUCodeEmitter* e : {&msb_emitter, &firstbit_emitter}) {
      differences += Decoder(*e).Interpolated(value, 0, 1) != unsigned_expected;
      differences += Decoder(*e).Interpolated(value, 3, 1) != unsigned_expected;
      differences += Decoder(*e).Interpolated(value, 1, 1) != signed_expected;
    }
  }
  CHECK(differences == 0);
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
}

REX_TEST_CASE(
    "The biased sign mode of an interpolated channel reads its UNORM16 value as the run-time "
    "conversion does",
    "[gpu]") {
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  size_t differences = 0;
  for (u32 value = 0; value <= 255 * 32; ++value) {
    const u32 unsigned_fraction = Decoder(msb_emitter).Interpolated(value, 0, 0);
    const u32 unsigned_number =
        static_cast<u32>(std::bit_cast<rex::f32>(unsigned_fraction) * 65536.0f);
    const u32 unorm = unsigned_number - (unsigned_number > 32768 ? 1 : 0);
    const rex::f32 unorm_value = static_cast<rex::f32>(unorm) / 65535.0f;
    const rex::f32 fraction = rex::gpu::ConvertTextureFraction(
        rex::gpu::DecodeTextureUnsignedBiased(unorm_value, 7, true, true), 7, 7, false);
    const rex::f32 integer = rex::gpu::ConvertTextureInteger(
        rex::gpu::DecodeTextureUnsignedBiased(unorm_value, 7, false, true), 7, false);
    for (CPUCodeEmitter* e : {&msb_emitter, &firstbit_emitter}) {
      differences += Decoder(*e).Interpolated(value, 2, 0) != std::bit_cast<u32>(fraction);
      differences += Decoder(*e).Interpolated(value, 2, 1) != std::bit_cast<u32>(integer);
    }
  }
  CHECK(differences == 0);
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
}

REX_TEST_CASE(
    "The gamma sign mode of a block format follows the load conversion and the fetch conversion of "
    "the run-time",
    "[gpu]") {
  constexpr TextureFormat kFormats[] = {
      TextureFormat::k_DXT1,
      TextureFormat::k_DXT2_3,
      TextureFormat::k_DXT4_5,
      TextureFormat::k_DXT1_AS_16_16_16_16,
      TextureFormat::k_DXT2_3_AS_16_16_16_16,
      TextureFormat::k_DXT4_5_AS_16_16_16_16,
      TextureFormat::k_DXT3A,
      TextureFormat::k_DXT3A_AS_1_1_1_1,
      TextureFormat::k_DXT5A,
      TextureFormat::k_DXN,
      TextureFormat::k_CTX1,
  };
  std::vector<std::array<u32, 4>> blocks;
  // DXT5A endpoints 192 and 188 at index 2 give 6124 32nds, the linear value 2040 16ths, whose
  // UNORM16 value is 32768.
  std::array<u32, 4> half_block = {192 | 188 << 8, 0, 0, 0};
  for (u32 texel = 0; texel < 16; ++texel) {
    SetField(half_block, 0, 16, 3, texel, 2);
  }
  blocks.push_back(half_block);
  u32 state = 0x2545F491;
  for (u32 block = 0; block < 96; ++block) {
    std::array<u32, 4> words;
    for (u32& word : words) {
      state = state * 1664525 + 1013904223;
      word = state;
    }
    blocks.push_back(words);
  }
  size_t compared = 0;
  size_t differences = 0;
  for (const TextureFormat format : kFormats) {
    const fetch::TextureFormatRow& row = fetch::kTextureFormatRows[static_cast<u32>(format)];
    for (const std::array<u32, 4>& words : blocks) {
      for (u32 texel = 0; texel < 16; ++texel) {
        std::array<u32, 4> expected[2];
        for (u32 component = 0; component < 4; ++component) {
          CPUCodeEmitter e;
          const u32 channel = fetch::BlockDecodeCodeEmitter(e).Channel(
              row.decode_class, words, texel, component, row.components[component].width);
          CHECK(!e.IsMisused());
          for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
            expected[number_mode][component] = RunTimeGamma(format, channel, number_mode);
          }
        }
        for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
          for (const bool zero_highest_bit_32 : {false, true}) {
            const std::array<u32, 4> result =
                FetchTexel(format, words, texel, 0xFF, number_mode, zero_highest_bit_32);
            if (result != expected[number_mode]) {
              UNSCOPED_INFO("format "
                            << static_cast<u32>(format) << " texel " << texel << " number mode "
                            << number_mode << std::hex << " gives " << result[0] << " " << result[1]
                            << " " << result[2] << " " << result[3] << " run-time "
                            << expected[number_mode][0] << " " << expected[number_mode][1] << " "
                            << expected[number_mode][2] << " " << expected[number_mode][3]);
              ++differences;
            }
            ++compared;
          }
        }
      }
    }
  }
  CHECK(compared == std::size(kFormats) * 97 * 16 * 4);
  CHECK(differences == 0);
}
