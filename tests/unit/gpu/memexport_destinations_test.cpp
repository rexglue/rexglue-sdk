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

#include <algorithm>
#include <bit>
#include <iterator>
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
#include "shader_translate_fixture.h"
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

std::unique_ptr<rex::gpu::Shader> AnalyzedMemExportShader(rex::test::SecondMemExportStream second,
                                                          bool pixel = false) {
  const std::vector<u32> ucode = rex::test::BuildMemExportVertexUcode(second, pixel);
  auto shader = std::make_unique<rex::gpu::Shader>(
      pixel ? rex::xenos::ShaderType::kPixel : rex::xenos::ShaderType::kVertex, 1, ucode.data(),
      ucode.size(), std::endian::native);
  rex::string::StringBuffer disasm;
  shader->AnalyzeUcode(disasm, {});
  return shader;
}

}  // namespace

REX_TEST_CASE("Earlier eM writes reach every branch of a shader", "[gpu][memexport]") {
  namespace detail = rex::test::ucode_corpus_detail;
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  using Export = rex::xenos::ucode::ExportRegister;
  constexpr u32 kJump = std::to_underlying(Opcode::kCondJmp) << 12;
  constexpr u32 kUnconditional = u32{1} << 13;
  constexpr u32 kFirst = 5;
  std::vector<u32> ucode(size_t{kFirst + 2} * 3);
  // Jumps 1 and 2 may go to 8 and 6, and 3 always goes to 6, where the shader ends.
  detail::WriteExec(ucode, 0, false, kFirst, 1, 0);
  detail::WriteControlFlow(ucode, 1, 8, kJump);
  detail::WriteControlFlow(ucode, 2, 6, kJump);
  detail::WriteControlFlow(ucode, 3, 6 | kUnconditional, kJump);
  detail::WriteExec(ucode, 6, true, kFirst + 1, 1, 0);
  detail::WriteExec(ucode, 8, false, kFirst, 1, 0);
  detail::WriteExec(ucode, 9, true, kFirst + 1, 1, 0);
  const detail::Instruction instructions[] = {
      detail::Export(std::to_underlying(Export::kExportData0), 1),
      detail::Export(std::to_underlying(Export::kVSPosition), 0),
  };
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(kFirst + i) * 3);
  }
  rex::gpu::Shader shader(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                          std::endian::native);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm, {});
  const auto& states = shader.GetControlFlowMemExportState();
  REQUIRE(states.size() == 10);
  CHECK(states[0].em_potentially_written_before == 0);
  CHECK(states[4].em_potentially_written_before == 0);
  CHECK(states[6].em_potentially_written_before == 1);
  CHECK(states[8].em_potentially_written_before == 1);
  CHECK(states[9].em_potentially_written_before == 1);
}

REX_TEST_CASE("A memexport stream is written when the host shader address checks pass",
              "[gpu][memexport]") {
  CHECK(draw_state::IsMemExportStreamWritten(MakeStream(ColorFormat::k_8_8_8_8)));
  CHECK(draw_state::IsMemExportStreamWritten(MakeStream(ColorFormat::k_32_32_32_32_FLOAT)));
  // The unused format bits below the Z marker are not checked.
  MemExportStream unused_bits = MakeStream(ColorFormat::k_8_8_8_8);
  unused_bits.dword_2 |= (u32{0b11111} << 3) | (u32{0b11} << 14);
  CHECK(draw_state::IsMemExportStreamWritten(unused_bits));
  // Y holds the index the shader adds at run time, so it is not checked.
  MemExportStream any_y = MakeStream(ColorFormat::k_8_8_8_8);
  any_y.dword_1 = 0;
  CHECK(draw_state::IsMemExportStreamWritten(any_y));
}

