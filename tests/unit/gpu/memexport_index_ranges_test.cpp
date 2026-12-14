/**
 * @file        tests/unit/gpu/memexport_index_ranges_test.cpp
 * @brief       Tests of bounding the memory export ranges of a vertex shader by its vertex indices.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/shader.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::gpu::Shader;
using rex::test::ucode_corpus_detail::Instruction;
namespace detail = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;
using Vector = ucode::AluVectorOpcode;
using Step = Shader::MemExportAddressStep;

constexpr u32 kEA = std::to_underlying(ucode::ExportRegister::kExportAddress);
constexpr u32 kEM0 = std::to_underlying(ucode::ExportRegister::kExportData0);
constexpr u32 kEM1 = std::to_underlying(ucode::ExportRegister::kExportData1);
constexpr u32 kPosition = std::to_underlying(ucode::ExportRegister::kVSPosition);
constexpr u32 kCondition = u32{1} << 10;

u32 OpcodeBits(ucode::ControlFlowOpcode opcode) {
  return std::to_underlying(opcode) << 12;
}

/** Source swizzle bits that read component in every slot. */
constexpr u32 Replicate(u32 component) {
  u32 swizzle = 0;
  for (u32 i = 0; i < 4; ++i) {
    swizzle |= ((component - i) & 3) << (i * 2);
  }
  return swizzle;
}

/** Makes source src (1 to 3) of an ALU instruction read one component in every slot. */
Instruction ReplicateSource(Instruction instruction, u32 src, u32 component) {
  const u32 shift = (3 - src) * 8;
  instruction.words[1] =
      (instruction.words[1] & ~(u32{0xFF} << shift)) | (Replicate(component) << shift);
  return instruction;
}

Instruction Predicated(Instruction instruction) {
  instruction.words[1] |= u32{1} << 28;
  return instruction;
}

Instruction VectorDestRelative(Instruction instruction) {
  instruction.words[0] |= u32{1} << 6;
  return instruction;
}

/** mad eA, r<index>, c0, c<stream>. */
Instruction WriteEA(u32 index, u32 stream) {
  return detail::Alu(Vector::kMad, kEA, true, 0b1111, {index, true}, {0, false}, {stream, false});
}

/** mad eA, r<index>.xxxx, c0, c<stream>. */
Instruction WriteEAFromX(u32 index, u32 stream) {
  return ReplicateSource(WriteEA(index, stream), 1, 0);
}

/** mad dest, r<src>.xxxx, c<multiplier>.xxxx, c<addend>.xxxx. */
Instruction MadX(u32 dest, u32 src, u32 multiplier, u32 addend) {
  Instruction instruction = detail::Alu(Vector::kMad, dest, false, 0b1111, {src, true},
                                        {multiplier, false}, {addend, false});
  for (u32 i = 1; i <= 3; ++i) {
    instruction = ReplicateSource(instruction, i, 0);
  }
  return instruction;
}

Instruction ExportData(u32 em, u32 temp) {
  return detail::Export(em, temp);
}

/** vfetch dest.xyzw of 4 floats from src.x through vf95. */
Instruction VertexFetch(u32 dest, u32 src) {
  return detail::VertexFetchPosition(dest, src);
}

/** Control flow and the instructions placed after it. */
class Program {
 public:
  explicit Program(u32 cf_count) : base_((cf_count + 1) / 2) {}

  Program& Exec(bool end, const std::vector<Instruction>& body, bool conditional = false) {
    u32 sequence = 0;
    for (u32 i = 0; i < body.size(); ++i) {
      sequence |= u32{body[i].is_fetch} << (i * 2);
    }
    const u32 low = (base_ + static_cast<u32>(instructions_.size())) |
                    (static_cast<u32>(body.size()) << 12) | (sequence << 16);
    if (conditional) {
      cf_.emplace_back(low, kCondition | OpcodeBits(end ? ucode::ControlFlowOpcode::kCondExecEnd
                                                        : ucode::ControlFlowOpcode::kCondExec));
    } else {
      cf_.emplace_back(low, (u32{1} << 9) | OpcodeBits(end ? ucode::ControlFlowOpcode::kExecEnd
                                                           : ucode::ControlFlowOpcode::kExec));
    }
    instructions_.insert(instructions_.end(), body.begin(), body.end());
    return *this;
  }

  Program& AllocMemory() {
    cf_.emplace_back(0, (u32{3} << 9) | OpcodeBits(ucode::ControlFlowOpcode::kAlloc));
    return *this;
  }

