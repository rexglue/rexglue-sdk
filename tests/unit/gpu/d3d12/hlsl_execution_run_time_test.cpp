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

#include <algorithm>
#include <array>
#include <bit>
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

using rex::f32;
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
using shader_test::ALU;
using shader_test::ALUScalarOpcode;
using shader_test::ALUVectorOpcode;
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

bool IsNaN(u32 bits) {
  return (bits & 0x7FFFFFFF) > 0x7F800000;
}

bool IsZero(u32 bits) {
  return (bits & 0x7FFFFFFF) == 0;
}

bool IsFinite(u32 bits) {
  return (bits & 0x7F800000) != 0x7F800000;
}

/** The bits with an infinity replaced by the largest finite float of its sign. */
u32 LimitInfinity(u32 bits) {
  return (bits & 0x7FFFFFFF) == 0x7F800000 ? bits - 1 : bits;
}

/** Records in which every pair of the values meets as a and b, with a third value as c. */
std::vector<OpInputs> MakeValueRecords(std::span<const u32> values) {
  std::vector<OpInputs> records;
  for (size_t offset = 0; offset < values.size(); ++offset) {
    for (size_t i = 0; i < values.size(); ++i) {
      records.push_back({values[i], values[(i + offset) % values.size()],
                         values[(i + 2 * offset + 5) % values.size()]});
    }
  }
  return records;
}

/** How a result of the fast HLSL compares with the result of the run-time. */
enum class ResultRule : rex::u8 {
  /** The same bits. */
  kSameBits,
  /** The same bits, or two zeros of any sign. */
  kAnyZeroSign,
  /**
   * For an estimate. The same bits, or two zeros of any sign. A component whose run-time result is
   * a NaN is counted in `skipped`.
   */
  kEstimate,
  /** As kEstimate, with an infinite result of the run-time limited to the finite floats. */
  kFiniteEstimate,
  /**
   * For a product with an infinity or a NaN as an operand. The same bits, or two zeros of any sign.
   * The run-time gives 0 for its product with a zero, and the fast HLSL gives a NaN. A component
   * whose fast HLSL result alone is a NaN is counted in `skipped`.
   */
  kPlainProduct,
};

/**
 * Compares the fast HLSL of a program with the run-time DXBC translator in the pixel stage, by one
 * ResultRule.
 *
 * - The color output of the run-time multiplies every color by the exponent bias, which quiets a
 *   signaling NaN and flushes a denormal on the software device. A component whose fast HLSL
 *   result is one of the two is counted in `excluded`.
 * - A host sum of two NaN operands returns the payload of one of them. The software device picks
 *   another one for the emitted code than for the run-time in add and adds. Two results that are
 *   both a NaN count as equal. `other_nan` counts those with other bits for the message of a
 *   failure.
 */
struct RunTimeComparison {
  ResultRule rule = ResultRule::kSameBits;
  u32 compared = 0;
  u32 excluded = 0;
  u32 skipped = 0;
  u32 other_nan = 0;
  u32 different = 0;
  std::string misses;

  bool IsMatch(u32 emitted, u32 run_time) const {
    return emitted == run_time ||
           (rule != ResultRule::kSameBits && IsZero(emitted) && IsZero(run_time));
  }