REX_TEST_CASE("The host shader eA checks accept a stream constant plus an index",
              "[gpu][memexport]") {
  using rex::xenos::kMemExportAddressCheckShifts;
  using rex::xenos::kMemExportAddressCheckValues;
  const MemExportStream stream = MakeStream(ColorFormat::k_32_32_32_32_FLOAT, 0x3FFFFFFF, 0x7FFFFF);
  auto passes = [](u32 component, u32 value) {
    return (value >> kMemExportAddressCheckShifts[component]) ==
           kMemExportAddressCheckValues[component];
  };
  CHECK(passes(0, stream.dword_0));
  CHECK(passes(2, stream.dword_2));
  CHECK(passes(3, stream.dword_3));
  // Y is 2^23 plus the element index, valid until the index leaves the mantissa.
  CHECK(passes(1, stream.dword_1));
  CHECK(passes(1, stream.dword_1 + 0x7FFFFF));
  CHECK_FALSE(passes(1, stream.dword_1 + 0x800000));
  CHECK_FALSE(passes(1, stream.dword_1 | 0x80000000));
  // The Z marker is the whole 0x4B0 field of the constant.
  CHECK(stream.const_0x4b0 == kMemExportAddressCheckValues[2]);
  CHECK(32 - kMemExportAddressCheckShifts[2] == 12);
}

REX_TEST_CASE("A memexport stream the host shader drops is not written", "[gpu][memexport]") {
  MemExportStream bad_x = MakeStream(ColorFormat::k_8_8_8_8);
  bad_x.dword_0 &= ~(u32{3} << 30);
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(bad_x));
  MemExportStream bad_z = MakeStream(ColorFormat::k_8_8_8_8);
  bad_z.dword_2 ^= u32{1} << 23;
  CHECK_FALSE(draw_state::IsMemExportStreamWritten(bad_z));
  // The shaders check all 12 bits of 0x4B0, the low 3 included.
  for (u32 bit = 20; bit < 23; ++bit) {
    MemExportStream low_marker_bit = MakeStream(ColorFormat::k_8_8_8_8);
    low_marker_bit.dword_2 |= u32{1} << bit;
    CHECK_FALSE(draw_state::IsMemExportStreamWritten(low_marker_bit));
  }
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

  SECTION("low marker bits in Z add no range") {
    MemExportStream stream = MakeStream(ColorFormat::k_16_16_16_16, kBaseDwords + 0x400);
    stream.dword_2 |= u32{1} << 21;
    WriteStream(*regs, 6, stream);
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    CHECK(ranges.empty());
    // With a zero multiplier the shader sees the same Z and skips the stream too.
    CHECK(draw_state::AreMemExportRangesComplete(*regs, *shader));
  }
}

REX_TEST_CASE("Memexport ranges mask the stream base to physical memory", "[gpu][memexport]") {
  const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant);
  REQUIRE(shader->GetMemExportStreamConstants().size() == 2);
  auto regs = std::make_unique<RegisterFile>();
  // 0xC0004000 in dwords, which mirrors physical 0x4000.
  constexpr u32 kMirrorDwords = (0xC0000000u >> 2) | kBaseDwords;

  SECTION("a stream in a mirror adds the physical range") {
    WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8, kMirrorDwords));
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges[0].base_address_dwords == kBaseDwords);
    CHECK(ranges[0].size_bytes == kIndexCount * 4);
  }

  SECTION("a stream and its mirror share one range") {
    WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords));
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_16_16_16_16, kMirrorDwords));
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges[0].base_address_dwords == kBaseDwords);
    CHECK(ranges[0].size_bytes == kIndexCount * 8);
  }
}

REX_TEST_CASE("Memexport ranges read the float constant bank the host shaders use",
              "[gpu][memexport]") {
  auto regs = std::make_unique<RegisterFile>();
  // SQ_PS_CONST of 0, which the drivers accept, still uploads pixel constants from c256.
  (*regs)[std::to_underlying(rex::xenos::Register::SQ_VS_CONST)] = 0;
  (*regs)[std::to_underlying(rex::xenos::Register::SQ_PS_CONST)] = 0;
  WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8));
  WriteStream(*regs, 256 + 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords + 0x400));

  SECTION("a pixel shader reads c256 up") {
    const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant, true);
    REQUIRE(shader->GetType() == rex::xenos::ShaderType::kPixel);
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges[0].base_address_dwords == kBaseDwords + 0x400);
  }

  SECTION("a vertex shader reads c0 up") {
    (*regs)[std::to_underlying(rex::xenos::Register::SQ_VS_CONST)] = 0x000FF100;
    const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant);
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges[0].base_address_dwords == kBaseDwords);
  }
}

