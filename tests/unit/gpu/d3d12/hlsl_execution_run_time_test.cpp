/**
 * @file        tests/unit/gpu/d3d12/hlsl_execution_run_time_test.cpp
 * @brief       The fast arithmetic of emitted HLSL against the run-time DXBC translator, on the
 *              software Direct3D 12 device
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "gpu/hlsl_alu_program.h"
#include "gpu/hlsl_dxbc_run.h"
#include "gpu/hlsl_execution.h"

namespace {

using rex::u32;
using rex::test::Bits4;
using rex::test::FromBits;
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::kRecordsPerDraw;
using rex::test::MakeAddressedRead;
using rex::test::MakeConstantScalar;
using rex::test::MakeConstantVector;
using rex::test::MakeMove;
using rex::test::MakeOpDraws;
using rex::test::MakeOpProgram;
using rex::test::MakeProgram;
using rex::test::Op;
using rex::test::OpForm;
using rex::test::OpInputs;
using rex::test::RunDXBCPixel;
using rex::test::ToExportComponent;
using rex::test::ToRegister;
using shader_test::Alu;
using shader_test::AluScalarOpcode;
using shader_test::AluVectorOpcode;
using shader_test::kW;
using shader_test::kX;
using shader_test::Program;

bool IsDenormal(u32 bits) {
  return (bits & 0x7F800000) == 0 && (bits & 0x007FFFFF) != 0;
}

/** True for a signaling NaN and a denormal, which the color output of the run-time changes. */
bool IsChangedByColorOutput(u32 bits) {
  const u32 exponent = bits & 0x7F800000;
  const u32 mantissa = bits & 0x007FFFFF;
  return (exponent == 0x7F800000 && mantissa != 0 && !(mantissa & 0x00400000)) || IsDenormal(bits);
}

/** Float bit patterns for the comparison with the run-time, special values and normal numbers. */
constexpr u32 kValues[] = {
    0x7F800001, 0xFF800001, 0x7FA00000, 0x7FC00000, 0xFFC00000, 0x7FC12345, 0x00000001, 0x80000001,
    0x00400000, 0x807FFFFF, 0x80000000, 0x00000000, 0x00800000, 0x80800000, 0x3F800000, 0xBF800000,
    0x7F800000, 0xFF800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x3F000000, 0xBF000000, 0x3EFFFFFF, 0x40490FDB,
    0xC0200000, 0x41200000, 0x3DCCCCCD, 0x437F8000, 0xC3808000, 0x4B800000, 0x5F000000, 0x1E3CE508,
};
constexpr size_t kValueCount = std::size(kValues);

/** Records in which every pair of kValues meets as a and b, with a third value as c. */
std::vector<OpInputs> MakeValueRecords() {
  std::vector<OpInputs> records;
  for (size_t offset = 0; offset < kValueCount; ++offset) {
    for (size_t i = 0; i < kValueCount; ++i) {
      records.push_back({kValues[i], kValues[(i + offset) % kValueCount],
                         kValues[(i + 2 * offset + 5) % kValueCount]});
    }
  }
  return records;
}

bool IsNaN(u32 bits) {
  return (bits & 0x7FFFFFFF) > 0x7F800000;
}

/**
 * Compares the fast HLSL of a program with the run-time DXBC translator in the pixel stage.
 *
 * Two classes of results are not compared bit for bit.
 * - The color output of the run-time multiplies every color by the exponent bias, which quiets a
 *   signaling NaN and flushes a denormal on the software device. A component whose fast HLSL
 *   result is one of the two is counted in `excluded`.
 * - A host product or sum of two NaN operands returns the payload of one of them. The software
 *   device picks another one for the emitted code than for the run-time in mul, mad, the dot
 *   products, mulsc and addsc. Two results that are both a NaN count as equal. `other_nan` counts
 *   those with other bits for the message of a failure.
 */
struct RunTimeComparison {
  u32 compared = 0;
  u32 excluded = 0;
  u32 other_nan = 0;
  u32 different = 0;
  std::string misses;

