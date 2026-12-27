/**
 * @file        tests/unit/gpu/hlsl_execution_metal_test.cpp
 * @brief       Runs emitted shaders as Metal libraries on the Metal device of the machine
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include <rex/types.h>

#include "gpu/console_records.h"
#include "gpu/hlsl_alu_program.h"
#include "gpu/hlsl_metal_run.h"
#include "test_layout.h"

namespace {

using rex::u32;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLStageDraw;
using rex::test::kRecordsPerDraw;
using rex::test::OpInputs;
using rex::xenos::ShaderContainerType;
using shader_test::Alu;
using shader_test::AluVectorOpcode;
using shader_test::Program;

/** Where the instruction under test runs. */
enum class Stage : rex::u8 { kVertex, kPixel };

constexpr const char* GetStageName(Stage stage) {
  return stage == Stage::kVertex ? "vertex" : "pixel";
}

/**
 * Runs one ALU instruction on the Metal device, one point on a pixel of its own for each draw. The
 * instruction reads the float constants of its stage and writes export register 0. In the vertex
 * stage that is texture coordinate 0, which a pixel function of the test copies to its color.
 */
class MetalStageRunner {
 public:
  /** @param is_exact True for exact math in both stages of the layout. */
  explicit MetalStageRunner(bool is_exact)
      : layout_(MakeLayout(is_exact)), device_(layout_), compiler_(layout_) {}

  /**
   * @param stage The stage of the instruction.
   * @param instruction The instruction.
   * @param draws The constants of the stage for each point.
   * @return The bits of color 0 of each pixel. A pixel that no draw wrote fails the test.
   */
  std::vector<Bits4> Run(Stage stage, const Alu& instruction,
                         std::span<const HLSLStageDraw> draws) {
    // The vertex shader moves vertex element 0 to the position, after the instruction if it has it.
    shader_test::Fixture vertex_fixture;
    vertex_fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
    vertex_fixture.interpolators.push_back({rex::xenos::ShaderUsage::kTexCoord, 0, 0});
    shader_test::VtxFetchFields fetch;
    fetch.destination = 1;
    Program vertex_program;
    vertex_program.AddBody(fetch);
    vertex_program.AddBody(rex::test::MakeMove(62, true, 1, true));
    if (stage == Stage::kVertex) {
      vertex_program.AddBody(instruction);
      vertex_program.Add(
          shader_test::Exec(0, 3, shader_test::Sequence({true, false, false}), true));
    } else {
      vertex_program.Add(shader_test::Exec(0, 2, shader_test::Sequence({true, false}), true));
    }
    const std::vector<rex::u8> vertex_library =
        compiler_.Compile(rex::test::TranslateHLSL(vertex_program, vertex_fixture, layout_),
                          ShaderContainerType::kVertex);

    std::string pixel_text;
    if (stage == Stage::kPixel) {
      shader_test::Fixture pixel_fixture;
      pixel_fixture.vertex = false;
      pixel_fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
      Program pixel_program;
      pixel_program.AddBody(instruction);
      pixel_program.Add(shader_test::Exec(0, 1, 0, true));
      pixel_text = rex::test::TranslateHLSL(pixel_program, pixel_fixture, layout_);
    } else {
      // An interpolated -0 of a point reads back as +0, so the coordinate is read flat.
      pixel_text = std::format(
          "#include <metal_stdlib>\nusing namespace metal;\n"
          "struct Input\n{{\n\tfloat4 position [[position]];\n"
          "\tfloat4 value [[user(TEXCOORD0), flat]];\n}};\n"
          "fragment float4 {}(Input input [[stage_in]])\n{{\n\treturn input.value;\n}}\n",
          layout_.metal.entry);
    }
    return Draw(vertex_library, compiler_.Compile(pixel_text, ShaderContainerType::kPixel), stage,
                draws);
  }

  /**
   * Runs a program in the pixel stage, one point on a pixel of its own for each draw.
   *
   * @param program The program, which reads the pixel constants and writes color 0.
   * @param draws The pixel constants for each point.
   * @return The bits of color 0 of each pixel. A pixel that no draw wrote fails the test.
   */
  std::vector<Bits4> RunPixel(const Program& program, std::span<const HLSLStageDraw> draws) {
    if (position_library_.empty()) {
      shader_test::Fixture vertex_fixture;
      vertex_fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
      shader_test::VtxFetchFields fetch;
      fetch.destination = 1;
      Program vertex_program;
      vertex_program.AddBody(fetch);
      vertex_program.AddBody(rex::test::MakeMove(62, true, 1, true));
      vertex_program.Add(shader_test::Exec(0, 2, shader_test::Sequence({true, false}), true));
      position_library_ =
          compiler_.Compile(rex::test::TranslateHLSL(vertex_program, vertex_fixture, layout_),
                            ShaderContainerType::kVertex);
    }
    shader_test::Fixture pixel_fixture;
    pixel_fixture.vertex = false;
    pixel_fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
    return Draw(position_library_,
                compiler_.Compile(rex::test::TranslateHLSL(program, pixel_fixture, layout_),
                                  ShaderContainerType::kPixel),
                Stage::kPixel, draws);
  }

