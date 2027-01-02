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
#include <cfloat>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "xenos/shader/interpreter.h"
#include "console_records.h"
#include "fake_title_context.h"
#include "test_memory.h"
#include "ucode_corpus.h"
#include "vertex_records.h"

namespace {

using rex::f32;
using rex::u32;

constexpr u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);
constexpr u32 kMulsc0 = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kMulsc0);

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

f32 RunRelativeConstant(rex::xenos::ShaderType shader_type, f32 address, u32 constant) {
  std::array<u32, 9> ucode{};
  ucode[0] = 1 | (2 << 12);
  ucode[1] = kExecEnd << 12;
  // maxa r0, r0, then max r1, c[a0 + constant], c[a0 + constant].
  ucode[5] =
      (std::to_underlying(rex::xenos::ucode::ALUVectorOpcode::kMaxA) << 24) | (u32{0b111} << 29);
  ucode[6] = 1 | (0b1111 << 16);
  ucode[7] = u32{0b111} << 29;
  ucode[8] = (constant << 8) | (constant << 16) |
             (std::to_underlying(rex::xenos::ucode::ALUVectorOpcode::kMax) << 24);
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  (*registers)[rex::xenos::Register::SQ_VS_CONST] = 0x000FF000;
  (*registers)[rex::xenos::Register::SQ_PS_CONST] = 0x000FF100;
  for (u32 i = 0; i < 512; ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + i * 4] =
        std::bit_cast<u32>(static_cast<f32>(i));
  }
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 4, address);
  interpreter.SetShader(shader_type, ucode.data());
  interpreter.Execute();
  return interpreter.GetTempRegisters()[4];
}

/** Runs one scalar operation on r0.w, its result written to r1.x. */
f32 RunScalarOnTemp(rex::xenos::ucode::ALUScalarOpcode opcode, f32 operand) {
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

u32 ScalarBits(rex::xenos::ucode::ALUScalarOpcode opcode, f32 operand) {
  return std::bit_cast<u32>(RunScalarOnTemp(opcode, operand));
}

/** Runs one vector operation of a vertex shader on r0, r1 and r2, its result written to r3. */
std::array<u32, 4> VectorBits(rex::xenos::ucode::ALUVectorOpcode opcode,
                              const std::array<std::array<u32, 4>, 3>& sources) {
  constexpr u32 kRetainPrev = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kRetainPrev);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = 3 | (0b1111 << 16) | (kRetainPrev << 26);
  // Sources r0, r1 and r2, all temporary registers.
  ucode[5] = 2 | (1 << 8) | (std::to_underlying(opcode) << 24) | (u32{0b111} << 29);
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  for (size_t i = 0; i < sources.size(); ++i) {
    for (size_t j = 0; j < 4; ++j) {
      interpreter.GetTempRegisters()[i * 4 + j] = std::bit_cast<f32>(sources[i][j]);
    }
  }
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  std::array<u32, 4> result;
  for (size_t j = 0; j < 4; ++j) {
    result[j] = std::bit_cast<u32>(interpreter.GetTempRegisters()[12 + j]);
  }
  return result;
}

struct VertexFetchFormat {
  rex::xenos::VertexFormat format;
  bool is_signed = false;
  bool normalized = false;
  u32 swizzle = 0b011'010'001'000;
};

struct VertexFetchInput {
  /** Of the register before the fetch. */
  f32 temp = 0.0f;
  f32 index = 0.0f;
  u32 size = 2;
  u32 fetch_flags = 0;
};

/**
 * Runs a vfetch of vertex 0 with the vertex dwords at kVertexAddress, or at physical_address when
 * given, through a fetch constant at fetch_address.
 */
