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
#include <cmath>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/texture_fixed_conversion.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;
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
    sample = rex::gpu::DecodeTextureUnsignedBiased(sample, field);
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
              "[gpu][texture]") {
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

REX_TEST_CASE("The packed conversion of fractions", "[gpu][texture]") {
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
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, false), kUnsigned) == 0);
  CHECK(GetTextureConversionBits(MakeFetch(TextureFormat::k_2_10_10_10, false),
                                 AllSigns(TextureSign::kSigned)) ==
        (Fields(9, 9, 9, 1) | kFraction | MinField(20)));
  CHECK(GetTextureConversionBits(
            MakeFetch(TextureFormat::k_24_8, true, 0, rex::xenos::REXGPU_SWIZZLE_RRRR),
            kUnsigned) == kPointSampled);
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

REX_TEST_CASE("The exponent bias of 32-bit float textures is added", "[gpu][texture]") {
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

REX_TEST_CASE("The packed conversion of integers and floats", "[gpu][texture]") {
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

REX_TEST_CASE("Floats have no signs", "[gpu][texture]") {
  rex::xenos::TextureFetch fetch = MakeFetch(TextureFormat::k_16_16_FLOAT, true);
  fetch.sign_x = TextureSign::kSigned;
  fetch.sign_y = TextureSign::kUnsignedBiased;
  fetch.sign_z = fetch.sign_w = TextureSign::kGamma;
  CHECK(rex::xenos::SwizzleSigns(fetch) == kUnsigned);
  fetch.format = TextureFormat::k_16_16;
  CHECK(rex::xenos::SwizzleSigns(fetch) == Signs(TextureSign::kSigned, TextureSign::kUnsignedBiased,
                                                 TextureSign::kGamma, TextureSign::kGamma));
}

REX_TEST_CASE("Unsigned-biased components are signed offset binary", "[gpu][texture]") {
  using rex::gpu::DecodeTextureUnsignedBiased;
  // 128 of 8 bits is 0, where 2u - 1 is 1/255.
  CHECK(DecodeTextureUnsignedBiased(Unorm(128, 8), 7) == 0.0f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(255, 8), 7) == 1.0f);
  CHECK(DecodeTextureUnsignedBiased(Unorm(0, 8), 7) == -128.0f / 127.0f);
  for (u32 width = 2; width <= 10; ++width) {
    const u32 half = UINT32_C(1) << (width - 1);
    for (u32 n = 0; n < (UINT32_C(1) << width); ++n) {
      CAPTURE(width, n);
      CHECK(DecodeTextureUnsignedBiased(Unorm(n, width), width - 1) ==
            static_cast<f32>((static_cast<double>(n) - half) / (half - 1.0)));
    }
  }
  // 1 bit.
  CHECK(DecodeTextureUnsignedBiased(0.0f, 0) == -1.0f);
  CHECK(DecodeTextureUnsignedBiased(1.0f, 0) == 1.0f);
}

REX_TEST_CASE("Fractions of up to 8 bits are rounded to twice their bits", "[gpu][texture]") {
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

REX_TEST_CASE("Integers scale to the stored range and round when point sampled", "[gpu][texture]") {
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

REX_TEST_CASE("Gamma textures convert to 255ths", "[gpu][texture]") {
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
              "[gpu][texture]") {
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

REX_TEST_CASE("Plain texture fetches convert like the packed conversion", "[gpu][texture]") {
  using namespace rex::gpu;
  u32 plain_count = 0;
  for (u32 format = 0; format < 64; ++format) {
    for (u32 sign = 0; sign < 4; ++sign) {
      for (const bool point_sampled : {false, true}) {
        for (const u32 num_format : {0u, 1u}) {
          const rex::u8 signs = AllSigns(static_cast<TextureSign>(sign));
          const rex::xenos::TextureFetch fetch =
              MakeFetch(static_cast<TextureFormat>(format), point_sampled, num_format);
          const u32 bits = GetTextureConversionBits(fetch, signs);
          const u32 variant = GetTextureFetchVariant(fetch, signs, bits);
          if (!variant) {
            continue;
          }
          CAPTURE(format, sign, point_sampled, num_format);
          ++plain_count;
          const bool is_signed = sign == std::to_underlying(TextureSign::kSigned);
          CHECK(sign != std::to_underlying(TextureSign::kUnsignedBiased));
          CHECK(((variant & kTextureFetchPlainSignedBit) != 0) == is_signed);
          CHECK(((variant & kTextureFetchPlainGammaBit) != 0) ==
                (sign == std::to_underlying(TextureSign::kGamma)));
          if (!(bits & (kPointSampled - 1))) {
            continue;
          }
          REQUIRE((bits & (kFraction | kSnap)) == kFraction);
          const f32 steps = is_signed ? kTexturePlainSignedSteps : kTexturePlainSteps;
          for (u32 i = 0; i < 4; ++i) {
            for (i32 n = is_signed ? -1000 : 0; n <= 1000; ++n) {
              const f32 value = static_cast<f32>(n) / 1000.0f;
              const f32 plain = std::max(RoundTextureConversionEven(value * steps) / steps, -1.0f);
              REQUIRE(plain == ConvertTextureFraction(value, (bits >> (6 * i)) & 63,
                                                      bits >> kTextureConversionMinFieldShift,
                                                      false));
            }
          }
        }
      }
    }
  }
  CHECK(plain_count > 40);
}

REX_TEST_CASE("Texture fetch variants of common and uncommon textures", "[gpu][texture]") {
  using namespace rex::gpu;
  using rex::xenos::ClampMode;
  const auto variant = [](const rex::xenos::TextureFetch& fetch, rex::u8 signs = kUnsigned) {
    return GetTextureFetchVariant(fetch, signs, GetTextureConversionBits(fetch, signs));
  };
  constexpr u32 kPlain = kTextureFetchPlainBit;
  for (const TextureFormat format :
       {TextureFormat::k_8_8_8_8, TextureFormat::k_5_6_5, TextureFormat::k_DXT1,
        TextureFormat::k_DXT4_5, TextureFormat::k_2_10_10_10, TextureFormat::k_24_8,
        TextureFormat::k_16_16_16_16_FLOAT, TextureFormat::k_32_FLOAT}) {
    CAPTURE(static_cast<u32>(format));
    CHECK(variant(MakeFetch(format, false)) == kPlain);
    CHECK(variant(MakeFetch(format, false), AllSigns(TextureSign::kUnsignedBiased)) == 0);
  }
  const rex::xenos::TextureFetch color = MakeFetch(TextureFormat::k_8_8_8_8, false);
  CHECK(variant(color, AllSigns(TextureSign::kSigned)) == (kPlain | kTextureFetchPlainSignedBit));
  CHECK(variant(color, Signs(TextureSign::kGamma, TextureSign::kGamma, TextureSign::kGamma,
                             TextureSign::kUnsigned)) == (kPlain | kTextureFetchPlainGammaBit));
  // Snapped, more bits, and integers.
  CHECK(variant(MakeFetch(TextureFormat::k_5_6_5, true)) == 0);
  CHECK(variant(MakeFetch(TextureFormat::k_16_16, false)) == 0);
  CHECK(variant(MakeFetch(TextureFormat::k_8_8_8_8, false, 1)) == 0);
  rex::xenos::TextureFetch biased = color;
  biased.exp_adjust = 1;
  CHECK(variant(biased) == 0);
  for (u32 i = 0; i < 8; ++i) {
    const ClampMode clamp = static_cast<ClampMode>(i);
    const bool is_plain = i <= 3 || clamp == ClampMode::kClampToBorder;
    CAPTURE(i);
    rex::xenos::TextureFetch clamped = color;
    clamped.dimension = rex::xenos::DataDimension::k2DOrStacked;
    clamped.clamp_z = clamp;
    CHECK(variant(clamped) == kPlain);
    clamped.dimension = rex::xenos::DataDimension::k3D;
    CHECK(variant(clamped) == (is_plain ? kPlain : 0));
    clamped = color;
    clamped.clamp_x = clamp;
    CHECK(variant(clamped) == (is_plain ? kPlain : 0));
    clamped = color;
    clamped.clamp_y = clamp;
    CHECK(variant(clamped) == (is_plain ? kPlain : 0));
  }
  CHECK(CombineTextureFetchVariants(kPlain, kPlain | kTextureFetchPlainSignedBit) ==
        (kPlain | kTextureFetchPlainSignedBit));
  CHECK(CombineTextureFetchVariants(kPlain, 0) == 0);
}
