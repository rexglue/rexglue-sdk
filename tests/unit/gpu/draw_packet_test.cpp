/**
 * @file        tests/unit/gpu/draw_packet_test.cpp
 * @brief       Index sources of draw packets and frames with skipped draws.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <cstring>
#include <utility>
#include <vector>

#include <catch2/benchmark/catch_benchmark.hpp>

#include <rex/types.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "fake_title_context.h"
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"
#include "gpu_test_double.h"
#include "ucode_corpus.h"
#include "xenos/shader/shader.h"

namespace {

using rex::u32;
using rex::xenos::IndexFormat;
using rex::xenos::PrimitiveType;
using rex::xenos::SourceSelect;

constexpr u32 kPackets = 0x4000;

struct Draw {
  PrimitiveType type = PrimitiveType::kNone;
  u32 count = 0;
  bool indexed = false;
  IndexFormat format = IndexFormat::kInt16;
  std::vector<u32> immediate_indices;
};

/** A command processor with no worker that keeps its draws. */
class DrawCommandProcessor final : public rex::gpu::CommandProcessor {
 public:
  DrawCommandProcessor(rex::gpu::null::NullXenosGraphicsDriver& driver,
                       rex::test::FakeTitleContext& title)
      : CommandProcessor(&driver, rex::TitleInfo{}, title, title, title) {}

  using CommandProcessor::MarkFrameIncomplete;
  using CommandProcessor::MarkMemExportWritten;
  using CommandProcessor::memexport_ranges_;
  using CommandProcessor::RequestDrawMemory;
  using CommandProcessor::ShouldSkipIncompleteFrame;
  using CommandProcessor::WriteBackMemExport;

  void IssueSwap(u32, u32, u32) override {}

  std::vector<Draw> draws;

 protected:
  bool SetupContext() override { return true; }
  void ShutdownContext() override {}
  rex::gpu::Shader* LoadShader(rex::xenos::ShaderType, u32, const u32*, u32) override {
    return nullptr;
  }
  bool IssueDraw(PrimitiveType type, u32 count, IndexBuffer* index_buffer, bool) override {
    Draw& draw = draws.emplace_back(type, count, index_buffer != nullptr);
    if (index_buffer) {
      draw.format = index_buffer->format;
      draw.immediate_indices.assign(index_buffer->immediate_indices.begin(),
                                    index_buffer->immediate_indices.end());
    }
    return true;
  }
  bool IssueCopy() override { return true; }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }

  /** Runs the packets, then a register write, which needs every dword before it to be read. */
  std::vector<Draw> Run(std::vector<u32> packets) {
    constexpr u32 kEndMarker = 0x00C0FFEE;
    auto& memory = rex::test::GetTestMemory();
    rex::test::FakeTitleContext title(memory);
    rex::gpu::null::NullXenosGraphicsDriver driver;
    DrawCommandProcessor cp(driver, title);
    packets.push_back(std::to_underlying(rex::xenos::Register::VGT_INDX_OFFSET));
    packets.push_back(kEndMarker);
    for (u32 i = 0; i < packets.size(); ++i) {
      *memory.TranslatePhysical<be_u32*>(kPackets + i * 4) = packets[i];
    }
    cp.ExecutePacket(kPackets, static_cast<u32>(packets.size()));
    CHECK((*driver.GetRegisterFile())[rex::xenos::Register::VGT_INDX_OFFSET] == kEndMarker);
    return cp.draws;
  }
};

