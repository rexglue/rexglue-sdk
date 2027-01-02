/**
 * @file        tests/unit/gpu/hlsl_execution.h
 * @brief       Runs one microcode program as emitted HLSL in either stage on the device of the
 *              platform.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include <rex/types.h>

#include "test_layout.h"
#include "hlsl_device.h"

namespace rex::test {

/** The guest state of one vertex or one pixel of a stage run. */
struct HLSLStageDraw {
  /** The float constants of the stage from register 0. */
  std::vector<Float4> constants;
  /** The float constants of the vertex stage from register 0, for a pixel run. */
  std::vector<Float4> vertex_constants;
  /** Loop constants 0 to 3, each as the count, the start address and the step. */
  std::array<std::array<rex::u8, 3>, 4> loop_constants = {};
  /** The float bits of the alpha test reference of a pixel. */
  rex::u32 alpha_test_reference = 0;
  /** The compare function of the alpha test of a pixel. Function 7 passes every alpha. */
  rex::u32 alpha_test_function = 7;
  /** The dwords of fetch constant 0. */
  std::array<rex::u32, 6> fetch_constant = {};
  /** The descriptor index of the texture of fetch constant 0 in every texture table. */
  rex::u32 texture = 0;
  /** The rows of `g_TextureValues` from row 0, for a layout with the constant. */
  std::vector<Float4> texture_values;
};

/** Adds instructions to a program in execs of four, the last of which ends the shader. */
inline void AddEndingExecs(shader_test::Program& program,
                           std::span<const shader_test::ALU> instructions) {
  constexpr size_t kExecSize = 4;
  for (size_t first = 0; first < instructions.size(); first += kExecSize) {
    const size_t count = std::min(kExecSize, instructions.size() - first);
    rex::u32 body_index = 0;
    for (size_t i = 0; i < count; ++i) {
      const rex::u32 index = program.AddBody(instructions[first + i]);
      body_index = i ? body_index : index;
    }
    program.Add(shader_test::Exec(body_index, static_cast<rex::u32>(count), 0,
                                  first + count == instructions.size()));
  }
}

/** A vector instruction that reads the constants `first` to `first` + 2 into export register 0. */
inline shader_test::ALU MakeConstantVector(shader_test::ALUVectorOpcode opcode,
                                           rex::u32 mask = 0b1111, rex::u32 first = 0) {
  shader_test::ALU alu;
  alu.vector_opcode = opcode;
  alu.vector_dest = 0;
  alu.vector_mask = mask;
  alu.export_data = true;
  alu.src1_register = first;
  alu.src2_register = first + 1;
  alu.src3_register = first + 2;
  alu.src1_temp = false;
  alu.src2_temp = false;
  alu.src3_temp = false;
  return alu;
}

/** A scalar instruction that takes a and b from two components of a constant. */
inline shader_test::ALU MakeConstantScalar(shader_test::ALUScalarOpcode opcode, rex::u32 constant,
                                           rex::u32 a, rex::u32 b) {
  shader_test::ALU alu;
  alu.scalar_opcode = opcode;
  alu.src3_register = constant;
  alu.src3_temp = false;
  alu.src3_swizzle = shader_test::ALUSwizzle(b, shader_test::kY, shader_test::kZ, a);
  return alu;
}

/** Sends the scalar result of an instruction to one component of export register 0. */
inline shader_test::ALU ToExportComponent(shader_test::ALU alu, rex::u32 component) {
  alu.export_data = true;
  alu.vector_dest = 0;
  alu.scalar_mask = 1u << component;
  return alu;
}

/** Sends the scalar result of an instruction to component x of a register. */
inline shader_test::ALU ToRegister(shader_test::ALU alu, rex::u32 register_index) {
  alu.scalar_dest = register_index;
  alu.scalar_mask = 0b0001;
  return alu;
}

/** A vector move from a constant or a register into a register or an export register. */
inline shader_test::ALU MakeMove(rex::u32 destination, bool is_export, rex::u32 source,
                                 bool is_register, rex::u32 mask = 0b1111) {
  shader_test::ALU alu;
  alu.vector_opcode = shader_test::ALUVectorOpcode::kMax;
  alu.vector_dest = destination;
  alu.vector_mask = mask;
  alu.export_data = is_export;
  alu.src1_register = source;
  alu.src2_register = source;
  alu.src1_temp = is_register;
  alu.src2_temp = is_register;
  return alu;
}