constexpr u32 kVertexAddress = 0x1000;
std::array<f32, 4> RunVertexFetch(VertexFetchFormat fetch, std::vector<u32> vertex_dwords,
                                  VertexFetchInput input = {}, u32 fetch_address = kVertexAddress,
                                  u32 physical_address = kVertexAddress) {
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12) | (0b01 << 16);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 12) | (1 << 19);
  ucode[4] = fetch.swizzle | (static_cast<u32>(fetch.is_signed) << 12) |
             (static_cast<u32>(!fetch.normalized) << 13) | (std::to_underlying(fetch.format) << 16);
  ucode[5] = 2;

  auto& memory = rex::test::GetTestMemory();
  for (u32 i = 0; i < vertex_dwords.size(); ++i) {
    *memory.TranslatePhysical<u32*>(physical_address + i * sizeof(u32)) = vertex_dwords[i];
  }
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::VertexFetch fetch_constant{};
  fetch_constant.type = rex::xenos::FetchConstantType::kVertex;
  fetch_constant.address = fetch_address >> 2;
  fetch_constant.endian = rex::xenos::Endian::kNone;
  fetch_constant.size = input.size;
  fetch_constant.dword_1 |= input.fetch_flags;
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0] = fetch_constant.dword_0;
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_FETCH_00_1] = fetch_constant.dword_1;

  rex::test::FakeTitleContext title(memory);
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 4, input.index);
  std::fill_n(interpreter.GetTempRegisters() + 4, 4, input.temp);
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  std::array<f32, 4> result;
  std::copy_n(interpreter.GetTempRegisters() + 4, 4, result.begin());
  return result;
}

constexpr u32 kLoopStart = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopStart);
constexpr u32 kLoopEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopEnd);
constexpr u32 kExec = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExec);
constexpr u32 kMax = std::to_underlying(rex::xenos::ucode::ALUVectorOpcode::kMax);

struct ControlFlow {
  u32 low;
  u32 high;
};

ControlFlow LoopStart(u32 skip_address, u32 loop_id) {
  return {skip_address | (loop_id << 16), kLoopStart << 12};
}

ControlFlow LoopEnd(u32 body_address, u32 loop_id) {
  return {body_address | (loop_id << 16), kLoopEnd << 12};
}

ControlFlow Exec(u32 address, u32 count, bool end = false) {
  return {address | (count << 12), (end ? kExecEnd : kExec) << 12};
}

std::array<u32, 3> CopyC0ToLoopRelative(u32 dest) {
  return {dest | (1 << 6) | (0b1111 << 16), 0, kMax << 24};
}

struct LoopConstantValue {
  u32 count;
  u32 start;
  rex::i32 step = 1;
};

std::array<f32, 64> RunLoops(std::span<const ControlFlow> control_flow,
                             std::span<const std::array<u32, 3>> alu,
                             std::span<const LoopConstantValue> loop_constants) {
  const u32 cf_pairs = static_cast<u32>((control_flow.size() + 1) / 2);
  std::vector<u32> ucode(size_t{3} * (cf_pairs + alu.size()));
  for (size_t i = 0; i < control_flow.size(); ++i) {
    ControlFlow cf = control_flow[i];
    if ((cf.high >> 12) == kExec || (cf.high >> 12) == kExecEnd) {
      cf.low += cf_pairs;
    }
    u32* pair = &ucode[3 * (i / 2)];
    if (i & 1) {
      pair[1] |= cf.low << 16;
      pair[2] = (cf.low >> 16) | (cf.high << 16);
    } else {
      pair[0] = cf.low;
      pair[1] = cf.high;
    }
  }
  for (size_t i = 0; i < alu.size(); ++i) {
    std::copy(alu[i].begin(), alu[i].end(), &ucode[3 * (cf_pairs + i)]);
  }

  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  for (u32 i = 0; i < 4; ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + i] =
        std::bit_cast<u32>(1.0f);
  }
  for (size_t i = 0; i < loop_constants.size(); ++i) {
    rex::xenos::LoopConstant loop_constant{};
    loop_constant.count = loop_constants[i].count;
    loop_constant.start = loop_constants[i].start;
    loop_constant.step = loop_constants[i].step;
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_LOOP_00) + i] =
        loop_constant.value;
  }
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 64 * 4, 0.0f);
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  std::array<f32, 64> x;
  for (u32 i = 0; i < 64; ++i) {
    x[i] = interpreter.GetTempRegisters()[size_t{i} * 4];
  }
  return x;
}

std::vector<u32> WrittenTemps(const std::array<f32, 64>& x) {
  std::vector<u32> written;
  for (u32 i = 0; i < 64; ++i) {
    if (x[i] == 1.0f) {
      written.push_back(i);
    }
  }
  return written;
}

