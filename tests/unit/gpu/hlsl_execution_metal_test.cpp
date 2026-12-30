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
#include <bit>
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

/** One primitive of DrawCoverage and the point sizes of its draw, the shared ones in 1/8 pixel. */
struct CoverageDraw {
  rex::test::HLSLTopology topology = rex::test::HLSLTopology::kPointList;
  std::vector<Float4> positions;
  u32 default_size = rex::test::kOnePixelPointSize;
  u32 minimum_size = 0;
  u32 maximum_size = 0;
  /** The size in pixels that the vertex shader writes, when it writes one. */
  rex::f32 written_size = 0.0f;
};

constexpr u32 kCoverageTargetSize = 32;

/**
 * Draws one primitive into a square target with a translated vertex shader, which moves vertex
 * element 0 to the position, and a fragment function of the test.
 *
 * @param writes_size The vertex shader writes component x of float constant 0 as its point size.
 * @return The count of the pixels the primitive covers.
 */
u32 DrawCoverage(bool writes_size, const CoverageDraw& draw) {
  const rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
  rex::test::HLSLMetalDevice device(layout);
  rex::test::HLSLMetalCompiler compiler(layout);
  shader_test::Fixture vertex_fixture;
  vertex_fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
  shader_test::VtxFetchFields fetch;
  fetch.destination = 1;
  Program vertex_program;
  vertex_program.AddBody(fetch);
  vertex_program.AddBody(rex::test::MakeMove(62, true, 1, true));
  if (writes_size) {
    // Export register 63 is the point size.
    vertex_program.AddBody(rex::test::MakeMove(63, true, 0, false, 0b0001));
    vertex_program.Add(shader_test::Exec(0, 3, shader_test::Sequence({true, false, false}), true));
  } else {
    vertex_program.Add(shader_test::Exec(0, 2, shader_test::Sequence({true, false}), true));
  }
  const std::vector<rex::u8> vertex_library =
      compiler.Compile(rex::test::TranslateHLSL(vertex_program, vertex_fixture, layout),
                       ShaderContainerType::kVertex);
  const std::vector<rex::u8> pixel_library =
      compiler.Compile(std::format("#include <metal_stdlib>\nusing namespace metal;\n"
                                   "fragment float4 {}()\n{{\n\treturn float4(1.0);\n}}\n",
                                   layout.metal.entry),
                       ShaderContainerType::kPixel);

  rex::test::HLSLVertexInput input;
  input.bytes.resize(sizeof(Float4) * draw.positions.size());
  std::memcpy(input.bytes.data(), draw.positions.data(), input.bytes.size());
  rex::test::HLSLSharedConstants shared(layout);
  shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
  shared.Set("g_PointSize", draw.default_size);
  shared.Set("g_PointSizeMin", draw.minimum_size);
  shared.Set("g_PointSizeMax", draw.maximum_size);

  rex::test::HLSLRun run;
  run.vertex_shader = vertex_library;
  run.pixel_shader = pixel_library;
  run.topology = draw.topology;
  run.vertex_inputs.push_back(std::move(input));
  rex::test::HLSLDraw& entry = run.draws.emplace_back();
  entry.vertex_constants = {{draw.written_size, 0.0f, 0.0f, 0.0f}};
  entry.shared_constants = shared.GetBytes();
  entry.vertex_count = static_cast<u32>(draw.positions.size());
  const std::vector<Float4> pixels =
      device.RunPixels(run, kCoverageTargetSize, kCoverageTargetSize);
  constexpr Float4 kNotWritten = {rex::test::kHLSLClearValue, rex::test::kHLSLClearValue,
                                  rex::test::kHLSLClearValue, rex::test::kHLSLClearValue};
  u32 covered = 0;
  for (const Float4& pixel : pixels) {
    covered += GetBits(pixel) != GetBits(kNotWritten);
  }
  return covered;
}

/** The pixels of the targets of DrawTargets, one pixel for each draw. */
struct TargetPixels {
  /** Each color target, with the bits of the pixel of each draw. */
  std::vector<std::vector<Bits4>> colors;
  /** The depth of the pixel of each draw, or empty. */
  std::vector<rex::f32> depth;
};

/**
 * Draws one point for each draw with a translated pixel shader in exact math, each on a pixel of
 * its own of one row.
 *
 * @param program The pixel shader.
 * @param pixel_outputs The output mask of its container.
 * @param constants The pixel constants of each draw.
 * @param color_target_count The color targets of the pass.
 * @param has_depth True for a pass with a depth target.
 */
