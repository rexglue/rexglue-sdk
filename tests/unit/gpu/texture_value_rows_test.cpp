/**
 * @file        tests/unit/gpu/texture_value_rows_test.cpp
 * @brief       The rows that give the values of a fixed-point texture from a host sample.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/texture_value_rows.h"
#include "texel_fetch_records.h"
#include "xenos/shader/texture_format_row.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;
using rex::gpu::GetTextureValueRow;
using rex::gpu::TextureValueKind;
using rex::gpu::TextureValueRow;
using rex::test::TexelFetchRecord;
using rex::xenos::TextureSign;

constexpr u32 kFormat8888 = 6;
constexpr u32 kFormat16161616 = 0x1A;

/** The value that a shader gives for a host sample with the rows. */
f32 Apply(const TextureValueRow& row, f32 sample, bool fused) {
  f32 scaled;
  if (fused) {
    scaled = std::fma(sample, row.scale, row.offset);
  } else {
    const f32 product = sample * row.scale;
    scaled = product + row.offset;
  }
  return row.limit >= scaled ? row.limit : scaled;
}

/** The host sample of a stored number. */
f32 Sample(u32 code, u32 bits) {
  return static_cast<f32>(code) / static_cast<f32>((u32{1} << bits) - 1);
}

f32 Largest(u32 bits) {
  return static_cast<f32>((u32{1} << bits) - 1);
}

u32 Bits(f32 value) {
  return std::bit_cast<u32>(value);
}

rex::xenos::TextureFetch GetFetch(const TexelFetchRecord& record) {
  rex::xenos::TextureFetch fetch{};
  fetch.dword_0 = record.fetch[0];
  fetch.dword_1 = record.fetch[1];
  fetch.dword_3 = record.fetch[3];
  return fetch;
}

/** The stored number of a component before the swizzle. */
u32 GetCode(const TexelFetchRecord& record, u32 component) {
  const rex::gpu::fetch::TextureFormatChannel& channel =
      rex::gpu::fetch::kTextureFormatRows[record.GetFormat()].components[component];
  return (record.words[channel.word] >> channel.offset) & ((u32{1} << channel.width) - 1);
}

}  // namespace

REX_TEST_CASE("T-INTEGER the value rows give the console's unsigned and biased integers", "[gpu]") {
  const std::vector<TexelFetchRecord> records =
      rex::test::ReadTexelFetchRecords("T-INTEGER.txt", "T-INTEGER");
  size_t unsigned_components = 0, biased_components = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    const TexelFetchRecord& record = records[i];
    const u32 format = record.GetFormat();
    if (format != kFormat8888 && format != kFormat16161616) {
      continue;
    }
    const rex::xenos::TextureFetch fetch = GetFetch(record);
    const u32 signs = (record.fetch[0] >> 2) & 0xFF;
    if (signs != 0x00 && signs != 0xAA) {
      continue;
    }
    REQUIRE(fetch.num_format == 1);
    REQUIRE(fetch.swizzle == rex::xenos::REXGPU_SWIZZLE_RGBA);
    REQUIRE(fetch.exp_adjust == 0);
    const u32 bits = format == kFormat8888 ? 8 : 16;
    const bool is_biased = signs == 0xAA;
    const TextureValueRow row = GetTextureValueRow(
        is_biased ? TextureValueKind::kBiasedInteger : TextureValueKind::kInteger, bits,
        Largest(bits), 0);
    for (u32 component = 0; component < 4; ++component) {
      const u32 code = GetCode(record, component);
      const f32 console = std::bit_cast<f32>(record.result[component]);
      CAPTURE(i, format, component, code);
      CHECK(Bits(Apply(row, Sample(code, bits), false)) == record.result[component]);
      if (is_biased) {
        CHECK(std::abs(Apply(row, Sample(code, bits), true) - console) <= 0.002f);
        ++biased_components;
      } else {
        CHECK(Bits(Apply(row, Sample(code, bits), true)) == record.result[component]);
        ++unsigned_components;
      }
    }
  }
  CHECK(unsigned_components == 56);
  CHECK(biased_components == 56);
}