REX_TEST_CASE("Memexport destinations are known, none or unknown", "[gpu][memexport]") {
  using draw_state::MemExportDestinations;
  CHECK(draw_state::ClassifyMemExportDestinations(false, 0, true) == MemExportDestinations::kNone);
  CHECK(draw_state::ClassifyMemExportDestinations(false, 2, true) == MemExportDestinations::kKnown);
  CHECK(draw_state::ClassifyMemExportDestinations(true, 0, true) ==
        MemExportDestinations::kUnknown);
  CHECK(draw_state::ClassifyMemExportDestinations(true, 2, true) ==
        MemExportDestinations::kUnknown);
  CHECK(draw_state::ClassifyMemExportDestinations(false, 0, false) ==
        MemExportDestinations::kUnknown);
  CHECK(draw_state::ClassifyMemExportDestinations(false, 2, false) ==
        MemExportDestinations::kUnknown);
  CHECK_FALSE(draw_state::IsMemExportWholeMemory(MemExportDestinations::kNone));
  CHECK_FALSE(draw_state::IsMemExportWholeMemory(MemExportDestinations::kKnown));
  CHECK(draw_state::IsMemExportWholeMemory(MemExportDestinations::kUnknown));
}

REX_TEST_CASE("Mixed known and unknown memexport streams take the whole memory",
              "[gpu][memexport]") {
  const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kAddressRelative);
  REQUIRE(shader->HasUnknownMemExportStream());
  auto regs = std::make_unique<RegisterFile>();
  WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8));
  std::vector<draw_state::MemExportRange> ranges;
  draw_state::AddMemExportRanges(*regs, *shader, ranges);
  // The known stream alone would cover only its own range.
  REQUIRE(ranges.size() == 1);
  const auto destinations = draw_state::ClassifyMemExportDestinations(
      shader->HasUnknownMemExportStream(), ranges.size(),
      draw_state::AreMemExportRangesComplete(*regs, *shader));
  CHECK(destinations == draw_state::MemExportDestinations::kUnknown);
  CHECK(draw_state::IsMemExportWholeMemory(destinations));
}

REX_TEST_CASE("Memexport ranges are complete only when the eA markers come from the streams",
              "[gpu][memexport]") {
  auto regs = std::make_unique<RegisterFile>();
  const auto set_float = [&regs](u32 constant, u32 component, float value) {
    (*regs)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + 4 * constant +
            component] = std::bit_cast<u32>(value);
  };

  SECTION("a const0100 multiplier keeps an empty range set exact") {
    const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant);
    REQUIRE_FALSE(shader->HasUnknownMemExportMultiplier());
    REQUIRE(shader->GetMemExportMultiplierConstants().contains(0));
    set_float(0, 1, 1.0f);
    set_float(0, 3, -0.0f);
    CHECK(draw_state::AreMemExportRangesComplete(*regs, *shader));
  }

  SECTION("a multiplier adding to X may reach a stream the CPU skipped") {
    const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant);
    set_float(0, 0, 1.0f);
    CHECK_FALSE(draw_state::AreMemExportRangesComplete(*regs, *shader));
    std::vector<draw_state::MemExportRange> ranges;
    draw_state::AddMemExportRanges(*regs, *shader, ranges);
    CHECK(draw_state::IsMemExportWholeMemory(draw_state::ClassifyMemExportDestinations(
        false, ranges.size(), draw_state::AreMemExportRangesComplete(*regs, *shader))));
    // With every stream valid the CPU sees them all.
    WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8));
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords + 0x400));
    CHECK(draw_state::AreMemExportRangesComplete(*regs, *shader));
  }

  SECTION("a register multiplier is complete only with every stream valid") {
    const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kTempMultiplier);
    REQUIRE(shader->HasUnknownMemExportMultiplier());
    WriteStream(*regs, 5, MakeStream(ColorFormat::k_8_8_8_8));
    CHECK_FALSE(draw_state::AreMemExportRangesComplete(*regs, *shader));
    WriteStream(*regs, 6, MakeStream(ColorFormat::k_8_8_8_8, kBaseDwords + 0x400));
    CHECK(draw_state::AreMemExportRangesComplete(*regs, *shader));
  }

  SECTION("a pixel shader multiplier is read from c256 up") {
    const auto shader = AnalyzedMemExportShader(rex::test::SecondMemExportStream::kConstant, true);
    set_float(0, 0, 1.0f);
    CHECK(draw_state::AreMemExportRangesComplete(*regs, *shader));
    set_float(256, 2, 2.0f);
    CHECK_FALSE(draw_state::AreMemExportRangesComplete(*regs, *shader));
  }
}

