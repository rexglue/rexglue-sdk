/**
 * @file        tests/unit/gpu/texture_decode_code_test.cpp
 * @brief       The shader code steps of the texel decode of a texture fetch against console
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
#include <bit>
#include <cstddef>
#include <ios>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "cpu_code_emitter.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_tap_code.h"
#include "texel_fetch_records.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::f32;
using rex::u32;
using rex::test::CPUCodeEmitter;
using rex::test::TexelFetchRecord;
using rex::xenos::TextureFormat;
namespace fetch = rex::gpu::fetch;
using Decoder = fetch::TexelDecodeCodeEmitter<CPUCodeEmitter>;

/** The texel count along x of the texture that a record is fetched from. */
constexpr u32 kWidth = 64;

constexpr u32 kOne = 0x3F800000;
constexpr u32 kMinusOne = 0xBF800000;

/** The result of the fetch of a record by the steps, from the fields of its fetch constant. */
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
  const auto tap =
      tap_index.Index(record.texel_x, kWidth, read(fetch::kTextureClampModeFields[0]), false);
  const auto unit = tap_index.Unit(tap.index, row.unit_shift_x);
  Decoder decoder(e);
  std::array<Decoder::ChannelField, 4> fields;
  for (size_t component = 0; component < 4; ++component) {
    const fetch::TextureFormatChannel& field = row.components[component];
    fields[component] = {field.word, field.offset, field.width, field.grid};
  }
  const u32 position_offset =
      decoder.PositionOffset(unit.position, row.position_shift, row.position_flip);
  const std::array<u32, 4> signs = read_all(fetch::kTextureSignFields);
  const std::array<u32, 4> decoded =
      decoder.Decode(row.decode_class, record.words, fields, static_cast<u32>(row.gamma_curve),
                     position_offset, signs, read(fetch::kTextureNumberModeField));
  const std::array<u32, 4> swizzle = read_all(fetch::kTextureSwizzleFields);
  return decoder.Result(decoded, tap.is_border, read(fetch::kTextureBorderFields[0]),
                        read(fetch::kTextureBorderFields[1]),
                        read(fetch::kTextureExponentBiasField), swizzle);
}

/** What a fixture was scored on. */
struct Score {
  size_t records = 0;
  size_t components = 0;
  /** The records of each format. */
  std::array<size_t, 64> by_format = {};
  /** The records with each sign mode in component x, in fraction and in integer number mode. */
  std::array<std::array<size_t, 4>, 2> by_mode = {};
  size_t border_records = 0;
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
    ++score.by_mode[record.GetNumberMode()][record.GetSign(0)];
    score.border_records += record.texel_x > 0x7FFFFFFF;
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

/** The decode of the first component of a texel of one word under one sign and number mode. */
u32 DecodeX(TextureFormat format, u32 word, u32 sign, u32 number_mode, u32 texel_x = 0) {
  CPUCodeEmitter e;
  TexelFetchRecord record;
  record.fetch[0] = sign << 2 | rex::test::kClampToEdgeWord;
  record.fetch[1] = static_cast<u32>(format);
  record.fetch[3] = rex::test::kIdentitySwizzleWord | number_mode;
  record.texel_x = texel_x;
  record.words[0] = word;
  const u32 result = Fetch(e, record)[0];
  CHECK(!e.IsMisused());
  return result;
}

}  // namespace

REX_TEST_CASE("T-BIASED the decode steps give the console's biased 8 bit channels", "[gpu]") {
  const Score score = ScoreRecords("T-BIASED.txt", "T-BIASED");
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_8_8_8_8)] == score.records);
}

REX_TEST_CASE("T-INTEGER the decode steps give the console's integer number mode", "[gpu]") {
  const Score score = ScoreRecords("T-INTEGER.txt", "T-INTEGER");
  CHECK(CountFormats(score) == 24);
  for (u32 sign = 0; sign < 3; ++sign) {
    CHECK(score.by_mode[1][sign] != 0);
  }
}

REX_TEST_CASE(
    "T-WIDEGRID the decode steps give the console's fractions of channels of 10 bits and more",
    "[gpu]") {
  const Score score = ScoreRecords("T-WIDEGRID.txt", "T-WIDEGRID");
  CHECK(CountFormats(score) == 10);
  for (u32 sign = 0; sign < 3; ++sign) {
    CHECK(score.by_mode[0][sign] != 0);
  }
}

