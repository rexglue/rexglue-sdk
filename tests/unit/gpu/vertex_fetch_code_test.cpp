/**
 * @file        tests/unit/gpu/vertex_fetch_code_test.cpp
 * @brief       Number conversions of vertex fetches.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include "rex_test.h"

#include <bit>

#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/vertex_fetch_code.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::f32;
using rex::i32;
using rex::i64;
using rex::u32;
using rex::u64;

/** The bits of value / max rounded toward zero, for 0 <= value <= max. */
u32 QuotientBits(u64 value, u64 max) {
  if (!value) {
    return 0;
  }
  u32 exponent = 127;
  while (value < max) {
    value <<= 1;
    --exponent;
  }
  // The quotient is in [1, 2) now.
  u32 mantissa = 0;
  u64 remainder = value - max;
  for (u32 i = 0; i < 23; ++i) {
    remainder <<= 1;
    mantissa <<= 1;
    if (remainder >= max) {
      remainder -= max;
      mantissa |= 1;
    }
  }
  return (exponent << 23) | mantissa;
}

u32 NormBits(i64 value, u32 width, bool is_signed) {
  const u64 max = (u64{1} << (width - is_signed)) - 1;
  const u64 magnitude = std::min(static_cast<u64>(value < 0 ? -value : value), max);
  return QuotientBits(magnitude, max) | (value < 0 ? 0x80000000u : 0);
}

u32 Convert(i64 value, u32 width, bool is_signed, bool is_normalized) {
  return std::bit_cast<u32>(
      fetch::FixedToFloat(static_cast<u32>(value), width, is_signed, is_normalized));
}

u32 BiasExponent(u32 bits, i32 bias) {
  fetch::HostCodeEmitter emitter;
  const u32 biased = fetch::EmitVertexExponentBias(emitter, bits, bias);
  CHECK(fetch::EmitTextureExponentBias(emitter, bits, static_cast<u32>(bias)) == biased);
  return biased;
}

}  // namespace

REX_TEST_CASE("Normalized vertex fetch components are quotients rounded toward zero",
              "[gpu][vertex_fetch]") {
  for (u32 width : {2u, 8u, 10u, 11u, 16u}) {
    u32 wrong = 0;
    for (i64 value = 0; value < i64{1} << width; ++value) {
      wrong += Convert(value, width, false, true) != NormBits(value, width, false);
      const i64 signed_value = value - (i64{1} << (width - 1));
      wrong += Convert(signed_value, width, true, true) != NormBits(signed_value, width, true);
    }
    CAPTURE(width);
    CHECK(wrong == 0);
  }
  // Around every power of two, where the precision changes.
  for (u32 bit = 0; bit <= 32; ++bit) {
    for (i64 offset = -3; offset <= 3; ++offset) {
      const i64 value = (i64{1} << bit) + offset;
      CAPTURE(value);
      if (value >= 0 && value <= UINT32_MAX) {
        CHECK(Convert(value, 32, false, true) == NormBits(value, 32, false));
      }
      if (value >= 0 && value <= INT32_MAX) {
        CHECK(Convert(value, 32, true, true) == NormBits(value, 32, true));
        CHECK(Convert(-value, 32, true, true) == NormBits(-value, 32, true));
      }
    }
  }
  CHECK(fetch::FixedToFloat(0x80000000u, 32, true, true) == -1.0f);
}

REX_TEST_CASE("Integer vertex fetch components are rounded toward zero", "[gpu][vertex_fetch]") {
  CHECK(fetch::FixedToFloat(0xFFFFFFFFu, 32, false, false) == 4294967040.0f);
  CHECK(fetch::FixedToFloat(0x7FFFFFFFu, 32, true, false) == 2147483520.0f);
  CHECK(fetch::FixedToFloat(0x80000001u, 32, true, false) == -2147483520.0f);
  CHECK(fetch::FixedToFloat(0x80000000u, 32, true, false) == -2147483648.0f);
  CHECK(fetch::FixedToFloat(0x01000001u, 32, false, false) == 16777216.0f);
  CHECK(fetch::FixedToFloat(0x01000003u, 32, false, false) == 16777218.0f);
  CHECK(fetch::FixedToFloat(static_cast<u32>(-32768), 16, true, false) == -32768.0f);
  CHECK(fetch::FixedToFloat(65535, 16, false, false) == 65535.0f);
  CHECK(std::bit_cast<u32>(fetch::FixedToFloat(0, 32, true, true)) == 0);
}

REX_TEST_CASE("The exponent bias of a fetch is added to the exponent field",
              "[gpu][vertex_fetch]") {
  CHECK(BiasExponent(std::bit_cast<u32>(1.5f), 3) == std::bit_cast<u32>(12.0f));
  CHECK(BiasExponent(std::bit_cast<u32>(-1.5f), -2) == std::bit_cast<u32>(-0.375f));
  for (i32 bias : {-32, -1, 1, 31}) {
    CAPTURE(bias);
    // Zero, denormals, infinity and NaN stay.
    for (u32 bits : {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x7F800000u, 0xFF800000u,
                     0x7FC12345u}) {
      CHECK(BiasExponent(bits, bias) == bits);
    }
  }
  // The mantissa stays if the exponent doesn't fit.
  CHECK(BiasExponent(0x00812345, -1) == 0x00012345);
  CHECK(BiasExponent(0x80812345, -32) == 0x80012345);
  CHECK(BiasExponent(0x7F012345, 1) == 0x7F812345);
  CHECK(BiasExponent(0x7F012345, 2) == 0x7F012345);
  CHECK(BiasExponent(0xFF012345, 31) == 0xFF012345);
}
