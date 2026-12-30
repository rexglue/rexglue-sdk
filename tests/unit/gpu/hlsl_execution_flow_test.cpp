/**
 * @file        tests/unit/gpu/hlsl_execution_flow_test.cpp
 * @brief       The control flow of emitted HLSL against known results, and against the run-time
 * DXBC translator on Direct3D 12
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
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>

#include "gpu/console_records.h"
#include "gpu/hlsl_alu_program.h"
#include "gpu/hlsl_dxbc_run.h"
#include "gpu/hlsl_execution.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLStageDraw;
using rex::test::HLSLStageRunner;
using rex::test::MakeAddressedRead;
using rex::test::MakeConstantScalar;
using rex::test::MakeMove;
using rex::test::ToRegister;
using shader_test::Alu;
using shader_test::AluScalarOpcode;
using shader_test::AluSwizzle;
using shader_test::AluVectorOpcode;
using shader_test::Exec;
using shader_test::Jump;
using shader_test::kW;
using shader_test::kX;
using shader_test::kY;
using shader_test::kZ;
using shader_test::LoopEnd;
using shader_test::LoopStart;
using shader_test::PredExec;
using shader_test::Program;
using shader_test::Sequence;
using shader_test::VtxFetchFields;

/** The register that every flow program sums its marks in and exports at its end. */
constexpr u32 kSumRegister = 2;
/** The first of the four constants that an address relative read reaches. */
constexpr u32 kAddressedConstant = 4;

/**
 * The constants of a flow program. c0.x is the input of the draw. c1, c2 and c3 mark component x,
 * y and z, and c4 to c7 hold 1, 2, 4 and 8 in component w. The sum of the reads through the loop
 * address shows which of them ran.
 */
std::vector<Float4> MakeFlowConstants(f32 input) {
  return {{input, 0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f, 0.0f},
          {0.0f, 0.0f, 1.0f, 0.0f},  {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 2.0f},
          {0.0f, 0.0f, 0.0f, 4.0f},  {0.0f, 0.0f, 0.0f, 8.0f}};
}

/** Adds a constant to the sum register. */
Alu AddMark(u32 constant) {
  Alu alu = MakeMove(kSumRegister, false, kSumRegister, true);
  alu.vector_opcode = AluVectorOpcode::kAdd;
  alu.src2_register = constant;
  alu.src2_temp = false;
  return alu;
}

/** Adds c[aL + 4] to the sum register. */
Alu AddLoopAddressedMark() {
  Alu alu = AddMark(kAddressedConstant);
  alu.const_0_relative = true;
  return alu;
}

Alu ExportSum() {
  return MakeMove(0, true, kSumRegister, true);
}

/** Sets the predicate when c0.x is above 0. */
Alu SetPredicateFromInput() {
  return ToRegister(MakeConstantScalar(AluScalarOpcode::kSetpGt, 0, kX, kX), 1);
}

/**
 * Four instructions that add 1 to the counter in r3.x and set the predicate from the counter and
 * c0.x. The predicate is `c0.x > counter` when `is_below` is true, else `counter > c0.x`.
 */
std::array<Alu, 4> CountAndCompare(bool is_below) {
  Alu count = MakeMove(3, false, 3, true);
  count.vector_opcode = AluVectorOpcode::kAdd;
  count.src2_register = 1;
  count.src2_temp = false;
  // r4.x takes the left side of the subtraction and r4.y the right side.
  Alu input = MakeMove(4, false, 0, false, is_below ? 0b0001 : 0b0010);
  input.src1_swizzle = AluSwizzle(kX, kX, kX, kX);
  input.src2_swizzle = AluSwizzle(kX, kX, kX, kX);
  Alu counter = MakeMove(4, false, 3, true, is_below ? 0b0010 : 0b0001);
  counter.src1_swizzle = AluSwizzle(kX, kX, kX, kX);
  counter.src2_swizzle = AluSwizzle(kX, kX, kX, kX);
  // The difference goes to the previous scalar, and the set predicate operation beside nothing
  // reads it from r5.x.
  Alu difference;
  difference.scalar_opcode = AluScalarOpcode::kSubs;
  difference.scalar_dest = 5;
  difference.scalar_mask = 0b0001;
  difference.src3_register = 4;
  difference.src3_swizzle = AluSwizzle(kY, kY, kZ, kX);
  return {count, input, counter, difference};
}