 private:
  static constexpr u32 kTargetWidth = 64;

  /** Draws one point for each draw with the libraries and returns color 0 of each pixel. */
  std::vector<Bits4> Draw(const std::vector<rex::u8>& vertex_library,
                          const std::vector<rex::u8>& pixel_library, Stage stage,
                          std::span<const HLSLStageDraw> draws) {
    const u32 count = static_cast<u32>(draws.size());
    const u32 height = (count + kTargetWidth - 1) / kTargetWidth;
    std::vector<Float4> positions(count);
    for (u32 i = 0; i < count; ++i) {
      positions[i] = {(2.0f * (static_cast<rex::f32>(i % kTargetWidth) + 0.5f)) /
                              static_cast<rex::f32>(kTargetWidth) -
                          1.0f,
                      1.0f - (2.0f * (static_cast<rex::f32>(i / kTargetWidth) + 0.5f)) /
                                 static_cast<rex::f32>(height),
                      0.0f, 1.0f};
    }
    rex::test::HLSLVertexInput input;
    input.bytes.resize(sizeof(Float4) * positions.size());
    std::memcpy(input.bytes.data(), positions.data(), input.bytes.size());

    rex::test::HLSLSharedConstants shared(layout_);
    shared.Set("g_AlphaTestFunction", u32{7});
    shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
    shared.Set("g_PointSize", rex::test::kOnePixelPointSize);

    rex::test::HLSLRun run;
    run.vertex_shader = vertex_library;
    run.pixel_shader = pixel_library;
    run.vertex_inputs.push_back(std::move(input));
    for (u32 i = 0; i < count; ++i) {
      rex::test::HLSLDraw& entry = run.draws.emplace_back();
      (stage == Stage::kVertex ? entry.vertex_constants : entry.pixel_constants) =
          draws[i].constants;
      entry.shared_constants = shared.GetBytes();
      entry.first_vertex = i;
    }
    const std::vector<Float4> pixels = device_.RunPixels(run, kTargetWidth, height);
    REQUIRE(pixels.size() == size_t{kTargetWidth} * height);
    constexpr Float4 kNotWritten = {rex::test::kHLSLClearValue, rex::test::kHLSLClearValue,
                                    rex::test::kHLSLClearValue, rex::test::kHLSLClearValue};
    std::vector<Bits4> outputs(count);
    u32 written = 0;
    for (u32 i = 0; i < count; ++i) {
      outputs[i] = GetBits(pixels[i]);
      written += outputs[i] != GetBits(kNotWritten);
    }
    CHECK(written == count);
    // The pixels after the last point keep the clear value.
    for (size_t i = count; i < pixels.size(); ++i) {
      CHECK(GetBits(pixels[i]) == GetBits(kNotWritten));
    }
    return outputs;
  }

  static rex::xenos::ShaderBindingLayout MakeLayout(bool is_exact) {
    rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
    const rex::xenos::Accuracy accuracy =
        is_exact ? rex::xenos::Accuracy::kExact : rex::xenos::Accuracy::kFast;
    layout.accuracy.vertex_math = accuracy;
    layout.accuracy.pixel_math = accuracy;
    return layout;
  }

  rex::xenos::ShaderBindingLayout layout_;
  rex::test::HLSLMetalDevice device_;
  rex::test::HLSLMetalCompiler compiler_;
  /** The vertex shader of RunPixel, which moves vertex element 0 to the position. */
  std::vector<rex::u8> position_library_;
};

}  // namespace

REX_TEST_CASE("A fast mad of a Metal library gives the product and the sum in both stages",
              "[gpu][hlsl][metal]") {
  MetalStageRunner runner(false);
  // Every product and every sum is a float, so a fused and a separate mad give the same bits.
  std::vector<HLSLStageDraw> draws(3);
  draws[0].constants = {
      {1.5f, 2.0f, -0.5f, 4.0f}, {2.0f, 0.25f, 8.0f, 0.5f}, {0.25f, 1.0f, 3.0f, -1.0f}};
  draws[1].constants = {
      {3.0f, -7.0f, 0.125f, 1024.0f}, {5.0f, 3.0f, 16.0f, 1024.0f}, {-15.0f, 0.5f, -2.0f, 1.0f}};
  draws[2].constants = {
      {0.0f, 1.0f, -1.0f, 0.5f}, {9.0f, 1.0f, 1.0f, 0.5f}, {6.0f, 1.0f, 1.0f, 0.75f}};
  const Float4 expected[] = {
      {3.25f, 1.5f, -1.0f, 1.0f}, {0.0f, -20.5f, 0.0f, 1048577.0f}, {6.0f, 2.0f, 0.0f, 1.0f}};
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    INFO(GetStageName(stage));
    const std::vector<Bits4> outputs =
        runner.Run(stage, rex::test::MakeConstantVector(AluVectorOpcode::kMad), draws);
    REQUIRE(outputs.size() == draws.size());
    for (size_t i = 0; i < draws.size(); ++i) {
      CAPTURE(i);
      CHECK(FromBits(outputs[i]) == expected[i]);
    }
  }
}