/**
 * Runs each record as a vfetch of vertex 0 into a register that holds the preload of the record,
 * and checks the components of its mask against the console words.
 */
void CheckConsoleFetches(std::span<const rex::test::FetchRecord> records) {
  auto& memory = rex::test::GetTestMemory();
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::VertexFetch fetch_constant{};
  fetch_constant.type = rex::xenos::FetchConstantType::kVertex;
  fetch_constant.address = kVertexAddress >> 2;
  fetch_constant.endian = rex::xenos::Endian::kNone;
  fetch_constant.size = 4;
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0] = fetch_constant.dword_0;
  (*registers)[rex::xenos::Register::SHADER_CONSTANT_FETCH_00_1] = fetch_constant.dword_1;
  rex::test::FakeTitleContext title(memory);
  rex::gpu::ShaderInterpreter interpreter(*registers, title);

  size_t matched = 0;
  std::string misses;
  for (size_t i = 0; i < records.size(); ++i) {
    const rex::test::FetchRecord& record = records[i];
    shader_test::VtxFetchFields fields;
    fields.destination = 1;
    fields.format = record.fetch.format_number;
    fields.is_signed = record.fetch.is_signed;
    fields.is_integer = record.fetch.is_integer;
    fields.exp_adjust = record.fetch.exp_adjust;
    fields.signed_rf_mode = record.fetch.signed_rf_mode;
    fields.destination_swizzle = record.fetch.destination_swizzle;
    shader_test::Program program;
    program.Add(shader_test::Exec(0, 1, shader_test::Sequence({true}), true));
    program.AddBody(fields);
    const std::vector<u32> ucode = program.Words();
    std::memcpy(memory.TranslatePhysical<u32*>(kVertexAddress), record.element.data(),
                sizeof(record.element));
    f32* const temps = interpreter.GetTempRegisters();
    std::fill_n(temps, 4, 0.0f);
    std::memcpy(temps + 4, record.preload.data(), sizeof(record.preload));
    interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
    interpreter.Execute();
    std::array<u32, 4> result;
    std::memcpy(result.data(), temps + 4, sizeof(result));
    bool is_match = true;
    for (u32 component = 0; component < 4; ++component) {
      if (record.mask & (1u << component)) {
        is_match &= result[component] == record.expected[component];
      }
    }
    matched += is_match;
    if (!is_match && i + 1 - matched <= 16) {
      misses += std::format(
          "record {} format {} signed {} integer {} exp {} rf {} element {:08X} {:08X} {:08X} "
          "{:08X} mask {:X} console {:08X} {:08X} {:08X} {:08X} interpreter {:08X} {:08X} "
          "{:08X} {:08X}\n",
          i, record.fetch.format_number, record.fetch.is_signed, record.fetch.is_integer,
          record.fetch.exp_adjust, record.fetch.signed_rf_mode, record.element[0],
          record.element[1], record.element[2], record.element[3], record.mask, record.expected[0],
          record.expected[1], record.expected[2], record.expected[3], result[0], result[1],
          result[2], result[3]);
    }
  }
  INFO(misses);
  INFO("matched " << matched << " of " << records.size() << " records");
  CHECK(!records.empty());
  CHECK(matched == records.size());
}

