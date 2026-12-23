/**
 * @file        tests/unit/gpu/alu_precision_translation_test.cpp
 * @brief       The SPIR-V translation of the console's toward zero sums and products.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <set>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;

constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);
constexpr u32 kInterpolator0 =
    std::to_underlying(rex::xenos::ucode::ExportRegister::kVSInterpolator0);
constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

/** The operation of r0 and r1 into r2, written to an interpolator. */
std::vector<u32> VertexUcode(Vector opcode) {
  return corpus::AssembleExecs({
      corpus::Alu(opcode, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Export(kPosition, 1),
      corpus::Export(kInterpolator0, 2),
  });
}

/** The operation of r0 and r1 into r2, written to the color. */
std::vector<u32> PixelUcode(Vector opcode) {
  return corpus::AssembleExecs({
      corpus::Alu(opcode, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Export(kColor0, 2),
  });
}

u32 CountOpcode(const std::vector<u32>& words, spv::Op opcode) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    count += static_cast<u32>(static_cast<spv::Op>(words[i] & 0xFFFF) == opcode);
  }
  return count;
}

u32 CountProductSteps(const std::vector<u32>& ucode, rex::xenos::ShaderType type) {
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  return CountOpcode(rex::test::TranslateSPIRV(ucode, options), spv::Op::OpUMulExtended);
}

REX_TEST_CASE("SPIR-V vertex shader products are cut toward zero, pixel shader ones are not",
              "[gpu]") {
  constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
  constexpr auto kPixel = rex::xenos::ShaderType::kPixel;
  const u32 vertex_max = CountProductSteps(VertexUcode(Vector::kMax), kVertex);
  CHECK(CountProductSteps(VertexUcode(Vector::kMul), kVertex) > vertex_max);
  CHECK(CountProductSteps(VertexUcode(Vector::kDp4), kVertex) > vertex_max);
  CHECK(CountProductSteps(PixelUcode(Vector::kMul), kPixel) ==
        CountProductSteps(PixelUcode(Vector::kMax), kPixel));
}

constexpr rex::gpu::MathAccuracy kFast = rex::gpu::MathAccuracy::kFast;
constexpr rex::gpu::MathAccuracy kExact = rex::gpu::MathAccuracy::kExact;

/** 4 dp4 of r0 with c0 to c3 into r2, written to the position. */
std::vector<u32> TransformUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kDp4, 2, false, 0b0001, {0, true}, {0, false}, {0, true}),
      corpus::Alu(Vector::kDp4, 2, false, 0b0010, {0, true}, {1, false}, {0, true}),
      corpus::Alu(Vector::kDp4, 2, false, 0b0100, {0, true}, {2, false}, {0, true}),
      corpus::Alu(Vector::kDp4, 2, false, 0b1000, {0, true}, {3, false}, {0, true}),
      corpus::Export(kPosition, 2),
  });
}

std::vector<u32> TranslateVertex(const std::vector<u32>& ucode,
                                 rex::gpu::MathAccuracy vertex_math) {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.vertex_math = vertex_math;
  return rex::test::TranslateSPIRV(ucode, options);
}

/** True if each float sum and product has the NoContraction decoration. */
bool AreSumsAndProductsNotContracted(const std::vector<u32>& words) {
  std::set<u32> decorated;
  std::vector<u32> results;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto opcode = static_cast<spv::Op>(words[i] & 0xFFFF);
    if (opcode == spv::Op::OpDecorate &&
        static_cast<spv::Decoration>(words[i + 2]) == spv::Decoration::NoContraction) {
      decorated.insert(words[i + 1]);
    } else if (opcode == spv::Op::OpFAdd || opcode == spv::Op::OpFMul) {
      results.push_back(words[i + 2]);
    }
  }
  return std::ranges::all_of(results, [&](u32 id) { return decorated.contains(id); });
}

REX_TEST_CASE("SPIR-V 4 dp4 transform with fast vertex math is host float math", "[gpu]") {
  const std::vector<u32> off = TranslateVertex(TransformUcode(), kFast);
  const std::vector<u32> on = TranslateVertex(TransformUcode(), kExact);
  CHECK(CountOpcode(off, spv::Op::OpUMulExtended) == 0);
  CHECK(CountOpcode(on, spv::Op::OpUMulExtended) >= 16);
  CHECK(CountOpcode(off, spv::Op::OpFMul) >= CountOpcode(on, spv::Op::OpFMul) + 16);
  CHECK(CountOpcode(off, spv::Op::OpFAdd) >= CountOpcode(on, spv::Op::OpFAdd) + 12);
  CHECK(AreSumsAndProductsNotContracted(off));
}

REX_TEST_CASE("SPIR-V vertex shader compares read operands as they are with fast vertex math",
              "[gpu]") {
  const auto compare = corpus::AssembleExecs({
      corpus::Alu(Vector::kSge, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Export(kPosition, 2),
  });
  const auto copy = corpus::AssembleExecs({
      corpus::Alu(Vector::kMax, 2, false, 0b1111, {0, true}, {0, true}, {0, true}),
      corpus::Export(kPosition, 2),
  });
  CHECK(CountOpcode(TranslateVertex(compare, kFast), spv::Op::OpBitwiseAnd) ==
        CountOpcode(TranslateVertex(copy, kFast), spv::Op::OpBitwiseAnd));
  CHECK(CountOpcode(TranslateVertex(compare, kExact), spv::Op::OpBitwiseAnd) >
        CountOpcode(TranslateVertex(copy, kExact), spv::Op::OpBitwiseAnd));
}

}  // namespace
