/**
 * @file        tests/unit/gpu/texture_fixed_conversion_test.cpp
 * @brief       Fixed-point texture fetch results converted to the values the console returns.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/texture.h>

#include "console_records.h"
#include "gpu/xenos/texture_fixed_conversion.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::xenos::TextureFormat;
using rex::xenos::TextureSign;

constexpr u32 kFraction = rex::gpu::kTextureConversionFractionBit;
constexpr u32 kSnap = rex::gpu::kTextureConversionSnapBit;
constexpr u32 kPointSampled = rex::gpu::kTextureConversionPointSampledBit;

/** Signs after the swizzle, X in the low bits. */
constexpr rex::u8 Signs(TextureSign x, TextureSign y, TextureSign z, TextureSign w) {
  return static_cast<rex::u8>(std::to_underlying(x) | (std::to_underlying(y) << 2) |
                              (std::to_underlying(z) << 4) | (std::to_underlying(w) << 6));
}

constexpr rex::u8 kUnsigned = Signs(TextureSign::kUnsigned, TextureSign::kUnsigned,
                                    TextureSign::kUnsigned, TextureSign::kUnsigned);

rex::xenos::TextureFetch MakeFetch(TextureFormat format, bool point_sampled, u32 num_format = 0,
                                   u32 swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA) {
  rex::xenos::TextureFetch fetch{};
  fetch.format = format;
  fetch.num_format = num_format;
  fetch.swizzle = swizzle;
  const auto filter =
      point_sampled ? rex::xenos::TextureFilter::kPoint : rex::xenos::TextureFilter::kLinear;
  fetch.mag_filter = filter;
  fetch.min_filter = filter;
  fetch.mip_filter = point_sampled ? rex::xenos::TextureFilter::kBaseMap : filter;
  fetch.aniso_filter = rex::xenos::AnisoFilter::kDisabled;
  return fetch;
}

constexpr rex::u8 AllSigns(TextureSign sign) {
  return Signs(sign, sign, sign, sign);
}

constexpr u32 Fields(u32 x, u32 y, u32 z, u32 w) {
  return x | (y << 6) | (z << 12) | (w << 18);
}

constexpr u32 MinField(u32 field) {
  return field << rex::gpu::kTextureConversionMinFieldShift;
}

/** The first component that a shader returns for a host sample. */
f32 Convert(TextureFormat format, TextureSign sign, f32 sample, bool point_sampled,
            u32 num_format = 0) {
  const u32 bits = rex::gpu::GetTextureConversionBits(MakeFetch(format, point_sampled, num_format),
                                                      AllSigns(sign));
  const u32 field = bits & rex::gpu::kTextureConversionFieldMask;
  if (sign == TextureSign::kUnsignedBiased) {
    sample = rex::gpu::DecodeTextureUnsignedBiased(sample, field, (bits & kFraction) != 0,
                                                   point_sampled);
  } else if (sign == TextureSign::kGamma) {
    sample = rex::gpu::ConvertTextureGamma(sample, point_sampled);
  }
  if (!(bits & kFraction)) {
    return rex::gpu::ConvertTextureInteger(sample, field, point_sampled);
  }
  return rex::gpu::ConvertTextureFraction(
      sample, field, bits >> rex::gpu::kTextureConversionMinFieldShift, (bits & kSnap) != 0);
}

/** The host's sample of an n of w bits, n / (2^w - 1). */
f32 Unorm(u32 n, u32 width) {
  return static_cast<f32>(n) / static_cast<f32>((UINT32_C(1) << width) - 1);
}

}  // namespace

REX_TEST_CASE("Point sampled fetch constants have point filters, no mip blending and no aniso",
              "[gpu]") {
  rex::xenos::TextureFetch fetch = MakeFetch(TextureFormat::k_8_8_8_8, true);
  CHECK(rex::gpu::IsTextureFetchPointSampled(fetch));
  fetch.mip_filter = rex::xenos::TextureFilter::kPoint;
  CHECK(rex::gpu::IsTextureFetchPointSampled(fetch));
  fetch.mip_filter = rex::xenos::TextureFilter::kLinear;
  CHECK_FALSE(rex::gpu::IsTextureFetchPointSampled(fetch));
  fetch = MakeFetch(TextureFormat::k_8_8_8_8, true);
  fetch.aniso_filter = rex::xenos::AnisoFilter::kMax21;
  CHECK_FALSE(rex::gpu::IsTextureFetchPointSampled(fetch));
  fetch = MakeFetch(TextureFormat::k_8_8_8_8, true);
  fetch.min_filter = rex::xenos::TextureFilter::kLinear;
  CHECK_FALSE(rex::gpu::IsTextureFetchPointSampled(fetch));
}