REX_TEST_CASE("T-REPEAT the decode steps fill four components from fewer channels as the console",
              "[gpu]") {
  const Score score = ScoreRecords("T-REPEAT.txt", "T-REPEAT");
  CHECK(CountFormats(score) == 21);
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_Cr_Y1_Cb_Y0_REP)] != 0);
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_Y1_Cr_Y0_Cb_REP)] != 0);
}

REX_TEST_CASE("T-RGRG the decode steps read a 32_32_FLOAT texel as x y x y", "[gpu]") {
  const Score score = ScoreRecords("T-RGRG.txt", "T-RGRG");
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_32_32_FLOAT)] == score.records);
}

REX_TEST_CASE("T-EXPAND the decode steps give the console's EXPAND channels", "[gpu]") {
  const Score score = ScoreRecords("T-EXPAND.txt", "T-EXPAND");
  CHECK(CountFormats(score) == 3);
  for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
    for (u32 sign = 0; sign < 3; ++sign) {
      CHECK(score.by_mode[number_mode][sign] != 0);
    }
  }
}

REX_TEST_CASE("T-HALF the decode steps give the console's float16 channels", "[gpu]") {
  const Score score = ScoreRecords("T-HALF.txt", "T-HALF");
  CHECK(CountFormats(score) == 3);
}

REX_TEST_CASE(
    "T-SIGNFLOAT the decode steps leave float16 channels alone in every sign and number mode",
    "[gpu]") {
  const Score score = ScoreRecords("T-SIGNFLOAT.txt", "T-SIGNFLOAT");
  CHECK(CountFormats(score) == 3);
  for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
    for (u32 sign = 0; sign < 3; ++sign) {
      CHECK(score.by_mode[number_mode][sign] != 0);
    }
  }
}

REX_TEST_CASE("T-EXPADD the result steps add the exponent bias to the exponent field", "[gpu]") {
  const Score score = ScoreRecords("T-EXPADD.txt", "T-EXPADD");
  CHECK(CountFormats(score) == 3);
}

REX_TEST_CASE(
    "T-EXPSWZ the result steps apply the exponent bias before the swizzle and to the border",
    "[gpu]") {
  const Score score = ScoreRecords("T-EXPSWZ.txt", "T-EXPSWZ");
  CHECK(score.border_records != 0);
  CHECK(score.border_records != score.records);
}

REX_TEST_CASE("T-FRAC8 the decode steps give the console's fractions on the grid of each channel",
              "[gpu]") {
  const Score score = ScoreRecords("T-FRAC8.txt", "T-FRAC8");
  CHECK(CountFormats(score) == 8);
  for (u32 sign = 0; sign < 3; ++sign) {
    CHECK(score.by_mode[0][sign] != 0);
  }
}

REX_TEST_CASE("T-FRAC4 the decode steps widen a 4 bit channel to 8 bits in fraction number mode",
              "[gpu]") {
  const Score score = ScoreRecords("T-FRAC4.txt", "T-FRAC4");
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_4_4_4_4)] == score.records);
  for (u32 sign = 0; sign < 3; ++sign) {
    CHECK(score.by_mode[0][sign] != 0);
  }
}

REX_TEST_CASE(
    "T-NOHOST the decode steps read the texels that share a word and the formats with no host "
    "format",
    "[gpu]") {
  const Score score = ScoreRecords("T-NOHOST.txt", "T-NOHOST");
  CHECK(CountFormats(score) == 8);
  CHECK(score.by_mode[0][3] != 0);
  CHECK(score.by_mode[1][3] != 0);
}

REX_TEST_CASE("T-GAMMA8 the decode steps give the console's 8 bit gamma curve", "[gpu]") {
  const Score score = ScoreRecords("T-GAMMA8.txt", "T-GAMMA8");
  CHECK(CountFormats(score) == 6);
  CHECK(score.by_mode[0][3] != 0);
  CHECK(score.by_mode[1][3] != 0);
}

REX_TEST_CASE("T-GAMMA1010 the decode steps read the bytes of a 2_10_10_10 texel in gamma mode",
              "[gpu]") {
  const Score score = ScoreRecords("T-GAMMA1010.txt", "T-GAMMA1010");
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_2_10_10_10)] == score.records);
  CHECK(score.by_mode[0][3] != 0);
  CHECK(score.by_mode[1][3] != 0);
}

