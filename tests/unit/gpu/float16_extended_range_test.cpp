/**
 * @file        tests/unit/gpu/float16_extended_range_test.cpp
 * @brief       Xenos float16 extended range conversion steps, interlock clamps and SPIR-V.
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
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/ucode.h>

#include <SPIRV/GLSL.std.450.h>

#include "float16_extended_range_scope.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/float16_extended_range.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
using rex::u64;
namespace float16 = rex::gpu::float16;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;
using rex::xenos::ColorRenderTargetFormat;

/** A host f32tof16 that rounds to nearest even and overflows to infinity, as IEEE does. */
u16 HostToF16Infinity(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u16 sign = static_cast<u16>((bits >> 16) & 0x8000);
  const u32 magnitude = bits & 0x7FFFFFFF;
  if (magnitude > 0x7F800000) {
    return sign | 0x7E00;
  }
  // 65520 and above round to 65536, which IEEE float16 cannot hold.
  if (magnitude >= 0x477FF000) {
    return sign | 0x7C00;
  }
  return rex::xenos::FloatToHalf(value, true, true);
}

/** A host f32tof16 that clamps to the largest IEEE float16 instead. */
u16 HostToF16Clamp(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u16 sign = static_cast<u16>((bits >> 16) & 0x8000);
  if ((bits & 0x7FFFFFFF) >= 0x477FF000) {
    return sign | 0x7BFF;
  }
  return rex::xenos::FloatToHalf(value, true, true);
}

/** A host f16tof32 reading exponent 31 as infinity and NaN, as IEEE does. */
f32 HostToF32(u16 value) {
  if ((value & 0x7C00) == 0x7C00) {
    const f32 special = (value & 0x3FF) ? std::numeric_limits<f32>::quiet_NaN()
                                        : std::numeric_limits<f32>::infinity();
    return (value & 0x8000) ? -special : special;
  }
  return rex::xenos::HalfToFloat(value, true);
}

/** The Xenos encoding, rounding to nearest even, with NaN as 0. */
u16 Reference(f32 value) {
  return std::isnan(value) ? 0 : rex::xenos::FloatToHalf(value, true, true);
}

u16 ToExtended(f32 value, bool clamping_host) {
  return clamping_host ? float16::Float32ToExtendedRangeSteps(value, HostToF16Clamp)
                       : float16::Float32ToExtendedRangeSteps(value, HostToF16Infinity);
}

REX_TEST_CASE("Float16 extended range packing gives the Xenos encoding",
              "[gpu][float16_extended_range]") {
  const auto check = [](f32 value, u16 expected) {
    INFO("value " << value);
    CHECK(ToExtended(value, false) == expected);
    CHECK(ToExtended(value, true) == expected);
    CHECK(Reference(value) == expected);
  };
  check(0.0f, 0x0000);
  check(1.0f, 0x3C00);
  check(-2.0f, 0xC000);
  check(65504.0f, 0x7BFF);
  // Rounds to 65504, still below exponent 31.
  check(65519.0f, 0x7BFF);
  // A tie that rounds to the even 65536, the first exponent 31 value.
  check(65520.0f, 0x7C00);
  check(65536.0f, 0x7C00);
  check(-65536.0f, 0xFC00);
  check(98304.0f, 0x7E00);
  check(131008.0f, 0x7FFF);
  check(-131008.0f, 0xFFFF);
  check(131072.0f, 0x7FFF);
  check(1.0e30f, 0x7FFF);
  check(std::numeric_limits<f32>::infinity(), 0x7FFF);
  check(-std::numeric_limits<f32>::infinity(), 0xFFFF);
  check(std::numeric_limits<f32>::quiet_NaN(), 0x0000);
  check(-std::numeric_limits<f32>::quiet_NaN(), 0x0000);
}

REX_TEST_CASE("Float16 extended range packing does not depend on the host overflow",
              "[gpu][float16_extended_range]") {
  u32 mismatches = 0;
  const auto check = [&](u32 bits) {
    const f32 value = std::bit_cast<f32>(bits);
    const u16 expected = Reference(value);
    mismatches += ToExtended(value, false) != expected;
    mismatches += ToExtended(value, true) != expected;
  };
  // Every value from 61440 to just above 131072, and a sparse sweep of everything else.
  for (u32 bits = 0x47700000; bits < 0x48001000; ++bits) {
    check(bits);
    check(bits | 0x80000000);
  }
  for (u64 bits = 0; bits <= 0xFFFFFFFF; bits += 4093) {
    check(static_cast<u32>(bits));
  }
  CHECK(mismatches == 0);
}