/** Sets the predicate when r5.x is above 0. */
Alu SetPredicateFromDifference() {
  Alu alu;
  alu.scalar_opcode = AluScalarOpcode::kSetpGt;
  alu.scalar_dest = 6;
  alu.scalar_mask = 0b0001;
  alu.src3_register = 5;
  alu.src3_swizzle = AluSwizzle(kX, kY, kZ, kX);
  return alu;
}

/** A jump back to the start that is never taken, which makes the emitted code the switch form. */
shader_test::Cf NeverJumpBack() {
  return Jump(0, false, true, 0, true);
}

std::string FormatBits(const Bits4& bits) {
  return std::format("{:08X} {:08X} {:08X} {:08X}", bits[0], bits[1], bits[2], bits[3]);
}

/**
 * Runs a program as fast emitted HLSL. On Direct3D 12 it runs the program through the run-time
 * translator too and checks that the results are equal.
 */
std::vector<Bits4> RunFlow(HLSLStageRunner& runner, const Program& program,
                           std::span<const HLSLStageDraw> draws, std::string_view name) {
  INFO(name);
  const std::vector<Bits4> emitted = runner.RunPixel(program, draws);
#if REX_PLATFORM_WIN32
  const std::vector<Bits4> run_time = rex::test::RunDXBCPixel(runner.GetDevice(), program, draws);
  REQUIRE(emitted.size() == run_time.size());
  for (size_t i = 0; i < emitted.size(); ++i) {
    INFO(std::format("draw {} emitted {} run-time {}", i, FormatBits(emitted[i]),
                     FormatBits(run_time[i])));
    CHECK(emitted[i] == run_time[i]);
  }
#endif
  return emitted;
}

void CheckValue(const Bits4& actual, const Float4& expected, std::string_view name) {
  INFO(std::format("{} emitted {} expected {}", name, FormatBits(actual),
                   FormatBits(GetBits(expected))));
  CHECK(actual == GetBits(expected));
}

/** One loop around a mark, a mark before it and a mark and an address relative read after it. */
Program MakeLoopProgram(bool is_switch_form) {
  Program program;
  program.Add(Exec(0, 1, 0));
  program.Add(LoopStart(0, 4));
  program.Add(Exec(1, 1, 0));
  program.Add(LoopEnd(0, 2));
  program.Add(Exec(2, 2, 0));
  if (is_switch_form) {
    program.Add(NeverJumpBack());
  }
  program.Add(Exec(4, 1, 0, true));
  program.AddBody(AddMark(1));
  program.AddBody(AddMark(2));
  program.AddBody(AddMark(3));
  program.AddBody(AddLoopAddressedMark());
  program.AddBody(ExportSum());
  return program;
}

/**
 * An outer loop with a mark, an inner loop around a mark, and a mark and an address relative read
 * after the inner loop. One more address relative read follows the outer loop.
 */
Program MakeNestedLoopProgram(bool is_switch_form) {
  Program program;
  program.Add(LoopStart(0, 7));
  program.Add(Exec(0, 1, 0));
  program.Add(LoopStart(1, 5));
  program.Add(Exec(1, 1, 0));
  program.Add(LoopEnd(1, 3));
  program.Add(Exec(2, 2, 0));
  program.Add(LoopEnd(0, 1));
  program.Add(Exec(4, 1, 0));
  if (is_switch_form) {
    program.Add(NeverJumpBack());
  }
  program.Add(Exec(5, 1, 0, true));
  program.AddBody(AddMark(1));
  program.AddBody(AddMark(2));
  program.AddBody(AddMark(3));
  program.AddBody(AddLoopAddressedMark());
  program.AddBody(AddLoopAddressedMark());
  program.AddBody(ExportSum());
  return program;
}

