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

}  // namespace
