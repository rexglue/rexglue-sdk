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
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/draw_range_gather.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::gpu::GetMemExportVertexIndexRange;
using rex::gpu::Shader;
using rex::gpu::VertexIndexRange;
using rex::gpu::draw_state::MemExportRange;
using rex::test::ucode_corpus_detail::Instruction;
using rex::xenos::ColorFormat;
using rex::xenos::MemExportStream;
using rex::xenos::RegisterFile;
namespace detail = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;
using Vector = ucode::AluVectorOpcode;
using Scalar = ucode::AluScalarOpcode;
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

namespace {

constexpr u32 kBaseDwords = 0x1000;
constexpr u32 kIndexCount = 64;

/** A stream constant as GPU_SET_MEMEXPORT_STREAM_CONSTANT builds it. */
MemExportStream MakeStream(ColorFormat format = ColorFormat::k_8_8_8_8,
                           u32 base_dwords = kBaseDwords, u32 index_count = kIndexCount) {
  MemExportStream stream{};
  stream.dword_0 = (u32{1} << 30) | base_dwords;
  stream.dword_1 = 0x4B000000;
  stream.dword_2 = (u32{0x4B0} << 20) | (std::to_underlying(format) << 8);
  stream.dword_3 = (u32{0x96} << 23) | index_count;
  return stream;
}

u32 FloatConstantRegister(u32 constant, u32 component) {
  return std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + 4 * constant + component;
}

void WriteStream(RegisterFile& regs, u32 constant, const MemExportStream& stream) {
  regs[FloatConstantRegister(constant, 0)] = stream.dword_0;
  regs[FloatConstantRegister(constant, 1)] = stream.dword_1;
  regs[FloatConstantRegister(constant, 2)] = stream.dword_2;
  regs[FloatConstantRegister(constant, 3)] = stream.dword_3;
}

void WriteFloat(RegisterFile& regs, u32 constant, u32 component, float value) {
  regs[FloatConstantRegister(constant, component)] = std::bit_cast<u32>(value);
}

void WriteLoopConstant(RegisterFile& regs, u32 loop_constant, u32 count, u32 start, rex::i32 step) {
  regs[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_LOOP_00) + loop_constant] =
      count | (start << 8) | ((static_cast<u32>(step) & 0xFF) << 16);
}

/** Registers with c0 the const0100 multiplier and the stream of c5. */
std::unique_ptr<RegisterFile> MakeRegisters() {
  auto regs = std::make_unique<RegisterFile>();
  WriteFloat(*regs, 0, 1, 1.0f);
  WriteStream(*regs, 5, MakeStream());
  return regs;
}

std::vector<MemExportRange> Ranges(const RegisterFile& regs, const Shader& shader,
                                   const VertexIndexRange* indices) {
  std::vector<MemExportRange> ranges;
  rex::gpu::draw_state::AddMemExportRanges(regs, shader, ranges, indices);
  return ranges;
}

/** Whether ranges are exactly the expected base and size pairs, in bytes, in order. */
bool RangesAre(const std::vector<MemExportRange>& ranges,
               const std::vector<std::pair<u32, u32>>& expected) {
  if (ranges.size() != expected.size()) {
    return false;
  }
  for (size_t i = 0; i < ranges.size(); ++i) {
    if ((ranges[i].base_address_dwords << 2) != expected[i].first ||
        ranges[i].size_bytes != expected[i].second) {
      return false;
    }
  }
  return true;
}

constexpr u32 kBase = kBaseDwords << 2;

/** eA from r0.x into the stream of c5, exporting r3 to the eM# in em. */
std::unique_ptr<Shader> IndexIsVertexIndex(std::initializer_list<u32> em = {kEM0}) {
  std::vector<Instruction> body{WriteEAFromX(0, 5)};
  for (u32 export_register : em) {
    body.push_back(ExportData(export_register, 3));
  }
  body.push_back(detail::Export(kPosition, 0));
  return Program(1).Exec(true, body).Analyze();
}

}  // namespace

