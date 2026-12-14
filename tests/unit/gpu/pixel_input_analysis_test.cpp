/**
 * @file        tests/unit/gpu/pixel_input_analysis_test.cpp
 * @brief       Which pixel shader inputs the ucode analysis finds reaching rounding-sensitive uses.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;
using Scalar = rex::xenos::ucode::AluScalarOpcode;

constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);
constexpr u32 kExportData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);

/** A pixel shader with its ucode analyzed. */
struct AnalyzedPixelShader {
  rex::gpu::Shader shader;

  explicit AnalyzedPixelShader(const std::vector<u32>& ucode)
      : shader(rex::xenos::ShaderType::kPixel, 1, ucode.data(), ucode.size(), std::endian::native) {
    rex::string::StringBuffer disassembly;
    shader.AnalyzeUcode(disassembly, "");
  }
};

/** Sets the swizzle of ALU source 1 to 3 to read the given component into each result one. */
corpus::Instruction WithSourceSwizzle(corpus::Instruction instruction, u32 source,
                                      const u32 (&components)[4]) {
  u32 swizzle = 0;
  for (u32 i = 0; i < 4; ++i) {
    swizzle |= ((components[i] - i) & 3) << (i * 2);
  }
  const u32 shift = (3 - source) * 8;
  instruction.words[1] = (instruction.words[1] & ~(u32{0xFF} << shift)) | (swizzle << shift);
  return instruction;
}

REX_TEST_CASE("Pixel shader inputs that reach a floor, frc or trunc are rounding-sensitive",
              "[gpu]") {
  // floor r2.xy, r1 needs X and Y of r1, the rest only reaches the color.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        corpus::Alu(Vector::kFloor, 2, false, 0b0011, {1, true}, {1, true}, {0, true}),
        corpus::Alu(Vector::kAdd, 2, false, 0b1100, {0, true}, {3, true}, {0, true}),
        corpus::Export(kColor0, 2),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b0011);
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(0) == 0);
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(3) == 0);
  }
  // frc r2.zw, r1 rounds only Z and W.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        corpus::Alu(Vector::kFrc, 2, false, 0b1100, {1, true}, {1, true}, {0, true}),
        corpus::Export(kColor0, 2),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b1100);
  }
  // add r3, r1, c0 then trunc r4, r3 reaches the rounding through the sum.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        corpus::Alu(Vector::kAdd, 3, false, 0b1111, {1, true}, {0, false}, {0, true}),
        corpus::Alu(Vector::kTrunc, 4, false, 0b0001, {3, true}, {3, true}, {0, true}),
        corpus::Export(kColor0, 4),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b0001);
  }
  // floors takes the W of its operand.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        corpus::Alu(Vector::kMax, 0, false, 0, {0, true}, {0, true}, {1, true}, Scalar::kFloors, 2,
                    0b0001),
        corpus::Export(kColor0, 2),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b1000);
  }
}

REX_TEST_CASE("Pixel shader inputs that only reach the color are not rounding-sensitive", "[gpu]") {
  // mul r2, r1, c0 exported, and r1 overwritten before a floor of it.
  const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 2, false, 0b1111, {1, true}, {0, false}, {0, true}),
      corpus::Alu(Vector::kMax, 1, false, 0b1111, {0, false}, {0, false}, {0, true}),
      corpus::Alu(Vector::kFloor, 3, false, 0b1111, {1, true}, {1, true}, {0, true}),
      corpus::Alu(Vector::kAdd, 2, false, 0b1111, {2, true}, {3, true}, {0, true}),
      corpus::Export(kColor0, 2),
  }));
  CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0);
  CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(2) == 0);
}

REX_TEST_CASE(
    "Pixel shader inputs that reach a0, a vertex fetch index or memory export data are "
    "rounding-sensitive",
    "[gpu]") {
  // mova from the W of r1.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        corpus::Alu(Vector::kMaxA, 2, false, 0, {1, true}, {1, true}, {0, true}),
        corpus::Export(kColor0, 0),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b1000);
  }
  // A vertex fetch indexed by r1.x.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        corpus::VertexFetchPosition(2, 1),
        corpus::Export(kColor0, 2),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b0001);
  }
  // r1.y moved into X of the memory export data.
  {
    const AnalyzedPixelShader analyzed(corpus::AssembleExecs({
        WithSourceSwizzle(WithSourceSwizzle(corpus::Alu(Vector::kMax, kExportData0, true, 0b0001,
                                                        {1, true}, {1, true}, {0, true}),
                                            1, {1, 1, 1, 1}),
                          2, {1, 1, 1, 1}),
        corpus::Export(kColor0, 0),
    }));
    CHECK(analyzed.shader.GetEntryRoundingSensitiveComponents(1) == 0b0010);
  }
}

}  // namespace