REX_TEST_CASE("The packed conversion of fractions", "[gpu]") {
  using rex::gpu::GetTextureConversionBits;
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, false), kUnsigned) ==
        (Fields(8, 8, 8, 8) | kFraction | MinField(7)));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, true), kUnsigned) ==
        (Fields(8, 8, 8, 8) | kFraction | kPointSampled | MinField(7)));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_5_6_5, false), kUnsigned) ==
        (Fields(8, 8, 8, 8) | kFraction | MinField(7)));
  // W reads red.
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_6_5_5, true), kUnsigned) ==
        (Fields(5, 5, 6, 5) | kFraction | kSnap | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_4_4_4_4, true), kUnsigned) ==
        (Fields(8, 8, 8, 8) | kFraction | kSnap | kPointSampled | MinField(7)));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_1_5_5_5, true), kUnsigned) ==
        (Fields(5, 5, 5, 8) | kFraction | kSnap | kPointSampled));
  // Not rounded.
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, true), kUnsigned) ==
        (Fields(10, 10, 10, 8) | kFraction | kSnap | kPointSampled | MinField(20)));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, false), kUnsigned) ==
        (Fields(10, 10, 10, 8) | kFraction | MinField(20)));
  // Twice the bits.
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10_AS_16_16_16_16, true),
                                 AllSigns(TextureSign::kSigned)) ==
        (Fields(9, 9, 9, 1) | kFraction | kSnap | kPointSampled | MinField(7)));
  // Gamma has the steps of the whole field, or 16 bits if expanded.
  for (const auto& [format, bits] : std::initializer_list<std::pair<TextureFormat, u32>>{
           {TextureFormat::k_2_10_10_10, Fields(10, 10, 10, 8) | kSnap | MinField(20)},
           {TextureFormat::k_2_10_10_10_AS_16_16_16_16, Fields(8, 8, 8, 8) | MinField(7)}}) {
    rex::xenos::TextureFetch fetch = MakeFetch(format, true);
    fetch.sign_x = fetch.sign_y = fetch.sign_z = fetch.sign_w = TextureSign::kGamma;
    CHECK((GetTextureConversionBits(fetch, AllSigns(TextureSign::kGamma)) & ~kPointSampled) ==
          (bits | kFraction));
  }
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_16_16, false), kUnsigned) ==
        (Fields(16, 16, 16, 16) | kFraction | MinField(7)));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, false),
                                 Signs(TextureSign::kSigned, TextureSign::kUnsignedBiased,
                                       TextureSign::kGamma, TextureSign::kUnsigned)) ==
        (Fields(7, 7, 8, 8) | kFraction | MinField(7)));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_16, false),
                                 AllSigns(TextureSign::kSigned)) ==
        (Fields(15, 15, 15, 15) | kFraction | MinField(20)));
  // 0 and 1 of the swizzle stay.
  CHECK(GetTextureConversionBits(
            MakeFetch(TextureFormat::k_8_8_8_8, false, 0, REXGPU_SWIZZLE(R, 0, 1, A)),
            AllSigns(TextureSign::kSigned)) == (Fields(7, 20, 20, 7) | kFraction | MinField(7)));
}

REX_TEST_CASE("The exponent bias of 32-bit float textures is added", "[gpu]") {
  for (const auto& [format, is_added] : std::initializer_list<std::pair<TextureFormat, bool>>{
           {TextureFormat::k_32_FLOAT, true},
           {TextureFormat::k_32_32_FLOAT, true},
           {TextureFormat::k_32_32_32_32_FLOAT, true},
           {TextureFormat::k_16_16_16_16_FLOAT, false},
           {TextureFormat::k_2_10_10_10, false},
           {TextureFormat::k_16_16, false}}) {
    for (u32 num_format : {0u, 1u}) {
      rex::xenos::TextureFetch fetch = MakeFetch(format, true, num_format);
      const auto adds_exponent = [&]() {
        return (rex::gpu::GetTextureConversionBits(fetch, kUnsigned) &
                rex::gpu::kTextureConversionAddExponentMask) ==
               rex::gpu::kTextureConversionAddExponentBit;
      };
      CAPTURE(static_cast<int>(format), num_format);
      CHECK_FALSE(adds_exponent());
      fetch.exp_adjust = -3;
      CHECK(adds_exponent() == is_added);
    }
  }
}

REX_TEST_CASE("The packed conversion of integers and floats", "[gpu]") {
  using rex::gpu::GetTextureConversionBits;
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, true, 1),
                                 Signs(TextureSign::kUnsigned, TextureSign::kSigned,
                                       TextureSign::kUnsignedBiased, TextureSign::kGamma)) ==
        (Fields(8, 7, 7, 8) | kPointSampled));
  // Z reads red and W green.
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_16_16, false, 1), kUnsigned) ==
        Fields(16, 16, 16, 16));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_1_5_5_5, false, 1),
                                 Signs(TextureSign::kUnsigned, TextureSign::kUnsigned,
                                       TextureSign::kUnsigned, TextureSign::kUnsignedBiased)) ==
        Fields(5, 5, 5, 0));
  CHECK(GetTextureConversionBits(
            MakeFetch(TextureFormat::k_8_8_8_8, false, 1, REXGPU_SWIZZLE(R, 0, 1, A)), kUnsigned) ==
        Fields(8, 1, 1, 8));
  // Compressed, video and 32-bit formats have the widths of what they decode to.
  for (const TextureFormat format : {TextureFormat::k_DXT1, TextureFormat::k_DXT4_5,
                                     TextureFormat::k_DXN, TextureFormat::k_Cr_Y1_Cb_Y0_REP}) {
    CAPTURE(std::to_underlying(format));
    CHECK(GetTextureConversionBits(MakeFetch(format, false, 1), kUnsigned) == Fields(8, 8, 8, 8));
  }
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_24_8, false, 1), kUnsigned) ==
        Fields(24, 24, 24, 24));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_32_32, false, 1), kUnsigned) ==
        Fields(32, 32, 32, 32));
  // Only the point sampling of floats.
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_32_FLOAT, true), kUnsigned) ==
        kPointSampled);
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_16_16_FLOAT, false, 1), kUnsigned) ==
        0);
}