/**
 * Runs microcode on the device of the platform, one vertex or one pixel for each draw. A program
 * reads its inputs from the float constants and the loop constants of the draw and writes its
 * results to export registers 0 to 2, which are texture coordinates 0 to 2 of a vertex shader and
 * color 0 of a pixel shader.
 */
class HLSLStageRunner {
 public:
  /** The interpolators a vertex run returns. */
  static constexpr size_t kVertexOutputCount = 3;
  using VertexOutputs = std::array<Bits4, kVertexOutputCount>;

  /**
   * @param is_exact True for exact `accuracy.pixel_math` in the layout of the emitted HLSL.
   * @param is_exact_vertex True for exact `accuracy.vertex_math` in that layout.
   */
  explicit HLSLStageRunner(bool is_exact, bool is_exact_vertex = true)
      : layout_(MakeLayout(is_exact, is_exact_vertex)), device_(layout_), compiler_(layout_) {}

  /** @param layout The layout of the emitted HLSL, which gets the loop constants of a draw. */
  explicit HLSLStageRunner(const rex::xenos::ShaderBindingLayout& layout)
      : layout_(AddLoopConstants(layout)), device_(layout_), compiler_(layout_) {}

  const rex::xenos::ShaderBindingLayout& GetLayout() const { return layout_; }

  HLSLDevice& GetDevice() { return device_; }

  /**
   * Runs a program as an emitted vertex shader and captures its interpolators.
   *
   * @param program The microcode.
   * @param draws The guest state of each vertex.
   * @param elements The vertex elements of the program. With elements and no vertex buffers, each
   *     draw has a float4 position of zeros of its own.
   * @return The bits of texture coordinates 0 to 2 of each vertex.
   */
  std::vector<VertexOutputs> RunVertex(
      const shader_test::Program& program, std::span<const HLSLStageDraw> draws,
      std::span<const rex::xenos::ShaderVertexElement> elements = {}) {
    shader_test::Fixture fixture;
    fixture.elements.assign(elements.begin(), elements.end());
    for (rex::u8 i = 0; i < kVertexOutputCount; ++i) {
      fixture.interpolators.push_back({rex::xenos::ShaderUsage::kTexCoord, i, i});
    }
    const std::vector<rex::u8> shader = compiler_.Compile(TranslateHLSL(program, fixture, layout_),
                                                          rex::xenos::ShaderContainerType::kVertex);
    HLSLRun run;
    run.vertex_shader = shader;
    run.vertex_buffers = vertex_buffers_;
    for (const HLSLStageDraw& draw : draws) {
      HLSLDraw& entry = run.draws.emplace_back();
      entry.vertex_constants = draw.constants;
      entry.shared_constants = MakeSharedConstants(draw);
    }
    if (!elements.empty() && vertex_buffers_.empty()) {
      for (rex::u32 i = 0; i < run.draws.size(); ++i) {
        run.draws[i].first_vertex = i;
      }
      HLSLVertexInput input;
      input.bytes.resize(sizeof(Float4) * draws.size());
      run.vertex_inputs.push_back(std::move(input));
    }
    const std::vector<std::vector<Float4>> vertices = device_.RunVertices(run);
    REQUIRE(vertices.size() == draws.size());
    std::vector<VertexOutputs> outputs(draws.size());
    for (size_t i = 0; i < draws.size(); ++i) {
      for (size_t j = 0; j < kVertexOutputCount; ++j) {
        // Entry 0 of a captured vertex is the position.
        outputs[i][j] = GetBits(vertices[i][1 + j]);
      }
    }
    return outputs;
  }

  /** Sets the float literals of the pixel shaders of the later runs, at indexes from 256. */
  void SetPixelLiterals(std::vector<shader_test::FixtureFloat> literals) {
    literals_ = std::move(literals);
  }

  /** Sets arguments of the pixel shader compiles of the later runs, after the ones of the build. */
  void SetPixelArguments(std::vector<std::string> arguments) {
    pixel_arguments_ = std::move(arguments);
  }

  /** Sets the textures that the pixel shaders of the later runs read. */
  void SetTextures(std::vector<HLSLTexture> textures) { textures_ = std::move(textures); }