REX_TEST_CASE("A memexport range is bounded by the vertex indices of the draw",
              "[gpu][memexport]") {
  auto regs = MakeRegisters();

  SECTION("an index of r0.x") {
    const VertexIndexRange indices{10, 19};
    CHECK(RangesAre(Ranges(*regs, *IndexIsVertexIndex(), &indices), {{kBase + 10 * 4, 40}}));
  }
  SECTION("eM1 writes the element after the index") {
    const VertexIndexRange indices{10, 19};
    CHECK(RangesAre(Ranges(*regs, *IndexIsVertexIndex({kEM0, kEM1}), &indices),
                    {{kBase + 10 * 4, 44}}));
    CHECK(RangesAre(Ranges(*regs, *IndexIsVertexIndex({kEM1}), &indices), {{kBase + 11 * 4, 40}}));
  }
  SECTION("the elements end at the index count") {
    const VertexIndexRange indices{60, 70};
    CHECK(RangesAre(Ranges(*regs, *IndexIsVertexIndex(), &indices), {{kBase + 60 * 4, 16}}));
  }
  SECTION("no element in the stream adds nothing") {
    const VertexIndexRange indices{64, 70};
    CHECK(Ranges(*regs, *IndexIsVertexIndex(), &indices).empty());
  }
  SECTION("an element size below a dword starts at the dword") {
    WriteStream(*regs, 5, MakeStream(ColorFormat::k_16));
    const VertexIndexRange indices{3, 6};
    CHECK(RangesAre(Ranges(*regs, *IndexIsVertexIndex(), &indices), {{kBase + 4, 10}}));
  }
  SECTION("an unset stream adds nothing") {
    WriteStream(*regs, 5, MemExportStream{});
    const VertexIndexRange indices{10, 19};
    CHECK(Ranges(*regs, *IndexIsVertexIndex(), &indices).empty());
  }
}

REX_TEST_CASE("A memexport index follows the ALU operations and float constants",
              "[gpu][memexport]") {
  auto regs = MakeRegisters();
  const VertexIndexRange indices{10, 19};

  SECTION("mad of constants") {
    WriteFloat(*regs, 1, 0, 2.0f);
    WriteFloat(*regs, 2, 0, 3.0f);
    // 2 * 10 + 3 to 2 * 19 + 3.
    CHECK(RangesAre(Ranges(*regs, *IndexFromVertexIndex(), &indices), {{kBase + 23 * 4, 76}}));
  }
  SECTION("a negative multiplier") {
    WriteFloat(*regs, 1, 0, -2.0f);
    WriteFloat(*regs, 2, 0, 50.0f);
    // 50 - 2 * 19 to 50 - 2 * 10.
    CHECK(RangesAre(Ranges(*regs, *IndexFromVertexIndex(), &indices), {{kBase + 12 * 4, 76}}));
  }
  SECTION("mul then floor") {
    WriteFloat(*regs, 1, 0, 0.25f);
    const auto shader =
        Program(1)
            .Exec(true,
                  {ReplicateSource(ReplicateSource(detail::Alu(Vector::kMul, 1, false, 0b1111,
                                                               {0, true}, {1, false}, {0, true}),
                                                   1, 0),
                                   2, 0),
                   detail::Alu(Vector::kFloor, 2, false, 0b1111, {1, true}, {0, true}, {0, true}),
                   WriteEA(2, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    // floor(2.5) to floor(4.75).
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase + 2 * 4, 12}}));
  }
  SECTION("saturation") {
    WriteFloat(*regs, 1, 0, 0.1f);
    Instruction mul = ReplicateSource(
        ReplicateSource(
            detail::Alu(Vector::kMul, 1, false, 0b1111, {0, true}, {1, false}, {0, true}), 1, 0),
        2, 0);
    const auto unclamped =
        Program(1)
            .Exec(true, {mul, WriteEA(1, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    // 1 to 1.9 widened by the rounding.
    CHECK(RangesAre(Ranges(*regs, *unclamped, &indices), {{kBase, 16}}));
    mul.words[0] |= u32{1} << 24;
    const auto clamped =
        Program(1)
            .Exec(true, {mul, WriteEA(1, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(RangesAre(Ranges(*regs, *clamped, &indices), {{kBase, 8}}));
  }
  SECTION("a scalar operation and the previous scalar") {
    // adds r5.w = r0.x + r0.x, then retain_prev r1.y.
    const Instruction adds =
        ReplicateSource(detail::Alu(Vector::kMax, 0, false, 0b0000, {0, true}, {0, true}, {0, true},
                                    Scalar::kAdds, 5, 0b1000),
                        3, 0);
    const Instruction retain = detail::Alu(Vector::kMax, 0, false, 0b0000, {0, true}, {0, true},
                                           {0, true}, Scalar::kRetainPrev, 1, 0b0010);
    const auto shader = Program(1)
                            .Exec(true, {adds, retain, WriteEA(1, 5), ExportData(kEM0, 3),
                                         detail::Export(kPosition, 0)})
                            .Analyze();
    REQUIRE(shader->GetMemExportAddressSteps().size() == 3);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase + 20 * 4, 76}}));
  }
}

REX_TEST_CASE("A memexport index the CPU cannot follow keeps the whole stream",
              "[gpu][memexport]") {
  auto regs = MakeRegisters();
  const VertexIndexRange indices{10, 19};
  // An index the CPU follows is bounded.
  REQUIRE(RangesAre(Ranges(*regs, *IndexIsVertexIndex(), &indices), {{kBase + 10 * 4, 40}}));

  SECTION("an index from r0.y") {
    const auto shader =
        Program(1)
            .Exec(true, {WriteEA(0, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, kIndexCount * 4}}));
  }
  SECTION("an index from a vertex fetch") {
    const auto shader = Program(1)
                            .Exec(true, {VertexFetch(1, 0), WriteEA(1, 5), ExportData(kEM0, 3),
                                         detail::Export(kPosition, 0)})
                            .Analyze();
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, kIndexCount * 4}}));
  }
  SECTION("an operation that is not followed") {
    const auto shader =
        Program(1)
            .Exec(true,
                  {detail::Alu(Vector::kDp4, 1, false, 0b1111, {0, true}, {1, false}, {0, true}),
                   WriteEA(1, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
            .Analyze();
    REQUIRE_FALSE(shader->GetMemExportAddressSteps().empty());
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, kIndexCount * 4}}));
  }
  SECTION("eA in a conditional exec") {
    const auto shader = Program(2)
                            .Exec(false, {WriteEAFromX(0, 5), ExportData(kEM0, 3)}, true)
                            .Exec(true, {detail::Export(kPosition, 0)})
                            .Analyze();
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, kIndexCount * 4}}));
  }
}