TargetPixels DrawTargets(const Program& program, u32 pixel_outputs,
                         std::span<const std::vector<Float4>> constants, u32 color_target_count,
                         bool has_depth) {
  rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
  layout.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
  rex::test::HLSLMetalDevice device(layout);
  rex::test::HLSLMetalCompiler compiler(layout);
  shader_test::Fixture vertex_fixture;
  vertex_fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
  shader_test::VtxFetchFields fetch;
  fetch.destination = 1;
  Program vertex_program;
  vertex_program.AddBody(fetch);
  vertex_program.AddBody(rex::test::MakeMove(62, true, 1, true));
  vertex_program.Add(shader_test::Exec(0, 2, shader_test::Sequence({true, false}), true));
  const std::vector<rex::u8> vertex_library =
      compiler.Compile(rex::test::TranslateHLSL(vertex_program, vertex_fixture, layout),
                       ShaderContainerType::kVertex);
  shader_test::Fixture pixel_fixture;
  pixel_fixture.vertex = false;
  pixel_fixture.pixel_outputs = pixel_outputs;
  const std::vector<rex::u8> pixel_library = compiler.Compile(
      rex::test::TranslateHLSL(program, pixel_fixture, layout), ShaderContainerType::kPixel);

  const u32 count = static_cast<u32>(constants.size());
  std::vector<Float4> positions(count);
  for (u32 i = 0; i < count; ++i) {
    positions[i] = {
        (2.0f * (static_cast<rex::f32>(i) + 0.5f)) / static_cast<rex::f32>(count) - 1.0f, 0.0f,
        0.0f, 1.0f};
  }
  rex::test::HLSLVertexInput input;
  input.bytes.resize(sizeof(Float4) * positions.size());
  std::memcpy(input.bytes.data(), positions.data(), input.bytes.size());
  rex::test::HLSLSharedConstants shared(layout);
  shared.Set("g_AlphaTestFunction", u32{7});
  shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
  shared.Set("g_PointSize", rex::test::kOnePixelPointSize);

  rex::test::HLSLRun run;
  run.vertex_shader = vertex_library;
  run.pixel_shader = pixel_library;
  run.vertex_inputs.push_back(std::move(input));
  for (u32 i = 0; i < count; ++i) {
    rex::test::HLSLDraw& entry = run.draws.emplace_back();
    entry.pixel_constants = constants[i];
    entry.shared_constants = shared.GetBytes();
    entry.first_vertex = i;
  }
  rex::test::HLSLMetalTargets targets =
      device.RunTargets(run, count, 1, color_target_count, has_depth);
  TargetPixels pixels;
  for (const std::vector<Float4>& color : targets.colors) {
    std::vector<Bits4>& bits = pixels.colors.emplace_back(count);
    std::ranges::transform(color, bits.begin(), GetBits);
  }
  pixels.depth = std::move(targets.depth);
  return pixels;
}

}  // namespace

REX_TEST_CASE("The point function of a Metal vertex shader gives a point its size",
              "[gpu][hlsl][metal]") {
  // A point at the middle of the target, where four pixels meet, covers its size squared.
  CoverageDraw draw;
  draw.positions = {{0.0f, 0.0f, 0.0f, 1.0f}};
  for (const u32 size : {2u, 6u, 20u}) {
    CAPTURE(size);
    draw.default_size = 8 * size;
    const u32 covered = DrawCoverage(false, draw);
    CHECK(covered == size * size);
  }
  // A size the shader writes replaces the one of the draw, within the limits of the draw.
  draw.default_size = 8 * 2;
  draw.written_size = 10.0f;
  draw.maximum_size = 8 * 16;
  u32 covered = DrawCoverage(true, draw);
  CHECK(covered == 10 * 10);
  draw.maximum_size = 8 * 4;
  covered = DrawCoverage(true, draw);
  CHECK(covered == 4 * 4);
  draw.minimum_size = 8 * 12;
  draw.maximum_size = 8 * 16;
  covered = DrawCoverage(true, draw);
  CHECK(covered == 12 * 12);
}

REX_TEST_CASE("The first function of a Metal vertex shader draws in a triangle pipeline",
              "[gpu][hlsl][metal]") {
  // One triangle over the whole target, in a pipeline of the triangle topology class.
  CoverageDraw draw;
  draw.topology = rex::test::HLSLTopology::kTriangleList;
  draw.positions = {
      {-1.0f, -1.0f, 0.0f, 1.0f}, {3.0f, -1.0f, 0.0f, 1.0f}, {-1.0f, 3.0f, 0.0f, 1.0f}};
  for (const bool writes_size : {false, true}) {
    CAPTURE(writes_size);
    const u32 covered = DrawCoverage(writes_size, draw);
    CHECK(covered == kCoverageTargetSize * kCoverageTargetSize);
  }
}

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

