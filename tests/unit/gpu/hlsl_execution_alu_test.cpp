/**
 * @file        tests/unit/gpu/hlsl_execution_alu_test.cpp
 * @brief       The arithmetic of emitted HLSL against console results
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
#include <charconv>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>

#include "gpu/console_records.h"
#include "gpu/hlsl_alu_program.h"
#include "gpu/hlsl_execution.h"

namespace {

using rex::f32;
using rex::f64;
using rex::i64;
using rex::u32;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::FindOp;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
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
using rex::test::ToExportComponent;
using rex::test::ToRegister;
using shader_test::ALU;
using shader_test::ALUScalarOpcode;
using shader_test::ALUSwizzle;
using shader_test::ALUVectorOpcode;
using shader_test::kW;
using shader_test::kX;
using shader_test::kY;
using shader_test::kZ;
using shader_test::Program;

/** Where a program runs. */
enum class Stage : rex::u8 { kVertex, kPixel };

/** Runs a program in a stage and returns export register 0 of each draw. */
std::vector<Bits4> RunStage(HLSLStageRunner& runner, Stage stage, const Program& program,
                            std::span<const HLSLStageDraw> draws) {
  switch (stage) {
    case Stage::kVertex: {
      std::vector<Bits4> outputs;
      for (const HLSLStageRunner::VertexOutputs& vertex : runner.RunVertex(program, draws)) {
        outputs.push_back(vertex[0]);
      }
      return outputs;
    }
    case Stage::kPixel:
      return runner.RunPixel(program, draws);
  }
  return {};
}

/** Runs one operation over records and returns the result of each. */
std::vector<u32> RunOp(HLSLStageRunner& runner, Stage stage, const Op& op,
                       std::span<const OpInputs> records, bool is_saturated = false) {
  const std::vector<HLSLStageDraw> draws = MakeOpDraws(op.form, records);
  const std::vector<Bits4> outputs =
      RunStage(runner, stage, MakeOpProgram(op, is_saturated), draws);
  REQUIRE(outputs.size() == draws.size());
  std::vector<u32> results(records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    results[i] = outputs[i / kRecordsPerDraw][i % kRecordsPerDraw];
  }
  return results;
}

/** Counts the records whose result has the bits of the console, and keeps the first misses. */
struct Score {
  u32 matched = 0;
  u32 total = 0;
  std::string misses;

  void Add(bool is_match, const std::string& record) {
    ++total;
    if (is_match) {
      ++matched;
    } else if (total - matched <= 8) {
      misses += record + "\n";
    }
  }
};

constexpr const char* GetStageName(Stage stage) {
  return stage == Stage::kVertex ? "vertex" : "pixel";
}

/**
 * Scores the records of an issue whose columns are an operation, a, b, c and the result, or the
 * vectors of a dot product and the result. A file without an operation column holds one operation.
 */
Score ScoreOpRecords(HLSLStageRunner& runner, Stage stage, const ConsoleRecords& records,
                     std::string_view single_op = {}, bool is_saturated = false) {
  Score score;
  const size_t first_input = single_op.empty() ? 1 : 0;
  const size_t input_count = records.column_count - first_input - 1;
  REQUIRE(input_count <= std::tuple_size_v<OpInputs>);
  const size_t op_count = single_op.empty() ? records.ops.size() : 1;
  for (size_t op_index = 0; op_index < op_count; ++op_index) {
    const Op& op = FindOp(single_op.empty() ? std::string_view(records.ops[op_index]) : single_op);
    std::vector<OpInputs> inputs;
    std::vector<u32> expected;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      if (single_op.empty() && record[0] != op_index) {
        continue;
      }
      OpInputs& entry = inputs.emplace_back();
      std::ranges::copy(record.subspan(first_input, input_count), entry.begin());
      expected.push_back(record.back());
    }
    if (inputs.empty()) {
      continue;
    }
    const std::vector<u32> actual = RunOp(runner, stage, op, inputs, is_saturated);
    for (size_t i = 0; i < inputs.size(); ++i) {
      score.Add(actual[i] == expected[i],
                std::format("{} {} a {:08X} b {:08X} c {:08X} console {:08X} emitted {:08X}",
                            GetStageName(stage), op.name, inputs[i][0], inputs[i][1], inputs[i][2],
                            expected[i], actual[i]));
    }
  }
  return score;
}

/** Checks that every record of an issue ran in both stages with the bits of the console. */
void CheckEveryRecord(std::string_view file, std::string_view single_op = {},
                      bool is_saturated = false) {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords(file);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    const Score score = ScoreOpRecords(runner, stage, records, single_op, is_saturated);
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

bool IsDenormal(u32 bits) {
  return (bits & 0x7F800000) == 0 && (bits & 0x007FFFFF) != 0;
}

}  // namespace

REX_TEST_CASE("A-ROUND: emitted sums and products round as the console in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-ROUND.txt");
}

REX_TEST_CASE("A-MAD: an emitted mad cuts the product and the sum as the console in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-MAD.txt");
}

REX_TEST_CASE("A-ZERO: an emitted product with a zero or denormal factor is +0 in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-ZERO.txt");
}

REX_TEST_CASE("A-NAN: emitted sums and products of an infinity or a NaN give the console bits",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-NAN.txt");
}

REX_TEST_CASE("A-FRC: an emitted frc gives the console bits in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-FRC.txt");
}

REX_TEST_CASE("A-SAT: the saturate modifier of an emitted operation gives the console bits",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-SAT.txt", {}, true);
}

namespace {

/** The program of a case of A-PS on the components of c0, which exports the previous scalar. */
Program MakePreviousScalarProgram(std::string_view name) {
  const auto scalar = [](ALUScalarOpcode opcode, u32 a, u32 b) {
    return ToRegister(MakeConstantScalar(opcode, 0, a, b), 3);
  };
  const auto saturated = [](ALU alu) {
    alu.scalar_clamp = true;
    return alu;
  };
  const auto predicated = [](ALU alu, bool condition) {
    alu.predicated = true;
    alu.predicate_condition = condition;
    return alu;
  };
  const ALU adds = scalar(ALUScalarOpcode::kAdds, kX, kY);
  const ALU subs = scalar(ALUScalarOpcode::kSubs, kX, kY);
  const ALU muls = scalar(ALUScalarOpcode::kMuls, kX, kY);
  const ALU set_predicate = scalar(ALUScalarOpcode::kSetpGt, kW, kW);
  ALU previous;
  previous.scalar_opcode = ALUScalarOpcode::kRetainPrev;
  const ALU read = ToExportComponent(previous, 0);
  if (name == "next_clause") {
    Program program;
    program.Add(shader_test::Exec(0, 1, 0));
    program.Add(shader_test::Exec(1, 1, 0, true));
    program.AddBody(adds);
    program.AddBody(read);
    return program;
  }
  std::vector<ALU> instructions;
  if (name == "saturated_adds") {
    instructions = {saturated(adds)};
  } else if (name == "saturated_muls") {
    instructions = {saturated(muls)};
  } else if (name == "saturated_maxs") {
    instructions = {saturated(scalar(ALUScalarOpcode::kMaxs, kX, kY))};
  } else if (name == "adds_under_p0") {
    instructions = {set_predicate, predicated(adds, true)};
  } else if (name == "subs_under_not_p0") {
    instructions = {set_predicate, predicated(subs, false)};
  } else if (name == "saturated_subs_under_p0") {
    instructions = {set_predicate, predicated(saturated(subs), true)};
  } else if (name == "saturated_muls_under_not_p0") {
    instructions = {set_predicate, predicated(saturated(muls), false)};
  } else if (name == "saturated_retain_prev") {
    instructions = {adds, saturated(ToRegister(previous, 3))};
  } else if (name == "muls_with_an_empty_mask") {
    ALU unmasked = muls;
    unmasked.scalar_mask = 0;
    instructions = {scalar(ALUScalarOpcode::kMaxs, kZ, kZ), unmasked};
  } else if (name == "vector_mul_between" || name == "push_between") {
    const bool is_push = name == "push_between";
    ALU between = MakeMove(4, false, 0, false);
    between.vector_opcode = is_push ? ALUVectorOpcode::kSetpGtPush : ALUVectorOpcode::kMul;
    between.src2_swizzle = is_push ? ALUSwizzle(kY, kX, kW, kZ) : shader_test::kIdentitySwizzle;
    instructions = {is_push ? subs : adds, between};
  } else {
    FAIL("no program for the case " << name);
  }
  instructions.push_back(read);
  return MakeProgram(instructions);
}

}  // namespace