REX_TEST_CASE("Without vertex indices memexport ranges are the whole streams", "[gpu][memexport]") {
  auto regs = MakeRegisters();
  WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords, kIndexCount / 2));
  const auto shader = Program(1)
                          .Exec(true, {WriteEAFromX(0, 5), ExportData(kEM0, 3), WriteEAFromX(0, 6),
                                       ExportData(kEM0, 3), detail::Export(kPosition, 0)})
                          .Analyze();
  REQUIRE_FALSE(shader->GetMemExportAddressSteps().empty());
  const VertexIndexRange indices{1, 2};
  REQUIRE(RangesAre(Ranges(*regs, *shader, &indices), {{kBase + 4, 8}}));
  CHECK(RangesAre(Ranges(*regs, *shader, nullptr), {{kBase, kIndexCount * 4}}));
}

REX_TEST_CASE("aL relative writes in a loop make the registers they reach unknown",
              "[gpu][memexport]") {
  auto regs = MakeRegisters();
  WriteFloat(*regs, 1, 0, 1.0f);
  // r3 = r0.x, then add r[aL+1] in a loop of i3, then eA from r3.
  const auto shader =
      Program(5)
          .Exec(false, {MadX(3, 0, 1, 2)})
          .LoopStart(3, 4)
          .Exec(false, {VectorDestRelative(detail::Alu(Vector::kAdd, 1, false, 0b1111, {0, true},
                                                       {0, true}, {0, true}))})
          .LoopEnd(3, 2)
          .Exec(true, {WriteEA(3, 5), ExportData(kEM0, 3), detail::Export(kPosition, 0)})
          .Analyze();
  REQUIRE(shader->GetMemExportAddressSteps().size() == 3);
  const VertexIndexRange indices{10, 19};
  constexpr std::pair<u32, u32> kBounded{kBase + 10 * 4, 40};
  constexpr std::pair<u32, u32> kWhole{kBase, kIndexCount * 4};
  // Loop constant 0 runs no iterations.
  REQUIRE(RangesAre(Ranges(*regs, *shader, &indices), {kBounded}));

  SECTION("aL 1 and 2 reach r2 and r3") {
    WriteLoopConstant(*regs, 3, 2, 1, 1);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {kWhole}));
  }
  SECTION("aL 5 and 6 reach r6 and r7") {
    WriteLoopConstant(*regs, 3, 2, 5, 1);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {kBounded}));
  }
  SECTION("aL counting down from 4 reaches r3 last") {
    WriteLoopConstant(*regs, 3, 3, 4, -1);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {kWhole}));
    WriteLoopConstant(*regs, 3, 2, 4, -1);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {kBounded}));
  }
  SECTION("aL 66 wraps to r3") {
    WriteLoopConstant(*regs, 3, 1, 66, 0);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {kWhole}));
  }
  SECTION("a loop of no iterations writes nothing") {
    WriteLoopConstant(*regs, 3, 0, 2, 1);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {kBounded}));
  }
}

