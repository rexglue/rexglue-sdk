/**
 * @file        tests/unit/gpu/float16_extended_range_test.cpp
 * @brief       Xenos float16 with the extended range in vertex fetches.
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
#include <limits>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/xenos/pipeline/shader/float16_extended_range.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
namespace float16 = rex::gpu::float16;

/** A host f16tof32 reading exponent 31 as infinity and NaN, as IEEE does. */
f32 HostToF32(u16 value) {
  if ((value & 0x7C00) == 0x7C00) {
    const f32 special = (value & 0x3FF) ? std::numeric_limits<f32>::quiet_NaN()
                                        : std::numeric_limits<f32>::infinity();
    return (value & 0x8000) ? -special : special;
  }
  return rex::xenos::HalfToFloat(value, true);
}

REX_TEST_CASE("Float16 extended range unpacking reads exponent 31 as finite", "[gpu]") {
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7C00, HostToF32) == 65536.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7E00, HostToF32) == 98304.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7FFF, HostToF32) == 131008.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0xFFFF, HostToF32) == -131008.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7BFF, HostToF32) == 65504.0f);
  u32 mismatches = 0;
  for (u32 value = 0; value <= 0xFFFF; ++value) {
    const f32 unpacked = float16::ExtendedRangeToFloat32Steps(static_cast<u16>(value), HostToF32);
    // The CPU conversion the shader interpreter uses.
    const f32 expected = rex::xenos::HalfToFloat(static_cast<u16>(value), true);
    mismatches += std::bit_cast<u32>(unpacked) != std::bit_cast<u32>(expected);
  }
  CHECK(mismatches == 0);
}

REX_TEST_CASE("HalfToFloat keeps every float16 denormal and reads exponent 31 as finite", "[gpu]") {
  u32 mismatches = 0;
  for (u32 value = 0; value <= 0xFFFF; ++value) {
    const u32 exponent = (value >> 10) & 0x1F;
    const u32 mantissa = value & 0x3FF;
    f32 expected =
        exponent ? std::ldexp(static_cast<f32>(1024 + mantissa), static_cast<int>(exponent) - 25)
                 : std::ldexp(static_cast<f32>(mantissa), -24);
    if (value & 0x8000) {
      expected = -expected;
    }
    const f32 converted = rex::xenos::HalfToFloat(static_cast<u16>(value), true);
    mismatches += std::bit_cast<u32>(converted) != std::bit_cast<u32>(expected);
  }
  CHECK(mismatches == 0);
}

}  // namespace