constexpr const char* GetFormName(bool is_switch_form) {
  return is_switch_form ? "switch form" : "structured form";
}

/**
 * The address of the vertex fetch of a program of MakeYieldProgram, 5 body instructions after the 3
 * slots of its control flow.
 */
constexpr rex::u16 kYieldFetchAddress = 8;

/**
 * The program of F-YIELD and F-YIELD-PREV in 5 clauses. The first loads r4 and r1. The second sets
 * the predicate, the address register and the previous scalar. The third runs before the fourth,
 * which reads all three, and the last exports.
 *
 * @param place The clause with the yield bit, 1 for the second, 2 for the third, 3 for the fourth,
 *     4 for these three and 0 for none.
 * @param is_fetch True for a third clause with a vertex fetch.
 * @param exports The instructions of the last clause.
 */
Program MakeYieldProgram(u32 place, bool is_fetch, std::span<const Alu> exports) {
  const auto scalar = [](AluScalarOpcode opcode, u32 a, u32 b) {
    Alu alu = MakeConstantScalar(opcode, 1, a, b);
    alu.src3_temp = true;
    return alu;
  };
  Alu address = MakeMove(5, false, 1, true);
  address.vector_opcode = AluVectorOpcode::kMaxA;
  address.src1_swizzle = AluSwizzle(kY, kY, kY, kY);
  address.src2_swizzle = address.src1_swizzle;
  Alu product = scalar(AluScalarOpcode::kMuls, kY, kW);
  product.scalar_dest = 8;
  product.scalar_mask = 0b0100;
  Alu sum = scalar(AluScalarOpcode::kAddsPrev, kZ, kZ);
  sum.scalar_dest = 4;
  sum.scalar_mask = 0b0010;
  Alu set = MakeMove(4, false, 3, false, 0b0100);
  set.src1_swizzle = AluSwizzle(kY, kY, kY, kY);
  set.src2_swizzle = set.src1_swizzle;
  set.predicated = true;
  set.predicate_condition = true;
  Alu clear = set;
  clear.src1_swizzle = AluSwizzle(kZ, kZ, kZ, kZ);
  clear.src2_swizzle = clear.src1_swizzle;
  clear.predicate_condition = false;

  Program program;
  const auto add_clause = [&](std::span<const Alu> instructions, u32 clause) {
    u32 first = 0;
    for (size_t i = 0; i < instructions.size(); ++i) {
      const u32 index = program.AddBody(instructions[i]);
      first = i ? first : index;
    }
    const bool is_yield = clause != 0 && (place == clause || place == 4);
    program.Add(Exec(first, static_cast<u32>(instructions.size()), 0, false, is_yield));
  };
  const Alu load[] = {MakeMove(4, false, 4, false), MakeMove(1, false, 0, false)};
  add_clause(load, 0);
  const Alu state[] = {ToRegister(scalar(AluScalarOpcode::kSetpGt, kX, kX), 8), address, product};
  add_clause(state, 1);
  if (is_fetch) {
    VtxFetchFields fetch;
    fetch.destination = 7;
    Alu twice = MakeMove(7, false, 7, true);
    twice.vector_opcode = AluVectorOpcode::kAdd;
    const u32 first = program.AddBody(fetch);
    program.AddBody(twice);
    program.Add(Exec(first, 2, Sequence({true, false}), false, place == 2 || place == 4));
  } else {
    Alu twice = MakeMove(7, false, 1, true);
    twice.vector_opcode = AluVectorOpcode::kAdd;
    add_clause(std::span(&twice, 1), 2);
  }
  const Alu read[] = {sum, MakeAddressedRead(4, false, 16, 0b0001), set, clear};
  add_clause(read, 3);
  u32 first = 0;
  for (size_t i = 0; i < exports.size(); ++i) {
    const u32 index = program.AddBody(exports[i]);
    first = i ? first : index;
  }
  program.Add(Exec(first, static_cast<u32>(exports.size()), 0, true));
  return program;
}