  void Add(u32 emitted, u32 run_time, const std::string& what) {
    if (IsChangedByColorOutput(emitted)) {
      ++excluded;
      return;
    }
    const bool is_estimate = rule == ResultRule::kEstimate || rule == ResultRule::kFiniteEstimate;
    if ((is_estimate && IsNaN(run_time)) ||
        (rule == ResultRule::kPlainProduct && IsNaN(emitted) && !IsNaN(run_time))) {
      ++skipped;
      return;
    }
    if (rule == ResultRule::kFiniteEstimate) {
      run_time = LimitInfinity(run_time);
    }
    ++compared;
    if (IsMatch(emitted, run_time)) {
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

struct VectorCase {
  ALUVectorOpcode opcode;
  const char* name;
};

struct ScalarCase {
  ALUScalarOpcode opcode;
  const char* name;
};

/** Compares vector operations, each in a pixel shader of its own, with the run-time translator. */
void CompareVectorOps(HLSLStageRunner& runner, std::span<const OpInputs> records,
                      std::span<const VectorCase> cases, RunTimeComparison& comparison) {
  const std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kVector, records);
  for (const VectorCase& test : cases) {
    const ALU instructions[] = {MakeConstantVector(test.opcode)};
    CompareProgram(runner, MakeProgram(instructions), draws, 0b1111, test.name, comparison);
  }
}

/** Compares scalar operations, each in a pixel shader of its own, with the run-time translator. */
void CompareScalarOps(HLSLStageRunner& runner, std::span<const OpInputs> records,
                      std::span<const ScalarCase> cases, RunTimeComparison& comparison) {
  const std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kScalarPrevious, records);
  for (const ScalarCase& test : cases) {
    const Op op = {test.name, OpForm::kScalarPrevious, ALUVectorOpcode::kMax, test.opcode};
    CompareProgram(runner, MakeOpProgram(op), draws, 0b1111, test.name, comparison);
  }
}

/** Compares the scalar forms with a constant with the run-time translator. */
void CompareConstantScalarOps(HLSLStageRunner& runner, std::span<const OpInputs> records,
                              std::span<const ScalarCase> cases, RunTimeComparison& comparison) {
  // The forms with a constant take a from c0 and b from r1, which holds c1.
  const std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kVector, records);
  for (const ScalarCase& test : cases) {
    std::vector<ALU> instructions = {MakeMove(1, false, 1, false)};
    for (u32 k = 0; k < kRecordsPerDraw; ++k) {
      ALU alu;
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
    CompareProgram(runner, MakeProgram(instructions), draws, 0b1111, test.name, comparison);
  }
}

}  // namespace

REX_TEST_CASE("The fast vector sums and selects of an emitted pixel shader equal the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords(kValues);
  // The kill operations are left out. A killed pixel has no color to compare.
  const VectorCase cases[] = {
      {ALUVectorOpcode::kAdd, "add"},
      {ALUVectorOpcode::kSeq, "seq"},
      {ALUVectorOpcode::kSgt, "sgt"},
      {ALUVectorOpcode::kSge, "sge"},
      {ALUVectorOpcode::kSne, "sne"},
      {ALUVectorOpcode::kFrc, "frc"},
      {ALUVectorOpcode::kTrunc, "trunc"},
      {ALUVectorOpcode::kFloor, "floor"},
      {ALUVectorOpcode::kCndEq, "cndeq"},
      {ALUVectorOpcode::kCndGe, "cndge"},
      {ALUVectorOpcode::kCndGt, "cndgt"},
      {ALUVectorOpcode::kCube, "cube"},
      {ALUVectorOpcode::kMax4, "max4"},
      {ALUVectorOpcode::kSetpEqPush, "setp_eq_push"},
      {ALUVectorOpcode::kSetpNePush, "setp_ne_push"},
      {ALUVectorOpcode::kSetpGtPush, "setp_gt_push"},
      {ALUVectorOpcode::kSetpGePush, "setp_ge_push"},
  };
  RunTimeComparison comparison;
  CompareVectorOps(runner, records, cases, comparison);
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded == records.size() * std::size(cases));
  CHECK(comparison.excluded != 0);
}