REX_TEST_CASE(
    "T-BIASED the value rows give the console's biased fractions within the rounding of the "
    "console",
    "[gpu]") {
  const std::vector<TexelFetchRecord> records =
      rex::test::ReadTexelFetchRecords("T-BIASED.txt", "T-BIASED");
  size_t checked = 0, lowest = 0, highest = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    const TexelFetchRecord& record = records[i];
    const rex::xenos::TextureFetch fetch = GetFetch(record);
    REQUIRE(record.GetFormat() == kFormat8888);
    REQUIRE(fetch.num_format == 0);
    REQUIRE(fetch.swizzle == rex::xenos::REXGPU_SWIZZLE_RGBA);
    REQUIRE(std::has_single_bit(record.mask));
    const u32 component = static_cast<u32>(std::countr_zero(record.mask));
    REQUIRE(record.GetSign(component) == static_cast<u32>(TextureSign::kUnsignedBiased));
    const i32 exponent = fetch.exp_adjust;
    const f32 power = std::ldexp(1.0f, exponent);
    const TextureValueRow row =
        GetTextureValueRow(TextureValueKind::kBiasedFraction, 8, Largest(8), exponent);
    const u32 code = GetCode(record, component);
    const f32 console = std::bit_cast<f32>(record.result[component]);
    for (const bool fused : {false, true}) {
      const f32 value = Apply(row, Sample(code, 8), fused);
      CAPTURE(i, component, code, exponent, fused);
      CHECK(std::abs(value - console) <= 3.1e-5f * power);
      if (code <= 1) {
        CHECK(console == -power);
        CHECK(Bits(value) == Bits(-power));
      }
      if (code == 0xFF) {
        CHECK(console == power);
        CHECK(Bits(value) == Bits(power));
      }
    }
    lowest += code <= 1;
    highest += code == 0xFF;
    ++checked;
  }
  CHECK(checked == 960);
  CHECK(lowest != 0);
  CHECK(highest != 0);
}

REX_TEST_CASE("T-EXPSWZ the value rows scale by the exponent bias", "[gpu]") {
  const std::vector<TexelFetchRecord> records =
      rex::test::ReadTexelFetchRecords("T-EXPSWZ.txt", "T-EXPSWZ");
  size_t unsigned_components = 0, biased_components = 0, scaled_components = 0;
  for (size_t i = 0; i < records.size(); ++i) {
    const TexelFetchRecord& record = records[i];
    const rex::xenos::TextureFetch fetch = GetFetch(record);
    REQUIRE(record.GetFormat() == kFormat8888);
    if (record.texel_x > 0x7FFFFFFF || fetch.num_format != 0) {
      continue;
    }
    const i32 exponent = fetch.exp_adjust;
    const f32 power = std::ldexp(1.0f, exponent);
    for (u32 component = 0; component < 4; ++component) {
      const u32 source = (fetch.swizzle >> (3 * component)) & 0b111;
      if (source >= 4) {
        continue;
      }
      const u32 sign = record.GetSign(source);
      TextureValueKind kind;
      if (sign == static_cast<u32>(TextureSign::kUnsigned)) {
        kind = TextureValueKind::kFraction;
        ++unsigned_components;
      } else if (sign == static_cast<u32>(TextureSign::kUnsignedBiased)) {
        kind = TextureValueKind::kBiasedFraction;
        ++biased_components;
      } else {
        continue;
      }
      scaled_components += exponent != 0;
      const TextureValueRow row = GetTextureValueRow(kind, 8, Largest(8), exponent);
      const u32 code = GetCode(record, source);
      const f32 console = std::bit_cast<f32>(record.result[component]);
      for (const bool fused : {false, true}) {
        CAPTURE(i, component, source, code, exponent, fused);
        CHECK(std::abs(Apply(row, Sample(code, 8), fused) - console) <= 3.1e-5f * power);
      }
    }
  }
  CHECK(unsigned_components != 0);
  CHECK(biased_components != 0);
  CHECK(scaled_components != 0);
}

