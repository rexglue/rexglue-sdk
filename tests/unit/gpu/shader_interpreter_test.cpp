/**
 * @file        tests/unit/gpu/shader_interpreter_test.cpp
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
#include <memory>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "fake_title_context.h"
#include "test_memory.h"

namespace {

using rex::f32;
using rex::u32;

constexpr u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);
constexpr u32 kMulsc0 = std::to_underlying(rex::xenos::ucode::AluScalarOpcode::kMulsc0);

std::array<u32, 6> MulConstTempProgram(bool abs_constants) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (static_cast<u32>(abs_constants) << 7) | (1 << 8) | (0b0001 << 20) | (kMulsc0 << 26);
  return ucode;
}

f32 RunMulConstTemp(bool abs_constants) {
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_000_W] = std::bit_cast<u32>(-2.0f);
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  interpreter.GetTempRegisters()[0] = 3.0f;
  const auto ucode = MulConstTempProgram(abs_constants);
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  return interpreter.GetTempRegisters()[4];
}

/** Runs one scalar operation on r0.w, its result written to r1.x. */
f32 RunScalarOnTemp(rex::xenos::ucode::AluScalarOpcode opcode, f32 operand) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 8) | (0b0001 << 20) | (std::to_underlying(opcode) << 26);
  // The scalar operand is source 3, the temporary register r0, whose w a one operand op reads.
  ucode[5] = u32{1} << 29;
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 4, operand);
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  return interpreter.GetTempRegisters()[4];
}

u32 ScalarBits(rex::xenos::ucode::AluScalarOpcode opcode, f32 operand) {
  return std::bit_cast<u32>(RunScalarOnTemp(opcode, operand));
}

struct VertexFetchFormat {
  rex::xenos::VertexFormat format;
  bool is_signed = false;
  bool normalized = false;
};

/**
 * Runs one vfetch_full of vertex 0 from fetch constant 0 into r1.xyzw, with the vertex's dwords
 * at a physical address of 0x1000.
 */
std::array<f32, 4> RunVertexFetch(VertexFetchFormat fetch, std::array<u32, 2> vertex_dwords) {
  constexpr u32 kVertexAddress = 0x1000;
  std::array<u32, 6> ucode{};
  // One exec at address 1 with one instruction, a fetch.
  ucode[0] = 1 | (1 << 12) | (0b01 << 16);
  ucode[1] = kExecEnd << 12;
  // vfetch_full r1.xyzw, r0.x, vf0. Bit 19 must be one.
  ucode[3] = (1 << 12) | (1 << 19);
  ucode[4] = 0b011'010'001'000 | (static_cast<u32>(fetch.is_signed) << 12) |
             (static_cast<u32>(!fetch.normalized) << 13) | (std::to_underlying(fetch.format) << 16);
  ucode[5] = 2;

  auto& memory = rex::test::GetTestMemory();
  std::copy(vertex_dwords.begin(), vertex_dwords.end(),
            memory.TranslatePhysical<u32*>(kVertexAddress));
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::VertexFetch fetch_constant{};
  fetch_constant.type = rex::xenos::FetchConstantType::kVertex;
  fetch_constant.address = kVertexAddress >> 2;
  fetch_constant.endian = rex::xenos::Endian::kNone;
  fetch_constant.size = 2;
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0] = fetch_constant.dword_0;
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_FETCH_00_1] = fetch_constant.dword_1;

  rex::test::FakeTitleContext title(memory);
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 8, 0.0f);
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  std::array<f32, 4> result;
  std::copy_n(interpreter.GetTempRegisters() + 4, 4, result.begin());
  return result;
}

}  // namespace

REX_TEST_CASE("A scalar constant and temp operation takes the absolute value of both operands",
              "[gpu][shader][interpreter]") {
  CHECK(RunMulConstTemp(true) == 6.0f);
}

REX_TEST_CASE(
    "A scalar constant and temp operation keeps the operand signs without the absolute flag",
    "[gpu][shader][interpreter]") {
  CHECK(RunMulConstTemp(false) == -6.0f);
}