/** The records of one signed_rf_mode value of V-ROUND or V-SIGNED. */
std::vector<rex::test::FetchRecord> ReadRFModeRecords(const char* file, u32 signed_rf_mode) {
  std::vector<rex::test::FetchRecord> records = rex::test::ReadFixedPointRecords(file);
  std::erase_if(records, [signed_rf_mode](const rex::test::FetchRecord& record) {
    return record.fetch.signed_rf_mode != signed_rf_mode;
  });
  return records;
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

REX_TEST_CASE("A scalar operation beside maxa reads its constant with the previous a0", "[gpu]") {
  std::array<u32, 9> ucode{};
  ucode[0] = 1 | (2 << 12);
  ucode[1] = kExecEnd << 12;
  // maxa r0, r0 + nop, then maxa r1, r1 + maxs r2.x, c[a0 + 8].xx, with the scalar's a0 from r0.w.
  constexpr u32 kMaxAOfTemps =
      (std::to_underlying(rex::xenos::ucode::ALUVectorOpcode::kMaxA) << 24) | (u32{0b11} << 30);
  constexpr u32 kMaxs = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kMaxs);
  constexpr u32 kRetainPrev = std::to_underlying(rex::xenos::ucode::ALUScalarOpcode::kRetainPrev);
  ucode[3] = kRetainPrev << 26;
  ucode[5] = kMaxAOfTemps;
  ucode[6] = (2 << 8) | (0b0001 << 20) | (kMaxs << 26);
  ucode[7] = 0b01 | (u32{0b101} << 29);
  ucode[8] = kMaxAOfTemps | (1 << 16) | (1 << 8) | 8;
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  (*registers)[rex::xenos::Register::SQ_VS_CONST] = 0x000FF000;
  for (u32 i = 0; i < 1024; ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + i] =
        // NOLINTNEXTLINE(bugprone-integer-division): a constant has 4 components
        std::bit_cast<u32>(static_cast<f32>(i / 4));
  }
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 4, 5.0f);
  std::fill_n(interpreter.GetTempRegisters() + 4, 4, 40.0f);
  interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
  interpreter.Execute();
  CHECK(interpreter.GetTempRegisters()[8] == 13.0f);
}

REX_TEST_CASE("Relative constants out of the range read constant 0 of the vertex shader", "[gpu]") {
  for (const auto shader_type : {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel}) {
    const u32 base = shader_type == rex::xenos::ShaderType::kVertex ? 0 : 256;
    CHECK(RunRelativeConstant(shader_type, 0.0f, 0) == static_cast<f32>(base));
    CHECK(RunRelativeConstant(shader_type, 200.0f, 55) == static_cast<f32>(base + 255));
    CHECK(RunRelativeConstant(shader_type, -20.0f, 25) == static_cast<f32>(base + 5));
    for (const auto& [address, constant] : {std::pair{-1.0f, 0u},
                                            {200.0f, 56u},
                                            {255.0f, 1u},
                                            {256.0f, 0u},
                                            {1000.0f, 0u},
                                            {-1000.0f, 255u}}) {
      CAPTURE(address, constant);
      CHECK(RunRelativeConstant(shader_type, address, constant) == 0.0f);
    }
  }
}

REX_TEST_CASE("Transcendental results are rounded to 21 mantissa bits, halfway away from zero",
              "[gpu][shader][interpreter]") {
  using rex::xenos::ucode::ALUScalarOpcode;
  // 1 / 3 is 0x3EAAAAAB as a float. Its two lowest bits, 0b11, are past the 21 kept bits, so the
  // result rounds up, away from zero.
  CHECK(ScalarBits(ALUScalarOpcode::kRcp, 3.0f) == 0x3EAAAAACu);
  CHECK(ScalarBits(ALUScalarOpcode::kRcp, -3.0f) == 0xBEAAAAACu);
  CHECK(ScalarBits(ALUScalarOpcode::kRcpc, 3.0f) == 0x3EAAAAACu);
  CHECK(ScalarBits(ALUScalarOpcode::kRcpf, 3.0f) == 0x3EAAAAACu);
  // The square root of 2 is 0x3FB504F3.
  CHECK(ScalarBits(ALUScalarOpcode::kSqrt, 2.0f) == 0x3FB504F4u);
  // The host's exp2 may differ by an ulp, but the result keeps only 21 mantissa bits.
  CHECK((ScalarBits(ALUScalarOpcode::kExp, 0.5f) & 3u) == 0);
  // 1 / sqrt(3) is 0x3F13CD3A: 0b10 is halfway, which rounds up.
  CHECK(ScalarBits(ALUScalarOpcode::kRsq, 3.0f) == 0x3F13CD3Cu);
  // Results that fit in 21 bits are unchanged.
  CHECK(RunScalarOnTemp(ALUScalarOpcode::kRcp, 2.0f) == 0.5f);
  CHECK(RunScalarOnTemp(ALUScalarOpcode::kLog, 8.0f) == 3.0f);
  CHECK(RunScalarOnTemp(ALUScalarOpcode::kRsq, 4.0f) == 0.5f);
  // Infinity stays infinity.
  CHECK(ScalarBits(ALUScalarOpcode::kRcp, 0.0f) == 0x7F800000u);
}