REX_TEST_CASE("The value rows are exact for every 8 and 16 bit integer", "[gpu]") {
  size_t wrong = 0;
  for (const u32 bits : {8u, 16u}) {
    const f32 half = std::ldexp(1.0f, static_cast<int>(bits) - 1);
    for (const i32 exponent : {-15, -11, 0, 6}) {
      const TextureValueRow unsigned_row =
          GetTextureValueRow(TextureValueKind::kInteger, bits, Largest(bits), exponent);
      const TextureValueRow biased_row =
          GetTextureValueRow(TextureValueKind::kBiasedInteger, bits, Largest(bits), exponent);
      for (u32 code = 0; code < (u32{1} << bits); ++code) {
        const f32 sample = Sample(code, bits);
        const f32 number = static_cast<f32>(code);
        const bool is_exact =
            Bits(Apply(unsigned_row, sample, false)) == Bits(std::ldexp(number, exponent)) &&
            Bits(Apply(unsigned_row, sample, true)) == Bits(std::ldexp(number, exponent)) &&
            Apply(biased_row, sample, false) == std::ldexp(number - half, exponent) &&
            std::abs(Apply(biased_row, sample, true) - std::ldexp(number - half, exponent)) <=
                std::ldexp(0.002f, exponent);
        if (!is_exact) {
          UNSCOPED_INFO("bits " << bits << " exponent " << exponent << " code " << code);
        }
        wrong += !is_exact;
      }
    }
  }
  CHECK(wrong == 0);
}

REX_TEST_CASE("The value rows of a texture that holds the numbers scale by the exponent only",
              "[gpu]") {
  const TextureValueRow unsigned_row =
      GetTextureValueRow(TextureValueKind::kInteger, 16, 1.0f, -11);
  CHECK(unsigned_row ==
        TextureValueRow{std::ldexp(1.0f, -11), -0.0f, -std::numeric_limits<f32>::infinity()});
  const TextureValueRow biased_row =
      GetTextureValueRow(TextureValueKind::kBiasedInteger, 16, 1.0f, -15);
  CHECK(biased_row ==
        TextureValueRow{std::ldexp(1.0f, -15), -1.0f, -std::numeric_limits<f32>::infinity()});
  CHECK(GetTextureValueRow(TextureValueKind::kFraction, 16, 65535.0f, 6) ==
        TextureValueRow{64.0f, -0.0f, -std::numeric_limits<f32>::infinity()});
}

REX_TEST_CASE("The identity rows return the sample", "[gpu]") {
  const TextureValueRow identity;
  CHECK(GetTextureValueRow(TextureValueKind::kFraction, 8, 255.0f, 0) == identity);
  CHECK(std::signbit(GetTextureValueRow(TextureValueKind::kFraction, 8, 255.0f, 0).offset));
  CHECK(std::signbit(identity.offset));
  for (const f32 sample : {0.0f, -0.0f, std::numeric_limits<f32>::denorm_min(),
                           -std::numeric_limits<f32>::denorm_min(), std::numeric_limits<f32>::max(),
                           std::numeric_limits<f32>::lowest(), std::numeric_limits<f32>::infinity(),
                           -std::numeric_limits<f32>::infinity(), 0.3f}) {
    for (const bool fused : {false, true}) {
      CAPTURE(Bits(sample), fused);
      CHECK(Bits(Apply(identity, sample, fused)) == Bits(sample));
    }
  }
  for (const bool fused : {false, true}) {
    CHECK(std::isnan(Apply(identity, std::numeric_limits<f32>::quiet_NaN(), fused)));
  }
}
