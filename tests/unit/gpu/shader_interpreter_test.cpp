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
