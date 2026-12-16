/**
 * @file        tests/unit/gpu/immediate_index_draw_test.cpp
 * @brief       Draw packets with their vertex indices in the packet.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <optional>
#include <utility>
#include <vector>

#include <rex/xenos/packet.h>
#include <rex/xenos/register.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"

namespace {

using rex::u32;

/** A command processor with no worker that keeps the index buffer of the last draw. */
class DrawRecordingCommandProcessor final : public rex::gpu::CommandProcessor {
 public:
  DrawRecordingCommandProcessor(rex::gpu::null::NullXenosGraphicsDriver& driver,
                                rex::test::FakeTitleContext& title)
      : CommandProcessor(&driver, rex::TitleInfo{}, title, title, title) {}

  void IssueSwap(const rex::gpu::SwapRequest&) override {}

  struct Draw {
    u32 index_count = 0;
    std::optional<IndexBuffer> index_buffer;
    rex::xenos::reg::VGT_DRAW_INITIATOR initiator = {};
    u32 dma_base = 0;
    rex::xenos::reg::VGT_DMA_SIZE dma_size = {};
  };
  u32 GetRegister(rex::xenos::Register index) const { return (*register_file_)[index]; }
  std::vector<Draw> draws;

 protected:
  bool SetupContext() override { return true; }
  void ShutdownContext() override {}
  rex::gpu::Shader* LoadShader(rex::xenos::ShaderType, u32, const u32*, u32) override {
    return nullptr;
  }
  bool IssueDraw(rex::xenos::PrimitiveType, u32 index_count, IndexBuffer* index_buffer,
                 bool) override {
    Draw& draw = draws.emplace_back();
    draw.index_count = index_count;
    draw.initiator.value = GetRegister(rex::xenos::Register::VGT_DRAW_INITIATOR);
    draw.dma_base = GetRegister(rex::xenos::Register::VGT_DMA_BASE);
    draw.dma_size.value = GetRegister(rex::xenos::Register::VGT_DMA_SIZE);
    if (index_buffer) {
      draw.index_buffer = *index_buffer;
    }
    return true;
  }
  bool IssueCopy() override { return true; }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

/** A DRAW_INDX_2 of a triangle list with its indices after the initiator. */
std::vector<u32> ImmediateDraw(rex::xenos::IndexFormat format, u32 index_count,
                               const std::vector<u32>& index_dwords) {
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kTriangleList;
  initiator.source_select = rex::xenos::SourceSelect::kImmediate;
  initiator.index_size = format;
  initiator.num_indices = index_count;
  std::vector<u32> packet = {
      rex::xenos::BuildPacketType3(rex::xenos::PM4_DRAW_INDX_2,
                                   static_cast<rex::u16>(1 + index_dwords.size())),
      initiator.value};
  packet.insert(packet.end(), index_dwords.begin(), index_dwords.end());
  return packet;
}

/** Runs the packet from guest physical memory and returns the draws it issued. */
std::vector<DrawRecordingCommandProcessor::Draw> Run(const std::vector<u32>& packet,
                                                     u32& packet_address_out) {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  DrawRecordingCommandProcessor cp(driver, title);
  const u32 block = memory.SystemHeapAlloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  packet_address_out = memory.GetPhysicalAddress(block);
  for (u32 i = 0; i < packet.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(packet_address_out + i * 4) = packet[i];
  }
  cp.ExecutePacket(packet_address_out, static_cast<u32>(packet.size()));
  driver.Shutdown();
  return cp.draws;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A draw with 16-bit indices in its packet reads them from there",
                     "[gpu][pm4]") {
  u32 address = 0;
  const auto draws =
      Run(ImmediateDraw(rex::xenos::IndexFormat::kInt16, 3, {0x00010002, 0x00030000}), address);
  REQUIRE(draws.size() == 1);
  CHECK(draws[0].index_count == 3);
  const auto& packet_index_buffer = draws[0].index_buffer;
  if (!packet_index_buffer) {
    FAIL("the draw has no index buffer");
  }
  const auto& index_buffer = *packet_index_buffer;
  // After the packet header and the draw initiator.
  CHECK(index_buffer.guest_base == address + 8);
  CHECK(index_buffer.format == rex::xenos::IndexFormat::kInt16);
  // Swaps whole dwords, as the first index is in the low half.
  CHECK(index_buffer.endianness == rex::xenos::Endian::k8in32);
  CHECK(index_buffer.count == 3);
  CHECK(index_buffer.length == 8);
  // The draw looks like one with an index buffer.
  CHECK(draws[0].initiator.source_select == rex::xenos::SourceSelect::kDMA);
  CHECK(draws[0].initiator.num_indices == 3);
  CHECK(draws[0].dma_base == address + 8);
  CHECK(draws[0].dma_size.num_words == 4);
  CHECK(draws[0].dma_size.swap_mode == rex::xenos::Endian::k8in32);
}

REX_TEST_CASE_METHOD(Fixture, "A draw with 32-bit indices in its packet reads them from there",
                     "[gpu][pm4]") {
  u32 address = 0;
  const auto draws = Run(ImmediateDraw(rex::xenos::IndexFormat::kInt32, 3, {1, 2, 3}), address);
  REQUIRE(draws.size() == 1);
  const auto& packet_index_buffer = draws[0].index_buffer;
  if (!packet_index_buffer) {
    FAIL("the draw has no index buffer");
  }
  const auto& index_buffer = *packet_index_buffer;
  CHECK(index_buffer.guest_base == address + 8);
  CHECK(index_buffer.format == rex::xenos::IndexFormat::kInt32);
  CHECK(index_buffer.endianness == rex::xenos::Endian::k8in32);
  CHECK(index_buffer.count == 3);
  CHECK(index_buffer.length == 12);
  CHECK(draws[0].dma_size.num_words == 6);
}