REX_TEST_CASE("T-GAMMA16 the decode steps give the console's gamma of 16 bit channels", "[gpu]") {
  const Score score = ScoreRecords("T-GAMMA16.txt", "T-GAMMA16");
  CHECK(CountFormats(score) == 2);
  CHECK(score.by_mode[0][3] != 0);
  CHECK(score.by_mode[1][3] != 0);
}

REX_TEST_CASE("T-GAMMA64 the decode steps give the console's gamma curve of 16 bit units",
              "[gpu]") {
  const Score score = ScoreRecords("T-GAMMA64.txt", "T-GAMMA64");
  CHECK(score.by_format[static_cast<u32>(TextureFormat::k_16_16_16_16)] == score.records);
  CHECK(score.by_mode[0][3] != 0);
  CHECK(score.by_mode[1][3] != 0);
}

REX_TEST_CASE("T-GAMMAFLOAT the decode steps take the gamma curve of the stored bits of a float",
              "[gpu]") {
  const Score score = ScoreRecords("T-GAMMAFLOAT.txt", "T-GAMMAFLOAT");
  CHECK(CountFormats(score) == 6);
  CHECK(score.by_mode[0][3] != 0);
  CHECK(score.by_mode[1][3] != 0);
}

REX_TEST_CASE("T-VIDEO the decode steps read the channels of a texel of a video format", "[gpu]") {
  const Score score = ScoreRecords("T-VIDEO.txt", "T-VIDEO");
  CHECK(CountFormats(score) == 2);
  for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
    for (u32 sign = 0; sign < 4; ++sign) {
      CHECK(score.by_mode[number_mode][sign] != 0);
    }
  }
}

REX_TEST_CASE("T-MPEG the decode steps clamp MPEG channels and read their gamma bytes", "[gpu]") {
  const Score score = ScoreRecords("T-MPEG.txt", "T-MPEG");
  CHECK(CountFormats(score) == 4);
  for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
    for (u32 sign = 0; sign < 4; ++sign) {
      CHECK(score.by_mode[number_mode][sign] != 0);
    }
  }
}

REX_TEST_CASE("The 24 bit float decode steps give Float20e4To32 for every exponent", "[gpu]") {
  CPUCodeEmitter msb_emitter(false);
  CPUCodeEmitter firstbit_emitter(true);
  size_t differences = 0;
  const auto check = [&](u32 value) {
    const u32 expected = std::bit_cast<u32>(rex::xenos::Float20e4To32(value));
    differences += Decoder(msb_emitter).DepthFloat(value) != expected;
    differences += Decoder(firstbit_emitter).DepthFloat(value) != expected;
  };
  for (u32 value = 0; value < 0x1000000; value += 251) {
    check(value);
  }
  for (u32 bit = 0; bit < 24; ++bit) {
    check(u32{1} << bit);
    check((u32{1} << bit) - 1);
  }
  check(0xFFFFFF);
  CHECK(differences == 0);
  CHECK(!msb_emitter.IsMisused());
  CHECK(!firstbit_emitter.IsMisused());
  for (u32 sign = 0; sign < 4; ++sign) {
    for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
      CAPTURE(sign, number_mode);
      CHECK(DecodeX(TextureFormat::k_24_8_FLOAT, 0x123456FF, sign, number_mode) ==
            std::bit_cast<u32>(rex::xenos::Float20e4To32(0x123456)));
    }
  }
}

REX_TEST_CASE(
    "A 1 bit channel reads as 0 or 1, and as the byte 0 or 255 with a sign in fraction "
    "mode",
    "[gpu]") {
  constexpr u32 kSignedByte = 0xBC010000;
  CHECK(DecodeX(TextureFormat::k_1, 0, 0, 0) == 0);
  CHECK(DecodeX(TextureFormat::k_1, 1, 0, 0) == kOne);
  CHECK(DecodeX(TextureFormat::k_1, 0, 1, 0) == 0);
  CHECK(DecodeX(TextureFormat::k_1, 1, 1, 0) == kSignedByte);
  CHECK(DecodeX(TextureFormat::k_1, 0, 2, 0) == kMinusOne);
  CHECK(DecodeX(TextureFormat::k_1, 1, 2, 0) == kOne);
  CHECK(DecodeX(TextureFormat::k_1, 1, 0, 1) == kOne);
  CHECK(DecodeX(TextureFormat::k_1, 1, 1, 1) == kMinusOne);
  CHECK(DecodeX(TextureFormat::k_1, 0, 2, 1) == kMinusOne);
  CHECK(DecodeX(TextureFormat::k_1, 1, 2, 1) == 0);
}