REX_TEST_CASE("The fast scalar sums and functions of an emitted pixel shader equal the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords(kValues);
  // The kill operations are left out. A killed pixel has no color to compare.
  const ScalarCase cases[] = {
      {ALUScalarOpcode::kAdds, "adds"},
      {ALUScalarOpcode::kAddsPrev, "adds_prev"},
      {ALUScalarOpcode::kSeqs, "seqs"},
      {ALUScalarOpcode::kSgts, "sgts"},
      {ALUScalarOpcode::kSges, "sges"},
      {ALUScalarOpcode::kSnes, "snes"},
      {ALUScalarOpcode::kSubs, "subs"},
      {ALUScalarOpcode::kSubsPrev, "subs_prev"},
      {ALUScalarOpcode::kFrcs, "frcs"},
      {ALUScalarOpcode::kTruncs, "truncs"},
      {ALUScalarOpcode::kFloors, "floors"},
      {ALUScalarOpcode::kSin, "sin"},
      {ALUScalarOpcode::kCos, "cos"},
      {ALUScalarOpcode::kSetpEq, "setp_eq"},
      {ALUScalarOpcode::kSetpNe, "setp_ne"},
      {ALUScalarOpcode::kSetpGt, "setp_gt"},
      {ALUScalarOpcode::kSetpGe, "setp_ge"},
      {ALUScalarOpcode::kSetpInv, "setp_inv"},
      {ALUScalarOpcode::kSetpPop, "setp_pop"},
      {ALUScalarOpcode::kSetpClr, "setp_clr"},
      {ALUScalarOpcode::kSetpRstr, "setp_rstr"},
  };
  const ScalarCase constant_cases[] = {
      {ALUScalarOpcode::kAddsc1, "addsc"},
      {ALUScalarOpcode::kSubsc1, "subsc"},
  };
  RunTimeComparison comparison;
  CompareScalarOps(runner, records, cases, comparison);
  CompareConstantScalarOps(runner, records, constant_cases, comparison);
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded ==
        records.size() * (std::size(cases) + std::size(constant_cases)));
  CHECK(comparison.excluded != 0);
}

REX_TEST_CASE("The fast min and max of an emitted pixel shader equal the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords(kValues);
  const VectorCase vector_cases[] = {
      {ALUVectorOpcode::kMax, "max"},
      {ALUVectorOpcode::kMin, "min"},
      {ALUVectorOpcode::kMaxA, "maxa"},
  };
  const ScalarCase scalar_cases[] = {
      {ALUScalarOpcode::kMaxs, "maxs"},
      {ALUScalarOpcode::kMins, "mins"},
      {ALUScalarOpcode::kMaxAs, "maxas"},
      {ALUScalarOpcode::kMaxAsf, "maxasf"},
  };
  RunTimeComparison comparison;
  comparison.rule = ResultRule::kAnyZeroSign;
  CompareVectorOps(runner, records, vector_cases, comparison);
  CompareScalarOps(runner, records, scalar_cases, comparison);
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded ==
        records.size() * (std::size(vector_cases) + std::size(scalar_cases)));
}

REX_TEST_CASE("The fast products of an emitted pixel shader equal the run-time for finite operands",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  std::vector<u32> finite_values;
  std::ranges::copy_if(kValues, std::back_inserter(finite_values), IsFinite);
  const VectorCase vector_cases[] = {
      {ALUVectorOpcode::kMul, "mul"},       {ALUVectorOpcode::kMad, "mad"},
      {ALUVectorOpcode::kDp4, "dp4"},       {ALUVectorOpcode::kDp3, "dp3"},
      {ALUVectorOpcode::kDp2Add, "dp2add"}, {ALUVectorOpcode::kDst, "dst"},
  };
  const ScalarCase scalar_cases[] = {
      {ALUScalarOpcode::kMuls, "muls"},
      {ALUScalarOpcode::kMulsPrev, "muls_prev"},
      {ALUScalarOpcode::kMulsPrev2, "muls_prev2"},
  };
  const ScalarCase constant_cases[] = {{ALUScalarOpcode::kMulsc1, "mulsc"}};
  for (const bool is_finite : {true, false}) {
    CAPTURE(is_finite);
    const std::vector<OpInputs> records = MakeValueRecords(
        is_finite ? std::span<const u32>(finite_values) : std::span<const u32>(kValues));
    RunTimeComparison comparison;
    comparison.rule = is_finite ? ResultRule::kAnyZeroSign : ResultRule::kPlainProduct;
    CompareVectorOps(runner, records, vector_cases, comparison);
    CompareScalarOps(runner, records, scalar_cases, comparison);
    CompareConstantScalarOps(runner, records, constant_cases, comparison);
    INFO(comparison.misses);
    CHECK(comparison.different == 0);
    CHECK((comparison.skipped == 0) == is_finite);
    CHECK(comparison.compared + comparison.excluded + comparison.skipped ==
          records.size() *
              (std::size(vector_cases) + std::size(scalar_cases) + std::size(constant_cases)));
  }
}