/**
 * Runs the program of each record of a yield fixture in the stage of the record.
 *
 * @param records Records that start with the stage, then the fetch flag when they have one, then
 *     the place, p, a, s and level.
 * @param has_fetch True for records with a fetch flag.
 * @return r4 of each record.
 */
std::vector<Bits4> RunYieldRecords(const ConsoleRecords& records, bool has_fetch) {
  const size_t place_column = has_fetch ? 2 : 1;
  // The stage, the fetch flag and the place select the program.
  std::map<std::array<u32, 3>, std::vector<size_t>> programs;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    programs[{record[0], has_fetch ? record[1] : 0, record[place_column]}].push_back(i);
  }
  HLSLStageRunner runner(true);
  std::vector<Bits4> results(records.count);
  for (const auto& [key, indices] : programs) {
    const auto [stage, is_fetch, place] = key;
    const bool is_pixel = stage != 0;
    std::vector<HLSLStageDraw> draws;
    for (const size_t index : indices) {
      const std::span<const u32> input = records.GetRecord(index).subspan(place_column + 1, 4);
      HLSLStageDraw& draw = draws.emplace_back();
      draw.constants.resize(32);
      draw.constants[0] = FromBits({input[0], input[1], input[2], input[3]});
      draw.constants[3] = {0.0f, 1.0f, 2.0f, 0.0f};
      for (u32 k = 0; k < 16; ++k) {
        draw.constants[16 + k] = {static_cast<f32>(100 + k), 1.0f, 0.0f, 0.0f};
      }
    }
    std::vector<Bits4> outputs;
    if (is_pixel) {
      REQUIRE(!is_fetch);
      const Alu exports[] = {MakeMove(0, true, 4, true)};
      outputs = runner.RunPixel(MakeYieldProgram(place, false, exports), draws);
    } else {
      const Alu exports[] = {MakeMove(0, true, 4, true), MakeMove(1, true, 7, true)};
      std::vector<rex::xenos::ShaderVertexElement> elements;
      if (is_fetch) {
        elements.push_back({rex::xenos::ShaderUsage::kPosition, 0, kYieldFetchAddress});
      }
      for (const HLSLStageRunner::VertexOutputs& vertex :
           runner.RunVertex(MakeYieldProgram(place, is_fetch != 0, exports), draws, elements)) {
        outputs.push_back(vertex[0]);
      }
    }
    REQUIRE(outputs.size() == indices.size());
    for (size_t i = 0; i < indices.size(); ++i) {
      results[indices[i]] = outputs[i];
    }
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

}  // namespace

REX_TEST_CASE(
    "F-YIELD: an emitted shader keeps its predicate over a yield, and its address over an ALU "
    "clause",
    "[gpu][hlsl][console]") {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("F-YIELD.txt");
  REQUIRE(records.columns == "stage,fetch,place,p,a,s,level,x,z,w");
  const std::vector<Bits4> results = RunYieldRecords(records, true);
  Score score;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const bool is_fetch = record[1] != 0;
    const bool is_address_match = is_fetch || results[i][0] == record[7];
    score.Add(is_address_match && results[i][2] == record[8] && results[i][3] == record[9],
              std::format("stage {} fetch {} place {} p {:08X} a {:08X} console {:08X} {:08X} "
                          "{:08X} emitted {}",
                          record[0], record[1], record[2], record[3], record[4], record[7],
                          record[8], record[9], FormatBits(results[i])));
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE("F-YIELD-PREV: an emitted shader keeps its previous scalar over a yield",
              "[gpu][hlsl][console]") {
  const ConsoleRecords records = rex::test::ReadConsoleRecords("F-YIELD-PREV.txt");
  REQUIRE(records.columns == "stage,place,p,a,s,level,y");
  const std::vector<Bits4> results = RunYieldRecords(records, false);
  Score score;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    score.Add(results[i][1] == record[6],
              std::format("stage {} place {} a {:08X} s {:08X} level {:08X} console {:08X} "
                          "emitted {:08X}",
                          record[0], record[1], record[3], record[4], record[5], record[6],
                          results[i][1]));
  }
  INFO(score.misses);
  CHECK(score.total == records.count);
  CHECK(score.matched == score.total);
}