REX_TEST_CASE("A-PS: the previous scalar of an emitted shader has the console bits",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-PS.txt");
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    for (size_t op_index = 0; op_index < records.ops.size(); ++op_index) {
      std::vector<HLSLStageDraw> draws;
      std::vector<u32> expected;
      for (size_t i = 0; i < records.count; ++i) {
        const std::span<const u32> record = records.GetRecord(i);
        if (record[0] == op_index) {
          draws.emplace_back().constants.push_back(
              FromBits({record[1], record[2], record[3], record[4]}));
          expected.push_back(record[5]);
        }
      }
      REQUIRE(!draws.empty());
      const std::vector<Bits4> outputs =
          RunStage(runner, stage, MakePreviousScalarProgram(records.ops[op_index]), draws);
      for (size_t i = 0; i < draws.size(); ++i) {
        const Bits4 input = GetBits(draws[i].constants[0]);
        score.Add(outputs[i][0] == expected[i],
                  std::format("{} {} x {:08X} y {:08X} z {:08X} w {:08X} console {:08X} emitted "
                              "{:08X}",
                              GetStageName(stage), records.ops[op_index], input[0], input[1],
                              input[2], input[3], expected[i], outputs[i][0]));
      }
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

namespace {

/** Every record of A-CFORM matches in a stage. */
void CheckConstantForms(Stage stage) {
  constexpr ALUScalarOpcode kOpcodes[] = {ALUScalarOpcode::kMulsc1, ALUScalarOpcode::kAddsc1,
                                          ALUScalarOpcode::kSubsc1};
  constexpr std::string_view kOpNames[] = {"mulsc", "addsc", "subsc"};
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-CFORM.txt");
  REQUIRE(std::ranges::equal(records.ops, kOpNames));
  // The operation, the constant component and the register component select the program.
  std::map<std::array<u32, 3>, std::vector<std::span<const u32>>> programs;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    programs[{record[0], record[1], record[2]}].push_back(record);
  }
  Score score;
  for (const auto& [key, scored] : programs) {
    const auto [op, constant_component, register_component] = key;
    ALU form;
    form.scalar_opcode = kOpcodes[op];
    form.src3_register = 0;
    form.src3_temp = false;
    form.src3_swizzle = register_component | (((constant_component - kW) & 3) << 6);
    const ALU instructions[] = {MakeMove(1, false, 1, false), ToExportComponent(form, 0)};
    std::vector<HLSLStageDraw> draws;
    for (const std::span<const u32> record : scored) {
      Bits4 constant = {};
      Bits4 value = {};
      constant[constant_component] = record[3];
      value[register_component] = record[4];
      draws.emplace_back().constants = {FromBits(constant), FromBits(value)};
    }
    const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = scored[i];
      score.Add(outputs[i][0] == record[5],
                std::format("{} {} constant {} {:08X} register {} {:08X} console {:08X} emitted "
                            "{:08X}",
                            GetStageName(stage), kOpNames[op], record[1], record[3], record[2],
                            record[4], record[5], outputs[i][0]));
    }
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

}  // namespace

REX_TEST_CASE("A-CFORM: a constant form of a vertex shader reads the operands the console reads",
              "[gpu][hlsl][console]") {
  CheckConstantForms(Stage::kVertex);
}

REX_TEST_CASE("A-CFORM: a constant form of a pixel shader reads the operands the console reads",
              "[gpu][hlsl][console]") {
  CheckConstantForms(Stage::kPixel);
}

REX_TEST_CASE("A-SECOND: an emitted scalar operation beside mad reads the operands of the console",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-SECOND.txt");
  // The operation, the swizzle and the vector operation select the program.
  std::map<std::array<u32, 3>, std::vector<std::span<const u32>>> programs;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    programs[{record[0], record[1], record[2]}].push_back(record);
  }
  Score score;
  for (const auto& [key, scored] : programs) {
    const auto [op, swizzle, is_beside_mad] = key;
    ALU pair = MakeMove(2, false, 1, true);
    pair.vector_opcode = is_beside_mad ? ALUVectorOpcode::kMad : ALUVectorOpcode::kAdd;
    pair.scalar_opcode = FindOp(records.ops[op]).scalar_opcode;
    pair.src3_register = 1;
    pair.src3_swizzle = swizzle;
    const ALU instructions[] = {MakeMove(1, false, 0, false), ToRegister(pair, 3),
                                MakeMove(0, true, 3, true)};
    std::vector<HLSLStageDraw> draws;
    for (const std::span<const u32> record : scored) {
      draws.emplace_back().constants = {FromBits({record[3], record[4], record[5], record[6]})};
    }
    // The records come from vertex shaders.
    const std::vector<Bits4> outputs =
        RunStage(runner, Stage::kVertex, MakeProgram(instructions), draws);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = scored[i];
      score.Add(outputs[i][0] == record[7],
                std::format("{} swizzle {:02X} beside mad {} console {:08X} emitted {:08X}",
                            records.ops[op], record[1], record[2], record[7], outputs[i][0]));
    }
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

namespace {

/** The true result of an estimate for an operand in the domain of its operation. */
f64 GetTrueEstimate(std::string_view op, f32 a) {
  const f64 value = a;
  if (op.starts_with("rcp")) {
    return 1.0 / value;
  }
  if (op.starts_with("rsq")) {
    return 1.0 / std::sqrt(value);
  }
  if (op == "sqrt") {
    return std::sqrt(value);
  }
  return op == "exp" ? std::exp2(value) : std::log2(value);
}

/** True when a result is within the distance from the true result that the console keeps. */
bool IsInEstimateBound(std::string_view op, u32 bits, f64 true_result) {
  const auto order = [](u32 word) {
    const i64 magnitude = word & UINT32_C(0x7FFFFFFF);
    return word >> 31 ? -magnitude : magnitude;
  };
  const i64 steps = op.starts_with("log") ? 1 : (op == "exp" || op.starts_with("rcp") ? 3 : 2);
  const u32 nearest = std::bit_cast<u32>(static_cast<f32>(true_result));
  if (std::abs(order(bits) - order(nearest)) <= steps) {
    return true;
  }
  return op.starts_with("log") && std::abs(std::bit_cast<f32>(bits) - true_result) <= 0x1p-22;
}

}  // namespace

REX_TEST_CASE("A-ESTIMATE: an emitted estimate gives the console bits or keeps the console bound",
              "[gpu][hlsl][console]") {
  constexpr std::pair<std::string_view, ALUScalarOpcode> kOpcodes[] = {
      {"exp", ALUScalarOpcode::kExp},   {"log", ALUScalarOpcode::kLog},
      {"logc", ALUScalarOpcode::kLogc}, {"rcp", ALUScalarOpcode::kRcp},
      {"rcpc", ALUScalarOpcode::kRcpc}, {"rcpf", ALUScalarOpcode::kRcpf},
      {"rsq", ALUScalarOpcode::kRsq},   {"rsqc", ALUScalarOpcode::kRsqc},
      {"rsqf", ALUScalarOpcode::kRsqf}, {"sqrt", ALUScalarOpcode::kSqrt}};
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-ESTIMATE.txt");
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score exact;
    Score bounded;
    for (u32 op = 0; op < records.ops.size(); ++op) {
      const std::string& name = records.ops[op];
      const auto* opcode =
          std::ranges::find(kOpcodes, name, [](const auto& row) { return row.first; });
      REQUIRE(opcode != std::end(kOpcodes));
      std::vector<HLSLStageDraw> draws;
      std::vector<std::span<const u32>> scored;
      for (size_t i = 0; i < records.count; ++i) {
        const std::span<const u32> record = records.GetRecord(i);
        if (record[0] == op) {
          draws.emplace_back().constants = {FromBits({record[1], 0, 0, 0})};
          scored.push_back(record);
        }
      }
      REQUIRE(!draws.empty());
      const ALU instructions[] = {
          ToExportComponent(MakeConstantScalar(opcode->second, 0, kX, kX), 0)};
      const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
      for (size_t i = 0; i < draws.size(); ++i) {
        const u32 input = scored[i][1];
        const u32 console = scored[i][2];
        const u32 emitted = outputs[i][0];
        const std::string miss = std::format("{} {} {:08X} console {:08X} emitted {:08X}",
                                             GetStageName(stage), name, input, console, emitted);
        if (scored[i][3]) {
          exact.Add(emitted == console, miss);
          continue;
        }
        const f64 true_result = GetTrueEstimate(name, std::bit_cast<f32>(input));
        CHECK(IsInEstimateBound(name, console, true_result));
        bounded.Add(IsInEstimateBound(name, emitted, true_result), miss);
      }
    }
    INFO(exact.misses);
    INFO(bounded.misses);
    CHECK(exact.total + bounded.total == records.count);
    CHECK(exact.matched == exact.total);
    CHECK(bounded.matched == bounded.total);
  }
}

REX_TEST_CASE("F-KILL: an emitted kill of a pixel gives the console result and pixels",
              "[gpu][hlsl][console]") {
  constexpr std::pair<std::string_view, ALUScalarOpcode> kScalarKills[] = {
      {"kills_eq", ALUScalarOpcode::kKillsEq},
      {"kills_gt", ALUScalarOpcode::kKillsGt},
      {"kills_ge", ALUScalarOpcode::kKillsGe},
      {"kills_ne", ALUScalarOpcode::kKillsNe},
      {"kills_one", ALUScalarOpcode::kKillsOne}};
  constexpr std::pair<std::string_view, ALUVectorOpcode> kVectorKills[] = {
      {"kill_eq", ALUVectorOpcode::kKillEq},
      {"kill_gt", ALUVectorOpcode::kKillGt},
      {"kill_ge", ALUVectorOpcode::kKillGe},
      {"kill_ne", ALUVectorOpcode::kKillNe}};
  constexpr u32 kKilledWord = 0xDEADBEEF;
  constexpr u32 kResultRegister = 1;
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("F-KILL.txt");
  const auto name = [](const auto& row) { return row.first; };
  Score score;
  u32 killed_count = 0;
  for (u32 op = 0; op < records.ops.size(); ++op) {
    ALU kill;
    const auto* scalar = std::ranges::find(kScalarKills, records.ops[op], name);
    const auto* vector = std::ranges::find(kVectorKills, records.ops[op], name);
    if (scalar != std::end(kScalarKills)) {
      kill = ToRegister(MakeConstantScalar(scalar->second, 0, kX, kX), kResultRegister);
    } else {
      REQUIRE(vector != std::end(kVectorKills));
      kill = MakeConstantVector(vector->second);
      kill.export_data = false;
      kill.vector_dest = kResultRegister;
    }
    const ALU instructions[] = {MakeMove(kResultRegister, false, 2, false), kill,
                                MakeMove(0, true, kResultRegister, true)};
    std::vector<HLSLStageDraw> draws;
    std::vector<std::span<const u32>> scored;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      if (record[0] == op) {
        draws.emplace_back().constants = {FromBits({record[1], record[2], record[3], record[4]}),
                                          FromBits({record[5], record[6], record[7], record[8]}),
                                          {1.0f, 1.0f, 1.0f, 1.0f}};
        scored.push_back(record);
      }
    }
    REQUIRE(!draws.empty());
    std::vector<rex::u8> is_written;
    const std::vector<Bits4> outputs =
        runner.RunPixel(MakeProgram(instructions), draws, &is_written);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = scored[i];
      const bool is_killed = record[9] == kKilledWord;
      killed_count += is_killed;
      score.Add(is_killed ? !is_written[i]
                          : (is_written[i] && std::ranges::equal(outputs[i], record.subspan(9))),
                std::format("{} a.x {:08X} b.x {:08X} console {:08X} emitted {:08X} written {}",
                            records.ops[op], record[1], record[5], record[9], outputs[i][0],
                            is_written[i]));
    }
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
  CHECK(killed_count != 0);
  CHECK(killed_count != records.count);
}

