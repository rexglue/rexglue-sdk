/**
 * @file        tests/unit/gpu/float16_render_target_bits_test.cpp
 * @brief       Float16 bits of 16-bit float host render targets written through 16-bit unorm views.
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
#include <cstddef>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/ucode.h>

#include <SPIRV/GLSL.std.450.h>

#include "float16_extended_range_scope.h"
#include "gpu/xenos/pipeline/shader/float16_extended_range.h"
#include "gpu/xenos/pipeline/render_target/float16_bits.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
using rex::gpu::SPIRVShaderTranslator;
namespace float16 = rex::gpu::float16;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;

/** A host f32tof16 rounding to nearest even, for values the conversion doesn't overflow. */
u16 HostToF16(f32 value) {
  return rex::xenos::FloatToHalf(value, true, true);
}

/** The float16 bits PackColorFloat16 gives a color component. */
u16 ShaderFloat16Bits(f32 value, bool extended_range) {
  if (extended_range) {
    return float16::Float32ToExtendedRangeSteps(value, HostToF16);
  }
  if (std::isnan(value)) {
    value = 0.0f;
  }
  return HostToF16(std::clamp(value, -float16::kIeeeMax, float16::kIeeeMax));
}

/** The pixel shader output for the bits. */
f32 ShaderOutput(u16 bits) {
  return static_cast<f32>(bits) * rex::gpu::float16_bits::kUnorm16Scale;
}

/** The Vulkan float to 16-bit unorm conversion, rounding to nearest, in float or double. */
u16 HostUnorm16(f32 value, bool in_double) {
  value = std::clamp(value, 0.0f, 1.0f);
  return static_cast<u16>(in_double ? std::nearbyint(static_cast<double>(value) * 65535.0)
                                    : std::nearbyint(value * 65535.0f));
}

REX_TEST_CASE("A 16-bit unorm view stores every float16 bit pattern the shader writes",
              "[gpu][vulkan][float16_render_target_bits]") {
  u32 float_mismatches = 0;
  u32 double_mismatches = 0;
  for (u32 bits = 0; bits <= 0xFFFF; ++bits) {
    const f32 output = ShaderOutput(static_cast<u16>(bits));
    float_mismatches += HostUnorm16(output, false) != bits;
    double_mismatches += HostUnorm16(output, true) != bits;
  }
  CHECK(float_mismatches == 0);
  CHECK(double_mismatches == 0);
  CHECK(ShaderOutput(0xFFFF) == 1.0f);
}

REX_TEST_CASE("Float16 render target bits convert like the interlock pack",
              "[gpu][vulkan][float16_render_target_bits]") {
  const auto check = [](f32 value, u16 ieee, u16 extended) {
    INFO("value " << value);
    CHECK(ShaderFloat16Bits(value, false) == ieee);
    CHECK(ShaderFloat16Bits(value, true) == extended);
    CHECK(HostUnorm16(ShaderOutput(ieee), true) == ieee);
    CHECK(HostUnorm16(ShaderOutput(extended), true) == extended);
  };
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  check(0.0f, 0x0000, 0x0000);
  check(-0.0f, 0x8000, 0x8000);
  check(1.0f, 0x3C00, 0x3C00);
  check(-2.0f, 0xC000, 0xC000);
  check(0.1f, 0x2E66, 0x2E66);
  check(65504.0f, 0x7BFF, 0x7BFF);
  // Exponent 31 is infinity in an IEEE float16 view, and an ordinary exponent on the Xenos.
  check(65536.0f, 0x7BFF, 0x7C00);
  check(-98304.0f, 0xFBFF, 0xFE00);
  check(131008.0f, 0x7BFF, 0x7FFF);
  check(kInfinity, 0x7BFF, 0x7FFF);
  check(-kInfinity, 0xFBFF, 0xFFFF);
  check(std::numeric_limits<f32>::quiet_NaN(), 0x0000, 0x0000);
}

constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);
constexpr u32 kColor1 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor1);

/** max oC0, r1, r1, and the same to oC1 with two targets. */
std::vector<u32> ColorPixelUcode(bool two_targets) {
  std::vector<corpus::Instruction> instructions{
      corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {1, true}, {1, true}, {0, true})};
  if (two_targets) {
    instructions.push_back(
        corpus::Alu(Vector::kMax, kColor1, true, 0b1111, {1, true}, {1, true}, {0, true}));
  }
  return corpus::AssembleExecs(instructions);
}