REX_TEST_CASE("An element fetch before a label of the program counter loop compiles",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
  for (auto& input : layout.vertex_inputs) {
    if (input.usage == rex::xenos::ShaderUsage::kTexCoord && input.usage_index == 1) {
      input.format = rex::xenos::VertexFormat::k_32_32_FLOAT;
      input.swizzle = "xy01";
    }
  }
  shader_test::Fixture fixture;
  // Two control flow pairs come before the vertex fetch.
  fixture.elements = {{rex::xenos::ShaderUsage::kTexCoord, 1, 2}};
  fixture.interpolators = {{rex::xenos::ShaderUsage::kTexCoord, 0, 0}};
  VtxFetchFields fetch;
  fetch.destination = 3;
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(Exec(1, 1, Sequence({false})));
  program.Add(Jump(1, false, false, 1, true));
  program.Add(Exec(2, 1, Sequence({false}), true));
  program.AddBody(fetch);
  program.AddBody(MakeMove(2, false, 3, true));
  program.AddBody(MakeMove(0, true, 2, true));
  const std::string text = rex::test::TranslateHLSL(program, fixture, layout);
  REQUIRE(text.find("switch (pc)") != std::string::npos);
  rex::test::HLSLCompiler compiler(layout);
  // The object format of the device first, which is another one on an Apple host.
  std::vector<rexglue::cli::ShaderTarget> targets = {rex::test::kHLSLRunTarget};
  for (const auto target :
       {rexglue::cli::ShaderTarget::kDXIL, rexglue::cli::ShaderTarget::kSPIRV}) {
    if (target != rex::test::kHLSLRunTarget) {
      targets.push_back(target);
    }
  }
  for (const auto target : targets) {
    const std::vector<rex::u8> object =
        compiler.Compile(text, rex::xenos::ShaderContainerType::kVertex, target);
    CHECK_FALSE(object.empty());
  }
}

REX_TEST_CASE("An emitted loop with a count of 0 runs nothing and keeps the loop address",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  HLSLStageRunner runner(false);
  // The start address of the loop is 2, which a skipped loop must not leave in the loop address.
  constexpr u8 kStart = 2;
  for (const bool is_switch_form : {false, true}) {
    for (const u8 count : {u8{0}, u8{1}, u8{3}}) {
      HLSLStageDraw draw;
      draw.constants = MakeFlowConstants(0.0f);
      draw.loop_constants[0] = {count, kStart, 0};
      const std::string name = std::format("{} count {}", GetFormName(is_switch_form), count);
      const std::vector<Bits4> outputs =
          RunFlow(runner, MakeLoopProgram(is_switch_form), std::span(&draw, 1), name);
      // The read after the loop takes c[0 + 4].
      CheckValue(outputs[0], {1.0f, static_cast<f32>(count), 1.0f, 1.0f}, name);
    }
  }
}