REX_TEST_CASE("The SPIR-V translator stores an unknown eA only when asked", "[gpu][memexport]") {
  using rex::test::SecondMemExportStream;
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  auto translate = [&](SecondMemExportStream second, bool unknown_written) {
    const std::vector<u32> ucode = rex::test::BuildMemExportVertexUcode(second);
    rex::test::PreparedSPIRV prepared(ucode, options);
    auto translator = rex::test::PreparedSPIRV::MakeTranslator(options);
    translator->SetUnknownMemExportStreamsWritten(unknown_written);
    REQUIRE(prepared.Translate(*translator));
    REQUIRE(prepared.GetTranslation().IsValid());
    return prepared.Words();
  };
  CHECK(translate(SecondMemExportStream::kConstant, false) ==
        translate(SecondMemExportStream::kConstant, true));
  const std::vector<u32> dropped = translate(SecondMemExportStream::kAddressRelative, false);
  const std::vector<u32> stored = translate(SecondMemExportStream::kAddressRelative, true);
  CHECK(stored != dropped);
  CHECK(stored.size() > dropped.size());
}

REX_TEST_CASE("A scalar eA write is an unknown stream stored with the setting",
              "[gpu][memexport]") {
  using rex::test::SecondMemExportStream;
  REQUIRE(AnalyzedMemExportShader(SecondMemExportStream::kScalarW)->HasUnknownMemExportStream());
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  // Counts OpStore, as the scalar W is one more store to eA.
  auto count_stores = [&](SecondMemExportStream second, bool unknown_written) {
    const std::vector<u32> ucode = rex::test::BuildMemExportVertexUcode(second);
    rex::test::PreparedSPIRV prepared(ucode, options);
    auto translator = rex::test::PreparedSPIRV::MakeTranslator(options);
    translator->SetUnknownMemExportStreamsWritten(unknown_written);
    REQUIRE(prepared.Translate(*translator));
    REQUIRE(prepared.GetTranslation().IsValid());
    const std::vector<u32> words = prepared.Words();
    constexpr u32 kOpStore = 62;
    u32 stores = 0;
    for (size_t i = 5; i < words.size();) {
      const u32 word_count = words[i] >> 16;
      REQUIRE(word_count);
      stores += (words[i] & 0xFFFF) == kOpStore;
      i += word_count;
    }
    return stores;
  };
  CHECK(count_stores(SecondMemExportStream::kScalarW, true) >
        count_stores(SecondMemExportStream::kVectorXYZ, true));
  CHECK(count_stores(SecondMemExportStream::kScalarW, false) ==
        count_stores(SecondMemExportStream::kVectorXYZ, false));
}