REX_TEST_CASE("The fast estimates of an emitted pixel shader equal the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords(kValues);
  const ScalarCase cases[] = {
      {ALUScalarOpcode::kLogc, "logc"}, {ALUScalarOpcode::kRcpc, "rcpc"},
      {ALUScalarOpcode::kRcpf, "rcpf"}, {ALUScalarOpcode::kRsqc, "rsqc"},
      {ALUScalarOpcode::kRsqf, "rsqf"}, {ALUScalarOpcode::kSqrt, "sqrt"},
  };
  // The run-time gives an infinity where the emitted code gives the largest finite float.
  const ScalarCase finite_cases[] = {
      {ALUScalarOpcode::kExp, "exp"},
      {ALUScalarOpcode::kLog, "log"},
      {ALUScalarOpcode::kRcp, "rcp"},
      {ALUScalarOpcode::kRsq, "rsq"},
  };
  RunTimeComparison comparison;
  comparison.rule = ResultRule::kEstimate;
  CompareScalarOps(runner, records, cases, comparison);
  comparison.rule = ResultRule::kFiniteEstimate;
  CompareScalarOps(runner, records, finite_cases, comparison);
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded + comparison.skipped ==
        records.size() * (std::size(cases) + std::size(finite_cases)));
}

REX_TEST_CASE("A fast product with a literal or of an operand with itself equals the run-time",
              "[gpu][hlsl][dxc]") {
  HLSLStageRunner runner(false);
  const std::vector<OpInputs> records = MakeValueRecords(kValues);
  // c1 is a literal of the emitted shader. The run-time reads the same bits from the draw.
  constexpr Bits4 kLiteral = {0x00800000, 0xBF800000, 0x7F7FFFFF, 0x3F000000};
  std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kVector, records);
  for (HLSLStageDraw& draw : draws) {
    draw.constants[1] = FromBits(kLiteral);
  }
  runner.SetPixelLiterals({{256 + 1, {kLiteral.begin(), kLiteral.end()}}});
  struct Case {
    ALUVectorOpcode opcode;
    u32 first;
    u32 second;
    const char* name;
  };
  const Case cases[] = {
      {ALUVectorOpcode::kMul, 0, 0, "mul square"},  {ALUVectorOpcode::kMad, 0, 0, "mad square"},
      {ALUVectorOpcode::kDp4, 0, 0, "dp4 square"},  {ALUVectorOpcode::kMul, 0, 1, "mul literal"},
      {ALUVectorOpcode::kMul, 1, 0, "literal mul"}, {ALUVectorOpcode::kMad, 0, 1, "mad literal"},
      {ALUVectorOpcode::kDp4, 0, 1, "dp4 literal"},
  };
  RunTimeComparison comparison;
  comparison.rule = ResultRule::kAnyZeroSign;
  for (const Case& test : cases) {
    ALU alu = MakeConstantVector(test.opcode);
    alu.src1_register = test.first;
    alu.src2_register = test.second;
    const ALU instructions[] = {alu};
    CompareProgram(runner, MakeProgram(instructions), draws, 0b1111, test.name, comparison);
  }
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared + comparison.excluded == records.size() * std::size(cases));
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
      draw.constants[n] = {static_cast<f32>(n + 10), 0.0f, 0.0f, 0.0f};
    }
    // The value is the operand of the scalar forms in x and of maxa in w.
    draw.constants[0] = FromBits({value, 0x41200000, 0, value});
  }
  RunTimeComparison comparison;
  for (const u32 kind : {0u, 1u, 2u}) {
    ALU set_address;
    if (kind == 2) {
      set_address = MakeConstantVector(ALUVectorOpcode::kMaxA);
      set_address.src2_register = 0;
      set_address.export_data = false;
      set_address.vector_dest = 1;
    } else {
      set_address =
          ToRegister(MakeConstantScalar(
                         kind == 0 ? ALUScalarOpcode::kMaxAs : ALUScalarOpcode::kMaxAsf, 0, kX, kX),
                     1);
    }
    const ALU instructions[] = {set_address, MakeAddressedRead(0, true, kOffset, 0b1111)};
    CompareProgram(runner, MakeProgram(instructions), draws, 0b0001,
                   kind == 0 ? "maxas" : (kind == 1 ? "maxasf" : "maxa"), comparison);
  }
  INFO(comparison.misses);
  CHECK(comparison.different == 0);
  CHECK(comparison.compared == 3 * draws.size());
}