REX_TEST_CASE("F-KILL-LATE: a kill after the color of an emitted pixel shader keeps the pixel",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("F-KILL-LATE.txt");
  const ALU kill = ToRegister(MakeConstantScalar(ALUScalarOpcode::kKillsGt, 0, kX, kX), 1);
  const ALU color = MakeMove(0, true, 1, false);
  Score score;
  for (u32 op = 0; op < records.ops.size(); ++op) {
    const bool is_late = records.ops[op] == "color_then_kill";
    Program program;
    program.Add(shader_test::Exec(0, 1, 0));
    program.Add(shader_test::Exec(1, 1, 0, true));
    program.AddBody(is_late ? color : kill);
    program.AddBody(is_late ? kill : color);
    std::vector<HLSLStageDraw> draws;
    std::vector<std::span<const u32>> scored;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      if (record[0] == op) {
        draws.emplace_back().constants = {FromBits({record[1], 0, 0, 0}), {1.0f, 1.0f, 1.0f, 1.0f}};
        scored.push_back(record);
      }
    }
    REQUIRE(!draws.empty());
    std::vector<rex::u8> is_written;
    runner.RunPixel(program, draws, &is_written);
    for (size_t i = 0; i < draws.size(); ++i) {
      score.Add((is_written[i] != 0) == (scored[i][2] != 0),
                std::format("{} {:08X} console {:08X} written {}", records.ops[op], scored[i][1],
                            scored[i][2], is_written[i]));
    }
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE("A-MAX4: an emitted max4 gives the console bits in both stages",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-MAX4.txt");
  const ALU instructions[] = {MakeConstantVector(ALUVectorOpcode::kMax4)};
  std::vector<HLSLStageDraw> draws(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    draws[i].constants = {FromBits({record[0], record[1], record[2], record[3]})};
  }
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      const u32 result = record[4];
      score.Add(outputs[i] == Bits4{result, result, result, result},
                std::format("{} {:08X} {:08X} {:08X} {:08X} console {:08X} emitted {:08X}",
                            GetStageName(stage), record[0], record[1], record[2], record[3], result,
                            outputs[i][0]));
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("A-DST: an emitted dst gives the console bits in both stages",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-DST.txt");
  const ALU instructions[] = {MakeConstantVector(ALUVectorOpcode::kDst)};
  std::vector<HLSLStageDraw> draws(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    draws[i].constants = {FromBits({0, record[0], record[1], 0}),
                          FromBits({0, record[2], 0, record[3]})};
  }
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      score.Add(std::ranges::equal(outputs[i], record.subspan(4)),
                std::format("{} a.y {:08X} b.y {:08X} console {:08X} emitted {:08X}",
                            GetStageName(stage), record[0], record[2], record[5], outputs[i][1]));
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("A-SETP: emitted set predicate operations give the console bits and predicate",
              "[gpu][hlsl][console]") {
  constexpr ALUVectorOpcode kPushOpcodes[] = {
      ALUVectorOpcode::kSetpEqPush, ALUVectorOpcode::kSetpNePush, ALUVectorOpcode::kSetpGtPush,
      ALUVectorOpcode::kSetpGePush};
  constexpr std::string_view kOpNames[] = {"setp_eq_push", "setp_ne_push", "setp_gt_push",
                                           "setp_ge_push", "setp_pop"};
  constexpr u32 kPredicateConstant = 2;
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-SETP.txt");
  REQUIRE(std::ranges::equal(records.ops, kOpNames));
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    for (u32 op = 0; op < std::size(kOpNames); ++op) {
      const bool is_push = op < std::size(kPushOpcodes);
      ALU operation = is_push ? MakeConstantVector(kPushOpcodes[op])
                              : MakeConstantScalar(ALUScalarOpcode::kSetpPop, 0, kX, kX);
      if (is_push) {
        operation.export_data = false;
        operation.vector_dest = 1;
      } else {
        operation = ToRegister(operation, 1);
      }
      // Component x is the result, and component y is 1.0 when the predicate is set.
      ALU predicated = MakeMove(1, false, kPredicateConstant, false, 0b0010);
      predicated.predicated = true;
      predicated.predicate_condition = true;
      ALU clear = predicated;
      clear.predicate_condition = false;
      clear.src1_swizzle = ALUSwizzle(kX, kX, kX, kX);
      clear.src2_swizzle = clear.src1_swizzle;
      const ALU instructions[] = {operation, predicated, clear, MakeMove(0, true, 1, true)};
      std::vector<HLSLStageDraw> draws;
      std::vector<std::span<const u32>> scored;
      for (size_t i = 0; i < records.count; ++i) {
        const std::span<const u32> record = records.GetRecord(i);
        if (record[0] == op) {
          draws.emplace_back().constants = {FromBits({record[1], 0, 0, record[2]}),
                                            FromBits({record[3], 0, 0, record[4]}),
                                            {0.0f, 1.0f, 0.0f, 0.0f}};
          scored.push_back(record);
        }
      }
      REQUIRE(!draws.empty());
      const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
      for (size_t i = 0; i < draws.size(); ++i) {
        const std::span<const u32> record = scored[i];
        score.Add(outputs[i][0] == record[5] && outputs[i][1] == record[6],
                  std::format("{} {} a.x {:08X} b.x {:08X} console {:08X} {:08X} emitted {:08X} "
                              "{:08X}",
                              GetStageName(stage), kOpNames[op], record[1], record[3], record[5],
                              record[6], outputs[i][0], outputs[i][1]));
      }
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("A-PREV2: an emitted muls_prev2 gives the console bits in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-PREV2.txt", "muls_prev2");
}

REX_TEST_CASE("A-DOT: emitted dot products give the console bits in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-DOT.txt");
}

REX_TEST_CASE("A-DENORM: emitted sums and products flush denormals as the console in both stages",
              "[gpu][hlsl][console]") {
  CheckEveryRecord("A-DENORM.txt");
}

REX_TEST_CASE("A-COMPARE: emitted compares against the console records", "[gpu][hlsl][console]") {
  // The compares read their operands through rexFlush, so a denormal is a zero on every host. The
  // records with a denormal compare operand count how many of them test that.
  constexpr u32 kMatched = 2155;
  constexpr u32 kDifferent = 0;
  constexpr u32 kWithDenormalOperand = 823;
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-COMPARE.txt");
  u32 with_denormal_operand = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    // The vector compares read a and b, the conditional moves and the scalar compares read a.
    const bool reads_b = record[0] <= records.GetOp("sne");
    with_denormal_operand += IsDenormal(record[1]) || (reads_b && IsDenormal(record[2]));
  }
  CHECK(records.GetOp("seq") == 0);
  CHECK(records.GetOp("sne") == 3);
  CHECK(with_denormal_operand == kWithDenormalOperand);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    const Score score = ScoreOpRecords(runner, stage, records);
    INFO(score.misses);
    CHECK(score.total == kMatched + kDifferent);
    CHECK(score.matched == kMatched);
  }
}

REX_TEST_CASE("A-MAXMIN: emitted max and min against the console records", "[gpu][hlsl][console]") {
  // As A-COMPARE. The compare reads the flushed operands and the result is a select of the
  // unflushed operand bits.
  constexpr u32 kMatched = 1733;
  constexpr u32 kDifferent = 0;
  constexpr u32 kWithDenormalOperand = 298;
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-MAXMIN.txt");
  u32 with_denormal_operand = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    with_denormal_operand += IsDenormal(record[1]) || IsDenormal(record[2]);
  }
  CHECK(with_denormal_operand == kWithDenormalOperand);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    const Score score = ScoreOpRecords(runner, stage, records);
    INFO(score.misses);
    CHECK(score.total == kMatched + kDifferent);
    CHECK(score.matched == kMatched);
  }
}