  /** Sets the samplers that the pixel shaders of the later runs read. */
  void SetSamplers(std::vector<HLSLSampler> samplers) { samplers_ = std::move(samplers); }

  /** Sets the vertex buffers that the vertex shaders of the later runs read. */
  void SetVertexBuffers(std::vector<HLSLVertexBuffer> buffers) {
    vertex_buffers_ = std::move(buffers);
  }

  /**
   * Runs a program as an emitted pixel shader, each draw on a pixel of its own.
   *
   * @param program The microcode.
   * @param draws The guest state of each pixel.
   * @param is_written Receives 1 for each pixel a draw wrote and 0 for each pixel the shader
   *     discarded. Without it, a discarded pixel fails the test.
   * @return The bits of color 0 of each pixel.
   */
  std::vector<Bits4> RunPixel(const shader_test::Program& program,
                              std::span<const HLSLStageDraw> draws,
                              std::vector<rex::u8>* is_written = nullptr) {
    if (position_shader_.empty()) {
      shader_test::Fixture fixture;
      fixture.elements = {{rex::xenos::ShaderUsage::kPosition, 0, 1}};
      shader_test::VtxFetchFields fetch;
      fetch.destination = 1;
      shader_test::ALU position;
      position.vector_opcode = shader_test::ALUVectorOpcode::kMax;
      position.vector_dest = 62;
      position.vector_mask = 0b1111;
      position.export_data = true;
      position.src1_register = 1;
      position.src2_register = 1;
      shader_test::Program vertex_program;
      vertex_program.Add(shader_test::Exec(0, 2, shader_test::Sequence({true, false}), true));
      vertex_program.AddBody(fetch);
      vertex_program.AddBody(position);
      position_shader_ = compiler_.Compile(TranslateHLSL(vertex_program, fixture, layout_),
                                           rex::xenos::ShaderContainerType::kVertex);
    }
    shader_test::Fixture fixture;
    fixture.vertex = false;
    fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
    fixture.floats = literals_;
    const std::vector<rex::u8> shader = compiler_.Compile(TranslateHLSL(program, fixture, layout_),
                                                          rex::xenos::ShaderContainerType::kPixel,
                                                          kHLSLRunTarget, pixel_arguments_);

    const rex::u32 count = static_cast<rex::u32>(draws.size());
    const rex::u32 height = (count + kTargetWidth - 1) / kTargetWidth;
    std::vector<Float4> positions(count);
    for (rex::u32 i = 0; i < count; ++i) {
      const rex::u32 row = i / kTargetWidth;
      positions[i] = {
          (2.0f * (static_cast<rex::f32>(i % kTargetWidth) + 0.5f)) /
                  static_cast<rex::f32>(kTargetWidth) -
              1.0f,
          1.0f - (2.0f * (static_cast<rex::f32>(row) + 0.5f)) / static_cast<rex::f32>(height), 0.0f,
          1.0f};
    }
    HLSLVertexInput input;
    input.bytes.resize(sizeof(Float4) * positions.size());
    std::memcpy(input.bytes.data(), positions.data(), input.bytes.size());
    HLSLRun run;
    run.vertex_shader = position_shader_;
    run.pixel_shader = shader;
    run.textures = textures_;
    run.samplers = samplers_;
    run.vertex_inputs.push_back(std::move(input));
    for (rex::u32 i = 0; i < count; ++i) {
      HLSLDraw& entry = run.draws.emplace_back();
      entry.vertex_constants = draws[i].vertex_constants;
      entry.pixel_constants = draws[i].constants;
      entry.shared_constants = MakeSharedConstants(draws[i]);
      entry.first_vertex = i;
    }
    const std::vector<Float4> pixels = device_.RunPixels(run, kTargetWidth, height);
    constexpr Float4 kNotWritten = {kHLSLClearValue, kHLSLClearValue, kHLSLClearValue,
                                    kHLSLClearValue};
    std::vector<Bits4> outputs(count);
    rex::u32 written = 0;
    if (is_written) {
      is_written->assign(count, 0);
    }
    for (rex::u32 i = 0; i < count; ++i) {
      outputs[i] = GetBits(pixels[i]);
      const bool is_pixel_written = outputs[i] != GetBits(kNotWritten);
      written += is_pixel_written;
      if (is_written) {
        (*is_written)[i] = is_pixel_written;
      }
    }
    if (!is_written) {
      CHECK(written == count);
    }
    return outputs;
  }