REX_TEST_CASE("An emitted loop with a count of 0 inside a loop leaves the outer loop its count",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  HLSLStageRunner runner(false);
  struct Case {
    u8 outer;
    u8 inner;
  };
  for (const bool is_switch_form : {false, true}) {
    for (const Case counts : {Case{2, 0}, Case{3, 0}, Case{0, 2}, Case{0, 0}, Case{3, 2}}) {
      HLSLStageDraw draw;
      draw.constants = MakeFlowConstants(0.0f);
      // The outer loop steps its address by 1 from 0. The inner loop starts at 2 and does not step.
      draw.loop_constants[0] = {counts.outer, 0, 1};
      draw.loop_constants[1] = {counts.inner, 2, 0};
      const std::string name = std::format("{} outer {} inner {}", GetFormName(is_switch_form),
                                           counts.outer, counts.inner);
      const std::vector<Bits4> outputs =
          RunFlow(runner, MakeNestedLoopProgram(is_switch_form), std::span(&draw, 1), name);
      // Iteration i of the outer loop reads c[i + 4], and the read after it takes c[0 + 4].
      const f32 outer = static_cast<f32>(counts.outer);
      CheckValue(outputs[0],
                 {outer, outer * static_cast<f32>(counts.inner), outer,
                  static_cast<f32>(1u << counts.outer)},
                 name);
    }
  }
}

REX_TEST_CASE("Emitted structured control flow runs the blocks the run-time runs",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  HLSLStageRunner runner(false);
  std::vector<HLSLStageDraw> draws;
  for (const f32 input : {-1.0f, 0.0f, 2.0f}) {
    draws.emplace_back().constants = MakeFlowConstants(input);
  }

  // A then block and an else block on the predicate.
  Program branches;
  branches.Add(Exec(0, 1, 0));
  branches.Add(PredExec(true, 1, 1, 0));
  branches.Add(PredExec(false, 2, 1, 0));
  branches.Add(Exec(3, 1, 0, true));
  branches.AddBody(SetPredicateFromInput());
  branches.AddBody(AddMark(1));
  branches.AddBody(AddMark(2));
  branches.AddBody(ExportSum());
  const std::vector<Bits4> branch_outputs = RunFlow(runner, branches, draws, "branches");
  CheckValue(branch_outputs[0], {0.0f, 1.0f, 0.0f, 0.0f}, "branches, predicate clear");
  CheckValue(branch_outputs[2], {1.0f, 0.0f, 0.0f, 0.0f}, "branches, predicate set");

  // A forward jump over a block, taken when the predicate is set.
  Program skip;
  skip.Add(Exec(0, 1, 0));
  skip.Add(Jump(3, false, true, 0, true));
  skip.Add(Exec(1, 1, 0));
  skip.Add(Exec(2, 2, 0, true));
  skip.AddBody(SetPredicateFromInput());
  skip.AddBody(AddMark(1));
  skip.AddBody(AddMark(2));
  skip.AddBody(ExportSum());
  const std::vector<Bits4> skip_outputs = RunFlow(runner, skip, draws, "jump over a block");
  CheckValue(skip_outputs[0], {1.0f, 1.0f, 0.0f, 0.0f}, "jump not taken");
  CheckValue(skip_outputs[2], {0.0f, 1.0f, 0.0f, 0.0f}, "jump taken");

  // A loop of three iterations that reads through the loop address, with a branch inside.
  Program loop;
  loop.Add(Exec(0, 1, 0));
  loop.Add(LoopStart(0, 5));
  loop.Add(Exec(1, 1, 0));
  loop.Add(PredExec(true, 2, 1, 0));
  loop.Add(LoopEnd(0, 2));
  loop.Add(Exec(3, 1, 0, true));
  loop.AddBody(SetPredicateFromInput());
  loop.AddBody(AddLoopAddressedMark());
  loop.AddBody(AddMark(2));
  loop.AddBody(ExportSum());
  for (HLSLStageDraw& draw : draws) {
    draw.loop_constants[0] = {3, 1, 1};
  }
  const std::vector<Bits4> loop_outputs = RunFlow(runner, loop, draws, "loop with a branch");
  // The loop reads c5, c6 and c7.
  CheckValue(loop_outputs[0], {0.0f, 0.0f, 0.0f, 14.0f}, "loop, predicate clear");
  CheckValue(loop_outputs[2], {0.0f, 3.0f, 0.0f, 14.0f}, "loop, predicate set");
}