REX_TEST_CASE("Byte ranges overlap with addresses wrapping at the buffer size",
              "[gpu][memexport]") {
  constexpr u32 kSize = 0x1000;
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x100, 0x10, 0x108, 0x10, kSize));
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x108, 0x10, 0x100, 0x10, kSize));
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x100, 0x100, 0x140, 0x10, kSize));
  // Adjacent ranges do not overlap.
  CHECK_FALSE(draw_state::DoWrappedByteRangesOverlap(0x100, 0x10, 0x110, 0x10, kSize));
  CHECK_FALSE(draw_state::DoWrappedByteRangesOverlap(0x110, 0x10, 0x100, 0x10, kSize));
  // Empty ranges overlap nothing.
  CHECK_FALSE(draw_state::DoWrappedByteRangesOverlap(0x100, 0, 0x100, 0x10, kSize));
  CHECK_FALSE(draw_state::DoWrappedByteRangesOverlap(0x100, 0x10, 0x100, 0, kSize));
  // A range past the end wraps to the start, from either side.
  CHECK(draw_state::DoWrappedByteRangesOverlap(0xFF0, 0x20, 0x8, 0x4, kSize));
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x8, 0x4, 0xFF0, 0x20, kSize));
  CHECK_FALSE(draw_state::DoWrappedByteRangesOverlap(0xFF0, 0x20, 0x10, 0x4, kSize));
  // Addresses above the buffer size are taken modulo it.
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x3100, 0x10, 0x100, 0x10, kSize));
  CHECK_FALSE(draw_state::DoWrappedByteRangesOverlap(0x3100, 0x10, 0x200, 0x10, kSize));
  // A range as large as the buffer covers all of it.
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x0, kSize, 0x800, 0x4, kSize));
  CHECK(draw_state::DoWrappedByteRangesOverlap(0x800, 0x4, 0x10, kSize, kSize));
}

REX_TEST_CASE("Memexporting draws copy guest indices only when an export may write them",
              "[gpu][memexport]") {
  constexpr u32 kSize = u32{1} << 29;
  const std::vector<draw_state::MemExportRange> ranges = {
      draw_state::MemExportRange(0x1000, 0x400), draw_state::MemExportRange(0x2000, 0x100)};
  // The export ranges are 0x4000 to 0x4400 and 0x8000 to 0x8100 in bytes.
  CHECK_FALSE(draw_state::IsMemExportIndexSnapshotNeeded(0x5000, 0x200, false, ranges, kSize));
  CHECK_FALSE(draw_state::IsMemExportIndexSnapshotNeeded(0x4400, 0x200, false, ranges, kSize));
  CHECK_FALSE(draw_state::IsMemExportIndexSnapshotNeeded(0x3E00, 0x200, false, ranges, kSize));
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x3E00, 0x202, false, ranges, kSize));
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x43FE, 0x2, false, ranges, kSize));
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x80F0, 0x20, false, ranges, kSize));
  // An index range spanning a whole export range overlaps it.
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x7000, 0x2000, false, ranges, kSize));
  // Exports that may write anywhere need the copy, and no indices need none.
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x5000, 0x200, true, ranges, kSize));
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x5000, 0x200, true, {}, kSize));
  CHECK_FALSE(draw_state::IsMemExportIndexSnapshotNeeded(0x4000, 0, true, ranges, kSize));
  CHECK_FALSE(draw_state::IsMemExportIndexSnapshotNeeded(0x4000, 0x200, false, {}, kSize));
  // An export base in a mirror of physical memory still aliases the indices.
  const std::vector<draw_state::MemExportRange> mirrored = {
      draw_state::MemExportRange((u32{0xA0000000} >> 2) | 0x1000, 0x400)};
  CHECK(draw_state::IsMemExportIndexSnapshotNeeded(0x4100, 0x20, false, mirrored, kSize));
  CHECK_FALSE(draw_state::IsMemExportIndexSnapshotNeeded(0x5000, 0x20, false, mirrored, kSize));
}