REX_TEST_CASE("Vertex shader selections compare denormals as zeros and return the operand bits",
              "[gpu]") {
  using rex::xenos::ucode::ALUScalarOpcode;
  using rex::xenos::ucode::ALUVectorOpcode;
  using Bits = std::array<u32, 4>;
  constexpr u32 kDenormal = 0x00000001;
  constexpr u32 kNegativeDenormal = 0x80000001;
  constexpr u32 kNegativeZero = 0x80000000;
  constexpr u32 kOne = 0x3F800000;
  // A tie of zeros keeps the first operand of max and the second of min.
  CHECK(VectorBits(ALUVectorOpcode::kMax, {{{kDenormal, kNegativeDenormal, kOne, kDenormal},
                                            {kNegativeZero, 0, 0x00000002, 0x00000002},
                                            {}}}) ==
        Bits{kDenormal, kNegativeDenormal, kOne, kDenormal});
  CHECK(VectorBits(ALUVectorOpcode::kMin, {{{kNegativeZero, kOne, kDenormal, kNegativeDenormal},
                                            {kDenormal, kNegativeDenormal, kNegativeZero, kOne},
                                            {}}}) ==
        Bits{kDenormal, kNegativeDenormal, kNegativeZero, kNegativeDenormal});
  // A denormal condition is 0.
  CHECK(VectorBits(ALUVectorOpcode::kCndEq, {{{kDenormal, kOne, kNegativeDenormal, 0},
                                              {kNegativeDenormal, kOne, kDenormal, kDenormal},
                                              {kOne, kDenormal, kOne, kOne}}}) ==
        Bits{kNegativeDenormal, kDenormal, kDenormal, kDenormal});
  // maxs of an operand with itself moves it.
  CHECK(ScalarBits(ALUScalarOpcode::kMaxs, std::bit_cast<f32>(kNegativeDenormal)) ==
        kNegativeDenormal);
}

REX_TEST_CASE("Unsigned packed vertex fetches read each component from its own bits", "[gpu]") {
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
              "[gpu]") {
  using rex::xenos::VertexFormat;
  CHECK(RunVertexFetch({VertexFormat::k_8_8_8_8, false, true}, {0xFF330000}) ==
        std::array<f32, 4>{0.0f, 0.0f, std::nextafter(0x33 / 255.0f, 0.0f), 1.0f});
  CHECK(RunVertexFetch({VertexFormat::k_2_10_10_10, false, true}, {(1u << 30) | (0x3FFu << 20)}) ==
        std::array<f32, 4>{0.0f, 0.0f, 1.0f, std::nextafter(1 / 3.0f, 0.0f)});
}