REX_TEST_CASE("A Metal pixel function writes every color target of its output mask",
              "[gpu][hlsl][metal]") {
  const std::vector<Bits4> records = rex::test::MakeBitPatternRecords();
  // Draw i gives target n the record i + 5 * n.
  std::vector<std::vector<Float4>> constants(records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    for (size_t target = 0; target < 4; ++target) {
      constants[i].push_back(FromBits(records[(i + 5 * target) % records.size()]));
    }
  }
  const auto make_program = [](u32 pixel_outputs) {
    std::vector<Alu> moves;
    for (u32 target = 0; target < 4; ++target) {
      if (pixel_outputs & (1u << target)) {
        moves.push_back(rex::test::MakeMove(target, true, target, false));
      }
    }
    Program program;
    rex::test::AddEndingExecs(program, moves);
    return program;
  };
  const auto check = [&](const TargetPixels& pixels, u32 target) {
    REQUIRE(target < pixels.colors.size());
    for (size_t i = 0; i < records.size(); ++i) {
      CAPTURE(target, i);
      CHECK(pixels.colors[target][i] == records[(i + 5 * target) % records.size()]);
    }
  };

  constexpr u32 kEveryColor = 0b1111;
  const TargetPixels every =
      DrawTargets(make_program(kEveryColor), kEveryColor, constants, 4, false);
  for (u32 target = 0; target < 4; ++target) {
    check(every, target);
  }
  // A shader with two of the four outputs, in a pass with four targets.
  constexpr u32 kTwoColors = 0b0101;
  const TargetPixels two = DrawTargets(make_program(kTwoColors), kTwoColors, constants, 4, false);
  check(two, 0);
  check(two, 2);
  // A shader with four outputs in a pass with one target.
  check(DrawTargets(make_program(kEveryColor), kEveryColor, constants, 1, false), 0);
}

REX_TEST_CASE("A Metal pixel function writes its depth, and a killed pixel keeps the targets",
              "[gpu][hlsl][metal]") {
  constexpr u32 kExportDepth = 61;
  constexpr rex::f32 kDepths[] = {0.0f, 0.25f, 0.5f, 1.0f, 0.123456f, 0.9999999f, 1.0e-30f};
  constexpr u32 kPixelOutputs = rex::xenos::kPixelOutputColor0 | rex::xenos::kPixelOutputDepth;
  // Constant 0 is the color, component x of constant 1 kills the pixel when it is above 0, and
  // component x of constant 2 is the depth.
  const Alu instructions[] = {
      rex::test::ToRegister(rex::test::MakeConstantScalar(shader_test::AluScalarOpcode::kKillsGt, 1,
                                                          shader_test::kX, shader_test::kX),
                            1),
      rex::test::MakeMove(0, true, 0, false),
      rex::test::MakeMove(kExportDepth, true, 2, false, 0b0001)};
  Program program;
  rex::test::AddEndingExecs(program, instructions);
  std::vector<std::vector<Float4>> constants;
  for (const bool is_killed : {false, true}) {
    for (const rex::f32 depth : kDepths) {
      constants.push_back({{1.0f, 2.0f, 3.0f, 4.0f},
                           {is_killed ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f},
                           {depth, 0.0f, 0.0f, 0.0f}});
    }
  }
  const Bits4 color = GetBits(Float4{1.0f, 2.0f, 3.0f, 4.0f});
  const Bits4 not_written = GetBits(Float4{rex::test::kHLSLClearValue, rex::test::kHLSLClearValue,
                                           rex::test::kHLSLClearValue, rex::test::kHLSLClearValue});

  const TargetPixels pixels = DrawTargets(program, kPixelOutputs, constants, 1, true);
  REQUIRE(pixels.depth.size() == constants.size());
  for (size_t i = 0; i < constants.size(); ++i) {
    CAPTURE(i);
    const bool is_killed = i >= std::size(kDepths);
    CHECK(pixels.colors[0][i] == (is_killed ? not_written : color));
    CHECK(std::bit_cast<u32>(pixels.depth[i]) ==
          std::bit_cast<u32>(is_killed ? rex::test::kMetalClearDepth
                                       : kDepths[i % std::size(kDepths)]));
  }
}