REX_TEST_CASE("Transcendental results are rounded to 21 mantissa bits, halfway away from zero",
              "[gpu][shader][interpreter]") {
  using rex::xenos::ucode::AluScalarOpcode;
  // 1 / 3 is 0x3EAAAAAB as a float. Its two lowest bits, 0b11, are past the 21 kept bits, so the
  // result rounds up, away from zero.
  CHECK(ScalarBits(AluScalarOpcode::kRcp, 3.0f) == 0x3EAAAAACu);
  CHECK(ScalarBits(AluScalarOpcode::kRcp, -3.0f) == 0xBEAAAAACu);
  CHECK(ScalarBits(AluScalarOpcode::kRcpc, 3.0f) == 0x3EAAAAACu);
  CHECK(ScalarBits(AluScalarOpcode::kRcpf, 3.0f) == 0x3EAAAAACu);
  // The square root of 2 is 0x3FB504F3.
  CHECK(ScalarBits(AluScalarOpcode::kSqrt, 2.0f) == 0x3FB504F4u);
  // The host's exp2 may differ by an ulp, but the result keeps only 21 mantissa bits.
  CHECK((ScalarBits(AluScalarOpcode::kExp, 0.5f) & 3u) == 0);
  // 1 / sqrt(3) is 0x3F13CD3A: 0b10 is halfway, which rounds up.
  CHECK(ScalarBits(AluScalarOpcode::kRsq, 3.0f) == 0x3F13CD3Cu);
  // Results that fit in 21 bits are unchanged.
  CHECK(RunScalarOnTemp(AluScalarOpcode::kRcp, 2.0f) == 0.5f);
  CHECK(RunScalarOnTemp(AluScalarOpcode::kLog, 8.0f) == 3.0f);
  CHECK(RunScalarOnTemp(AluScalarOpcode::kRsq, 4.0f) == 0.5f);
  // Infinity stays infinity.
  CHECK(ScalarBits(AluScalarOpcode::kRcp, 0.0f) == 0x7F800000u);
}

REX_TEST_CASE("Unsigned packed vertex fetches read each component from its own bits",
              "[gpu][shader][interpreter]") {
  using rex::xenos::VertexFormat;
  CHECK(RunVertexFetch({VertexFormat::k_8_8_8_8}, {0x44332211}) ==
        std::array<f32, 4>{0x11, 0x22, 0x33, 0x44});
  const u32 dword_2_10_10_10 = (3u << 30) | (0x155u << 20) | (0x0AAu << 10) | 0x2FFu;
  CHECK(RunVertexFetch({VertexFormat::k_2_10_10_10}, {dword_2_10_10_10}) ==
        std::array<f32, 4>{0x2FF, 0x0AA, 0x155, 3});
  const u32 dword_10_11_11 = (0x2AAu << 22) | (0x555u << 11) | 0x123u;
  const auto fetched_10_11_11 = RunVertexFetch({VertexFormat::k_10_11_11}, {dword_10_11_11});
  CHECK(fetched_10_11_11[0] == 0x123);
  CHECK(fetched_10_11_11[1] == 0x555);
  CHECK(fetched_10_11_11[2] == 0x2AA);
  const u32 dword_11_11_10 = (0x555u << 21) | (0x2AAu << 10) | 0x123u;
  const auto fetched_11_11_10 = RunVertexFetch({VertexFormat::k_11_11_10}, {dword_11_11_10});
  CHECK(fetched_11_11_10[0] == 0x123);
  CHECK(fetched_11_11_10[1] == 0x2AA);
  CHECK(fetched_11_11_10[2] == 0x555);
  const auto fetched_16_16 = RunVertexFetch({VertexFormat::k_16_16}, {0xBEEF1234});
  CHECK(fetched_16_16[0] == 0x1234);
  CHECK(fetched_16_16[1] == 0xBEEF);
  CHECK(RunVertexFetch({VertexFormat::k_16_16_16_16}, {0x22221111, 0x44443333}) ==
        std::array<f32, 4>{0x1111, 0x2222, 0x3333, 0x4444});
}

REX_TEST_CASE("Normalized unsigned packed vertex fetches divide each component by its own maximum",
              "[gpu][shader][interpreter]") {
  using rex::xenos::VertexFormat;
  CHECK(RunVertexFetch({VertexFormat::k_8_8_8_8, false, true}, {0xFF330000}) ==
        std::array<f32, 4>{0.0f, 0.0f, 0x33 / 255.0f, 1.0f});
  CHECK(RunVertexFetch({VertexFormat::k_2_10_10_10, false, true}, {(1u << 30) | (0x3FFu << 20)}) ==
        std::array<f32, 4>{0.0f, 0.0f, 1.0f, 1 / 3.0f});
}

REX_TEST_CASE("Signed packed vertex fetches read the first component from bit 0",
              "[gpu][shader][interpreter]") {
  using rex::xenos::VertexFormat;
  CHECK(RunVertexFetch({VertexFormat::k_8_8_8_8, true}, {0x7F80FF01}) ==
        std::array<f32, 4>{1, -1, -128, 127});
  CHECK(RunVertexFetch({VertexFormat::k_16_16, true}, {0x8000FFFE})[0] == -2);
}