REX_TEST_CASE("Float16 extended range unpacking reads exponent 31 as finite",
              "[gpu][float16_extended_range]") {
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7C00, HostToF32) == 65536.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7E00, HostToF32) == 98304.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7FFF, HostToF32) == 131008.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0xFFFF, HostToF32) == -131008.0f);
  CHECK(float16::ExtendedRangeToFloat32Steps(0x7BFF, HostToF32) == 65504.0f);
  u32 mismatches = 0;
  u32 round_trip_mismatches = 0;
  for (u32 value = 0; value <= 0xFFFF; ++value) {
    const f32 unpacked = float16::ExtendedRangeToFloat32Steps(static_cast<u16>(value), HostToF32);
    // The CPU conversion the shader interpreter uses.
    const f32 expected = rex::xenos::HalfToFloat(static_cast<u16>(value), true);
    mismatches += std::bit_cast<u32>(unpacked) != std::bit_cast<u32>(expected);
    // HalfToFloat flushes denormals that are powers of two, so only zeros and normals round trip.
    if ((value & 0x7C00) || !(value & 0x3FF)) {
      round_trip_mismatches += ToExtended(unpacked, false) != value;
    }
  }
  CHECK(mismatches == 0);
  CHECK(round_trip_mismatches == 0);
}

REX_TEST_CASE("Float16 interlock render targets clamp to the extended range with both settings",
              "[gpu][float16_extended_range]") {
  const auto clamps = [](ColorRenderTargetFormat format) {
    f32 rgb_low, alpha_low, rgb_high, alpha_high;
    u32 keep_low, keep_high;
    rex::gpu::RenderTargetCache::GetPSIColorClampsAndKeepMasks(
        format, 0b1111, rgb_low, alpha_low, rgb_high, alpha_high, keep_low, keep_high);
    return std::vector<f32>{rgb_low, alpha_low, rgb_high, alpha_high};
  };
  for (ColorRenderTargetFormat format :
       {ColorRenderTargetFormat::k_16_16_FLOAT, ColorRenderTargetFormat::k_16_16_16_16_FLOAT}) {
    {
      rex::test::ScopedFloat16ExtendedRange scope(false);
      CHECK(clamps(format) == std::vector<f32>{-65504.0f, -65504.0f, 65504.0f, 65504.0f});
    }
    {
      // Resolves read exponent 31 as infinity or NaN, so render targets keep the IEEE range.
      rex::test::ScopedFloat16ExtendedRange scope(true);
      CHECK(clamps(format) == std::vector<f32>{-65504.0f, -65504.0f, 65504.0f, 65504.0f});
    }
    {
      rex::test::ScopedFloat16ExtendedRange scope(false, true);
      CHECK(clamps(format) == std::vector<f32>{-65504.0f, -65504.0f, 65504.0f, 65504.0f});
    }
    {
      rex::test::ScopedFloat16ExtendedRange scope(true, true);
      CHECK(clamps(format) == std::vector<f32>{-131008.0f, -131008.0f, 131008.0f, 131008.0f});
    }
  }
  rex::test::ScopedFloat16ExtendedRange scope(true, true);
  CHECK(clamps(ColorRenderTargetFormat::k_16_16) == std::vector<f32>{-32.0f, -32.0f, 32.0f, 32.0f});
}

constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);
constexpr u32 kExportAddress =
    std::to_underlying(rex::xenos::ucode::ExportRegister::kExportAddress);
constexpr u32 kExportData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);
constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

/** mad eA, r0, r0, c1 and r2 to eM0, with the export format chosen at run time. */
std::vector<u32> MemExportVertexUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMad, kExportAddress, true, 0b1111, {0, true}, {0, true}, {1, false}),
      corpus::Export(kExportData0, 2),
      corpus::Export(kPosition, 1),
  });
}

/** A vfetch of four float16 values to the position. */
std::vector<u32> Float16FetchVertexUcode() {
  corpus::Instruction fetch = corpus::VertexFetchPosition(4, 0);
  constexpr u32 k16x4Float = std::to_underlying(rex::xenos::VertexFormat::k_16_16_16_16_FLOAT);
  fetch.words[1] = (fetch.words[1] & ~(u32{0x3F} << 16)) | (k16x4Float << 16);
  fetch.words[2] = 2;
  return corpus::AssembleExecs({fetch, corpus::Export(kPosition, 4)});
}