REX_TEST_CASE("Vertex fetches leave the components that a format lacks", "[gpu]") {
  using rex::xenos::VertexFormat;
  // The register has 0 before the fetch, and the swizzle's constants are written with any format.
  CHECK(RunVertexFetch({VertexFormat::k_16_16}, {0x00020001}) == std::array<f32, 4>{1, 2, 0, 0});
  CHECK(RunVertexFetch({VertexFormat::k_32}, {7}, {.temp = 5.0f}) ==
        std::array<f32, 4>{7, 5, 5, 5});
  CHECK(RunVertexFetch({VertexFormat::k_32, false, false, 0b011'101'100'000}, {7},
                       {.temp = 5.0f}) == std::array<f32, 4>{7, 0, 1, 5});
  // The packed formats with 3 components repeat X.
  CHECK(RunVertexFetch({VertexFormat::k_10_11_11}, {0x00000123}, {.temp = 5.0f}) ==
        std::array<f32, 4>{0x123, 0, 0, 0x123});
  CHECK(RunVertexFetch({VertexFormat::k_11_11_10}, {0x00000123}, {.temp = 5.0f}) ==
        std::array<f32, 4>{0x123, 0, 0, 0x123});
}

REX_TEST_CASE("Vertex format numbers without a name read as one that has a name", "[gpu]") {
  using rex::xenos::VertexFormat;
  for (u32 format : {0u, 2u, 4u, 8u, 15u}) {
    CAPTURE(format);
    CHECK(RunVertexFetch({static_cast<VertexFormat>(format)}, {0x44332211}) ==
          std::array<f32, 4>{0x11, 0x22, 0x33, 0x44});
  }
  for (u32 format : {46u, 51u, 54u, 59u, 62u}) {
    CAPTURE(format);
    CHECK(RunVertexFetch({static_cast<VertexFormat>(format)},
                         {0x3F800000, 0x40000000, 0x40400000, 0x40800000},
                         {.size = 4}) == std::array<f32, 4>{1, 2, 3, 4});
  }
  for (u32 format = 0; format < 64; ++format) {
    CAPTURE(format);
    const VertexFormat fetched =
        rex::xenos::GetFetchedVertexFormat(static_cast<VertexFormat>(format));
    CHECK(rex::xenos::GetVertexFormatComponentCount(fetched) > 0);
    CHECK(rex::xenos::GetFetchedVertexFormat(fetched) == fetched);
  }
}

REX_TEST_CASE("Vertex fetches outside of the buffer read its last dword or zero", "[gpu]") {
  using rex::xenos::VertexFormat;
  constexpr VertexFetchFormat kTwoDwords = {VertexFormat::k_32_32};
  constexpr u32 kZeroOutside = u32{1} << 26;
  constexpr u32 kNoLimit = u32{1} << 30;
  const auto run = [&](f32 index, u32 size, u32 flags) {
    const auto result = RunVertexFetch(kTwoDwords, {100, 200},
                                       {.index = index, .size = size, .fetch_flags = flags});
    return std::pair(result[0], result[1]);
  };
  CHECK(run(0, 2, 0) == std::pair(100.0f, 200.0f));
  CHECK(run(0, 1, 0) == std::pair(100.0f, 100.0f));
  CHECK(run(0, 1, kZeroOutside) == std::pair(100.0f, 0.0f));
  CHECK(run(0, 1, kNoLimit) == std::pair(100.0f, 200.0f));
  CHECK(run(0, 1, kZeroOutside | kNoLimit) == std::pair(100.0f, 200.0f));
  CHECK(run(1000, 2, 0) == std::pair(200.0f, 200.0f));
  CHECK(run(1000, 2, kZeroOutside) == std::pair(0.0f, 0.0f));
  // A negative index reads the first vertex.
  CHECK(run(-5, 2, kZeroOutside) == std::pair(100.0f, 200.0f));
  // A size of 0 keeps the first dword.
  CHECK(run(0, 0, 0) == std::pair(100.0f, 0.0f));
  CHECK(run(0, 0, kZeroOutside) == std::pair(100.0f, 0.0f));
}

REX_TEST_CASE("Signed packed vertex fetches read the first component from bit 0", "[gpu]") {
  using rex::xenos::VertexFormat;
  CHECK(RunVertexFetch({VertexFormat::k_8_8_8_8, true}, {0x7F80FF01}) ==
        std::array<f32, 4>{1, -1, -128, 127});
  CHECK(RunVertexFetch({VertexFormat::k_16_16, true}, {0x8000FFFE})[0] == -2);
}

REX_TEST_CASE("aL is the counter of the loop that is running", "[gpu]") {
  const std::array control_flow{LoopStart(3, 0), Exec(0, 1), LoopEnd(1, 0), Exec(0, 0, true)};
  const std::vector<std::array<u32, 3>> alu{CopyC0ToLoopRelative(0)};
  const std::array loops{LoopConstantValue{3, 5}};
  CHECK(WrittenTemps(RunLoops(control_flow, alu, loops)) == std::vector<u32>{5, 6, 7});
}

REX_TEST_CASE("Each loop frees its level of the loop stack when it ends", "[gpu]") {
  const std::array control_flow{LoopStart(3, 0), Exec(0, 1),       LoopEnd(1, 0),   LoopStart(6, 1),
                                Exec(0, 1),      LoopEnd(4, 1),    LoopStart(9, 2), Exec(0, 1),
                                LoopEnd(7, 2),   LoopStart(12, 3), Exec(0, 1),      LoopEnd(10, 3),
                                Exec(0, 0, true)};
  const std::vector<std::array<u32, 3>> alu{CopyC0ToLoopRelative(0)};
  const std::array loops{LoopConstantValue{1, 10}, LoopConstantValue{1, 20},
                         LoopConstantValue{1, 30}, LoopConstantValue{1, 40}};
  CHECK(WrittenTemps(RunLoops(control_flow, alu, loops)) == std::vector<u32>{10, 20, 30, 40});
}

REX_TEST_CASE("A loop with a count of 0 takes no level of the loop stack", "[gpu]") {
  const std::array control_flow{LoopStart(3, 0), Exec(0, 1),    LoopEnd(1, 0),   LoopStart(6, 1),
                                Exec(0, 1),      LoopEnd(4, 1), Exec(0, 0, true)};
  const std::vector<std::array<u32, 3>> alu{CopyC0ToLoopRelative(0)};
  const std::array loops{LoopConstantValue{0, 3}, LoopConstantValue{1, 9}};
  CHECK(WrittenTemps(RunLoops(control_flow, alu, loops)) == std::vector<u32>{9});
}

REX_TEST_CASE("aL returns to the outer loop's counter when an inner loop ends", "[gpu]") {
  const std::array control_flow{LoopStart(7, 0), Exec(0, 1), LoopStart(5, 1), Exec(1, 1),
                                LoopEnd(3, 1),   Exec(2, 1), LoopEnd(1, 0),   Exec(0, 0, true)};
  const std::vector<std::array<u32, 3>> alu{CopyC0ToLoopRelative(0), CopyC0ToLoopRelative(20),
                                            CopyC0ToLoopRelative(40)};
  const std::array loops{LoopConstantValue{2, 4}, LoopConstantValue{1, 10}};
  CHECK(WrittenTemps(RunLoops(control_flow, alu, loops)) == std::vector<u32>{4, 5, 30, 44, 45});
}

REX_TEST_CASE("A vertex fetch through a mirror above 512 MB reads physical memory", "[gpu]") {
  using rex::xenos::VertexFormat;
  for (const u32 mirror : {0x20000000u, 0xA0000000u, 0xC0000000u}) {
    INFO("mirror " << mirror);
    CHECK(RunVertexFetch({VertexFormat::k_8_8_8_8}, {0x44332211}, {}, mirror | kVertexAddress) ==
          std::array<f32, 4>{0x11, 0x22, 0x33, 0x44});
  }
}

REX_TEST_CASE("A vertex fetch past the end of physical memory wraps to its start", "[gpu]") {
  using rex::xenos::VertexFormat;
  // The second dword of the vertex is at 0x20000000, which mirrors physical 0.
  const u32 wrapped = *rex::test::GetTestMemory().TranslatePhysical<const u32*>(0);
  const auto fetched = RunVertexFetch({VertexFormat::k_16_16_16_16}, {0x22221111, wrapped}, {},
                                      0x1FFFFFFC, 0x1FFFFFFC);
  CHECK(fetched == std::array<f32, 4>{0x1111, 0x2222, static_cast<f32>(wrapped & 0xFFFF),
                                      static_cast<f32>(wrapped >> 16)});
}

REX_TEST_CASE("muls_prev2 multiplies when ps > -FLT_MAX and src0.b > 0", "[gpu]") {
  using rex::gpu::ShaderInterpreter;
  const f32 inf = std::numeric_limits<f32>::infinity();
  const f32 nan = std::numeric_limits<f32>::quiet_NaN();
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(1.0f, 1.0f));
  // A +Inf ps or src0.b passes.
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(inf, 1.0f));
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(1.0f, inf));
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(-FLT_MAX / 2.0f, FLT_MIN));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(-FLT_MAX, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(-inf, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(nan, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, 0.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, -0.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, -1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, nan));
}

