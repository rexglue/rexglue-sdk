/**
 * @file        tests/unit/gpu/swap_request_test.cpp
 * @brief       The part of the front buffer that a swap shows.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <utility>
#include <vector>

#include <rex/xenos/packet.h>
#include <rex/xenos/register.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/swap_request.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::gpu::SwapRect;
using rex::gpu::SwapRequest;

constexpr u32 Pack(u32 x, u32 y) {
  return x << 16 | y;
}

/** A command processor with no worker that keeps its swaps and their fetch constants. */
class SwapRecordingCommandProcessor final : public rex::gpu::CommandProcessor {
 public:
  SwapRecordingCommandProcessor(rex::gpu::null::NullXenosGraphicsDriver& driver,
                                rex::test::FakeTitleContext& title)
      : CommandProcessor(&driver, rex::TitleInfo{}, title, title, title) {}

  void IssueSwap(const SwapRequest& request) override {
    swaps.emplace_back(request, GetFetchDword(0));
  }

  u32 GetFetchDword(u32 index) const {
    return register_file_
        ->values[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) + index];
  }
  std::vector<std::pair<SwapRequest, u32>> swaps;

 protected:
  bool SetupContext() override { return true; }
  void ShutdownContext() override {}
  rex::gpu::Shader* LoadShader(rex::xenos::ShaderType, u32, const u32*, u32) override {
    return nullptr;
  }
  bool IssueDraw(rex::xenos::PrimitiveType, u32, IndexBuffer*, bool) override { return true; }
  bool IssueCopy() override { return true; }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

/** Runs the packets from guest physical memory. */
void Run(SwapRecordingCommandProcessor& cp, const std::vector<u32>& packets) {
  auto& memory = rex::test::GetTestMemory();
  const u32 block = memory.SystemHeapAlloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const u32 address = memory.GetPhysicalAddress(block);
  for (u32 i = 0; i < packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(address + i * 4) = packets[i];
  }
  cp.ExecutePacket(address, static_cast<u32>(packets.size()));
}

std::vector<u32> SetFetch(u32 value) {
  return {rex::xenos::BuildPacketType0(
              std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0), 6),
          value,
          value,
          value,
          value,
          value,
          value};
}

std::vector<u32> Swap(u32 frontbuffer_ptr) {
  return {rex::xenos::BuildPacketType3(rex::xenos::PM4_XE_SWAP, 5),
          rex::xenos::kSwapSignature,
          frontbuffer_ptr,
          1280,
          720,
          std::to_underlying(rex::xenos::FrontBufferColorSpace::kYCbCr709)};
}

std::vector<u32> SetScaler(u32 source_xy, u32 source_wh, u32 output_wh) {
  return {rex::xenos::BuildPacketType3(rex::xenos::PM4_XE_SET_SCALER, 4),
          rex::xenos::kScalerSignature, source_xy, source_wh, output_wh};
}

}  // namespace

REX_TEST_CASE("The swap source is the rectangle of the display scaler in host pixels",
              "[gpu][swap]") {
  struct Case {
    u32 width, height;
    u32 source_xy, source_wh;
    u32 guest_width, guest_height, host_width, host_height;
    std::array<u32, 4> expected;
  };
  constexpr Case kCases[] = {
      // All of the front buffer, and without padding of its texture.
      {1280, 720, 0, 0, 1280, 720, 1280, 720, {0, 0, 1280, 720}},
      {1280, 720, 0, 0, 1280, 736, 2560, 1472, {0, 0, 2560, 1440}},
      {0, 0, 0, 0, 1280, 720, 1280, 720, {0, 0, 1280, 720}},
      {1280, 720, 0, 0, 0, 0, 1280, 720, {0, 0, 1280, 720}},
      // A part of it, also with a resolution scale.
      {1280, 720, 0, Pack(640, 480), 1280, 720, 1280, 720, {0, 0, 640, 480}},
      {1280, 720, Pack(320, 120), Pack(640, 480), 1280, 720, 3840, 1440, {960, 240, 1920, 960}},
      // Not past its end, and all of it when the rectangle is outside.
      {1280, 720, Pack(960, 600), Pack(640, 480), 1280, 720, 1280, 720, {960, 600, 320, 120}},
      {640, 480, Pack(960, 600), Pack(640, 480), 640, 480, 640, 480, {0, 0, 640, 480}},
  };
  for (const Case& test : kCases) {
    SwapRequest request;
    request.width = test.width;
    request.height = test.height;
    request.scaler.source_xy = test.source_xy;
    request.scaler.source_wh = test.source_wh;
    const SwapRect rect = rex::gpu::GetSwapSourceRect(request, test.guest_width, test.guest_height,
                                                      test.host_width, test.host_height);
    CAPTURE(&test - kCases);
    CHECK(std::array<u32, 4>{rect.x, rect.y, rect.width, rect.height} == test.expected);
  }
}

REX_TEST_CASE("A swap is shown at the output size of the display scaler", "[gpu][swap]") {
  SwapRequest request;
  rex::VideoMode video_mode;
  CHECK(rex::gpu::GetSwapDisplaySize(request, video_mode) == std::pair<u32, u32>(1280, 720));
  request.scaler.output_wh = Pack(960, 720);
  CHECK(rex::gpu::GetSwapDisplaySize(request, video_mode) == std::pair<u32, u32>(960, 720));
}

REX_TEST_CASE_METHOD(Fixture, "A change of the display scaler repeats the swap before it",
                     "[gpu][pm4][swap]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  SwapRecordingCommandProcessor cp(driver, title);

  // Kept for the next swap if there was none.
  Run(cp, SetScaler(0, Pack(1280, 720), Pack(1280, 720)));
  CHECK(cp.swaps.empty());
  Run(cp, SetFetch(0x1111));
  Run(cp, Swap(0xA000));
  REQUIRE(cp.swaps.size() == 1);
  CHECK(cp.swaps[0].first.frontbuffer_ptr == 0xA000);
  CHECK(cp.swaps[0].first.color_space == rex::xenos::FrontBufferColorSpace::kYCbCr709);
  CHECK(cp.swaps[0].first.scaler.source_wh == Pack(1280, 720));

  Run(cp, SetFetch(0x2222));
  Run(cp, SetScaler(0, Pack(1280, 720), Pack(1280, 720)));
  CHECK(cp.swaps.size() == 1);
  Run(cp, SetScaler(Pack(8, 4), Pack(640, 480), Pack(960, 720)));
  REQUIRE(cp.swaps.size() == 2);
  CHECK(cp.swaps[1].first.frontbuffer_ptr == 0xA000);
  CHECK(cp.swaps[1].first.scaler.source_xy == Pack(8, 4));
  CHECK(cp.swaps[1].first.scaler.output_wh == Pack(960, 720));
  CHECK(cp.swaps[1].second == 0x1111);
  CHECK(cp.GetFetchDword(5) == 0x2222);

  // The front buffer may have changed after a draw.
  Run(cp, {rex::xenos::BuildPacketType3(rex::xenos::PM4_DRAW_INDX_2, 1), 0x00030000u});
  Run(cp, SetScaler(0, Pack(1280, 720), Pack(1280, 720)));
  CHECK(cp.swaps.size() == 2);
  driver.Shutdown();
}