REX_TEST_CASE("A component takes the sign of the fetch constant that the console reads for it",
              "[gpu]") {
  using enum TextureFormat;
  // Unsigned, signed, unsigned biased and gamma for X to W, whose values are the field numbers.
  constexpr u8 kXYZW = 0b11'10'01'00;
  constexpr u8 kXYXY = 0b01'00'01'00;
  constexpr u8 kXXXX = 0b00'00'00'00;
  constexpr u8 kXYZX = 0b00'10'01'00;
  constexpr std::pair<TextureFormat, u8> kSigns[] = {
      {k_16, kXYXY},
      {k_16_INTERLACED, kXYXY},
      {k_16_16, kXYXY},
      {k_16_16_EXPAND, kXYXY},
      {k_32_32, kXYXY},
      {k_16_MPEG, kXYXY},
      {k_16_16_MPEG, kXYXY},
      {k_16_MPEG_INTERLACED, kXYXY},
      {k_DXN, kXYXY},
      {k_16_16_MPEG_INTERLACED, kXYXY},
      {k_DXT3A, kXYXY},
      {k_DXT5A, kXYXY},
      {k_CTX1, kXYXY},
      {k_24_8, kXXXX},
      {k_16_EXPAND, kXXXX},
      {k_32, kXXXX},
      {k_10_11_11, kXYZX},
      {k_11_11_10, kXYZX},
      {k_8, kXYZW},
      {k_8_8, kXYZW},
      {k_5_6_5, kXYZW},
      {k_6_5_5, kXYZW},
      {k_1_5_5_5, kXYZW},
      {k_4_4_4_4, kXYZW},
      {k_8_8_8_8, kXYZW},
      {k_2_10_10_10, kXYZW},
      {k_DXT1, kXYZW},
      {k_DXT4_5, kXYZW},
      {k_16_16_16_16, kXYZW},
      {k_32_32_32_32, kXYZW},
      {k_16_16_16_16_EXPAND, kXYZW},
      {k_10_11_11_AS_16_16_16_16, kXYZW},
      {k_DXT3A_AS_1_1_1_1, kXYZW},
  };
  for (const auto& [format, signs] : kSigns) {
    CAPTURE(static_cast<u32>(format));
    rex::xenos::TextureFetch fetch = MakeFetch(format, true);
    fetch.sign_x = TextureSign::kUnsigned;
    fetch.sign_y = TextureSign::kSigned;
    fetch.sign_z = TextureSign::kUnsignedBiased;
    fetch.sign_w = TextureSign::kGamma;
    fetch.swizzle = 0b011'010'001'000;
    CHECK(rex::xenos::SwizzleSigns(fetch) == signs);
    // W, Z, Y, X.
    fetch.swizzle = 0b000'001'010'011;
    CHECK(rex::xenos::SwizzleSigns(fetch) ==
          static_cast<u8>((signs >> 6) | ((signs >> 2) & 0b11'00) | ((signs & 0b11'00) << 2) |
                          ((signs & 0b11) << 6)));
  }
}

REX_TEST_CASE("Components of a float format that the console converts alike take one sign field",
              "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-FLOATSIGN.txt");
  REQUIRE(records.columns == "format,signs,number_mode,x,y,z,w");
  u32 matched = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const auto record = records.GetRecord(i);
    rex::xenos::TextureFetch fetch =
        MakeFetch(static_cast<TextureFormat>(record[0]), false, record[2]);
    fetch.sign_x = static_cast<TextureSign>(record[1] & 3);
    fetch.sign_y = static_cast<TextureSign>((record[1] >> 2) & 3);
    fetch.sign_z = static_cast<TextureSign>((record[1] >> 4) & 3);
    fetch.sign_w = static_cast<TextureSign>((record[1] >> 6) & 3);
    const auto is_gamma = [&fetch](u32 component) {
      return rex::xenos::GetComponentSign(fetch, component) == TextureSign::kGamma;
    };
    bool is_match = true;
    for (u32 a = 0; a < 4; ++a) {
      for (u32 b = 0; b < a; ++b) {
        const bool is_equal = record[3 + a] == record[3 + b] && record[3 + a] != 0;
        is_match &= !is_equal || is_gamma(a) == is_gamma(b);
      }
    }
    if (!is_match) {
      UNSCOPED_INFO("record " << i);
    }
    matched += static_cast<u32>(is_match);
  }
  CHECK(matched == records.count);
}

REX_TEST_CASE("Floats have no signs", "[gpu]") {
  rex::xenos::TextureFetch fetch = MakeFetch(TextureFormat::k_16_16_FLOAT, true);
  fetch.sign_x = TextureSign::kSigned;
  fetch.sign_y = TextureSign::kUnsignedBiased;
  fetch.sign_z = fetch.sign_w = TextureSign::kGamma;
  CHECK(rex::xenos::SwizzleSigns(fetch) == kUnsigned);
  fetch.format = TextureFormat::k_16_16;
  CHECK(rex::xenos::SwizzleSigns(fetch) == Signs(TextureSign::kSigned, TextureSign::kUnsignedBiased,
                                                 TextureSign::kSigned,
                                                 TextureSign::kUnsignedBiased));
}