  /** loop_start of a loop constant that skips to the control flow index skip. */
  Program& LoopStart(u32 loop_constant, u32 skip) {
    cf_.emplace_back(skip | (loop_constant << 16),
                     OpcodeBits(ucode::ControlFlowOpcode::kLoopStart));
    return *this;
  }

  /** loop_end of a loop constant that jumps back to the control flow index body. */
  Program& LoopEnd(u32 loop_constant, u32 body) {
    cf_.emplace_back(body | (loop_constant << 16), OpcodeBits(ucode::ControlFlowOpcode::kLoopEnd));
    return *this;
  }

  /** A jump on b0 to a control flow index. */
  Program& Jump(u32 target) {
    cf_.emplace_back(target, kCondition | OpcodeBits(ucode::ControlFlowOpcode::kCondJmp));
    return *this;
  }

  std::unique_ptr<Shader> Analyze(
      rex::xenos::ShaderType type = rex::xenos::ShaderType::kVertex) const {
    std::vector<u32> words(size_t{base_ + instructions_.size()} * 3);
    for (u32 i = 0; i < cf_.size(); ++i) {
      detail::WriteControlFlow(words, i, cf_[i].first, cf_[i].second);
    }
    for (size_t i = 0; i < instructions_.size(); ++i) {
      std::copy(instructions_[i].words.begin(), instructions_[i].words.end(),
                words.begin() + static_cast<std::ptrdiff_t>((base_ + i) * 3));
    }
    auto shader =
        std::make_unique<Shader>(type, 1, words.data(), words.size(), std::endian::native);
    rex::string::StringBuffer disasm;
    shader->AnalyzeUcode(disasm, {}, true);
    return shader;
  }

 private:
  u32 base_;
  std::vector<std::pair<u32, u32>> cf_;
  std::vector<Instruction> instructions_;
};