std::vector<u32> Translate(bool two_targets, bool float16_bits, bool fsi = false,
                           bool extended_range = false) {
  rex::test::ScopedFloat16ExtendedRange scope(extended_range, extended_range);
  rex::test::SPIRVTranslateOptions options;
  options.fsi = fsi;
  options.float16_render_target_bits = float16_bits;
  return rex::test::TranslateSPIRV(ColorPixelUcode(two_targets), options);
}

/** Calls f(opcode, word offset) for every instruction. */
template <typename F>
void ForEachInstruction(const std::vector<u32>& words, F&& f) {
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    f(static_cast<spv::Op>(words[i] & 0xFFFF), i);
  }
}

u32 CountConstants(const std::vector<u32>& words, u32 value) {
  u32 count = 0;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    count +=
        static_cast<u32>(op == spv::OpConstant && (words[i] >> 16) == 4 && words[i + 3] == value);
  });
  return count;
}

u32 CountOps(const std::vector<u32>& words, spv::Op op_counted) {
  u32 count = 0;
  ForEachInstruction(words,
                     [&](spv::Op op, size_t) { count += static_cast<u32>(op == op_counted); });
  return count;
}

u32 CountExtInst(const std::vector<u32>& words, u32 instruction) {
  u32 count = 0;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    count += static_cast<u32>(op == spv::OpExtInst && (words[i] >> 16) >= 5 &&
                              words[i + 4] == instruction);
  });
  return count;
}

/** The Offset decoration of a member of the struct with a member of the name, or UINT32_MAX. */
u32 MemberOffset(const std::vector<u32>& words, const std::string& name) {
  u32 struct_id = UINT32_MAX;
  u32 member = UINT32_MAX;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    if (op != spv::OpMemberName) {
      return;
    }
    const char* member_name = reinterpret_cast<const char*>(&words[i + 3]);
    if (name == member_name) {
      struct_id = words[i + 1];
      member = words[i + 2];
    }
  });
  u32 offset = UINT32_MAX;
  ForEachInstruction(words, [&](spv::Op op, size_t i) {
    if (op == spv::OpMemberDecorate && words[i + 1] == struct_id && words[i + 2] == member &&
        words[i + 3] == spv::DecorationOffset) {
      offset = words[i + 4];
    }
  });
  return offset;
}

constexpr u32 kScaleBits = std::bit_cast<u32>(rex::gpu::float16_bits::kUnorm16Scale);

REX_TEST_CASE("SPIR-V host render targets write float16 bits only with the setting",
              "[gpu][shader][float16_render_target_bits]") {
  const std::vector<u32> off = Translate(false, false);
  const std::vector<u32> on = Translate(false, true);
  CHECK(CountConstants(off, kScaleBits) == 0);
  CHECK(CountExtInst(off, GLSLstd450PackHalf2x16) == 0);
  CHECK(CountConstants(on, kScaleBits) == 1);
  // Two pairs of the target.
  CHECK(CountExtInst(on, GLSLstd450PackHalf2x16) == 2);
  CHECK(CountConstants(on, 0x477FE000) == 1);
  // The target's bit of the system constant.
  CHECK(CountOps(on, spv::OpSelectionMerge) == CountOps(off, spv::OpSelectionMerge) + 1);
  CHECK(MemberOffset(on, "color_float16_bits") ==
        offsetof(SPIRVShaderTranslator::SystemConstants, color_float16_bits));

  const std::vector<u32> two_off = Translate(true, false);
  const std::vector<u32> two_on = Translate(true, true);
  CHECK(CountExtInst(two_on, GLSLstd450PackHalf2x16) == 4);
  CHECK(CountOps(two_on, spv::OpSelectionMerge) == CountOps(two_off, spv::OpSelectionMerge) + 2);
}

REX_TEST_CASE("SPIR-V float16 render target bits take the extended range with its setting",
              "[gpu][shader][float16_render_target_bits]") {
  const std::vector<u32> on = Translate(false, true, false, true);
  // A standard and a halved conversion per pair.
  CHECK(CountExtInst(on, GLSLstd450PackHalf2x16) == 4);
  CHECK(CountConstants(on, 0x47FFE000) == 1);
  CHECK(CountConstants(on, kScaleBits) == 1);
}

REX_TEST_CASE("SPIR-V float16 render target bits leave the interlock path unchanged",
              "[gpu][shader][float16_render_target_bits]") {
  CHECK(Translate(false, true, true) == Translate(false, false, true));
  CHECK(CountConstants(Translate(false, true, true), kScaleBits) == 0);
}

}  // namespace