REX_TEST_CASE("Unsigned-biased components are signed offset binary", "[gpu]") {
  using rex::gpu::DecodeTextureUnsignedBiased;
  // 128 of 8 bits is 0, where 2u - 1 is 1/255.
  CHECK(DecodeTextureUnsignedBiased(Unorm(128, 8), 7, true, true) == 0.0f);
  CHECK(Unorm(128, 8) * 2.0f - 1.0f == 0.003921628f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(255, 8), 7, true, true) == 1.0f);
  // A normalized num_format clamps 0 and 1 of 8 bits to -1 and rounds the others half up to a
  // multiple of 2^-14.
  CHECK(DecodeTextureUnsignedBiased(Unorm(0, 8), 7, true, true) == -1.0f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(1, 8), 7, true, true) == -1.0f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(64, 8), 7, true, true) == -8257.0f / 16384.0f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(126, 8), 7, true, true) == -258.0f / 16384.0f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(127, 8), 7, true, true) == -129.0f / 16384.0f);
  for (u32 n = 0; n < 256; ++n) {
    CAPTURE(n);
    const double exact = (static_cast<double>(n) - 128.0) / 127.0;
    CHECK(DecodeTextureUnsignedBiased(Unorm(n, 8), 7, true, true) ==
          static_cast<f32>(std::floor(std::max(exact, -1.0) * 16384.0 + 0.5) / 16384.0));
    CHECK(DecodeTextureUnsignedBiased(Unorm(n, 8), 7, false, true) == static_cast<f32>(exact));
  }
  for (u32 width = 2; width <= 10; ++width) {
    if (width == 8) {
      continue;
    }
    const u32 half = UINT32_C(1) << (width - 1);
    for (u32 n = 0; n < (UINT32_C(1) << width); ++n) {
      CAPTURE(width, n);
      const double exact = (static_cast<double>(n) - half) / (half - 1.0);
      CHECK(DecodeTextureUnsignedBiased(Unorm(n, width), width - 1, true, true) ==
            static_cast<f32>(std::max(exact, -1.0)));
      CHECK(DecodeTextureUnsignedBiased(Unorm(n, width), width - 1, false, true) ==
            static_cast<f32>(exact));
    }
  }
  // 1 bit, or no width, keeps 2u - 1.
  CHECK(DecodeTextureUnsignedBiased(0.0f, 0, true, true) == -1.0f);
  CHECK(DecodeTextureUnsignedBiased(1.0f, 0, true, true) == 1.0f);
  // A filtered sample halfway between 64 and 65 of 8 bits decodes between their values.
  const f32 between =
      DecodeTextureUnsignedBiased((Unorm(64, 8) + Unorm(65, 8)) * 0.5f, 7, false, false);
  CHECK(between > DecodeTextureUnsignedBiased(Unorm(64, 8), 7, false, true));
  CHECK(between < DecodeTextureUnsignedBiased(Unorm(65, 8), 7, false, true));
}

REX_TEST_CASE("Fractions of up to 8 bits are rounded to twice their bits", "[gpu]") {
  for (u32 n = 0; n < 256; ++n) {
    CAPTURE(n);
    CHECK(Convert(TextureFormat::k_8, TextureSign::kUnsigned, Unorm(n, 8), true) ==
          static_cast<f32>(std::round(n * 65536.0 / 255.0) / 65536.0));
    CHECK(Convert(TextureFormat::k_8, TextureSign::kUnsignedBiased, Unorm(n, 8), true) ==
          static_cast<f32>(std::max(std::round((n - 128.0) * 16384.0 / 127.0) / 16384.0, -1.0)));
  }
  for (u32 n = 0; n < 32; ++n) {
    CAPTURE(n);
    // As the console and as a host that expands to 8 bits.
    const f32 expected = static_cast<f32>(std::round(n * 1024.0 / 31.0) / 1024.0);
    CHECK(Convert(TextureFormat::k_5_6_5, TextureSign::kUnsigned, Unorm(n, 5), true) == expected);
    CHECK(Convert(TextureFormat::k_5_6_5, TextureSign::kUnsigned, Unorm((n << 3) | (n >> 2), 8),
                  true) == expected);
  }
  CHECK(Convert(TextureFormat::k_5_6_5, TextureSign::kUnsigned, Unorm(31, 5), true) == 1.0f);
  CHECK(Convert(TextureFormat::k_5_6_5, TextureSign::kUnsignedBiased, Unorm(198, 8), true) ==
        137.0f / 256.0f);
  // 4 bits are 8 when signed, 3 of 7 being 54 of 127.
  CHECK(Convert(TextureFormat::k_4_4_4_4, TextureSign::kSigned, 3.0f / 7.0f, true) ==
        6966.0f / 16384.0f);
  // A 6-bit page table mip level of 10 scaled by 4096 / 65: 2^10, where the host's 10 / 63 gives
  // 1025 after the floor.
  const f32 mip_scale = 4096.0f / 65.0f;
  CHECK(std::floor(std::exp2(Unorm(10, 6) * mip_scale)) == 1025.0f);
  // 10 to 16 bits aren't rounded.
  CHECK(Convert(TextureFormat::k_2_10_10_10, TextureSign::kUnsigned, Unorm(341, 10), true) ==
        Unorm(341, 10));
  CHECK(Convert(TextureFormat::k_16, TextureSign::kSigned, 1.0f / 32767.0f, true) ==
        1.0f / 32767.0f);
}