REX_TEST_CASE("An emitted max and min return the unflushed operand bits of a denormal and a zero",
              "[gpu][hlsl][console]") {
  struct Case {
    const char* op;
    u32 a;
    u32 b;
    u32 expected;
  };
  // The compare reads a denormal as a zero of its sign and the result is the operand itself.
  const Case cases[] = {
      {"max", 0x00000001, 0x80000000, 0x00000001},  {"max", 0x80000000, 0x00000001, 0x80000000},
      {"max", 0x80000001, 0x00000000, 0x80000001},  {"min", 0x80000001, 0x00000000, 0x00000000},
      {"min", 0x00000000, 0x80000001, 0x80000001},  {"min", 0x00000001, 0x80000000, 0x80000000},
      {"maxs", 0x00000001, 0x80000000, 0x00000001}, {"mins", 0x00000000, 0x80000001, 0x80000001},
  };
  HLSLStageRunner runner(true);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    for (const Case& test : cases) {
      const std::array<OpInputs, 1> inputs = {OpInputs{test.a, test.b, 0, 0, 0, 0, 0, 0}};
      const std::vector<u32> actual = RunOp(runner, stage, FindOp(test.op), inputs);
      INFO(GetStageName(stage) << " " << test.op << " a " << std::format("{:08X}", test.a) << " b "
                               << std::format("{:08X}", test.b));
      REQUIRE(actual.size() == 1);
      CHECK(actual[0] == test.expected);
    }
  }
}

