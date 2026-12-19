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
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/ucode.h>

#include <SPIRV/GLSL.std.450.h>

#include "gpu/xenos/pipeline/shader/float16_extended_range.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
namespace float16 = rex::gpu::float16;
namespace corpus = rex::test::ucode_corpus_detail;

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

constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);

/** A vfetch of four float16 values to the position. */
std::vector<u32> Float16FetchVertexUcode() {
  corpus::Instruction fetch = corpus::VertexFetchPosition(4, 0);
  constexpr u32 k16x4Float = std::to_underlying(rex::xenos::VertexFormat::k_16_16_16_16_FLOAT);
  fetch.words[1] = (fetch.words[1] & ~(u32{0x3F} << 16)) | (k16x4Float << 16);
  fetch.words[2] = 2;
  return corpus::AssembleExecs({fetch, corpus::Export(kPosition, 4)});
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

REX_TEST_CASE("SPIR-V float16 vertex fetches read exponent 31 as finite", "[gpu]") {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  const std::vector<u32> words = rex::test::TranslateSPIRV(Float16FetchVertexUcode(), options);
  CHECK(CountExtInst(words, GLSLstd450UnpackHalf2x16) == 2);
  CHECK(CountConstants(words, 0x7C00) == 1);
  CHECK(CountConstants(words, 0x7C000000) == 1);
}

}  // namespace