REX_TEST_CASE("The 2-bit channel of 2_10_10_10_AS_16 rounds on the grid of the 10-bit channels",
              "[gpu]") {
  const u32 bits = rex::gpu::GetTextureConversionBits(
      MakeFetch(TextureFormat::k_2_10_10_10_AS_16_16_16_16, true), kUnsigned);
  const u32 field_w =
      (bits >> (3 * rex::gpu::kTextureConversionFieldBits)) & rex::gpu::kTextureConversionFieldMask;
  const f32 expected[] = {0.0f, 349525.0f / 1048576.0f, 699051.0f / 1048576.0f, 1.0f};
  for (u32 n = 0; n < 4; ++n) {
    CAPTURE(n);
    CHECK(rex::gpu::ConvertTextureFraction(Unorm(n, 2), field_w,
                                           bits >> rex::gpu::kTextureConversionMinFieldShift,
                                           (bits & kSnap) != 0) == expected[n]);
  }
}

REX_TEST_CASE("Snapped fractions of 9 to 11 bits round the quotient of the stored value", "[gpu]") {
  // 255 of 511 in a signed 10-bit channel.
  CHECK(std::bit_cast<u32>(Convert(TextureFormat::k_2_10_10_10_AS_16_16_16_16, TextureSign::kSigned,
                                   255.0f / 511.0f, true)) == 1056931712u);
  struct Channel {
    TextureFormat format;
    TextureSign sign;
    int field;
  };
  for (const Channel& channel :
       {Channel{TextureFormat::k_2_10_10_10_AS_16_16_16_16, TextureSign::kSigned, 9},
        Channel{TextureFormat::k_2_10_10_10_AS_16_16_16_16, TextureSign::kUnsigned, 10},
        Channel{TextureFormat::k_10_11_11_AS_16_16_16_16, TextureSign::kSigned, 10},
        Channel{TextureFormat::k_10_11_11_AS_16_16_16_16, TextureSign::kUnsigned, 11}}) {
    const double steps = static_cast<double>((1 << channel.field) - 1);
    const double scale = static_cast<double>(1 << (2 * channel.field));
    for (int stored = channel.sign == TextureSign::kSigned ? -static_cast<int>(steps) : 0;
         stored <= static_cast<int>(steps); ++stored) {
      CAPTURE(channel.field, stored);
      CHECK(Convert(channel.format, channel.sign, static_cast<f32>(stored / steps), true) ==
            static_cast<f32>(std::round(stored * scale / steps) / scale));
    }
  }
}

REX_TEST_CASE("Integers scale to the stored range and round when point sampled", "[gpu]") {
  CHECK(Convert(TextureFormat::k_8, TextureSign::kUnsigned, Unorm(200, 8), true, 1) == 200.0f);
  // Signed 8 bits by 127, the host's -128 being -1.
  CHECK(Convert(TextureFormat::k_8, TextureSign::kSigned, -1.0f, true, 1) == -127.0f);
  for (u32 n : {0u, 1u, 127u, 128u, 255u}) {
    CAPTURE(n);
    CHECK(Convert(TextureFormat::k_8, TextureSign::kUnsignedBiased, Unorm(n, 8), true, 1) ==
          static_cast<f32>(static_cast<int>(n) - 128));
  }
  // Unsigned-biased 1 bit is -1 or 0, and signed, stored as -1 of 127, 0 or -1.
  CHECK(Convert(TextureFormat::k_1, TextureSign::kUnsignedBiased, 0.0f, false, 1) == -1.0f);
  CHECK(Convert(TextureFormat::k_1, TextureSign::kUnsignedBiased, 1.0f, false, 1) == 0.0f);
  CHECK(Convert(TextureFormat::k_1, TextureSign::kSigned, -1.0f / 127.0f, true, 1) == -1.0f);
  // 1 / 31 that a host expanded to 8 / 255 rounds back to 1 only when point sampled.
  CHECK(Convert(TextureFormat::k_5_6_5, TextureSign::kUnsigned, 8.0f / 255.0f, true, 1) == 1.0f);
  CHECK(Convert(TextureFormat::k_5_6_5, TextureSign::kUnsigned, 8.0f / 255.0f, false, 1) ==
        0.972549081f);
}

REX_TEST_CASE("Gamma textures convert to 255ths", "[gpu]") {
  using rex::gpu::ConvertTextureGamma;
  for (u32 n = 0; n < 256; ++n) {
    CAPTURE(n);
    const double linear = n < 64    ? n / 4.0
                          : n < 96  ? (n - 32) / 2.0
                          : n < 192 ? n - 64
                                    : 2.0 * n - 255;
    CHECK(ConvertTextureGamma(Unorm(n, 8), true) ==
          static_cast<f32>(std::floor(linear + 0.5)) / 255.0f);
    CHECK(std::abs(ConvertTextureGamma(Unorm(n, 8), false) - linear / 255.0) < 1.0e-6);
    CHECK(Convert(TextureFormat::k_8, TextureSign::kGamma, Unorm(n, 8), true, 1) ==
          std::floor(linear + 0.5));
  }
}

