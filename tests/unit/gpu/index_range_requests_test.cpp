/**
 * @file        tests/unit/gpu/index_range_requests_test.cpp
 * @brief       Tests of narrowing the vertex fetch ranges of a draw to the indices it fetches.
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
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/draw_range_gather.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "ucode_corpus.h"

namespace {

using rex::i32;
using rex::i64;
using rex::u32;
using rex::u64;
using rex::gpu::GatherVertexFetchRanges;
using rex::gpu::GetDrawVertexIndexRange;
using rex::gpu::NarrowVertexFetchRange;
using rex::gpu::Shader;
using rex::gpu::VertexFetchRangeNarrower;
using rex::gpu::VertexIndexRange;
using rex::test::ucode_corpus_detail::Instruction;
namespace detail = rex::test::ucode_corpus_detail;
namespace ucode = rex::xenos::ucode;
using Ranges = std::vector<std::pair<u32, u32>>;

constexpr u32 kCondition = u32{1} << 10;

u32 OpcodeBits(ucode::ControlFlowOpcode opcode) {
  return std::to_underlying(opcode) << 12;
}

/** vfetch dest.xyzw of 4 floats from src.<swizzle>, as vfetch_full or vfetch_mini. */
Instruction VertexFetch(u32 dest, u32 src, u32 fetch_constant, u32 stride, i32 offset,
                        bool mini = false, u32 src_swizzle = 0, bool predicated = false) {
  constexpr u32 k32x4Float = std::to_underlying(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  Instruction instruction{};
  instruction.is_fetch = true;
  instruction.words[0] = std::to_underlying(ucode::FetchOpcode::kVertexFetch) | (src << 5) |
                         (dest << 12) | (u32{1} << 19) | ((fetch_constant / 3) << 20) |
                         ((fetch_constant % 3) << 25) | (src_swizzle << 30);
  instruction.words[1] =
      0b011'010'001'000 | (k32x4Float << 16) | (u32{mini} << 30) | (u32{predicated} << 31);
  instruction.words[2] = stride | ((static_cast<u32>(offset) & 0x7FFFFF) << 8);
  return instruction;
}

/** add dest.<mask> = r1 + r1. */
Instruction AluWrite(u32 dest, u32 mask) {
  return detail::Alu(ucode::AluVectorOpcode::kAdd, dest, false, mask, {1, true}, {1, true},
                     {0, true});
}

Instruction ExportPosition(u32 temp) {
  return detail::Export(std::to_underlying(ucode::ExportRegister::kVSPosition), temp);
}

/** Control flow and the instructions placed after it, native endian. */
class Program {
 public:
  explicit Program(u32 cf_count) : base_((cf_count + 1) / 2) {}

  /** An exec of the instructions, conditional on b0 when conditional is set. */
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

  /** A jump on b0 to a control flow index. */
  Program& Jump(u32 target) {
    cf_.emplace_back(target, kCondition | OpcodeBits(ucode::ControlFlowOpcode::kCondJmp));
    return *this;
  }

  std::unique_ptr<Shader> Analyze() const {
    std::vector<u32> words(size_t{base_ + instructions_.size()} * 3);
    for (u32 i = 0; i < cf_.size(); ++i) {
      detail::WriteControlFlow(words, i, cf_[i].first, cf_[i].second);
    }
    for (size_t i = 0; i < instructions_.size(); ++i) {
      std::copy(instructions_[i].words.begin(), instructions_[i].words.end(),
                words.begin() + static_cast<std::ptrdiff_t>((base_ + i) * 3));
    }
    auto shader = std::make_unique<Shader>(rex::xenos::ShaderType::kVertex, 1, words.data(),
                                           words.size(), std::endian::native);
    rex::string::StringBuffer disasm;
    shader->AnalyzeUcode(disasm, {}, true);
    return shader;
  }

 private:
  u32 base_;
  std::vector<std::pair<u32, u32>> cf_;
  std::vector<Instruction> instructions_;
};

/** Whether every fetch of a constant's binding is at the vertex index; false without a binding. */
bool FetchedWithVertexIndex(const Shader& shader, u32 fetch_constant) {
  const Shader::VertexBinding* binding = shader.GetVertexBinding(fetch_constant);
  if (!binding || binding->attributes.empty()) {
    return false;
  }
  for (const Shader::VertexBinding::Attribute& attribute : binding->attributes) {
    if (!attribute.fetched_with_vertex_index) {
      return false;
    }
  }
  return true;
}

/** A binding of attributes at the vertex index, each a stride and offset in words. */
Shader::VertexBinding MakeBinding(std::initializer_list<std::pair<u32, i32>> attributes,
                                  bool fetched_with_vertex_index = true) {
  Shader::VertexBinding binding{};
  binding.fetch_constant = 0;
  for (const auto& [stride, offset] : attributes) {
    Shader::VertexBinding::Attribute attribute{};
    attribute.fetch_instr.attributes.stride = stride;
    attribute.fetch_instr.attributes.offset = offset;
    attribute.fetched_with_vertex_index = fetched_with_vertex_index;
    binding.attributes.push_back(attribute);
  }
  binding.stride_words =
      binding.attributes.empty() ? 0 : binding.attributes[0].fetch_instr.attributes.stride;
  return binding;
}

}  // namespace