REX_TEST_CASE("A fast product with a zero factor is zero in both stages",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  // Zeros of both signs against infinities and NaNs, in both operand orders.
  const Float4 zeros = FromBits({0x00000000, 0x00000000, 0x80000000, 0x80000000});
  const Float4 others = FromBits({0x7F800000, 0x7FC00000, 0x7F800000, 0xFFC00000});
  std::vector<HLSLStageDraw> draws(2);
  draws[0].constants = {zeros, others};
  draws[1].constants = {others, zeros};
  std::vector<HLSLStageDraw> scalar_draws(2);
  scalar_draws[0].constants = {FromBits({0x00000000, 0x7F800000, 0, 0})};
  scalar_draws[1].constants = {FromBits({0x7FC00000, 0x80000000, 0, 0})};
  const ALU scalar = ToExportComponent(MakeConstantScalar(ALUScalarOpcode::kMuls, 0, kX, kY), 0);
  HLSLStageRunner runner(false, false);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    INFO(GetStageName(stage));
    for (const ALUVectorOpcode opcode : {ALUVectorOpcode::kMul, ALUVectorOpcode::kDp4}) {
      INFO("opcode " << static_cast<u32>(opcode));
      const ALU instructions[] = {MakeConstantVector(opcode)};
      const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
      REQUIRE(outputs.size() == draws.size());
      for (const Bits4& output : outputs) {
        for (const u32 bits : output) {
          CHECK(bits == 0);
        }
      }
    }
    const ALU instructions[] = {scalar};
    const std::vector<Bits4> outputs =
        RunStage(runner, stage, MakeProgram(instructions), scalar_draws);
    REQUIRE(outputs.size() == scalar_draws.size());
    for (const Bits4& output : outputs) {
      CHECK(output[0] == 0);
    }
  }
}

REX_TEST_CASE("A fast max and min of a NaN give the result of the host form in both stages",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr Bits4 kFirst = {0x7FC00000, 0x3F800000, 0x7FC00000, 0x40000000};
  constexpr Bits4 kSecond = {0x3F800000, 0x7FC00000, 0xFFC00000, 0x7FC00000};
  // The max and min of DXIL give the operand that is not a NaN. The compare of SPIR-V and of Metal
  // gives the second operand.
  constexpr bool kIsCompare = rex::test::kHLSLRunTarget != rexglue::cli::ShaderTarget::kDXIL;
  std::vector<HLSLStageDraw> draws(1);
  draws[0].constants = {FromBits(kFirst), FromBits(kSecond)};
  HLSLStageRunner runner(false, false);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    for (const ALUVectorOpcode opcode : {ALUVectorOpcode::kMax, ALUVectorOpcode::kMin}) {
      INFO(GetStageName(stage) << " opcode " << static_cast<u32>(opcode));
      const ALU instructions[] = {MakeConstantVector(opcode)};
      const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
      REQUIRE(outputs.size() == draws.size());
      CHECK(outputs[0][0] == kSecond[0]);
      CHECK((outputs[0][2] & 0x7FFFFFFF) > 0x7F800000);
      for (const size_t i : {size_t{1}, size_t{3}}) {
        if (kIsCompare) {
          CHECK((outputs[0][i] & 0x7FFFFFFF) > 0x7F800000);
        } else {
          CHECK(outputs[0][i] == kFirst[i]);
        }
      }
    }
  }
}

REX_TEST_CASE("A fast normalize of a zero vector gives zero in both stages",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  ALU dot = MakeConstantVector(ALUVectorOpcode::kDp3);
  dot.src2_register = 0;
  dot.export_data = false;
  dot.vector_dest = 1;
  ALU reciprocal_root = MakeConstantScalar(ALUScalarOpcode::kRsq, 1, kX, kX);
  reciprocal_root.src3_temp = true;
  ALU scale = MakeConstantVector(ALUVectorOpcode::kMul);
  scale.src2_register = 2;
  scale.src2_temp = true;
  scale.src2_swizzle = ALUSwizzle(kX, kX, kX, kX);
  const ALU instructions[] = {dot, ToRegister(reciprocal_root, 2), scale};
  std::vector<HLSLStageDraw> draws(3);
  draws[0].constants = {FromBits({0, 0, 0, 0})};
  draws[1].constants = {FromBits({0x80000000, 0, 0x80000000, 0})};
  draws[2].constants = {Float4{2.0f, 0.0f, 0.0f, 0.0f}};
  HLSLStageRunner runner(false, false);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    INFO(GetStageName(stage));
    const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
    REQUIRE(outputs.size() == draws.size());
    for (size_t i = 0; i < 2; ++i) {
      for (const u32 bits : outputs[i]) {
        CHECK((bits & 0x7FFFFFFF) == 0);
      }
    }
    CHECK(outputs[2][0] == 0x3F800000);
  }
}