REX_TEST_CASE("The integers of blocks with fractions and of wide gamma components aren't rounded",
              "[gpu]") {
  const auto is_point_sampled = [](TextureFormat format, TextureSign sign) {
    rex::xenos::TextureFetch fetch = MakeFetch(format, true, 1);
    fetch.sign_x = sign;
    const bool has_fractions = rex::gpu::HasTextureFractionalIntegers(fetch);
    CHECK(((rex::gpu::GetTextureConversionBits(fetch, AllSigns(sign)) & kPointSampled) == 0) ==
          has_fractions);
    return !has_fractions;
  };
  CHECK(is_point_sampled(TextureFormat::k_8_8_8_8, TextureSign::kGamma));
  CHECK(is_point_sampled(TextureFormat::k_DXT1, TextureSign::kGamma));
  CHECK(is_point_sampled(TextureFormat::k_16_16, TextureSign::kUnsigned));
  CHECK_FALSE(is_point_sampled(TextureFormat::k_16_16, TextureSign::kGamma));
  CHECK_FALSE(is_point_sampled(TextureFormat::k_DXN, TextureSign::kUnsigned));
  CHECK_FALSE(is_point_sampled(TextureFormat::k_DXT5A, TextureSign::kSigned));
  CHECK(is_point_sampled(TextureFormat::k_8_8_8_8_AS_16_16_16_16, TextureSign::kUnsigned));
  CHECK_FALSE(is_point_sampled(TextureFormat::k_8_8_8_8_AS_16_16_16_16, TextureSign::kGamma));
}

REX_TEST_CASE("The packed conversion flags loaded gamma components of 10 and 11 bits", "[gpu]") {
  using rex::gpu::GetTextureConversionBits;
  constexpr u32 kLoadedGamma = rex::gpu::kTextureConversionLoadedGammaBit;
  const auto flags = [](u32 mask) {
    return mask << rex::gpu::kTextureConversionComponentFlagShift;
  };
  const rex::u8 gamma = AllSigns(TextureSign::kGamma);
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, true, 1), gamma, 0b0111) ==
        (Fields(10, 10, 10, 8) | kLoadedGamma | flags(0b0111) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, true, 1), gamma, 0b0101) ==
        (Fields(10, 8, 10, 8) | kLoadedGamma | flags(0b0101) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, true, 1), gamma, 0) ==
        (Fields(8, 8, 8, 8) | kPointSampled));
  // The 2 bit channel is not flagged.
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, true, 1), gamma, 0b1111) ==
        (Fields(10, 10, 10, 8) | kLoadedGamma | flags(0b0111) | kPointSampled));
  for (const TextureFormat format : {TextureFormat::k_10_11_11, TextureFormat::k_11_11_10}) {
    const auto& info = *rex::xenos::FormatInfo::Get(format);
    const u32 x = info.component_bits[0], y = info.component_bits[1], z = info.component_bits[2];
    CAPTURE(std::to_underlying(format));
    CHECK(GetTextureConversionBits(MakeFetch(format, true, 1), gamma, 0b0111) ==
          (Fields(x, y, z, 8) | kLoadedGamma | flags(0b0111) | kPointSampled));
    // W reads the first channel.
    CHECK(GetTextureConversionBits(MakeFetch(format, true, 1), gamma, 0b1111) ==
          (Fields(x, y, z, x) | kLoadedGamma | flags(0b1111) | kPointSampled));
  }
  // Expanded formats and other widths are not flagged.
  for (const TextureFormat format :
       {TextureFormat::k_2_10_10_10_AS_16_16_16_16, TextureFormat::k_10_11_11_AS_16_16_16_16,
        TextureFormat::k_11_11_10_AS_16_16_16_16, TextureFormat::k_8_8_8_8,
        TextureFormat::k_16_16}) {
    CAPTURE(std::to_underlying(format));
    for (u32 mask = 0; mask < 16; ++mask) {
      CHECK(GetTextureConversionBits(MakeFetch(format, true, 1), gamma, mask) ==
            GetTextureConversionBits(MakeFetch(format, true, 1), gamma, 0));
    }
  }
  // Fractions and the exponent bias never read the flags.
  for (u32 format_index = 0; format_index < 64; ++format_index) {
    const auto format = static_cast<TextureFormat>(format_index);
    if (!rex::xenos::FormatInfo::Get(format)) {
      continue;
    }
    for (const TextureSign sign : {TextureSign::kUnsigned, TextureSign::kSigned,
                                   TextureSign::kUnsignedBiased, TextureSign::kGamma}) {
      for (u32 mask = 0; mask < 16; ++mask) {
        for (const bool point_sampled : {false, true}) {
          CAPTURE(format_index, std::to_underlying(sign), mask, point_sampled);
          const u32 integer_bits =
              GetTextureConversionBits(MakeFetch(format, point_sampled, 1), AllSigns(sign), mask);
          CHECK((integer_bits & rex::gpu::kTextureConversionAddExponentBit) == 0);
          CHECK(
              GetTextureConversionBits(MakeFetch(format, point_sampled, 0), AllSigns(sign), mask) ==
              GetTextureConversionBits(MakeFetch(format, point_sampled, 0), AllSigns(sign), 0));
        }
      }
    }
  }
}