  void Add(u32 emitted, u32 run_time, const std::string& what) {
    if (IsChangedByColorOutput(emitted)) {
      ++excluded;
      return;
    }
    ++compared;
    if (emitted == run_time) {
      return;
    }
    if (IsNaN(emitted) && IsNaN(run_time)) {
      ++other_nan;
    } else if (different++ < 24) {
      misses += std::format("{} emitted {:08X} run-time {:08X}\n", what, emitted, run_time);
    }
  }
};

void CompareProgram(HLSLStageRunner& runner, const Program& program,
                    std::span<const HLSLStageDraw> draws, u32 component_mask, std::string_view name,
                    RunTimeComparison& comparison) {
  const std::vector<Bits4> emitted = runner.RunPixel(program, draws);
  const std::vector<Bits4> run_time = RunDXBCPixel(runner.GetDevice(), program, draws);
  REQUIRE(emitted.size() == run_time.size());
  const u32 different_before = comparison.different;
  const u32 other_nan_before = comparison.other_nan;
  for (size_t i = 0; i < emitted.size(); ++i) {
    for (u32 k = 0; k < 4; ++k) {
      if (component_mask & (1u << k)) {
        comparison.Add(emitted[i][k], run_time[i][k],
                       std::format("{} draw {} component {}", name, i, k));
      }
    }
  }
  if (comparison.different != different_before || comparison.other_nan != other_nan_before) {
    comparison.misses += std::format(
        "{} has {} different results and {} NaN results with other "
        "bits\n",
        name, comparison.different - different_before, comparison.other_nan - other_nan_before);
  }
}

}  // namespace

REX_TEST_CASE("The fast vector operations of an emitted pixel shader equal the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords();
  const std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kVector, records);
  struct Case {
    AluVectorOpcode opcode;
    const char* name;
  };
  // The kill operations are left out. A killed pixel has no color to compare.
  const Case cases[] = {
      {AluVectorOpcode::kAdd, "add"},
      {AluVectorOpcode::kMul, "mul"},
      {AluVectorOpcode::kMax, "max"},
      {AluVectorOpcode::kMin, "min"},
      {AluVectorOpcode::kSeq, "seq"},
      {AluVectorOpcode::kSgt, "sgt"},
      {AluVectorOpcode::kSge, "sge"},
      {AluVectorOpcode::kSne, "sne"},
      {AluVectorOpcode::kFrc, "frc"},
      {AluVectorOpcode::kTrunc, "trunc"},
      {AluVectorOpcode::kFloor, "floor"},
      {AluVectorOpcode::kMad, "mad"},
      {AluVectorOpcode::kCndEq, "cndeq"},
      {AluVectorOpcode::kCndGe, "cndge"},
      {AluVectorOpcode::kCndGt, "cndgt"},
      {AluVectorOpcode::kDp4, "dp4"},
      {AluVectorOpcode::kDp3, "dp3"},
      {AluVectorOpcode::kDp2Add, "dp2add"},
      {AluVectorOpcode::kCube, "cube"},
      {AluVectorOpcode::kMax4, "max4"},
      {AluVectorOpcode::kSetpEqPush, "setp_eq_push"},
      {AluVectorOpcode::kSetpNePush, "setp_ne_push"},
      {AluVectorOpcode::kSetpGtPush, "setp_gt_push"},
      {AluVectorOpcode::kSetpGePush, "setp_ge_push"},
      {AluVectorOpcode::kDst, "dst"},
      {AluVectorOpcode::kMaxA, "maxa"},
  };
  RunTimeComparison comparison;
  for (const Case& test : cases) {
    const Alu instructions[] = {MakeConstantVector(test.opcode)};
    CompareProgram(runner, MakeProgram(instructions), draws, 0b1111, test.name, comparison);
  }
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded == 4 * draws.size() * std::size(cases));
  CHECK(comparison.excluded != 0);
}

namespace {

struct ScalarCase {
  AluScalarOpcode opcode;
  const char* name;
};

/** Compares scalar operations, each in a pixel shader of its own, with the run-time translator. */
void CompareScalarOps(HLSLStageRunner& runner, std::span<const OpInputs> records,
                      std::span<const ScalarCase> cases, RunTimeComparison& comparison) {
  const std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kScalarPrevious, records);
  for (const ScalarCase& test : cases) {
    const Op op = {test.name, OpForm::kScalarPrevious, AluVectorOpcode::kMax, test.opcode};
    CompareProgram(runner, MakeOpProgram(op), draws, 0b1111, test.name, comparison);
  }
  CHECK(comparison.compared + comparison.excluded == 4 * draws.size() * cases.size());
}

}  // namespace

