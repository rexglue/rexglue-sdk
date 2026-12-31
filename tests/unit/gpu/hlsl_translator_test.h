/**
 * @file        tests/unit/gpu/hlsl_translator_test.h
 * @brief       Emits shadergen HLSL from microcode and searches the text, for the translator tests.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <format>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gpu/test_layout.h"
#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_translator.h"
#include "shadergen/shader_binding_layout.h"
#include "xenos/shader/shader_container.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace hlsl_translator_test {

using namespace shader_test;
using rex::gpu::HLSLShaderTranslator;
using rex::xenos::MakeReferenceLayout;
using rex::xenos::ShaderBindingLayout;

constexpr u32 kExportPosition = 62;
constexpr u32 kExportPointSize = 63;
constexpr u32 kExportDepth = 61;
constexpr u32 kExportAddress = 32;

struct Emitted {
  bool ok = false;
  std::string text;
  std::string error;
  u32 vertex_buffer_inputs = 0;
  u32 fetch_constant_textures = 0;
  u32 cube_textures = 0;
};

inline Emitted EmitWith(const Program& program, Fixture fixture, const ShaderBindingLayout& layout,
                        HLSLShaderTranslator::RuleReport* report = nullptr) {
  fixture.microcode = program.Words();
  const Built built = Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  auto result = HLSLShaderTranslator::Translate(*container, layout, report);
  Emitted emitted;
  emitted.ok = result.has_value();
  if (result) {
    emitted.text = result->text;
    emitted.vertex_buffer_inputs = result->vertex_buffer_inputs;
    emitted.fetch_constant_textures = result->fetch_constant_textures;
    emitted.cube_textures = result->cube_textures;
  } else {
    emitted.error = result.error().message;
  }
  INFO(emitted.text);
  INFO(emitted.error);
  return emitted;
}

/** Emits with every instruction in the form the hardware executes it. */
inline Emitted Emit(const Program& program, Fixture fixture, ShaderBindingLayout layout) {
  layout.trim_output = false;
  return EmitWith(program, std::move(fixture), layout);
}

/** Emits with every instruction in the form the hardware executes it and counts the rule rewrites.
 */
inline Emitted EmitRules(const Program& program, Fixture fixture, ShaderBindingLayout layout,
                         HLSLShaderTranslator::RuleReport& report) {
  layout.trim_output = false;
  return EmitWith(program, std::move(fixture), layout, &report);
}

inline Emitted Emit(const Program& program, Fixture fixture = Fixture{}) {
  return Emit(program, std::move(fixture), MakeTestLayout());
}

/** Emits with what the shader does not need left out. */
inline Emitted EmitTrimmed(const Program& program, Fixture fixture = Fixture{},
                           bool exact = false) {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.accuracy.pixel_math = exact ? rex::xenos::Accuracy::kExact : rex::xenos::Accuracy::kFast;
  return EmitWith(program, std::move(fixture), layout);
}

inline Emitted EmitExact(const Program& program, Fixture fixture = Fixture{}) {
  ShaderBindingLayout layout = MakeTestLayout();
  layout.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
  return Emit(program, std::move(fixture), layout);
}

/** A program with one exec that ends the shader, holding the given ALU instruction. */
inline Program One(const ALU& alu) {
  Program program;
  program.Add(Exec(0, 1, Sequence({false}), true));
  program.AddBody(alu);
  return program;
}

inline Fixture Pixel() {
  Fixture fixture;
  fixture.vertex = false;
  fixture.pixel_outputs = kPixelOutputColor0;
  return fixture;
}

inline ALU VectorOp(ALUVectorOpcode opcode, u32 destination = 2, u32 mask = 0b1111) {
  ALU alu;
  alu.vector_opcode = opcode;
  alu.vector_dest = destination;
  alu.vector_mask = mask;
  alu.src1_register = 0;
  alu.src2_register = 1;
  alu.src3_register = 2;
  return alu;
}

/** The scalar operand swizzle that selects a as the component a and b as the component b. */
inline u32 ScalarSwizzle(u32 a, u32 b) {
  return ALUSwizzle(b, kY, kZ, a);
}

inline ALU ScalarOp(ALUScalarOpcode opcode, u32 destination = 2, u32 mask = 0b0001) {
  ALU alu;
  alu.scalar_opcode = opcode;
  alu.scalar_dest = destination;
  alu.scalar_mask = mask;
  alu.src3_register = 1;
  alu.src3_swizzle = ScalarSwizzle(kX, kY);
  return alu;
}

inline bool Has(const std::string& text, std::string_view needle) {
  return text.find(needle) != std::string::npos;
}

/** True when a whole line of the text, without its indent, is the statement. */
inline bool HasStatement(const std::string& text, std::string_view statement) {
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    size_t first = start;
    while (first < end && (text[first] == '\t' || text[first] == ' ')) {
      ++first;
    }
    if (std::string_view(text).substr(first, end - first) == statement) {
      return true;
    }
    start = end + 1;
  }
  return false;
}

/** True when the statements appear as whole lines of the text in this order. */
inline bool InOrder(const std::string& text, std::initializer_list<std::string_view> statements) {
  auto wanted = statements.begin();
  size_t start = 0;
  while (start < text.size() && wanted != statements.end()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    size_t first = start;
    while (first < end && (text[first] == '\t' || text[first] == ' ')) {
      ++first;
    }
    if (std::string_view(text).substr(first, end - first) == *wanted) {
      ++wanted;
    }
    start = end + 1;
  }
  return wanted == statements.end();
}

#define CHECK_STATEMENT(text, statement) CHECK(HasStatement((text), (statement)))
#define CHECK_HAS(text, needle) CHECK(Has((text), (needle)))
#define CHECK_LACKS(text, needle) CHECK_FALSE(Has((text), (needle)))

/** The container hash of the shader a program makes with a fixture. */
inline u64 GetShaderHashOf(const Program& program, Fixture fixture) {
  fixture.microcode = program.Words();
  const Built built = Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  return container->GetHash();
}

}  // namespace hlsl_translator_test