REX_TEST_CASE("A fast estimate is limited in the c and f forms only",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr ALUScalarOpcode kOpcodes[] = {
      ALUScalarOpcode::kExp, ALUScalarOpcode::kLog,  ALUScalarOpcode::kLogc,
      ALUScalarOpcode::kRcp, ALUScalarOpcode::kRcpc, ALUScalarOpcode::kRcpf,
      ALUScalarOpcode::kRsq, ALUScalarOpcode::kRsqc, ALUScalarOpcode::kRsqf};
  // Zero, negative zero, infinity, an exponent past the largest float, negative infinity, the two
  // smallest denormals and a NaN.
  constexpr u32 kInputs[] = {0x00000000, 0x80000000, 0x7F800000, 0x43480000,
                             0xFF800000, 0x00000001, 0x80000001, 0x7FC00000};
  std::vector<HLSLStageDraw> draws;
  for (const u32 input : kInputs) {
    draws.emplace_back().constants = {FromBits({input, 0, 0, 0})};
  }
  HLSLStageRunner runner(false, false);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    for (const ALUScalarOpcode opcode : kOpcodes) {
      INFO(GetStageName(stage) << " opcode " << static_cast<u32>(opcode));
      const ALU instructions[] = {ToExportComponent(MakeConstantScalar(opcode, 0, kX, kX), 0)};
      const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
      REQUIRE(outputs.size() == draws.size());
      for (size_t i = 0; i < draws.size(); ++i) {
        INFO("input " << std::format("{:08X}", kInputs[i]));
        if (opcode == ALUScalarOpcode::kRcpc || opcode == ALUScalarOpcode::kRsqc ||
            opcode == ALUScalarOpcode::kRcpf || opcode == ALUScalarOpcode::kRsqf) {
          CHECK((outputs[i][0] & 0x7FFFFFFF) != 0x7F800000);
        }
        if (opcode == ALUScalarOpcode::kLogc) {
          CHECK(outputs[i][0] != 0xFF800000);
        }
      }
      // The plain forms keep the infinity of the host, at +0 and for exp at +infinity.
      if (opcode == ALUScalarOpcode::kRcp || opcode == ALUScalarOpcode::kRsq) {
        CHECK(outputs[0][0] == 0x7F800000);
      }
      if (opcode == ALUScalarOpcode::kLog) {
        CHECK(outputs[0][0] == 0xFF800000);
      }
      if (opcode == ALUScalarOpcode::kExp) {
        CHECK(outputs[2][0] == 0x7F800000);
      }
      const bool gives_zero = opcode == ALUScalarOpcode::kRcpf || opcode == ALUScalarOpcode::kRsqf;
      if (gives_zero) {
        CHECK((outputs[0][0] & 0x7FFFFFFF) == 0);
        CHECK((outputs[1][0] & 0x7FFFFFFF) == 0);
      }
    }
  }
}

REX_TEST_CASE("An emitted cube of normal numbers gives the same bits in every mode and stage",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kNormals[] = {0x3F800000, 0xBF800000, 0x3F000000, 0xBE800000,
                              0x40400000, 0xC0E00000, 0x3FC00000, 0xBFA00000};
  std::vector<OpInputs> records;
  for (const u32 x : kNormals) {
    for (const u32 y : kNormals) {
      for (const u32 z : kNormals) {
        records.push_back({x, y, z, 0, 0, 0, 0, 0});
      }
    }
  }
  HLSLStageRunner fast(false);
  const std::vector<u32> reference = RunOp(fast, Stage::kPixel, FindOp("cube"), records);
  HLSLStageRunner exact(true);
  for (const bool is_exact : {false, true}) {
    HLSLStageRunner& runner = is_exact ? exact : fast;
    for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
      const std::vector<u32> actual = RunOp(runner, stage, FindOp("cube"), records);
      REQUIRE(actual.size() == reference.size());
      u32 different = 0;
      for (size_t i = 0; i < actual.size(); ++i) {
        different += actual[i] != reference[i];
      }
      INFO(GetStageName(stage) << (is_exact ? " exact" : " fast"));
      CHECK(different == 0);
    }
  }
}