REX_TEST_CASE("Bounded memexport ranges merge when they overlap or touch", "[gpu][memexport]") {
  auto regs = MakeRegisters();
  const auto shader = Program(1)
                          .Exec(true, {WriteEAFromX(0, 5), ExportData(kEM0, 3), WriteEAFromX(0, 6),
                                       ExportData(kEM0, 3), detail::Export(kPosition, 0)})
                          .Analyze();
  // Elements 0 to 9 of each stream, 40 bytes.
  const VertexIndexRange indices{0, 9};

  SECTION("touching") {
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords + 10));
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, 80}}));
  }
  SECTION("overlapping") {
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords + 5));
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, 60}}));
  }
  SECTION("the same base") {
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_16_16_16_16));
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, 80}}));
  }
  SECTION("apart") {
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords + 11));
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, 40}, {kBase + 44, 40}}));
  }
  SECTION("with ranges already gathered, bridging two of them") {
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords));
    std::vector<MemExportRange> ranges;
    ranges.emplace_back(kBaseDwords + 11, 8);
    ranges.emplace_back(kBaseDwords + 9, 8);
    ranges.emplace_back(kBaseDwords + 100, 4);
    rex::gpu::draw_state::AddMemExportRanges(*regs, *shader, ranges, &indices);
    CHECK(RangesAre(ranges, {{kBase + 400, 4}, {kBase, 52}}));
  }
}

REX_TEST_CASE("Memexport streams that depend on the index are not bounded", "[gpu][memexport]") {
  auto regs = MakeRegisters();
  const auto shader = IndexFromVertexIndex();
  const VertexIndexRange indices{0, 9};
  const std::vector<MemExportRange> whole = Ranges(*regs, *shader, nullptr);
  REQUIRE(whole.size() == 1);
  CHECK_FALSE(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, whole[0].size_bytes}}));
  for (const u32 component : {0u, 2u, 3u}) {
    WriteFloat(*regs, 0, component, 1.0f);
    CHECK(RangesAre(Ranges(*regs, *shader, &indices), {{kBase, whole[0].size_bytes}}));
    WriteFloat(*regs, 0, component, 0.0f);
  }
}

REX_TEST_CASE("A bounded memexport range holds every element the host may write",
              "[gpu][memexport]") {
  auto regs = std::make_unique<RegisterFile>();
  WriteFloat(*regs, 0, 1, 1.0f);
  WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords, 0x10000));
  const auto shader = IndexFromVertexIndex();
  const VertexIndexRange indices{3, 1000};
  for (const auto [multiplier, addend] :
       {std::pair{1.0f / 3.0f, 0.5f}, std::pair{7.1f, -3.3f}, std::pair{0.999999f, 0.000001f}}) {
    WriteFloat(*regs, 1, 0, multiplier);
    WriteFloat(*regs, 2, 0, addend);
    const std::vector<MemExportRange> ranges = Ranges(*regs, *shader, &indices);
    REQUIRE(ranges.size() == 1);
    const u32 first = ((ranges[0].base_address_dwords << 2) - kBase) / 4;
    const u32 end = first + ranges[0].size_bytes / 4;
    CHECK(end - first < 0x10000);
    for (u32 i = indices.first; i <= indices.last; ++i) {
      const float vertex_index = static_cast<float>(i);
      // The product rounded or exact, then 2^23 added as the const0100 MAD does.
      const float product = vertex_index * multiplier;
      const float rounded_product_value = product + addend;
      for (const float value :
           {rounded_product_value, std::fma(vertex_index, multiplier, addend)}) {
        const float ea_y = std::fma(value, 1.0f, 0x1p23f);
        if (ea_y < 0x1p23f || ea_y >= 0x1p24f) {
          continue;
        }
        const u32 element = (std::bit_cast<u32>(ea_y) & 0x7FFFFF);
        CHECK(element >= first);
        CHECK(element < end);
      }
    }
  }
}