REX_TEST_CASE("Loaded gamma components of 10 and 11 bits read their stored byte as integers",
              "[gpu]") {
  for (const auto& [format, width] : std::initializer_list<std::pair<TextureFormat, u32>>{
           {TextureFormat::k_2_10_10_10, 10}, {TextureFormat::k_10_11_11, 11}}) {
    const u32 bits = rex::gpu::GetTextureConversionBits(MakeFetch(format, true, 1),
                                                        AllSigns(TextureSign::kGamma), 0b0111);
    const u32 field = bits & rex::gpu::kTextureConversionFieldMask;
    const bool loaded_gamma =
        (bits & (UINT32_C(1) << rex::gpu::kTextureConversionComponentFlagShift)) != 0;
    CHECK(loaded_gamma);
    CHECK(field == rex::xenos::FormatInfo::Get(format)->component_bits[0]);
    for (u32 k = 0; k < 256; ++k) {
      CAPTURE(width, k);
      // The load shader stores the byte in the high bits of the field.
      const f32 sample = Unorm(k << (width - 8), width);
      CHECK(rex::gpu::ConvertTextureInteger(sample, field, true, loaded_gamma) ==
            static_cast<f32>(k));
      CHECK(std::abs(rex::gpu::ConvertTextureInteger(sample, field, false, loaded_gamma) -
                     static_cast<f32>(k)) < 1.0f / 256.0f);
    }
  }
}

REX_TEST_CASE("Integer fetches of loaded gamma components read the console values", "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-GAMMA1010.txt");
  const u32 bits = rex::gpu::GetTextureConversionBits(
      MakeFetch(TextureFormat::k_2_10_10_10, true, 1), AllSigns(TextureSign::kGamma), 0b0111);
  // The 8 bit gamma byte as the load shader converts it, and stores it in the high bits of the
  // 10 bit field.
  const auto linear_byte = [](u32 gamma_byte) {
    const u32 gamma = gamma_byte << 2;
    const u32 linear = gamma < 384 ? (gamma < 256 ? gamma : gamma * 2 - 255)
                                   : ((gamma < 768 ? gamma * 4 - 1020 : gamma * 8 - 4080) & 0xFFF);
    return (linear + 8) >> 4;
  };
  size_t checked = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const auto record = records.GetRecord(i);
    rex::xenos::TextureFetch fetch{};
    fetch.dword_0 = record[0];
    fetch.dword_1 = record[1];
    fetch.dword_3 = record[2];
    REQUIRE(fetch.format == TextureFormat::k_2_10_10_10);
    REQUIRE(fetch.sign_x == TextureSign::kGamma);
    REQUIRE(fetch.sign_y == TextureSign::kGamma);
    REQUIRE(fetch.sign_z == TextureSign::kGamma);
    REQUIRE(std::has_single_bit(record[4]));
    // The host field of channel w holds 2 bits.
    const u32 channel = (fetch.swizzle >> (3 * std::countr_zero(record[4]))) & 0b111;
    if (fetch.num_format != 1 || channel > 2) {
      continue;
    }
    const u32 field = (bits >> (channel * rex::gpu::kTextureConversionFieldBits)) &
                      rex::gpu::kTextureConversionFieldMask;
    const bool loaded_gamma =
        (bits >> (rex::gpu::kTextureConversionComponentFlagShift + channel)) & 1;
    const u32 stored = linear_byte((record[3] >> (8 * channel)) & 0xFF) << 2;
    CAPTURE(i, record[3], channel);
    CHECK(rex::gpu::ConvertTextureInteger(Unorm(stored, 10), field, true, loaded_gamma) ==
          std::bit_cast<f32>(record[5]));
    ++checked;
  }
  CHECK(checked == 299);
}

REX_TEST_CASE("The packed conversion flags signed components that the cache read as unsigned",
              "[gpu]") {
  using rex::gpu::GetTextureConversionBits;
  const auto flags = [](u32 mask) {
    return mask << rex::gpu::kTextureConversionComponentFlagShift;
  };
  const rex::u8 signed_signs = AllSigns(TextureSign::kSigned);
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, true, 1), signed_signs,
                                 0b1111) == (Fields(8, 8, 8, 8) | flags(0b1111) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, true, 1), signed_signs,
                                 0b0101) == (Fields(8, 7, 8, 7) | flags(0b0101) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, true, 1), signed_signs, 0) ==
        (Fields(7, 7, 7, 7) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_1_5_5_5, true, 1), signed_signs,
                                 0b1111) == (Fields(5, 5, 5, 1) | flags(0b1111) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_5_6_5, true, 1), signed_signs,
                                 0b1111) == (Fields(5, 6, 5, 5) | flags(0b1111) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, true, 1), signed_signs,
                                 0b1111) ==
        (Fields(10, 10, 10, 2) | flags(0b1111) | kPointSampled));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_16_16_16_16, true, 1), signed_signs,
                                 0b1111) ==
        (Fields(16, 16, 16, 16) | flags(0b1111) | kPointSampled));
  // Components of more than 16 bits and components that are not signed are not flagged.
  CHECK(
      GetTextureConversionBits(MakeFetch(TextureFormat::k_32_32, true, 1), signed_signs, 0b1111) ==
      GetTextureConversionBits(MakeFetch(TextureFormat::k_32_32, true, 1), signed_signs, 0));
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_8_8_8_8, true, 1),
                                 Signs(TextureSign::kSigned, TextureSign::kUnsigned,
                                       TextureSign::kUnsignedBiased, TextureSign::kSigned),
                                 0b1001) == (Fields(8, 8, 7, 8) | flags(0b1001) | kPointSampled));
  // The flags are two's complement ones, and the exponent bit is clear.
  for (u32 format_index = 0; format_index < 64; ++format_index) {
    const auto format = static_cast<TextureFormat>(format_index);
    if (!rex::xenos::FormatInfo::Get(format)) {
      continue;
    }
    for (u32 mask = 0; mask < 16; ++mask) {
      CAPTURE(format_index, mask);
      const u32 bits = GetTextureConversionBits(MakeFetch(format, true, 1), signed_signs, mask);
      CHECK((bits & rex::gpu::kTextureConversionLoadedGammaBit) == 0);
      CHECK((bits & rex::gpu::kTextureConversionAddExponentBit) == 0);
      CHECK(GetTextureConversionBits(MakeFetch(format, true, 0), signed_signs, mask) ==
            GetTextureConversionBits(MakeFetch(format, true, 0), signed_signs, 0));
    }
  }
}