 private:
  static constexpr rex::u32 kTargetWidth = 64;
  static constexpr const char* kLoopConstantsName = "g_LoopConstants";

  /** The reference layout with the loop constants of a draw in the shared block. */
  static rex::xenos::ShaderBindingLayout MakeLayout(bool is_exact, bool is_exact_vertex) {
    rex::xenos::ShaderBindingLayout layout = shader_test::MakeTestLayout();
    layout.alpha_test_variants = true;
    layout.accuracy.pixel_math =
        is_exact ? rex::xenos::Accuracy::kExact : rex::xenos::Accuracy::kFast;
    layout.accuracy.vertex_math =
        is_exact_vertex ? rex::xenos::Accuracy::kExact : rex::xenos::Accuracy::kFast;
    return AddLoopConstants(std::move(layout));
  }

  /** A layout with the loop constants of a draw after its shared constants. */
  static rex::xenos::ShaderBindingLayout AddLoopConstants(rex::xenos::ShaderBindingLayout layout) {
    rex::u32 offset = 4 * layout.descriptor_table_bytes;
    for (const rex::xenos::SharedConstant& constant : layout.shared_constants) {
      offset = std::max(offset, constant.offset + rex::xenos::GetSharedConstantSize(constant));
    }
    offset = (offset + 15) / 16 * 16;
    layout.shared_constants.push_back(
        {kLoopConstantsName, rex::xenos::SharedConstantType::kInt4, offset, 4});
    // An array of the shared block is a macro with an argument for SPIR-V and for Metal.
    layout.loop_constant_expression =
        std::string(kLoopConstantsName) +
        (kHLSLRunTarget == rexglue::cli::ShaderTarget::kDXIL ? "[{index}]" : "({index})");
    return layout;
  }

  /**
   * A shared block with the alpha test, the loop constants and the texture of the draw, and with no
   * vertex index limit.
   */
  std::vector<rex::u8> MakeSharedConstants(const HLSLStageDraw& draw) const {
    HLSLSharedConstants shared(layout_);
    shared.Set("g_AlphaTestReference", draw.alpha_test_reference);
    shared.Set("g_AlphaTestFunction", draw.alpha_test_function);
    shared.Set("g_VertexIndexMax", rex::u32{0xFFFFFF});
    shared.Set("g_PointSize", kOnePixelPointSize);
    for (rex::u32 i = 0; i < draw.loop_constants.size(); ++i) {
      // The emitted code reads each byte as a signed number, as it does for a literal.
      const std::array<rex::u8, 3>& loop = draw.loop_constants[i];
      const std::array<rex::i32, 4> value = {static_cast<rex::i8>(loop[0]),
                                             static_cast<rex::i8>(loop[1]),
                                             static_cast<rex::i8>(loop[2]), 0};
      shared.Set(kLoopConstantsName, value, i);
    }
    const std::array<rex::u32, 6>& words = draw.fetch_constant;
    shared.Set(rex::xenos::kTextureFetchConstantsName,
               Bits4{words[0], words[1], words[2], words[3]}, 0);
    shared.Set(rex::xenos::kTextureFetchConstantsName, Bits4{words[4], words[5], 0, 0}, 1);
    for (const HLSLDescriptorTable table :
         {HLSLDescriptorTable::kTexture2D, HLSLDescriptorTable::kTexture3D,
          HLSLDescriptorTable::kTextureCube}) {
      shared.SetDescriptorIndex(table, 0, draw.texture);
    }
    for (rex::u32 i = 0; i < draw.texture_values.size(); ++i) {
      shared.Set(rex::xenos::kTextureValuesName, draw.texture_values[i], i);
    }
    return shared.GetBytes();
  }

  rex::xenos::ShaderBindingLayout layout_;
  HLSLDevice device_;
  HLSLCompiler compiler_;
  std::vector<rex::u8> position_shader_;
  std::vector<std::string> pixel_arguments_;
  std::vector<shader_test::FixtureFloat> literals_;
  std::vector<HLSLTexture> textures_;
  std::vector<HLSLSampler> samplers_;
  std::vector<HLSLVertexBuffer> vertex_buffers_;
};

}  // namespace rex::test