REX_TEST_CASE("A memexporting shader selects synchronous pipeline creation with the setting",
              "[gpu][memexport]") {
  using rex::test::SecondMemExportStream;
  const auto analyzed = [](rex::xenos::ShaderType type, const std::vector<u32>& ucode) {
    auto shader = std::make_unique<rex::gpu::Shader>(type, 2, ucode.data(), ucode.size(),
                                                     std::endian::native);
    rex::string::StringBuffer disasm;
    shader->AnalyzeUcode(disasm, {});
    return shader;
  };
  const auto plain_vertex =
      analyzed(rex::xenos::ShaderType::kVertex, rex::test::BuildVertexUcode(2, 1));
  const auto plain_pixel =
      analyzed(rex::xenos::ShaderType::kPixel, rex::test::BuildTrivialPixelUcode());
  const auto export_vertex = AnalyzedMemExportShader(SecondMemExportStream::kConstant);
  const auto export_pixel = AnalyzedMemExportShader(SecondMemExportStream::kConstant, true);
  REQUIRE_FALSE(plain_vertex->GetMemExportEMWritten());
  REQUIRE_FALSE(plain_pixel->GetMemExportEMWritten());
  REQUIRE(export_vertex->GetMemExportEMWritten());
  REQUIRE(export_pixel->GetMemExportEMWritten());

  // Off keeps every pipeline async.
  CHECK(draw_state::IsAsyncPipelineCreationAllowed(*export_vertex, export_pixel.get(), false));
  CHECK(draw_state::IsAsyncPipelineCreationAllowed(*plain_vertex, export_pixel.get(), false));
  // On, either stage exporting creates the pipeline at the draw.
  CHECK(draw_state::IsAsyncPipelineCreationAllowed(*plain_vertex, plain_pixel.get(), true));
  CHECK(draw_state::IsAsyncPipelineCreationAllowed(*plain_vertex, nullptr, true));
  CHECK_FALSE(draw_state::IsAsyncPipelineCreationAllowed(*export_vertex, plain_pixel.get(), true));
  CHECK_FALSE(draw_state::IsAsyncPipelineCreationAllowed(*export_vertex, nullptr, true));
  CHECK_FALSE(draw_state::IsAsyncPipelineCreationAllowed(*plain_vertex, export_pixel.get(), true));
}

REX_TEST_CASE("A pipeline without a pixel shader is created asynchronously only with the setting",
              "[gpu][memexport]") {
  using rex::test::SecondMemExportStream;
  const std::vector<u32> plain_vertex_ucode = rex::test::BuildVertexUcode(2, 1);
  const std::vector<u32> plain_pixel_ucode = rex::test::BuildTrivialPixelUcode();
  rex::gpu::Shader plain_vertex(rex::xenos::ShaderType::kVertex, 2, plain_vertex_ucode.data(),
                                plain_vertex_ucode.size(), std::endian::native);
  rex::gpu::Shader plain_pixel(rex::xenos::ShaderType::kPixel, 3, plain_pixel_ucode.data(),
                               plain_pixel_ucode.size(), std::endian::native);
  rex::string::StringBuffer disasm;
  plain_vertex.AnalyzeUcode(disasm, {});
  plain_pixel.AnalyzeUcode(disasm, {});
  const auto export_vertex = AnalyzedMemExportShader(SecondMemExportStream::kConstant);
  const auto export_pixel = AnalyzedMemExportShader(SecondMemExportStream::kConstant, true);
  REQUIRE(export_vertex->GetMemExportEMWritten());

  // A pixel shader allows it whatever the setting, and memexport is left to the sync setting.
  for (const bool vertex_only : {false, true}) {
    CAPTURE(vertex_only);
    CHECK(draw_state::AreAsyncPipelineShadersAllowed(plain_vertex, &plain_pixel, vertex_only));
    CHECK(draw_state::AreAsyncPipelineShadersAllowed(*export_vertex, &plain_pixel, vertex_only));
    CHECK(
        draw_state::AreAsyncPipelineShadersAllowed(plain_vertex, export_pixel.get(), vertex_only));
  }
  // Without one only with the setting, and never with a memexporting vertex shader.
  CHECK_FALSE(draw_state::AreAsyncPipelineShadersAllowed(plain_vertex, nullptr, false));
  CHECK(draw_state::AreAsyncPipelineShadersAllowed(plain_vertex, nullptr, true));
  CHECK_FALSE(draw_state::AreAsyncPipelineShadersAllowed(*export_vertex, nullptr, false));
  CHECK_FALSE(draw_state::AreAsyncPipelineShadersAllowed(*export_vertex, nullptr, true));
}