REX_TEST_CASE("k_1 reads bit x of its word and k_1_REVERSE the bits of each byte from the top",
              "[gpu]") {
  for (u32 texel_x = 0; texel_x < 64; ++texel_x) {
    CAPTURE(texel_x);
    const u32 bit = texel_x & 31;
    const u32 reversed_bit = (bit & 24) + 7 - (bit & 7);
    CHECK(DecodeX(TextureFormat::k_1, u32{1} << bit, 0, 0, texel_x) == kOne);
    CHECK(DecodeX(TextureFormat::k_1, ~(u32{1} << bit), 0, 0, texel_x) == 0);
    CHECK(DecodeX(TextureFormat::k_1_REVERSE, u32{1} << reversed_bit, 0, 0, texel_x) == kOne);
    CHECK(DecodeX(TextureFormat::k_1_REVERSE, ~(u32{1} << reversed_bit), 0, 0, texel_x) == 0);
  }
}

REX_TEST_CASE("k_32_32_32_FLOAT reads x y z z and never the fourth word", "[gpu]") {
  CPUCodeEmitter e;
  TexelFetchRecord record;
  record.fetch[0] = rex::test::kClampToEdgeWord;
  record.fetch[1] = static_cast<u32>(TextureFormat::k_32_32_32_FLOAT);
  record.fetch[3] = rex::test::kIdentitySwizzleWord;
  record.words = {0x7FC12345, 0x00000001, 0xFF800000, 0x3F800000};
  CHECK(Fetch(e, record) == std::array<u32, 4>{0x7FC12345, 0x00000001, 0xFF800000, 0xFF800000});
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("The gamma sign mode reads as the unsigned sign mode in a format with no curve",
              "[gpu]") {
  for (const TextureFormat format :
       {TextureFormat::k_16_EXPAND, TextureFormat::k_16_16_EXPAND, TextureFormat::k_24_8_FLOAT}) {
    for (u32 number_mode = 0; number_mode < 2; ++number_mode) {
      CAPTURE(format, number_mode);
      CHECK(DecodeX(format, 0x9C3A71E5, 3, number_mode) ==
            DecodeX(format, 0x9C3A71E5, 0, number_mode));
    }
  }
}

REX_TEST_CASE("The swizzle steps pick a component, 0 for selector 4 and 1 for selector 5",
              "[gpu]") {
  CPUCodeEmitter e;
  const std::array<u32, 4> components = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
  for (u32 selector = 0; selector < 4; ++selector) {
    CHECK(fetch::EmitTextureSwizzle<CPUCodeEmitter>(e, components, selector) ==
          components[selector]);
  }
  CHECK(fetch::EmitTextureSwizzle<CPUCodeEmitter>(e, components, 4) == 0);
  CHECK(fetch::EmitTextureSwizzle<CPUCodeEmitter>(e, components, 5) == kOne);
  CHECK(fetch::EmitTextureSwizzle<CPUCodeEmitter>(e, components, 6) == 0);
  CHECK(fetch::EmitTextureSwizzle<CPUCodeEmitter>(e, components, 7) == 0);
  CHECK(!e.IsMisused());
}

REX_TEST_CASE("A border tap of a point fetch reads the border color with the exponent bias",
              "[gpu]") {
  // The results of the channel values 16 and 128, and of 128 with an exponent bias of 2.
  constexpr u32 kSixteen = 0x3D808000;
  constexpr u32 kHalf = 0x3F008100;
  constexpr u32 kHalfTimesFour = 0x40008100;
  CPUCodeEmitter e;
  TexelFetchRecord record;
  // Clamp mode 6 along x, and a texel outside the texture.
  record.fetch[0] = 6 << 10;
  record.fetch[1] = static_cast<u32>(TextureFormat::k_32_FLOAT);
  record.fetch[3] = rex::test::kIdentitySwizzleWord;
  record.texel_x = 0xFFFFFFFF;
  record.words[0] = 0x12345678;
  CHECK(Fetch(e, record) == std::array<u32, 4>{0, 0, 0, 0});
  record.fetch[5] = 4;
  CHECK(Fetch(e, record) == std::array<u32, 4>{0, 0, 0, kOne});
  record.fetch[5] = 2;
  CHECK(Fetch(e, record) == std::array<u32, 4>{kHalf, kSixteen, kHalf, 0});
  record.fetch[5] = 3;
  CHECK(Fetch(e, record) == std::array<u32, 4>{kSixteen, kHalf, kHalf, 0});
  record.fetch[5] = 2;
  record.fetch[3] |= 2 << 13;
  CHECK(Fetch(e, record)[0] == kHalfTimesFour);
  record.texel_x = 0;
  record.fetch[3] = rex::test::kIdentitySwizzleWord;
  CHECK(Fetch(e, record) == std::array<u32, 4>{0x12345678, 0x12345678, 0x12345678, 0x12345678});
  CHECK(!e.IsMisused());
}

REX_TEST_CASE(
    "The gamma sign mode of a format with no console record follows the load conversion of the "
    "run-time",
    "[gpu]") {
  const auto decode = [](TextureFormat format, u32 word, u32 number_mode) {
    CPUCodeEmitter e;
    TexelFetchRecord record;
    record.fetch[0] = 0xFF << 2 | rex::test::kClampToEdgeWord;
    record.fetch[1] = static_cast<u32>(format);
    record.fetch[3] = rex::test::kIdentitySwizzleWord | number_mode;
    record.words[0] = word;
    const std::array<u32, 4> result = Fetch(e, record);
    CHECK(!e.IsMisused());
    return result;
  };
  // A 5 bit channel expands to a byte and takes the 8 bit curve.
  CHECK(decode(TextureFormat::k_5_6_5, 0x13, 0)[0] == 0x3EB8B800);
  CHECK(decode(TextureFormat::k_5_6_5, 0x13, 1)[0] == 0x42B80000);
  CHECK(decode(TextureFormat::k_4_4_4_4, 0xA, 0)[0] == 0x3ED4D400);
  // The AS_16_16_16_16 formats keep 16 bits of the linear value.
  CHECK(decode(TextureFormat::k_8_8_8_8_AS_16_16_16_16, 0xC3, 0)[0] == 0x3F078800);
  const std::array<u32, 4> wide =
      decode(TextureFormat::k_2_10_10_10_AS_16_16_16_16, 0x2F1 | UINT32_C(2) << 30, 0);
  CHECK(wide[0] == 0x3EF8F800);
  CHECK(wide[3] == 0x3ED55400);
  CHECK(decode(TextureFormat::k_10_11_11_AS_16_16_16_16, 0x5A3, 0)[0] == 0x3EE92800);
  // Bytes 1 to 3 of a 24 or 32 bit channel, or both halves of a 32_32 channel, give the result.
  for (const TextureFormat format : {TextureFormat::k_24_8, TextureFormat::k_32}) {
    CAPTURE(format);
    CHECK(decode(format, 0x9C3A71E5, 0)[0] == 0x3EB8D600);
    CHECK(decode(format, 0x9C3A71E5, 1)[0] == 0x42B81D2A);
  }
  CHECK(decode(TextureFormat::k_32_32, 0x9C3A71E5, 0)[0] == 0x3EB93800);
  CHECK(decode(TextureFormat::k_32_32, 0x9C3A71E5, 1)[0] == 0x42B87EC8);
  // Integer number mode of an AS_16_16_16_16 format reads the UNORM16 value times 255.
  CHECK(decode(TextureFormat::k_8_8_8_8_AS_16_16_16_16, 0xC3, 1)[0] == 0x43070000);
  CHECK(decode(TextureFormat::k_10_11_11_AS_16_16_16_16, 0x5A3, 1)[0] == 0x42E83FC0);
  // A field of 10_11_11 or 11_11_10 reads the byte that holds its lowest bit after the curve.
  CHECK(decode(TextureFormat::k_10_11_11, 0x9C3A71E5, 0) ==
        std::array<u32, 4>{0x3F4B1963, 0x3E441883, 0x3D703C0F, 0x3F4B1963});
  CHECK(decode(TextureFormat::k_10_11_11, 0x9C3A71E5, 1) ==
        std::array<u32, 4>{0x434B0000, 0x42440000, 0x41700000, 0x434B0000});
  CHECK(decode(TextureFormat::k_11_11_10, 0x9C3A71E5, 0) ==
        std::array<u32, 4>{0x3F4B32CD, 0x3E441883, 0x3D701E04, 0x3F4B32CD});
  CHECK(decode(TextureFormat::k_11_11_10, 0x9C3A71E5, 1) ==
        std::array<u32, 4>{0x434B0000, 0x42440000, 0x41700000, 0x434B0000});
}