REX_TEST_CASE("cube doubles the major axis like mul", "[gpu]") {
  using rex::gpu::ShaderInterpreter;
  const f32 inf = std::numeric_limits<f32>::infinity();
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(1.5f) == 3.0f);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-1.5f) == -3.0f);
  // A zero of either sign gives +0.
  CHECK(std::bit_cast<rex::u32>(ShaderInterpreter::CubeMajorAxisTimes2(-0.0f)) == 0u);
  // An overflow gives the largest finite value of its sign, an infinity stays.
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(FLT_MAX) == FLT_MAX);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-FLT_MAX) == -FLT_MAX);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(inf) == inf);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-inf) == -inf);
  // A NaN keeps its bits.
  CHECK(std::bit_cast<rex::u32>(ShaderInterpreter::CubeMajorAxisTimes2(
            std::bit_cast<f32>(0x7FC12345u))) == 0x7FC12345u);
}

REX_TEST_CASE("The interpreter keeps the predicate of the vector operation as the console does",
              "[gpu]") {
  namespace corpus = rex::test::ucode_corpus_detail;
  using Scalar = rex::xenos::ucode::ALUScalarOpcode;
  using Vector = rex::xenos::ucode::ALUVectorOpcode;
  constexpr u32 kPredicatedOnTrue = 0b11u << 27;
  const rex::test::ConsoleRecords records = rex::test::ReadConsoleRecords("A-PREDPAIR.txt");
  REQUIRE(records.columns == "vector_opcode,scalar_opcode,a,b,c,predicate");
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  corpus::Instruction predicated =
      corpus::ALU(Vector::kMax, 5, false, 0b1111, {6, true}, {6, true}, {6, true});
  predicated.words[1] |= kPredicatedOnTrue;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const std::vector<u32> ucode = corpus::AssembleExecs(
        {corpus::ALU(static_cast<Vector>(record[0]), 3, false, 0b1111, {0, true}, {1, true},
                     {2, true}, static_cast<Scalar>(record[1]), 4, 0b0001),
         predicated});
    rex::gpu::ShaderInterpreter interpreter(*registers, title);
    f32* const temps = interpreter.GetTempRegisters();
    for (size_t source = 0; source < 3; ++source) {
      std::fill_n(temps + source * 4, 4, std::bit_cast<f32>(record[2 + source]));
    }
    std::fill_n(temps + size_t{5} * 4, 4, 0.0f);
    std::fill_n(temps + size_t{6} * 4, 4, 1.0f);
    interpreter.SetShader(rex::xenos::ShaderType::kVertex, ucode.data());
    interpreter.Execute();
    CAPTURE(i, record[0], record[1]);
    CHECK(temps[size_t{5} * 4] == static_cast<f32>(record[5]));
  }
}