std::vector<u32> ColorPixelUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {1, true}, {1, true}, {0, true}),
  });
}

/** Counts the 32 bit scalar OpConstant of a value. */
u32 CountConstants(const std::vector<u32>& words, u32 value) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<u32>((words[i] & 0xFFFF) == spv::OpConstant && (words[i] >> 16) == 4 &&
                              words[i + 3] == value);
  }
  return count;
}

u32 CountExtInst(const std::vector<u32>& words, u32 instruction) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<u32>((words[i] & 0xFFFF) == spv::OpExtInst && (words[i] >> 16) >= 5 &&
                              words[i + 4] == instruction);
  }
  return count;
}

std::vector<u32> TranslateSPIRV(const std::vector<u32>& ucode, rex::xenos::ShaderType type,
                                bool fsi, bool extended_range, bool render_targets = false) {
  rex::test::ScopedFloat16ExtendedRange scope(extended_range, render_targets);
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  options.fsi = fsi;
  return rex::test::TranslateSPIRV(ucode, options);
}

constexpr u32 kExtendedMaxBits = 0x47FFE000;
constexpr u32 kIeeeMaxBits = 0x477FE000;
constexpr u32 kPackHalf2x16 = GLSLstd450PackHalf2x16;
constexpr u32 kUnpackHalf2x16 = GLSLstd450UnpackHalf2x16;

REX_TEST_CASE("SPIR-V memory exports pack float16 with the extended range only with the setting",
              "[gpu][shader][float16_extended_range]") {
  const std::vector<u32> ucode = MemExportVertexUcode();
  const std::vector<u32> off = TranslateSPIRV(ucode, rex::xenos::ShaderType::kVertex, false, false);
  const std::vector<u32> on = TranslateSPIRV(ucode, rex::xenos::ShaderType::kVertex, false, true);
  REQUIRE(CountExtInst(off, kPackHalf2x16) == 4);
  // Rounded to nearest even before the pack.
  CHECK(CountConstants(off, 0xFFFFE000) == 1);
  CHECK(CountConstants(on, 0xFFFFE000) == 1);
  CHECK(CountConstants(off, kExtendedMaxBits) == 0);
  CHECK(CountConstants(on, kExtendedMaxBits) == 1);
  CHECK(CountConstants(on, kIeeeMaxBits) == 1);
  // A standard and a halved conversion per pair.
  CHECK(CountExtInst(on, kPackHalf2x16) == 8);
}

REX_TEST_CASE("SPIR-V float16 vertex fetches read exponent 31 as finite with any setting",
              "[gpu][shader][float16_extended_range]") {
  const std::vector<u32> ucode = Float16FetchVertexUcode();
  const std::vector<u32> off = TranslateSPIRV(ucode, rex::xenos::ShaderType::kVertex, false, false);
  CHECK(TranslateSPIRV(ucode, rex::xenos::ShaderType::kVertex, false, true) == off);
  CHECK(CountExtInst(off, kUnpackHalf2x16) == 2);
  CHECK(CountConstants(off, 0x7C00) == 1);
  CHECK(CountConstants(off, 0x7C000000) == 1);
}

REX_TEST_CASE("SPIR-V interlock float16 render targets use the extended range with both settings",
              "[gpu][shader][float16_extended_range]") {
  const std::vector<u32> ucode = ColorPixelUcode();
  const std::vector<u32> off = TranslateSPIRV(ucode, rex::xenos::ShaderType::kPixel, true, false);
  // The main setting alone keeps the IEEE range in render targets.
  CHECK(TranslateSPIRV(ucode, rex::xenos::ShaderType::kPixel, true, true) == off);
  CHECK(TranslateSPIRV(ucode, rex::xenos::ShaderType::kPixel, true, false, true) == off);
  const std::vector<u32> on =
      TranslateSPIRV(ucode, rex::xenos::ShaderType::kPixel, true, true, true);
  REQUIRE(CountExtInst(off, kPackHalf2x16) > 0);
  CHECK(CountConstants(off, kExtendedMaxBits) == 0);
  CHECK(CountConstants(on, kExtendedMaxBits) == 1);
  CHECK(CountExtInst(on, kPackHalf2x16) == 2 * CountExtInst(off, kPackHalf2x16));
  CHECK(CountConstants(off, 0x7C00) == 0);
  CHECK(CountConstants(on, 0x7C00) == 1);
}

}  // namespace