REX_TEST_CASE("The fast scalar arithmetic of an emitted pixel shader equals the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords();
  const ScalarCase cases[] = {
      {AluScalarOpcode::kAdds, "adds"},
      {AluScalarOpcode::kAddsPrev, "adds_prev"},
      {AluScalarOpcode::kMuls, "muls"},
      {AluScalarOpcode::kMulsPrev, "muls_prev"},
      {AluScalarOpcode::kMulsPrev2, "muls_prev2"},
      {AluScalarOpcode::kMaxs, "maxs"},
      {AluScalarOpcode::kMins, "mins"},
      {AluScalarOpcode::kSeqs, "seqs"},
      {AluScalarOpcode::kSgts, "sgts"},
      {AluScalarOpcode::kSges, "sges"},
      {AluScalarOpcode::kSnes, "snes"},
      {AluScalarOpcode::kMaxAs, "maxas"},
      {AluScalarOpcode::kMaxAsf, "maxasf"},
      {AluScalarOpcode::kSubs, "subs"},
      {AluScalarOpcode::kSubsPrev, "subs_prev"},
  };
  RunTimeComparison comparison;
  CompareScalarOps(runner, records, cases, comparison);

  // The forms with a constant take a from c0 and b from r1, which holds c1.
  const std::vector<HLSLStageDraw> vector_draws = MakeOpDraws(OpForm::kVector, records);
  const ScalarCase constant_cases[] = {
      {AluScalarOpcode::kMulsc1, "mulsc"},
      {AluScalarOpcode::kAddsc1, "addsc"},
      {AluScalarOpcode::kSubsc1, "subsc"},
  };
  for (const ScalarCase& test : constant_cases) {
    std::vector<Alu> instructions = {MakeMove(1, false, 1, false)};
    for (u32 k = 0; k < kRecordsPerDraw; ++k) {
      Alu alu;
      alu.scalar_opcode = test.opcode;
      alu.src3_register = 0;
      alu.src3_temp = false;
      // The constant component is the w selector and the register component the x selector. The
      // two selectors between them are part of the register number and stay 0. The run-time reads
      // the constant for equal components too, where the console and the emitted code read the
      // register.
      const u32 constant_component = (k + 1) & 3;
      alu.src3_swizzle = k | (((constant_component - kW) & 3) << 6);
      instructions.push_back(ToExportComponent(alu, k));
    }
    CompareProgram(runner, MakeProgram(instructions), vector_draws, 0b1111, test.name, comparison);
  }
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.excluded != 0);
}

REX_TEST_CASE(
    "The fast scalar functions and predicate operations of an emitted pixel shader equal the "
    "run-time",
    "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords();
  // The kill operations are left out. A killed pixel has no color to compare.
  const ScalarCase cases[] = {
      {AluScalarOpcode::kFrcs, "frcs"},
      {AluScalarOpcode::kTruncs, "truncs"},
      {AluScalarOpcode::kFloors, "floors"},
      {AluScalarOpcode::kExp, "exp"},
      {AluScalarOpcode::kLogc, "logc"},
      {AluScalarOpcode::kLog, "log"},
      {AluScalarOpcode::kRcpc, "rcpc"},
      {AluScalarOpcode::kRcpf, "rcpf"},
      {AluScalarOpcode::kRcp, "rcp"},
      {AluScalarOpcode::kRsqc, "rsqc"},
      {AluScalarOpcode::kRsqf, "rsqf"},
      {AluScalarOpcode::kRsq, "rsq"},
      {AluScalarOpcode::kSqrt, "sqrt"},
      {AluScalarOpcode::kSin, "sin"},
      {AluScalarOpcode::kCos, "cos"},
      {AluScalarOpcode::kSetpEq, "setp_eq"},
      {AluScalarOpcode::kSetpNe, "setp_ne"},
      {AluScalarOpcode::kSetpGt, "setp_gt"},
      {AluScalarOpcode::kSetpGe, "setp_ge"},
      {AluScalarOpcode::kSetpInv, "setp_inv"},
      {AluScalarOpcode::kSetpPop, "setp_pop"},
      {AluScalarOpcode::kSetpClr, "setp_clr"},
      {AluScalarOpcode::kSetpRstr, "setp_rstr"},
  };
  RunTimeComparison comparison;
  CompareScalarOps(runner, records, cases, comparison);
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.excluded != 0);
}