REX_TEST_CASE(
    "V-ROUND: an interpreted fixed point fetch with signed_rf_mode 0 gives the console bits",
    "[gpu][shader][interpreter]") {
  CheckConsoleFetches(ReadRFModeRecords("V-ROUND.txt", 0));
}

REX_TEST_CASE(
    "V-ROUND: an interpreted fixed point fetch with signed_rf_mode 1 gives the console bits",
    "[gpu][shader][interpreter]") {
  CheckConsoleFetches(ReadRFModeRecords("V-ROUND.txt", 1));
}

REX_TEST_CASE(
    "V-SIGNED: an interpreted fixed point fetch with signed_rf_mode 0 gives the console bits",
    "[gpu][shader][interpreter]") {
  CheckConsoleFetches(ReadRFModeRecords("V-SIGNED.txt", 0));
}

REX_TEST_CASE(
    "V-SIGNED: an interpreted fixed point fetch with signed_rf_mode 1 gives the console bits",
    "[gpu][shader][interpreter]") {
  CheckConsoleFetches(ReadRFModeRecords("V-SIGNED.txt", 1));
}

REX_TEST_CASE("V-PACKED-W: an interpreted fetch of 10_11_11 and 11_11_10 gives w the bits of x",
              "[gpu][shader][interpreter]") {
  CheckConsoleFetches(rex::test::ReadPackedWRecords());
}

REX_TEST_CASE("V-EXPBIAS: an interpreted fetch with an exponent bias gives the console bits",
              "[gpu][shader][interpreter]") {
  CheckConsoleFetches(rex::test::ReadExponentBiasRecords());
}
