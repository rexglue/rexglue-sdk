/**
 * @file        tests/unit/gpu/memexport_destinations_test.cpp
 * @brief       Memory export stream validation and the destinations of a memexporting draw.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::xenos::ColorFormat;
using rex::xenos::MemExportStream;
using rex::xenos::RegisterFile;
namespace draw_state = rex::gpu::draw_state;

constexpr u32 kBaseDwords = 0x1000;
constexpr u32 kIndexCount = 64;

/** A stream constant as GPU_SET_MEMEXPORT_STREAM_CONSTANT builds it. */
MemExportStream MakeStream(ColorFormat format, u32 base_dwords = kBaseDwords,
                           u32 index_count = kIndexCount) {
  MemExportStream stream{};
  stream.dword_0 = (u32{1} << 30) | base_dwords;
  stream.dword_1 = 0x4B000000;
  stream.dword_2 = (u32{0x4B0} << 20) | (std::to_underlying(format) << 8);
  stream.dword_3 = (u32{0x96} << 23) | index_count;
  return stream;
}

void WriteStream(RegisterFile& regs, u32 float_constant, const MemExportStream& stream) {
  const u32 first =
      std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + 4 * float_constant;
  regs[first] = stream.dword_0;
  regs[first + 1] = stream.dword_1;
  regs[first + 2] = stream.dword_2;
  regs[first + 3] = stream.dword_3;
}

std::unique_ptr<rex::gpu::Shader> AnalyzedMemExportShader(rex::test::SecondMemExportStream second) {
  const std::vector<u32> ucode = rex::test::BuildMemExportVertexUcode(second);
  auto shader = std::make_unique<rex::gpu::Shader>(rex::xenos::ShaderType::kVertex, 1, ucode.data(),
                                                   ucode.size(), std::endian::native);
  rex::string::StringBuffer disasm;
  shader->AnalyzeUcode(disasm, {});
  return shader;
}

}  // namespace

REX_TEST_CASE("A memexport stream is written when the host shader address checks pass",
              "[gpu][memexport]") {
  CHECK(draw_state::IsMemExportStreamWritten(MakeStream(ColorFormat::k_8_8_8_8)));
  CHECK(draw_state::IsMemExportStreamWritten(MakeStream(ColorFormat::k_32_32_32_32_FLOAT)));
  // The shaders check only the exponent of Z, so the low 3 bits of 0x4B0 do not matter.
  MemExportStream low_marker_bits = MakeStream(ColorFormat::k_8_8_8_8);
  low_marker_bits.dword_2 |= u32{0b111} << 20;
  CHECK(draw_state::IsMemExportStreamWritten(low_marker_bits));
  // Y holds the index the shader adds at run time, so it is not checked.
  MemExportStream any_y = MakeStream(ColorFormat::k_8_8_8_8);
  any_y.dword_1 = 0;
  CHECK(draw_state::IsMemExportStreamWritten(any_y));
}

REX_TEST_CASE("A memexport stream the host shader drops is not written", "[gpu][memexport]") {
  MemExportStream bad_x = MakeStream(ColorFormat::k_8_8_8_8);
  bad_x.dword_0 &= ~(u32{3} << 30);
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(bad_x));
  MemExportStream bad_z = MakeStream(ColorFormat::k_8_8_8_8);
  bad_z.dword_2 ^= u32{1} << 23;
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(bad_z));
  MemExportStream bad_w = MakeStream(ColorFormat::k_8_8_8_8);
  bad_w.dword_3 ^= u32{1} << 23;
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(bad_w));
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(MakeStream(ColorFormat::k_8_8_8_8, 0x1000, 0)));
  // 18 is DXT1 as a texture format, which no memexport format case handles.
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(MakeStream(static_cast<ColorFormat>(18))));
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(MemExportStream{}));
}

REX_TEST_CASE("Memexport ranges follow the streams the host shader writes", "[gpu][memexport]") {
  const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant);
  REQUIRE(shader->GetMemExportStreamConstants().size() == 2);
  auto regs = std::make_unique<RegisterFile>();

  SECTION("an unset stream constant adds nothing") {
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    CHECK(ranges.empty());
  }

  SECTION("a valid stream adds its range") {
    WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8));
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges[0].base_address_dwords == kBaseDwords);
    CHECK(ranges[0].size_bytes == kIndexCount * 4);
  }

  SECTION("low marker bits in Z still add the range") {
    MemExportStream stream = MakeStream(ColorFormat::k_16_16_16_16, kBaseDwords + 0x400);
    stream.dword_2 |= u32{1} << 21;
    WriteStream(*regs, 6, stream);
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges[0].base_address_dwords == kBaseDwords + 0x400);
    CHECK(ranges[0].size_bytes == kIndexCount * 8);
  }
}
