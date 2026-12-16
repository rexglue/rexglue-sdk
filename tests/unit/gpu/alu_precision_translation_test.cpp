/**
 * @file        tests/unit/gpu/alu_precision_translation_test.cpp
 * @brief       The SPIR-V translation of the console's scalar estimates and toward zero rounding.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "alu_precision_scope.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
namespace alu = rex::gpu::alu;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;
using Scalar = rex::xenos::ucode::AluScalarOpcode;

constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);
constexpr u32 kInterpolator0 =
    std::to_underlying(rex::xenos::ucode::ExportRegister::kVSInterpolator0);
constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);

/** rcp r2.x and r0 * r1 into r3, both only reaching an interpolator. */
std::vector<u32> InsensitiveVertexUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 3, false, 0b1111, {0, true}, {1, true}, {0, true}, Scalar::kRcp, 2,
                  0b0001),
      corpus::Export(kPosition, 1),
      corpus::Export(kInterpolator0, 3),
      corpus::Export(kInterpolator0 + 1, 2),
  });
}

/** r0 * r1 into r2.x and rcp into r5.x, both indexing the vertex fetch through a sum. */
std::vector<u32> SensitiveVertexUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 2, false, 0b0001, {0, true}, {1, true}, {0, true}, Scalar::kRcp, 5,
                  0b0001),
      corpus::Alu(Vector::kAdd, 2, false, 0b0001, {2, true}, {5, true}, {0, true}),
      corpus::VertexFetchPosition(4, 2),
      corpus::Export(kPosition, 4),
  });
}

/** rcp and a multiply in a pixel shader. */
std::vector<u32> PixelUcode() {
  return corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 3, false, 0b1111, {0, true}, {1, true}, {0, true}, Scalar::kRcp, 3,
                  0b1000),
      corpus::Alu(Vector::kMax, kColor0, true, 0b1111, {3, true}, {3, true}, {0, true}),
  });
}

struct Instructions {
  std::vector<u32> words;
  u32 Count(spv::Op opcode) const {
    u32 count = 0;
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      count += static_cast<u32>(static_cast<spv::Op>(words[i] & 0xFFFF) == opcode);
    }
    return count;
  }
  bool HasExecutionMode(spv::ExecutionMode mode) const {
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      if (static_cast<spv::Op>(words[i] & 0xFFFF) == spv::OpExecutionMode &&
          (words[i] >> 16) >= 3 && words[i + 2] == static_cast<u32>(mode)) {
        return true;
      }
    }
    return false;
  }
  bool HasName(const std::string& name) const {
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      if (static_cast<spv::Op>(words[i] & 0xFFFF) != spv::OpName) {
        continue;
      }
      std::string found;
      for (size_t j = i + 2; j < i + (words[i] >> 16); ++j) {
        for (u32 byte = 0; byte < 4; ++byte) {
          const char c = static_cast<char>((words[j] >> (byte * 8)) & 0xFF);
          if (c) {
            found.push_back(c);
          }
        }
      }
      if (found == name) {
        return true;
      }
    }
    return false;
  }
};

Instructions Translate(const std::vector<u32>& ucode, rex::xenos::ShaderType type,
                       const alu::Precision& precision) {
  rex::test::ScopedAluPrecision scope(precision);
  rex::test::SPIRVTranslateOptions options;
  options.type = type;
  options.features = rex::gpu::SPIRVShaderTranslator::Features(true);
  return {rex::test::TranslateSPIRV(ucode, options)};
}

constexpr alu::Precision kOff{};
constexpr alu::Precision kExact{true, false, false};
constexpr alu::Precision kTowardZero{false, true, false};
constexpr alu::Precision kAll{true, true, true};
constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
constexpr auto kPixel = rex::xenos::ShaderType::kPixel;

REX_TEST_CASE("Vertex shaders round toward zero without the SPIR-V rounding mode",
              "[gpu][shader][alu_precision]") {
  // The rounding mode would also round fetch normalization and the viewport transform.
  for (const alu::Precision& precision : {kOff, kTowardZero, kAll}) {
    const Instructions vertex = Translate(InsensitiveVertexUcode(), kVertex, precision);
    CHECK(vertex.HasExecutionMode(spv::ExecutionModeRoundingModeRTE));
    CHECK_FALSE(vertex.HasExecutionMode(spv::ExecutionModeRoundingModeRTZ));
    const Instructions sensitive = Translate(SensitiveVertexUcode(), kVertex, precision);
    CHECK(sensitive.HasExecutionMode(spv::ExecutionModeRoundingModeRTE));
    CHECK_FALSE(sensitive.HasExecutionMode(spv::ExecutionModeRoundingModeRTZ));
  }
  const Instructions pixel = Translate(PixelUcode(), kPixel, kAll);
  CHECK(pixel.HasExecutionMode(spv::ExecutionModeRoundingModeRTE));
  CHECK_FALSE(pixel.HasExecutionMode(spv::ExecutionModeRoundingModeRTZ));
}

REX_TEST_CASE("Only rounding-sensitive vertex results step to zero by default",
              "[gpu][shader][alu_precision]") {
  const std::vector<u32> insensitive = InsensitiveVertexUcode();
  CHECK(Translate(insensitive, kVertex, kOff).Count(spv::OpUMulExtended) == 0);
  CHECK(Translate(insensitive, kVertex, kTowardZero).Count(spv::OpUMulExtended) == 0);
  // Every result with alu_precision_all_vertex_results.
  CHECK(Translate(insensitive, kVertex, alu::Precision{false, true, true})
            .Count(spv::OpUMulExtended) >= 1);

  const std::vector<u32> sensitive = SensitiveVertexUcode();
  CHECK(Translate(sensitive, kVertex, kOff).Count(spv::OpUMulExtended) == 0);
  CHECK(Translate(sensitive, kVertex, kTowardZero).Count(spv::OpUMulExtended) >= 1);
  CHECK(Translate(PixelUcode(), kPixel, alu::Precision{false, true, true})
            .Count(spv::OpUMulExtended) == 0);
  CHECK(Translate(PixelUcode(), kPixel, alu::Precision{false, true, false, true})
            .Count(spv::OpUMulExtended) >= 1);
}

REX_TEST_CASE("The console's estimates are emitted for rounding-sensitive vertex results only",
              "[gpu][shader][alu_precision]") {
  const std::string rcp_coefficients = "xe_var_rcp_coefficients";
  CHECK_FALSE(Translate(SensitiveVertexUcode(), kVertex, kOff).HasName(rcp_coefficients));
  const Instructions sensitive = Translate(SensitiveVertexUcode(), kVertex, kExact);
  CHECK(sensitive.HasName(rcp_coefficients));
  CHECK(sensitive.Count(spv::OpIMul) >= 4);
  // The host division is replaced.
  CHECK(sensitive.Count(spv::OpFDiv) <
        Translate(SensitiveVertexUcode(), kVertex, kOff).Count(spv::OpFDiv));

  CHECK_FALSE(Translate(InsensitiveVertexUcode(), kVertex, kExact).HasName(rcp_coefficients));
  CHECK(Translate(InsensitiveVertexUcode(), kVertex, alu::Precision{true, false, true})
            .HasName(rcp_coefficients));
  CHECK_FALSE(Translate(PixelUcode(), kPixel, kAll).HasName(rcp_coefficients));
  CHECK(Translate(PixelUcode(), kPixel, alu::Precision{true, false, false, true})
            .HasName(rcp_coefficients));
}

}  // namespace