REX_TEST_CASE("A-MAD: an exact mad of a Metal library gives the console bits in both stages",
              "[gpu][hlsl][metal][console]") {
  MetalStageRunner runner(true);
  const ConsoleRecords records = rex::test::ReadConsoleRecords("A-MAD.txt");
  REQUIRE(records.column_count == 5);
  std::vector<OpInputs> inputs(records.count);
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    inputs[i] = {record[1], record[2], record[3]};
  }
  const std::vector<HLSLStageDraw> draws =
      rex::test::MakeOpDraws(rex::test::OpForm::kVector, inputs);
  for (const Stage stage : {Stage::kVertex, Stage::kPixel}) {
    const std::vector<Bits4> outputs =
        runner.Run(stage, rex::test::MakeConstantVector(AluVectorOpcode::kMad), draws);
    REQUIRE(outputs.size() == draws.size());
    u32 matched = 0;
    std::string misses;
    for (size_t i = 0; i < records.count; ++i) {
      const u32 expected = records.GetRecord(i)[4];
      const u32 actual = outputs[i / kRecordsPerDraw][i % kRecordsPerDraw];
      if (actual == expected) {
        ++matched;
      } else if (i + 1 - matched <= 8) {
        misses += std::format("{} a {:08X} b {:08X} c {:08X} console {:08X} emitted {:08X}\n",
                              GetStageName(stage), inputs[i][0], inputs[i][1], inputs[i][2],
                              expected, actual);
      }
    }
    INFO(misses);
    CHECK(matched == records.count);
  }
}

REX_TEST_CASE("The exact operations of a Metal library give the console bits in the pixel stage",
              "[gpu][hlsl][metal][console]") {
  struct Issue {
    const char* file;
    bool is_saturated;
  };
  MetalStageRunner runner(true);
  for (const Issue issue :
       {Issue{"A-ROUND.txt", false}, Issue{"A-ZERO.txt", false}, Issue{"A-NAN.txt", false},
        Issue{"A-FRC.txt", false}, Issue{"A-SAT.txt", true}, Issue{"A-DOT.txt", false},
        Issue{"A-DENORM.txt", false}, Issue{"A-COMPARE.txt", false},
        Issue{"A-MAXMIN.txt", false}}) {
    const ConsoleRecords records = rex::test::ReadConsoleRecords(issue.file);
    // The columns are the operation, its inputs and the result.
    const size_t input_count = records.column_count - 2;
    REQUIRE(input_count <= std::tuple_size_v<OpInputs>);
    u32 total = 0;
    u32 matched = 0;
    std::string misses;
    for (size_t op_index = 0; op_index < records.ops.size(); ++op_index) {
      const rex::test::Op& op = rex::test::FindOp(records.ops[op_index]);
      std::vector<OpInputs> inputs;
      std::vector<u32> expected;
      for (size_t i = 0; i < records.count; ++i) {
        const std::span<const u32> record = records.GetRecord(i);
        if (record[0] != op_index) {
          continue;
        }
        std::ranges::copy(record.subspan(1, input_count), inputs.emplace_back().begin());
        expected.push_back(record.back());
      }
      if (inputs.empty()) {
        continue;
      }
      const std::vector<HLSLStageDraw> draws = rex::test::MakeOpDraws(op.form, inputs);
      const std::vector<Bits4> outputs =
          runner.RunPixel(rex::test::MakeOpProgram(op, issue.is_saturated), draws);
      REQUIRE(outputs.size() == draws.size());
      for (size_t i = 0; i < inputs.size(); ++i) {
        const u32 actual = outputs[i / kRecordsPerDraw][i % kRecordsPerDraw];
        ++total;
        if (actual == expected[i]) {
          ++matched;
        } else if (total - matched <= 8) {
          misses += std::format("{} {} a {:08X} b {:08X} c {:08X} console {:08X} emitted {:08X}\n",
                                issue.file, op.name, inputs[i][0], inputs[i][1], inputs[i][2],
                                expected[i], actual);
        }
      }
    }
    INFO(misses);
    CHECK(total == records.count);
    CHECK(matched == total);
  }
}