REX_TEST_CASE("The shorter forms of a fast product equal the run-time", "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords();
  // c1 is a literal of the emitted shader. The run-time reads the same bits from the draw.
  constexpr Bits4 kLiteral = {0x00800000, 0xBF800000, 0x7F7FFFFF, 0x3F000000};
  std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kVector, records);
  for (HLSLStageDraw& draw : draws) {
    draw.constants[1] = FromBits(kLiteral);
  }
  runner.SetPixelLiterals({{256 + 1, {kLiteral.begin(), kLiteral.end()}}});
  struct Case {
    AluVectorOpcode opcode;
    u32 first;
    u32 second;
    const char* name;
  };
  const Case cases[] = {
      {AluVectorOpcode::kMul, 0, 0, "mul square"},  {AluVectorOpcode::kMad, 0, 0, "mad square"},
      {AluVectorOpcode::kDp4, 0, 0, "dp4 square"},  {AluVectorOpcode::kMul, 0, 1, "mul literal"},
      {AluVectorOpcode::kMul, 1, 0, "literal mul"}, {AluVectorOpcode::kMad, 0, 1, "mad literal"},
      {AluVectorOpcode::kDp4, 0, 1, "dp4 literal"},
  };
  RunTimeComparison comparison;
  for (const Case& test : cases) {
    Alu alu = MakeConstantVector(test.opcode);
    alu.src1_register = test.first;
    alu.src2_register = test.second;
    const Alu instructions[] = {alu};
    CompareProgram(runner, MakeProgram(instructions), draws, 0b1111, test.name, comparison);
  }
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded == 4 * draws.size() * std::size(cases));
}

REX_TEST_CASE("The fast address register of an emitted pixel shader equals the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  // Values around the constants 0 to 7 that the read reaches, the halves between them, and values
  // that the limits of the address register cut.
  constexpr u32 kAddressValues[] = {
      0x00000000, 0x80000000, 0x3EFFFFFF, 0x3F000000, 0xBEFFFFFF, 0xBF000000, 0xBF000001,
      0x3F800000, 0x3FC00000, 0x40000000, 0x40200000, 0x40400000, 0xBF800000, 0xBFC00000,
      0xC0000000, 0xC0200000, 0xC0400000, 0xC0800000, 0xC0900000, 0x40600000, 0x00000001,
      0x80000001, 0x807FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0x43800000,
      0xC3800000, 0x4B800000, 0xCB800000, 0x437F8000,
  };
  constexpr u32 kOffset = 4;
  std::vector<HLSLStageDraw> draws;
  for (const u32 value : kAddressValues) {
    HLSLStageDraw& draw = draws.emplace_back();
    draw.constants.resize(8);
    for (u32 n = 0; n < 8; ++n) {
      draw.constants[n] = {static_cast<rex::f32>(n + 10), 0.0f, 0.0f, 0.0f};
    }
    // The value is the operand of the scalar forms in x and of maxa in w.
    draw.constants[0] = FromBits({value, 0x41200000, 0, value});
  }
  RunTimeComparison comparison;
  for (const u32 kind : {0u, 1u, 2u}) {
    Alu set_address;
    if (kind == 2) {
      set_address = MakeConstantVector(AluVectorOpcode::kMaxA);
      set_address.src2_register = 0;
      set_address.export_data = false;
      set_address.vector_dest = 1;
    } else {
      set_address =
          ToRegister(MakeConstantScalar(
                         kind == 0 ? AluScalarOpcode::kMaxAs : AluScalarOpcode::kMaxAsf, 0, kX, kX),
                     1);
    }
    const Alu instructions[] = {set_address, MakeAddressedRead(0, true, kOffset, 0b1111)};
    CompareProgram(runner, MakeProgram(instructions), draws, 0b0001,
                   kind == 0 ? "maxas" : (kind == 1 ? "maxasf" : "maxa"), comparison);
  }
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared == 3 * draws.size());
}