namespace {

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** A triangle list draw in the implicit major mode. */
std::unique_ptr<RegisterFile> MakeDraw(u32 min_index, u32 max_index, bool auto_index,
                                       u32 index_count, u32 index_offset = 0) {
  auto regs = std::make_unique<RegisterFile>();
  (*regs)[rex::xenos::Register::VGT_MIN_VTX_INDX] = min_index;
  (*regs)[rex::xenos::Register::VGT_MAX_VTX_INDX] = max_index;
  rex::xenos::reg::VGT_INDX_OFFSET offset{};
  offset.indx_offset = index_offset;
  (*regs)[rex::xenos::Register::VGT_INDX_OFFSET] = offset.value;
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kTriangleList;
  initiator.source_select =
      auto_index ? rex::xenos::SourceSelect::kAutoIndex : rex::xenos::SourceSelect::kDMA;
  initiator.major_mode = rex::xenos::MajorMode::kImplicit;
  initiator.num_indices = index_count;
  (*regs)[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
  return regs;
}

void SetTessellation(RegisterFile& regs, rex::xenos::MajorMode major_mode) {
  auto initiator = regs.Get<rex::xenos::reg::VGT_DRAW_INITIATOR>();
  initiator.major_mode = major_mode;
  regs[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
  rex::xenos::reg::VGT_OUTPUT_PATH_CNTL path{};
  path.path_select = rex::xenos::VGTOutputPath::kTessellationEnable;
  regs[rex::xenos::Register::VGT_OUTPUT_PATH_CNTL] = path.value;
}

}  // namespace

REX_TEST_CASE("memexport_index_ranges is off by default", "[gpu][memexport]") {
  XenosOwner settings;
  CHECK_FALSE(settings.memexport_index_ranges.Get());
}

REX_TEST_CASE("The memexport vertex indices of a draw follow the setting and the registers",
              "[gpu][memexport]") {
  VertexIndexRange range{};

  SECTION("off gives none") {
    const auto regs = MakeDraw(10, 19, false, 30);
    CHECK_FALSE(GetMemExportVertexIndexRange(*regs, false, range));
    REQUIRE(GetMemExportVertexIndexRange(*regs, true, range));
    CHECK(range.first == 10);
    CHECK(range.last == 19);
  }
  SECTION("auto indices") {
    const auto regs = MakeDraw(0, 0xFFFFFF, true, 5, 10);
    REQUIRE(GetMemExportVertexIndexRange(*regs, true, range));
    CHECK(range.first == 10);
    CHECK(range.last == 14);
  }
  SECTION("a tessellated draw gives none") {
    const auto regs = MakeDraw(10, 19, false, 30);
    SetTessellation(*regs, rex::xenos::MajorMode::kExplicit);
    CHECK_FALSE(GetMemExportVertexIndexRange(*regs, true, range));
  }
  SECTION("the output path does not apply in the implicit major mode") {
    const auto regs = MakeDraw(10, 19, false, 30);
    SetTessellation(*regs, rex::xenos::MajorMode::kImplicit);
    REQUIRE(GetMemExportVertexIndexRange(*regs, true, range));
    CHECK(range.first == 10);
    CHECK(range.last == 19);
  }
  SECTION("clamp registers past 24 bits give none") {
    const auto regs = MakeDraw(0, 0x1000000, false, 30);
    CHECK_FALSE(GetMemExportVertexIndexRange(*regs, true, range));
  }
  SECTION("a minimum above the maximum gives none") {
    const auto regs = MakeDraw(20, 19, false, 30);
    CHECK_FALSE(GetMemExportVertexIndexRange(*regs, true, range));
  }
}

REX_TEST_CASE("Memexport ranges from the vertex indices of a draw", "[gpu][memexport]") {
  auto regs = MakeDraw(10, 19, false, 30);
  WriteFloat(*regs, 0, 1, 1.0f);
  WriteStream(*regs, 5, MakeStream());
  const auto shader = IndexIsVertexIndex();
  auto ranges_for = [&](bool enabled) {
    VertexIndexRange range{};
    return Ranges(*regs, *shader,
                  GetMemExportVertexIndexRange(*regs, enabled, range) ? &range : nullptr);
  };
  CHECK(RangesAre(ranges_for(true), {{kBase + 10 * 4, 40}}));
  // Off adds the whole stream as before.
  CHECK(RangesAre(ranges_for(false), {{kBase, kIndexCount * 4}}));
  SetTessellation(*regs, rex::xenos::MajorMode::kExplicit);
  CHECK(RangesAre(ranges_for(true), {{kBase, kIndexCount * 4}}));
}