REX_TEST_CASE("Signed integers are the two's complement of the unsigned code", "[gpu]") {
  const auto expected = [](u32 code, u32 width) {
    return static_cast<f32>(code >= (UINT32_C(1) << (width - 1))
                                ? static_cast<int>(code) - static_cast<int>(UINT32_C(1) << width)
                                : static_cast<int>(code));
  };
  for (u32 width = 1; width <= 16; ++width) {
    for (u32 code = 0; code < (UINT32_C(1) << width); ++code) {
      CAPTURE(width, code);
      CHECK(rex::gpu::ConvertTextureInteger(Unorm(code, width), width, true, false, true) ==
            expected(code, width));
      // A component that is not flagged reads the code.
      CHECK(rex::gpu::ConvertTextureInteger(Unorm(code, width), width, true) ==
            static_cast<f32>(code));
    }
  }
  // Hosts that decode 4, 5 and 6 bits as 8 and 10 and 11 bits as 16.
  for (u32 width = 4; width <= 11; ++width) {
    if (width == 7 || width == 8 || width == 9) {
      continue;
    }
    const u32 host_width = width <= 6 ? 8 : 16;
    for (u32 code = 0; code < (UINT32_C(1) << width); ++code) {
      CAPTURE(width, code);
      const u32 host_code = (code << (host_width - width)) | (code >> (2 * width - host_width));
      CHECK(rex::gpu::ConvertTextureInteger(Unorm(host_code, host_width), width, true, false,
                                            true) == expected(code, width));
    }
  }
}

namespace {

/** The base formats whose unsigned texture holds the code of each channel. */
bool IsTwosComplementFormat(TextureFormat format) {
  for (const TextureFormat listed :
       {TextureFormat::k_8, TextureFormat::k_1_5_5_5, TextureFormat::k_5_6_5,
        TextureFormat::k_6_5_5, TextureFormat::k_8_8_8_8, TextureFormat::k_2_10_10_10,
        TextureFormat::k_8_8, TextureFormat::k_4_4_4_4, TextureFormat::k_10_11_11,
        TextureFormat::k_11_11_10, TextureFormat::k_16, TextureFormat::k_16_16,
        TextureFormat::k_16_16_16_16}) {
    if (format == listed) {
      return true;
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("Signed integer fetches of unsigned codes read the console values", "[gpu]") {
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("T-INTEGER.txt");
  size_t checked = 0, minimum_texels = 0, signed_records = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const auto record = records.GetRecord(i);
    rex::xenos::TextureFetch fetch{};
    fetch.dword_0 = record[0];
    fetch.dword_1 = record[1];
    fetch.dword_3 = record[2];
    const TextureFormat format = fetch.format;
    const auto& info = *rex::xenos::FormatInfo::Get(format);
    REQUIRE(fetch.num_format == 1);
    if (fetch.sign_x != TextureSign::kSigned ||
        !IsTwosComplementFormat(rex::xenos::GetBaseFormat(format))) {
      continue;
    }
    ++signed_records;
    const rex::u64 texel = record[3] | (rex::u64{record[4]} << 32);
    const u32 bits = rex::gpu::GetTextureConversionBits(MakeFetch(format, true, 1),
                                                        AllSigns(TextureSign::kSigned), 0b1111);
    u32 offset = 0;
    bool has_minimum = false;
    for (u32 channel = 0; channel < 4 && info.component_bits[channel]; ++channel) {
      const u32 width = info.component_bits[channel];
      const u32 code = static_cast<u32>((texel >> offset) & ((UINT64_C(1) << width) - 1));
      offset += width;
      has_minimum |= width >= 2 && code == (UINT32_C(1) << (width - 1));
      const u32 field = (bits >> (channel * rex::gpu::kTextureConversionFieldBits)) &
                        rex::gpu::kTextureConversionFieldMask;
      const bool flagged = (bits >> (rex::gpu::kTextureConversionComponentFlagShift + channel)) & 1;
      CAPTURE(i, record[1], channel, code);
      REQUIRE(flagged);
      CHECK(rex::gpu::ConvertTextureInteger(Unorm(code, width), field, true, false, flagged) ==
            std::bit_cast<f32>(record[7 + channel]));
      ++checked;
    }
    minimum_texels += has_minimum;
  }
  CHECK(signed_records == 633);
  CHECK(checked == 2241);
  CHECK(minimum_texels == 511);
}