/** r1 = r0.x * c1.x + c2.x, then an export of r3 to eM0 at r1. */
std::unique_ptr<Shader> IndexFromVertexIndex(
    rex::xenos::ShaderType type = rex::xenos::ShaderType::kVertex) {
  return Program(2)
      .AllocMemory()
      .Exec(true,
            {MadX(1, 0, 1, 2), WriteEA(1, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
      .Analyze(type);
}

}  // namespace

REX_TEST_CASE("The memexport address steps follow eA Y back to the vertex index",
              "[gpu][memexport]") {
  SECTION("an index computed from r0.x") {
    const auto shader = IndexFromVertexIndex();
    const std::vector<Step>& steps = shader->GetMemExportAddressSteps();
    REQUIRE(steps.size() == 2);
    CHECK(steps[0].is_alu);
    CHECK(steps[0].alu.vector_opcode == Vector::kMad);
    CHECK(steps[0].alu_vector_components == 0b0010);
    CHECK_FALSE(steps[0].alu_scalar);
    CHECK(steps[0].stream_constant == UINT32_MAX);
    CHECK(steps[1].is_alu);
    CHECK(steps[1].alu_vector_components == 0b0010);
    CHECK(steps[1].stream_constant == 5);
  }
  SECTION("an index of r0.x itself") {
    const auto shader =
        Program(1)
            .Exec(true, {WriteEAFromX(0, 7), ExportData(kEM1, 3), detail::Export(kPosition, 0)})
            .Analyze();
    const std::vector<Step>& steps = shader->GetMemExportAddressSteps();
    REQUIRE(steps.size() == 1);
    CHECK(steps[0].stream_constant == 7);
  }
  SECTION("instructions eA Y does not depend on are left out") {
    const auto shader =
        Program(1)
            .Exec(true,
                  {MadX(1, 0, 1, 2), MadX(2, 0, 3, 4),
                   detail::Alu(Vector::kAdd, 4, false, 0b1101, {0, true}, {0, true}, {0, true}),
                   WriteEA(1, 5), ExportData(kEM0, 2), detail::Export(kPosition, 0)})
            .Analyze();
    const std::vector<Step>& steps = shader->GetMemExportAddressSteps();
    REQUIRE(steps.size() == 2);
    CHECK(steps[0].alu.vector_and_constant_result.storage_index == 1);
    CHECK(steps[1].stream_constant == 5);
  }
  SECTION("each eA write is a step") {
    const auto shader =
        Program(1)
            .Exec(true, {WriteEAFromX(0, 5), ExportData(kEM0, 3), WriteEAFromX(0, 6),
                         ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    const std::vector<Step>& steps = shader->GetMemExportAddressSteps();
    REQUIRE(steps.size() == 2);
    CHECK(steps[0].stream_constant == 5);
    CHECK(steps[1].stream_constant == 6);
  }
}

REX_TEST_CASE("The memexport address steps mark values from other sources as unknown",
              "[gpu][memexport]") {
  SECTION("a vertex fetch") {
    const auto shader = Program(1)
                            .Exec(true, {VertexFetch(1, 0), WriteEA(1, 5), ExportData(kEM0, 3),
                                         detail::Export(kPosition, 0)})
                            .Analyze();
    const std::vector<Step>& steps = shader->GetMemExportAddressSteps();
    REQUIRE(steps.size() == 2);
    CHECK_FALSE(steps[0].is_alu);
    CHECK(steps[0].unknown_register == 1);
    CHECK(steps[0].unknown_components == 0b0010);
    CHECK(steps[0].unknown_loop_constant == UINT32_MAX);
    CHECK(steps[1].stream_constant == 5);
  }
  SECTION("an aL relative write in a loop") {
    // loop_start i3, L3; exec { add r[aL+4] }; loop_end i3, L1; exec_end.
    const auto shader =
        Program(4)
            .LoopStart(3, 3)
            .Exec(false, {VectorDestRelative(detail::Alu(Vector::kAdd, 4, false, 0b0011, {0, true},
                                                         {0, true}, {0, true}))})
            .LoopEnd(3, 1)
            .Exec(true, {WriteEAFromX(0, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    const std::vector<Step>& steps = shader->GetMemExportAddressSteps();
    REQUIRE(steps.size() == 2);
    CHECK_FALSE(steps[0].is_alu);
    CHECK(steps[0].unknown_register == 4);
    CHECK(steps[0].unknown_components == 0b0011);
    CHECK(steps[0].unknown_loop_constant == 3);
    CHECK(steps[1].stream_constant == 5);
  }
}

REX_TEST_CASE("The memexport address steps are empty where the index may not be computed once",
              "[gpu][memexport]") {
  // The same shader without the condition has steps.
  REQUIRE_FALSE(IndexFromVertexIndex()->GetMemExportAddressSteps().empty());

  SECTION("a pixel shader") {
    CHECK(IndexFromVertexIndex(rex::xenos::ShaderType::kPixel)->GetMemExportAddressSteps().empty());
  }
  SECTION("eA in a conditional exec") {
    const auto shader =
        Program(2)
            .Exec(false, {MadX(1, 0, 1, 2), WriteEA(1, 5), ExportData(kEM0, 3)}, true)
            .Exec(true, {detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
  SECTION("the index computed in a loop") {
    const auto shader =
        Program(4)
            .LoopStart(0, 3)
            .Exec(false, {MadX(1, 0, 1, 2)})
            .LoopEnd(0, 1)
            .Exec(true, {WriteEA(1, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
  SECTION("eA written in a loop") {
    const auto shader = Program(4)
                            .LoopStart(0, 3)
                            .Exec(false, {WriteEAFromX(0, 5), ExportData(kEM0, 3)})
                            .LoopEnd(0, 1)
                            .Exec(true, {detail::Export(kPosition, 0)})
                            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
  SECTION("a predicated instruction computing the index") {
    const auto shader = Program(1)
                            .Exec(true, {Predicated(MadX(1, 0, 1, 2)), WriteEA(1, 5),
                                         ExportData(kEM0, 3), detail::Export(kPosition, 0)})
                            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
  SECTION("an eA without a stream constant") {
    const auto shader =
        Program(1)
            .Exec(true,
                  {detail::Alu(Vector::kMad, kEA, true, 0b1111, {0, true}, {0, false}, {2, true}),
                   ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
  SECTION("a jump") {
    const auto shader =
        Program(3)
            .Exec(false, {MadX(1, 0, 1, 2)})
            .Jump(2)
            .Exec(true, {WriteEA(1, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
  SECTION("an aL relative write outside a loop") {
    const auto shader =
        Program(1)
            .Exec(true, {VectorDestRelative(detail::Alu(Vector::kAdd, 4, false, 0b0001, {0, true},
                                                        {0, true}, {0, true})),
                         WriteEAFromX(0, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(shader->GetMemExportAddressSteps().empty());
  }
}

REX_TEST_CASE("A loop the index does not depend on keeps the memexport address steps",
              "[gpu][memexport]") {
  const auto shader =
      Program(4)
          .LoopStart(0, 3)
          .Exec(false,
                {detail::Alu(Vector::kAdd, 6, false, 0b1111, {6, true}, {0, true}, {0, true})})
          .LoopEnd(0, 1)
          .Exec(true, {MadX(1, 0, 1, 2), WriteEA(1, 5), ExportData(kEM0, 3),
                       detail::Export(kPosition, 0)})
          .Analyze();
  CHECK(shader->GetMemExportAddressSteps().size() == 2);
}