u32 Initiator(PrimitiveType type, SourceSelect source, IndexFormat format, u32 count) {
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = type;
  initiator.source_select = source;
  initiator.index_size = format;
  initiator.num_indices = count;
  return initiator.value;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Draw packets pass on their immediate indices", "[gpu]") {
  const std::vector<Draw> draws = Run({
      // The indices 1, 2, 3, 4 and 5, then padding.
      rex::xenos::BuildPacketType3(rex::xenos::PM4_DRAW_INDX_2, 4),
      Initiator(PrimitiveType::kTriangleStrip, SourceSelect::kImmediate, IndexFormat::kInt16, 5),
      0x00020001,
      0x00040003,
      0x00000005,
      // After the visibility query token.
      rex::xenos::BuildPacketType3(rex::xenos::PM4_DRAW_INDX, 4),
      0,
      Initiator(PrimitiveType::kLineList, SourceSelect::kImmediate, IndexFormat::kInt32, 2),
      0x00012345,
      0x00FFFFFF,
      rex::xenos::BuildPacketType3(rex::xenos::PM4_DRAW_INDX_2, 1),
      Initiator(PrimitiveType::kPointList, SourceSelect::kAutoIndex, IndexFormat::kInt16, 3),
  });
  REQUIRE(draws.size() == 3);
  CHECK(draws[0].type == PrimitiveType::kTriangleStrip);
  CHECK(draws[0].count == 5);
  CHECK(draws[0].indexed);
  CHECK(draws[0].format == IndexFormat::kInt16);
  CHECK(draws[0].immediate_indices == std::vector<u32>{0x00020001, 0x00040003, 0x00000005});
  CHECK(draws[1].type == PrimitiveType::kLineList);
  CHECK(draws[1].count == 2);
  CHECK(draws[1].format == IndexFormat::kInt32);
  CHECK(draws[1].immediate_indices == std::vector<u32>{0x00012345, 0x00FFFFFF});
  CHECK(draws[2].type == PrimitiveType::kPointList);
  CHECK_FALSE(draws[2].indexed);
}

REX_TEST_CASE_METHOD(Fixture, "A frame with a draw skipped for its pipeline is not presented",
                     "[gpu]") {
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::null::NullXenosGraphicsDriver driver;
  DrawCommandProcessor cp(driver, title);
  CHECK_FALSE(cp.ShouldSkipIncompleteFrame());
  cp.MarkFrameIncomplete();
  CHECK(cp.ShouldSkipIncompleteFrame());
  REQUIRE(driver.async_skip_incomplete_frames.Set(false));
  CHECK_FALSE(cp.ShouldSkipIncompleteFrame());
}

REX_TEST_CASE_METHOD(Fixture, "A memexport draw requests its streams and marks them written",
                     "[gpu]") {
  constexpr u32 kStreamBaseDwords = 0x00100000 >> 2;
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::null::NullXenosGraphicsDriver driver;
  DrawCommandProcessor cp(driver, title);
  rex::xenos::RegisterFile& regs = *driver.GetRegisterFile();
  for (const u32 float_constant : {5u, 6u}) {
    const u32 first =
        std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_000_X) + 4 * float_constant;
    regs[first] = (u32{1} << 30) | kStreamBaseDwords;
    regs[first + 1] = 0x4B000000;
    regs[first + 2] =
        (u32{0x4B0} << 20) | (std::to_underlying(rex::xenos::ColorFormat::k_8_8_8_8) << 8);
    regs[first + 3] = (u32{0x96} << 23) | 64;
  }
  const std::vector<u32> ucode =
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant, false);
  rex::gpu::Shader shader(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                          std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, {});

  rex::test::TestSharedMemory shared(title);
  bool whole_memory = true;
  REQUIRE(cp.RequestDrawMemory(shared, shader, nullptr, whole_memory));
  CHECK_FALSE(whole_memory);
  REQUIRE_FALSE(cp.memexport_ranges_.empty());
  CHECK(shared.uploads == 1);

  // Memory an export wrote is valid, so nothing uploads over it.
  rex::test::TestSharedMemory written(title);
  cp.MarkMemExportWritten(written, false);
  REQUIRE(written.RequestRange(cp.memexport_ranges_[0].base_address_dwords << 2,
                               cp.memexport_ranges_[0].size_bytes));
  CHECK(written.uploads == 0);

  std::vector<rex::u8> exported(cp.memexport_ranges_[0].size_bytes * cp.memexport_ranges_.size());
  for (size_t i = 0; i < exported.size(); ++i) {
    exported[i] = static_cast<rex::u8>(i + 1);
  }
  cp.WriteBackMemExport(nullptr, exported.data());
  CHECK(std::memcmp(rex::test::GetTestMemory().TranslatePhysical<rex::u8*>(
                        cp.memexport_ranges_[0].base_address_dwords << 2),
                    exported.data(), cp.memexport_ranges_[0].size_bytes) == 0);

  BENCHMARK("the memory request of a memexport draw") {
    return cp.RequestDrawMemory(shared, shader, nullptr, whole_memory);
  };
}