REX_TEST_CASE("Emitted switch form control flow repeats a block as the run-time does",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  HLSLStageRunner runner(false);
  // The block runs again while c0.x is above the counter. It runs once, twice and four times.
  std::vector<HLSLStageDraw> draws;
  for (const f32 input : {0.5f, 1.5f, 3.5f}) {
    draws.emplace_back().constants = MakeFlowConstants(input);
  }
  Program program;
  program.Add(Exec(0, 4, 0));
  program.Add(Exec(4, 2, 0));
  program.Add(Jump(0, false, true, 0, true));
  program.Add(Exec(6, 1, 0, true));
  for (const Alu& alu : CountAndCompare(true)) {
    program.AddBody(alu);
  }
  program.AddBody(SetPredicateFromDifference());
  program.AddBody(AddMark(2));
  program.AddBody(ExportSum());
  const std::vector<Bits4> outputs = RunFlow(runner, program, draws, "jump back");
  CheckValue(outputs[0], {0.0f, 1.0f, 0.0f, 0.0f}, "one pass");
  CheckValue(outputs[1], {0.0f, 2.0f, 0.0f, 0.0f}, "two passes");
  CheckValue(outputs[2], {0.0f, 4.0f, 0.0f, 0.0f}, "four passes");
}

REX_TEST_CASE("An emitted shader ends at an early end as the run-time does",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  HLSLStageRunner runner(false);
  std::vector<HLSLStageDraw> draws;
  for (const f32 input : {-1.0f, 2.0f}) {
    draws.emplace_back().constants = MakeFlowConstants(input);
  }

  // An exec on the predicate that ends the shader, with code after it.
  Program early;
  early.Add(Exec(0, 2, 0));
  early.Add(PredExec(true, 2, 2, 0, true));
  early.Add(Exec(4, 2, 0, true));
  early.AddBody(SetPredicateFromInput());
  early.AddBody(AddMark(1));
  early.AddBody(AddMark(2));
  early.AddBody(ExportSum());
  early.AddBody(AddMark(3));
  early.AddBody(ExportSum());
  const std::vector<Bits4> early_outputs = RunFlow(runner, early, draws, "early end");
  CheckValue(early_outputs[0], {1.0f, 0.0f, 1.0f, 0.0f}, "end not taken");
  CheckValue(early_outputs[1], {1.0f, 1.0f, 0.0f, 0.0f}, "end taken");

  // The same inside a loop of four iterations. The shader ends in the iteration in which the
  // counter passes c0.x.
  std::vector<HLSLStageDraw> loop_draws;
  for (const f32 input : {1.5f, 100.0f}) {
    HLSLStageDraw& draw = loop_draws.emplace_back();
    draw.constants = MakeFlowConstants(input);
    draw.loop_constants[0] = {4, 0, 0};
  }
  for (const bool is_switch_form : {false, true}) {
    Program program;
    program.Add(LoopStart(0, 5));
    program.Add(Exec(0, 4, 0));
    program.Add(Exec(4, 2, 0));
    program.Add(PredExec(true, 6, 1, 0, true));
    program.Add(LoopEnd(0, 1));
    program.Add(Exec(7, 1, 0));
    if (is_switch_form) {
      program.Add(NeverJumpBack());
    }
    program.Add(Exec(8, 1, 0, true));
    for (const Alu& alu : CountAndCompare(false)) {
      program.AddBody(alu);
    }
    program.AddBody(SetPredicateFromDifference());
    program.AddBody(AddMark(2));
    program.AddBody(ExportSum());
    program.AddBody(AddMark(3));
    program.AddBody(ExportSum());
    const std::string name = std::format("early end in a loop, {}", GetFormName(is_switch_form));
    const std::vector<Bits4> outputs = RunFlow(runner, program, loop_draws, name);
    CheckValue(outputs[0], {0.0f, 2.0f, 0.0f, 0.0f}, name + ", end in the second iteration");
    CheckValue(outputs[1], {0.0f, 4.0f, 1.0f, 0.0f}, name + ", end never taken");
  }
}