REX_TEST_CASE("A vertex fetch at the initial r0.x uses the vertex index", "[gpu][xenos]") {
  const auto shader =
      Program(1).Exec(true, {VertexFetch(1, 0, 95, 4, 0), ExportPosition(1)}).Analyze();
  CHECK(FetchedWithVertexIndex(*shader, 95));
  REQUIRE(shader->GetVertexBinding(95));
  CHECK(shader->GetVertexBinding(95)->attributes.size() == 1);
  CHECK_FALSE(shader->GetVertexBinding(0));
}

REX_TEST_CASE("A vertex fetch from another register or component does not use the vertex index",
              "[gpu][xenos]") {
  SECTION("r1.x") {
    const auto shader =
        Program(1).Exec(true, {VertexFetch(2, 1, 95, 4, 0), ExportPosition(2)}).Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("r0.y") {
    const auto shader =
        Program(1).Exec(true, {VertexFetch(2, 0, 95, 4, 0, false, 1), ExportPosition(2)}).Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
}

REX_TEST_CASE("A vertex fetch after a write to r0.x does not use the vertex index",
              "[gpu][xenos]") {
  SECTION("ALU write of r0.x") {
    const auto shader =
        Program(1)
            .Exec(true, {AluWrite(0, 0b0001), VertexFetch(2, 0, 95, 4, 0), ExportPosition(2)})
            .Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("ALU write of r0.yzw only") {
    const auto shader =
        Program(1)
            .Exec(true, {AluWrite(0, 0b1110), VertexFetch(2, 0, 95, 4, 0), ExportPosition(2)})
            .Analyze();
    CHECK(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("A fetch into r0 before a second fetch from r0.x") {
    const auto shader = Program(1)
                            .Exec(true, {VertexFetch(0, 0, 95, 4, 0), VertexFetch(2, 0, 92, 4, 0),
                                         ExportPosition(2)})
                            .Analyze();
    CHECK(FetchedWithVertexIndex(*shader, 95));
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 92));
  }
  SECTION("A write in a later exec does not affect an earlier fetch") {
    const auto shader = Program(2)
                            .Exec(false, {VertexFetch(2, 0, 95, 4, 0)})
                            .Exec(true, {AluWrite(0, 0b0001), ExportPosition(2)})
                            .Analyze();
    CHECK(FetchedWithVertexIndex(*shader, 95));
  }
}

REX_TEST_CASE("A vertex fetch after a backward jump does not use the vertex index",
              "[gpu][xenos]") {
  SECTION("Backward jump") {
    const auto shader = Program(3)
                            .Exec(false, {VertexFetch(2, 0, 95, 4, 0)})
                            .Jump(0)
                            .Exec(true, {ExportPosition(2)})
                            .Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("Forward jump") {
    const auto shader = Program(3)
                            .Exec(false, {VertexFetch(2, 0, 95, 4, 0)})
                            .Jump(2)
                            .Exec(true, {ExportPosition(2)})
                            .Analyze();
    CHECK(FetchedWithVertexIndex(*shader, 95));
  }
}

REX_TEST_CASE("A vertex fetch mini is filed under the constant of its vertex fetch full",
              "[gpu][xenos]") {
  SECTION("Same exec") {
    const auto shader = Program(1)
                            .Exec(true, {VertexFetch(1, 0, 95, 8, 0),
                                         VertexFetch(2, 0, 5, 0, 4, true), ExportPosition(1)})
                            .Analyze();
    REQUIRE(shader->GetVertexBinding(95));
    CHECK(shader->GetVertexBinding(95)->attributes.size() == 2);
    CHECK_FALSE(shader->GetVertexBinding(5));
    CHECK(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("Following unconditional exec with no label between") {
    const auto shader = Program(2)
                            .Exec(false, {VertexFetch(1, 0, 95, 8, 0)})
                            .Exec(true, {VertexFetch(2, 0, 5, 0, 4, true), ExportPosition(1)})
                            .Analyze();
    CHECK(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("A label before the mini") {
    const auto shader = Program(3)
                            .Exec(false, {VertexFetch(1, 0, 95, 8, 0)})
                            .Jump(2)
                            .Exec(true, {VertexFetch(2, 0, 5, 0, 4, true), ExportPosition(1)})
                            .Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("The full in a conditional exec") {
    const auto shader = Program(2)
                            .Exec(false, {VertexFetch(1, 0, 95, 8, 0)}, true)
                            .Exec(true, {VertexFetch(2, 0, 5, 0, 4, true), ExportPosition(1)})
                            .Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
  SECTION("A predicated full") {
    const auto shader = Program(1)
                            .Exec(true, {VertexFetch(1, 0, 95, 8, 0, false, 0, true),
                                         VertexFetch(2, 0, 5, 0, 4, true), ExportPosition(1)})
                            .Analyze();
    CHECK_FALSE(FetchedWithVertexIndex(*shader, 95));
  }
}

REX_TEST_CASE("The vertex index range of a draw follows the clamp registers", "[gpu][xenos]") {
  VertexIndexRange range;
  SECTION("Indexed draws use the clamp range") {
    REQUIRE(GetDrawVertexIndexRange(10, 20, 5, false, 100, range));
    CHECK(range.first == 10);
    CHECK(range.last == 20);
  }
  SECTION("No range for a minimum above the maximum") {
    CHECK_FALSE(GetDrawVertexIndexRange(21, 20, 0, false, 3, range));
  }
  SECTION("No range for a minimum outside 24 bits") {
    CHECK_FALSE(GetDrawVertexIndexRange(0x1000000, 0x1000001, 0, false, 3, range));
  }
  SECTION("A maximum outside 24 bits does not apply") {
    REQUIRE(GetDrawVertexIndexRange(0, 0xFFFFFFFF, 0, false, 3, range));
    CHECK(range.last == 0xFFFFFF);
  }
  SECTION("Auto indices are the offset to the offset plus count - 1, clamped") {
    REQUIRE(GetDrawVertexIndexRange(0, 0xFFFFFF, 10, true, 5, range));
    CHECK(range.first == 10);
    CHECK(range.last == 14);
    REQUIRE(GetDrawVertexIndexRange(12, 13, 10, true, 5, range));
    CHECK(range.first == 12);
    CHECK(range.last == 13);
    REQUIRE(GetDrawVertexIndexRange(20, 30, 10, true, 5, range));
    CHECK(range.first == 20);
    CHECK(range.last == 20);
  }
  SECTION("Auto indices that wrap use the clamp range") {
    REQUIRE(GetDrawVertexIndexRange(3, 0xFFFFF0, 0xFFFFFE, true, 4, range));
    CHECK(range.first == 3);
    CHECK(range.last == 0xFFFFF0);
  }
  SECTION("Only the lower 24 bits of the offset apply") {
    REQUIRE(GetDrawVertexIndexRange(0, 0xFFFFFF, 0xFF000002, true, 2, range));
    CHECK(range.first == 2);
    CHECK(range.last == 3);
  }
}

REX_TEST_CASE("A vertex fetch range is narrowed to the elements of the index range",
              "[gpu][xenos]") {
  constexpr u32 kStart = 0x10000;
  constexpr u32 kLength = 0x1000;
  u32 start = kStart;
  u32 length = kLength;
  SECTION("Two attributes of one stride") {
    const auto binding = MakeBinding({{4, 0}, {4, 1}});
    REQUIRE(NarrowVertexFetchRange(binding, {2, 5}, start, length));
    CHECK(start == kStart + 2 * 16);
    // The last element of the second attribute ends at word 5 * 4 + 1 + 4.
    CHECK(start + length == kStart + (5 * 4 + 1 + 4) * 4);
  }
  SECTION("An attribute not at the vertex index keeps the whole range") {
    auto binding = MakeBinding({{4, 0}, {4, 1}});
    binding.attributes[1].fetched_with_vertex_index = false;
    CHECK_FALSE(NarrowVertexFetchRange(binding, {2, 5}, start, length));
    CHECK(start == kStart);
    CHECK(length == kLength);
  }
  SECTION("A range covering the buffer is not narrowed") {
    const auto binding = MakeBinding({{4, 0}});
    CHECK_FALSE(NarrowVertexFetchRange(binding, {0, 0xFFFFFF}, start, length));
    CHECK(start == kStart);
    CHECK(length == kLength);
  }
  SECTION("Indices past the buffer give an empty range at its end") {
    const auto binding = MakeBinding({{4, 0}});
    REQUIRE(NarrowVertexFetchRange(binding, {0x1000, 0x2000}, start, length));
    CHECK(start == kStart + kLength);
    CHECK(length == 0);
  }
  SECTION("A negative offset is clamped to the buffer start") {
    const auto binding = MakeBinding({{2, -4}});
    REQUIRE(NarrowVertexFetchRange(binding, {1, 3}, start, length));
    CHECK(start == kStart);
    CHECK(start + length == kStart + (3 * 2 - 4 + 4) * 4);
  }
  SECTION("No attributes keep the whole range") {
    const auto binding = MakeBinding({});
    CHECK_FALSE(NarrowVertexFetchRange(binding, {2, 5}, start, length));
    CHECK(length == kLength);
  }
}

REX_TEST_CASE("A narrowed vertex fetch range holds every word the draw can fetch", "[gpu][xenos]") {
  constexpr u32 kStart = 0x20000;
  constexpr u32 kLength = 0x800;
  constexpr u32 kBufferWords = kLength / 4;
  for (u32 stride : {0u, 1u, 3u, 4u, 7u}) {
    for (i32 offset : {-3, 0, 2, 5}) {
      for (const VertexIndexRange& indices :
           {VertexIndexRange{0, 0}, VertexIndexRange{1, 9}, VertexIndexRange{30, 40},
            VertexIndexRange{100, 200}}) {
        const auto binding = MakeBinding({{stride, offset}, {stride, offset + 2}});
        u32 start = kStart;
        u32 length = kLength;
        NarrowVertexFetchRange(binding, indices, start, length);
        for (u32 index = indices.first; index <= indices.last; ++index) {
          for (const auto& attribute : binding.attributes) {
            for (i32 word = 0; word < 4; ++word) {
              const i64 element_word = i64{index} * attribute.fetch_instr.attributes.stride +
                                       attribute.fetch_instr.attributes.offset + word;
              if (element_word < 0 || element_word >= kBufferWords) {
                continue;
              }
              const u64 address = kStart + static_cast<u64>(element_word) * 4;
              INFO("stride " << stride << " offset " << offset << " index " << index);
              CHECK(address >= start);
              CHECK(address + 4 <= u64{start} + length);
            }
          }
        }
      }
    }
  }
}

REX_TEST_CASE("Narrowed vertex fetch constants are gathered again by the next draw",
              "[gpu][xenos]") {
  // vf95 at the vertex index, vf92 from r1.x.
  const auto shader =
      Program(1)
          .Exec(true, {VertexFetch(1, 0, 95, 4, 0), VertexFetch(2, 1, 92, 4, 0), ExportPosition(1)})
          .Analyze();
  std::array<rex::xenos::VertexFetch, rex::xenos::kVertexFetchConstantCount> fetches{};
  for (u32 i = 0; i < fetches.size(); ++i) {
    fetches[i].type = rex::xenos::FetchConstantType::kVertex;
    fetches[i].address = 0x1000 + i * 0x400;
    fetches[i].size = 0x400;
  }
  const auto get_fetch = [&fetches](u32 index) { return fetches[index]; };
  const u32(&bitmap)[3] = shader->GetConstantRegisterMap().vertex_fetch_bitmap;
  REQUIRE(bitmap[2] == ((u32{1} << (95 - 64)) | (u32{1} << (92 - 64))));

  u64 in_sync[2] = {};
  Ranges ranges;
  u64 gathered[2] = {};
  const VertexFetchRangeNarrower narrower(*shader, nullptr, {3, 7});
  REQUIRE(GatherVertexFetchRanges(bitmap, in_sync, false, get_fetch, narrower, ranges, gathered)
              .error == rex::gpu::VertexFetchGatherError::kNone);
  REQUIRE(ranges.size() == 2);
  // Gathered in index order: vf92 whole, then vf95 narrowed.
  CHECK(ranges[0] == std::pair<u32, u32>(fetches[92].address << 2, fetches[92].size << 2));
  CHECK(ranges[1] == std::pair<u32, u32>((fetches[95].address << 2) + 3 * 16, 5 * 16));
  CHECK(gathered[1] == (u64{1} << (92 - 64)));
  in_sync[0] |= gathered[0];
  in_sync[1] |= gathered[1];

  // The next draw with other indices requests its own elements of vf95 only.
  ranges.clear();
  const VertexFetchRangeNarrower next_narrower(*shader, nullptr, {20, 20});
  REQUIRE(
      GatherVertexFetchRanges(bitmap, in_sync, false, get_fetch, next_narrower, ranges, gathered)
          .error == rex::gpu::VertexFetchGatherError::kNone);
  REQUIRE(ranges.size() == 1);
  CHECK(ranges[0] == std::pair<u32, u32>((fetches[95].address << 2) + 20 * 16, 16));
  CHECK(gathered[1] == 0);
}

REX_TEST_CASE("Vertex fetch constants the pixel shader also fetches are not narrowed",
              "[gpu][xenos]") {
  const auto vertex_shader =
      Program(1).Exec(true, {VertexFetch(1, 0, 95, 4, 0), ExportPosition(1)}).Analyze();
  u32 start = 0x4000;
  u32 length = 0x1000;
  SECTION("Without a pixel shader") {
    const VertexFetchRangeNarrower narrower(*vertex_shader, nullptr, {1, 2});
    CHECK(narrower(95, start, length));
    CHECK(length == 2 * 16);
  }
  SECTION("With a pixel shader fetching the same constant") {
    const auto pixel_shader =
        Program(1).Exec(true, {VertexFetch(1, 0, 95, 4, 0), ExportPosition(1)}).Analyze();
    const VertexFetchRangeNarrower narrower(*vertex_shader, pixel_shader.get(), {1, 2});
    CHECK_FALSE(narrower(95, start, length));
    CHECK(length == 0x1000);
  }
  SECTION("A default narrower narrows nothing") {
    const VertexFetchRangeNarrower narrower;
    CHECK_FALSE(narrower(95, start, length));
    CHECK(length == 0x1000);
  }
}