REX_TEST_CASE(
    "T-CUBETIE: an emitted cube of coordinates with equal magnitudes gives the console bits in "
    "both stages",
    "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("T-CUBETIE.txt");
  REQUIRE(records.columns == "x,y,z,tc,sc,major,face");
  ALU cube = MakeConstantVector(ALUVectorOpcode::kCube);
  cube.src2_register = cube.src1_register;
  cube.src1_swizzle = ALUSwizzle(kZ, kZ, kX, kY);
  cube.src2_swizzle = ALUSwizzle(kY, kX, kZ, kZ);
  const ALU instructions[] = {cube};
  std::vector<HLSLStageDraw> draws(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    draws[i].constants = {FromBits({record[0], record[1], record[2], 0})};
  }
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      score.Add(std::ranges::equal(outputs[i], record.subspan(3)),
                std::format("{} x {:08X} y {:08X} z {:08X} console {:08X} {:08X} {:08X} {:08X} "
                            "emitted {:08X} {:08X} {:08X} {:08X}",
                            GetStageName(stage), record[0], record[1], record[2], record[3],
                            record[4], record[5], record[6], outputs[i][0], outputs[i][1],
                            outputs[i][2], outputs[i][3]));
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("A-MOV: an emitted move keeps the console bits in both stages",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-MOV.txt");
  const ALU one_move[] = {MakeMove(0, true, 0, false)};
  const ALU two_moves[] = {MakeMove(1, false, 0, false), MakeMove(0, true, 1, true)};
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    for (const u32 moves : {1u, 2u}) {
      std::vector<OpInputs> inputs;
      std::vector<u32> expected;
      for (size_t i = 0; i < records.count; ++i) {
        const std::span<const u32> record = records.GetRecord(i);
        if (record[0] == moves) {
          inputs.push_back({record[1]});
          expected.push_back(record[2]);
        }
      }
      REQUIRE(!inputs.empty());
      const std::vector<HLSLStageDraw> draws = MakeOpDraws(OpForm::kVector, inputs);
      const Program program = MakeProgram(moves == 1 ? std::span<const ALU>(one_move)
                                                     : std::span<const ALU>(two_moves));
      const std::vector<Bits4> outputs = RunStage(runner, stage, program, draws);
      for (size_t i = 0; i < inputs.size(); ++i) {
        const u32 actual = outputs[i / kRecordsPerDraw][i % kRecordsPerDraw];
        score.Add(actual == expected[i],
                  std::format("{} moves {} value {:08X} console {:08X} emitted {:08X}",
                              GetStageName(stage), moves, inputs[i][0], expected[i], actual));
      }
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

namespace {

/** The first constant that holds its own number in component x, and one past the last. */
constexpr u32 kFirstNumberedConstant = 8;
constexpr u32 kConstantFileSize = 256;

/** A constant file in which c[n] is `make(n)` from kFirstNumberedConstant up, and zero below. */
template <typename Make>
std::vector<Float4> MakeNumberedConstants(Make make) {
  std::vector<Float4> constants(kConstantFileSize);
  for (u32 n = kFirstNumberedConstant; n < kConstantFileSize; ++n) {
    constants[n] = make(n);
  }
  return constants;
}

}  // namespace

REX_TEST_CASE("A-A0: an emitted address register reads the constant the console reads",
              "[gpu][hlsl][console]") {
  // maxasf takes the floor of the flushed operand.
  constexpr u32 kMatched = 2434;
  constexpr u32 kDifferent = 0;
  constexpr u32 kFloorOfDenormal = 3;
  constexpr u32 kKindCount = 3;
  constexpr u32 kFloorKind = 1;
  constexpr u32 kOffsets[] = {16, 128};
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-A0.txt");
  u32 floor_of_denormal = 0;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    floor_of_denormal += record[0] == kFloorKind && IsDenormal(record[2]);
  }
  CHECK(floor_of_denormal == kFloorOfDenormal);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    for (u32 kind = 0; kind < kKindCount; ++kind) {
      for (const u32 offset : kOffsets) {
        // Kind 0 is maxas, 1 is maxasf and 2 is maxa, which takes the address from component w.
        ALU set_address;
        if (kind == 2) {
          set_address = MakeConstantVector(ALUVectorOpcode::kMaxA);
          set_address.src2_register = 0;
          set_address.export_data = false;
          set_address.vector_dest = 1;
        } else {
          set_address = ToRegister(
              MakeConstantScalar(kind == 0 ? ALUScalarOpcode::kMaxAs : ALUScalarOpcode::kMaxAsf, 0,
                                 kX, kX),
              1);
        }
        const ALU instructions[] = {set_address, MakeAddressedRead(0, true, offset, 0b1111)};
        std::vector<HLSLStageDraw> draws;
        std::vector<std::array<u32, 2>> values;
        for (size_t i = 0; i < records.count; ++i) {
          const std::span<const u32> record = records.GetRecord(i);
          if (record[0] != kind || record[1] != offset) {
            continue;
          }
          HLSLStageDraw& draw = draws.emplace_back();
          draw.constants = MakeNumberedConstants(
              [](u32 n) { return Float4{static_cast<rex::f32>(n), 0.0f, 0.0f, 0.0f}; });
          draw.constants[0] = FromBits({record[2], record[2], record[2], record[2]});
          values.push_back({record[2], record[3]});
        }
        REQUIRE(!draws.empty());
        const std::vector<Bits4> outputs =
            RunStage(runner, stage, MakeProgram(instructions), draws);
        for (size_t i = 0; i < draws.size(); ++i) {
          score.Add(outputs[i][0] == values[i][1],
                    std::format("{} kind {} offset {} value {:08X} console {:08X} emitted {:08X}",
                                GetStageName(stage), kind, offset, values[i][0], values[i][1],
                                outputs[i][0]));
        }
      }
    }
    INFO(score.misses);
    CHECK(score.total == kMatched + kDifferent);
    CHECK(score.matched == kMatched);
  }
}

namespace {

/** The four words of a header field, 8 hex digits each with one space between them. */
Bits4 GetHeaderWords(const ConsoleRecords& records, std::string_view key) {
  const std::string_view field = rex::test::GetHeaderField(records, key);
  Bits4 words = {};
  REQUIRE(field.size() == words.size() * 9 - 1);
  for (size_t i = 0; i < words.size(); ++i) {
    const std::string_view word = field.substr(i * 9, 8);
    REQUIRE(rex::test::IsConsoleRecordWord(word));
    std::from_chars(word.data(), word.data() + word.size(), words[i], 16);
  }
  return words;
}

}  // namespace

REX_TEST_CASE(
    "A-CONSTEND: an emitted read past either end of the pixel constants gives the console constant",
    "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-CONSTEND.txt");
  REQUIRE(records.columns == "offset,a0,x,y,z,w");
  const Float4 vertex_constant = FromBits(GetHeaderWords(records, "vertex_constant_0"));
  // The offset and the register of the input constant with a0 select the program.
  std::map<std::pair<u32, u32>, std::vector<size_t>> programs;
  std::set<rex::i32> indexes;
  std::vector<HLSLStageDraw> all_draws(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const rex::i32 index =
        static_cast<rex::i32>(std::bit_cast<f32>(record[1])) + static_cast<rex::i32>(record[0]);
    const u32 input = index == 1 ? 2 : 1;
    HLSLStageDraw& draw = all_draws[i];
    draw.vertex_constants = {vertex_constant};
    for (u32 n = 0; n < kConstantFileSize; ++n) {
      const f32 value = static_cast<f32>(n);
      draw.constants.push_back({value + 0.25f, value + 0.5f, value + 0.75f, value + 0.125f});
    }
    if (index >= 0 && index < static_cast<rex::i32>(kConstantFileSize)) {
      draw.constants[index] = FromBits({record[2], record[3], record[4], record[5]});
    }
    draw.constants[input] = FromBits({record[1], 0, 0, 0});
    indexes.insert(index);
    programs[{record[0], input}].push_back(i);
  }
  CHECK(indexes.contains(-1));
  CHECK(indexes.contains(0));
  CHECK(indexes.contains(255));
  CHECK(indexes.contains(256));
  Score score;
  for (const auto& [key, scored] : programs) {
    const auto [offset, input] = key;
    ALU read = MakeMove(0, true, offset, false);
    read.const_0_relative = true;
    read.const_1_relative = true;
    read.const_address_register_relative = true;
    const ALU instructions[] = {
        ToRegister(MakeConstantScalar(ALUScalarOpcode::kMaxAs, input, kX, kX), 1), read};
    std::vector<HLSLStageDraw> draws;
    for (const size_t i : scored) {
      draws.push_back(all_draws[i]);
    }
    const std::vector<Bits4> outputs = runner.RunPixel(MakeProgram(instructions), draws);
    for (size_t i = 0; i < draws.size(); ++i) {
      const std::span<const u32> record = records.GetRecord(scored[i]);
      score.Add(std::ranges::equal(outputs[i], record.subspan(2)),
                std::format("offset {} a0 {:08X} console {:08X} {:08X} {:08X} {:08X} emitted "
                            "{:08X} {:08X} {:08X} {:08X}",
                            record[0], record[1], record[2], record[3], record[4], record[5],
                            outputs[i][0], outputs[i][1], outputs[i][2], outputs[i][3]));
    }
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE("A-LATE: the scalar half beside an emitted maxa reads with the earlier address",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-LATE.txt");
  constexpr u32 kOffset = 128;
  // maxas sets the address from z. A maxa of w then runs beside a maxs that reads c[a0 + 128].x,
  // and the next instruction reads c[a0 + 128].x again.
  ALU pair = MakeMove(1, false, 3, true);
  pair.vector_opcode = ALUVectorOpcode::kMaxA;
  pair.scalar_opcode = ALUScalarOpcode::kMaxs;
  pair.scalar_dest = 2;
  pair.scalar_mask = 0b0001;
  pair.src3_register = kOffset;
  pair.src3_temp = false;
  pair.src3_swizzle = ALUSwizzle(kX, kY, kZ, kX);
  pair.const_0_relative = true;
  pair.const_address_register_relative = true;
  const ALU instructions[] = {
      ToRegister(MakeConstantScalar(ALUScalarOpcode::kMaxAs, 0, kX, kX), 1),
      MakeMove(3, false, 1, false),
      pair,
      MakeAddressedRead(2, false, kOffset, 0b0010),
      MakeMove(0, true, 2, true),
  };
  const Program program = MakeProgram(instructions);
  std::vector<HLSLStageDraw> draws(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    draws[i].constants = MakeNumberedConstants(
        [](u32 n) { return Float4{static_cast<rex::f32>(n), 0.0f, 0.0f, 0.0f}; });
    draws[i].constants[0] = FromBits({record[0], 0, 0, 0});
    draws[i].constants[1] = FromBits({0, 0, 0, record[1]});
  }
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    const std::vector<Bits4> outputs = RunStage(runner, stage, program, draws);
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      score.Add(outputs[i][0] == record[2] && outputs[i][1] == record[3],
                std::format("{} z {:08X} w {:08X} console {:08X} {:08X} emitted {:08X} {:08X}",
                            GetStageName(stage), record[0], record[1], record[2], record[3],
                            outputs[i][0], outputs[i][1]));
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("A-PREDPAIR: an emitted instruction keeps the predicate of its vector operation",
              "[gpu][hlsl][console]") {
  constexpr u32 kOne = 3;
  constexpr u32 kZero = 4;
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-PREDPAIR.txt");
  REQUIRE(records.columns == "vector_opcode,scalar_opcode,a,b,c,predicate");
  std::map<std::pair<u32, u32>, std::vector<size_t>> pairs;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    pairs[{record[0], record[1]}].push_back(i);
  }
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    Score score;
    for (const auto& [opcodes, indices] : pairs) {
      ALU pair = MakeConstantVector(static_cast<ALUVectorOpcode>(opcodes.first));
      pair.export_data = false;
      pair.vector_dest = 1;
      pair.scalar_opcode = static_cast<ALUScalarOpcode>(opcodes.second);
      pair.scalar_dest = 2;
      pair.scalar_mask = 0b0001;
      ALU predicated = MakeMove(3, false, kOne, false);
      predicated.predicated = true;
      predicated.predicate_condition = true;
      const ALU instructions[] = {MakeMove(3, false, kZero, false), pair, predicated,
                                  MakeMove(0, true, 3, true)};
      std::vector<HLSLStageDraw> draws;
      for (const size_t index : indices) {
        const std::span<const u32> record = records.GetRecord(index);
        HLSLStageDraw& draw = draws.emplace_back();
        for (u32 i = 0; i < 3; ++i) {
          const u32 bits = record[2 + i];
          draw.constants.push_back(FromBits({bits, bits, bits, bits}));
        }
        draw.constants.push_back({1.0f, 1.0f, 1.0f, 1.0f});
        draw.constants.push_back({0.0f, 0.0f, 0.0f, 0.0f});
      }
      const std::vector<Bits4> outputs = RunStage(runner, stage, MakeProgram(instructions), draws);
      for (size_t i = 0; i < draws.size(); ++i) {
        const std::span<const u32> record = records.GetRecord(indices[i]);
        const bool predicate = FromBits(outputs[i])[0] == 1.0f;
        score.Add(predicate == (record[5] != 0),
                  std::format("{} vector {} scalar {} a {:08X} b {:08X} c {:08X} console {}",
                              GetStageName(stage), record[0], record[1], record[2], record[3],
                              record[4], record[5]));
      }
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}

REX_TEST_CASE("F-REPEAT: an emitted loop counts and addresses its constants as the console",
              "[gpu][hlsl][console]") {
  HLSLStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("F-REPEAT.txt");
  constexpr u32 kOffset = 128;
  constexpr u32 kRegisterCount = 3;
  constexpr u32 kFirstRegister = 4;
  // The body adds 1 to r4.x and c[aL + 128] to r6, and copies c[aL + 128] to r5.
  ALU count = MakeMove(4, false, 4, true);
  count.vector_opcode = ALUVectorOpcode::kAdd;
  count.src2_register = 1;
  count.src2_temp = false;
  ALU sum = MakeMove(6, false, 6, true);
  sum.vector_opcode = ALUVectorOpcode::kAdd;
  sum.src2_register = kOffset;
  sum.src2_temp = false;
  sum.const_0_relative = true;
  ALU copy = MakeMove(5, false, kOffset, false);
  copy.const_0_relative = true;
  copy.const_1_relative = true;
  const auto make_program = [&](bool is_repeat, std::span<const ALU> exports) {
    Program program;
    program.Add(shader_test::LoopStart(0, 3, is_repeat));
    program.Add(shader_test::Exec(0, 3, 0));
    program.Add(shader_test::LoopEnd(0, 1));
    program.Add(shader_test::Exec(3, static_cast<u32>(exports.size()), 0, true));
    program.AddBody(count);
    program.AddBody(sum);
    program.AddBody(copy);
    for (const ALU& alu : exports) {
      program.AddBody(alu);
    }
    return program;
  };
  // What each record wrote to r4, r5 and r6 in each stage.
  std::vector<std::array<Bits4, kRegisterCount>> vertex_outputs(records.count);
  std::vector<std::array<Bits4, kRegisterCount>> pixel_outputs(records.count);
  for (const u32 repeat : {0u, 1u}) {
    std::vector<HLSLStageDraw> draws;
    std::vector<size_t> indices;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      if (record[0] != repeat) {
        continue;
      }
      HLSLStageDraw& draw = draws.emplace_back();
      draw.constants = MakeNumberedConstants([](u32 n) {
        return Float4{static_cast<rex::f32>(n), static_cast<rex::f32>(n) + 0.5f, 0.0f, 1.0f};
      });
      draw.constants[1] = {1.0f, 0.0f, 0.0f, 0.0f};
      draw.loop_constants[0] = {static_cast<rex::u8>(record[1]), static_cast<rex::u8>(record[2]),
                                static_cast<rex::u8>(record[3])};
      indices.push_back(i);
    }
    REQUIRE(!draws.empty());
    const ALU vertex_exports[] = {MakeMove(0, true, 4, true), MakeMove(1, true, 5, true),
                                  MakeMove(2, true, 6, true)};
    const std::vector<HLSLStageRunner::VertexOutputs> vertices =
        runner.RunVertex(make_program(repeat != 0, vertex_exports), draws);
    for (size_t i = 0; i < indices.size(); ++i) {
      vertex_outputs[indices[i]] = vertices[i];
    }
    for (u32 j = 0; j < kRegisterCount; ++j) {
      const ALU pixel_export[] = {MakeMove(0, true, kFirstRegister + j, true)};
      const std::vector<Bits4> pixels =
          runner.RunPixel(make_program(repeat != 0, pixel_export), draws);
      for (size_t i = 0; i < indices.size(); ++i) {
        pixel_outputs[indices[i]][j] = pixels[i];
      }
    }
  }
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    const auto& outputs = stage == Stage::kVertex ? vertex_outputs : pixel_outputs;
    Score score;
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      bool is_match = true;
      for (u32 j = 0; j < kRegisterCount; ++j) {
        for (u32 k = 0; k < 4; ++k) {
          is_match = is_match && outputs[i][j][k] == record[4 + 4 * j + k];
        }
      }
      score.Add(
          is_match,
          std::format("{} repeat {} count {} start {} step {} console r4.x {:08X} r5.x "
                      "{:08X} r6.x {:08X} emitted {:08X} {:08X} {:08X}",
                      GetStageName(stage), record[0], record[1], record[2], record[3], record[4],
                      record[8], record[12], outputs[i][0][0], outputs[i][1][0], outputs[i][2][0]));
    }
    INFO(score.misses);
    CHECK(score.total == records.count);
    CHECK(score.matched == score.total);
  }
}
