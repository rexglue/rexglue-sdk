/**
 * @file        tests/unit/gpu/resolve_shader_test.cpp
 * @brief       The resolve shaders run on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "console_records.h"
#include "d3d12_warp_draw.h"
#include "rex_test.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <span>
#include <tuple>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/draw_state.h"

namespace {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_32bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_32bpp_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_64bpp_cs.h"
}  // namespace shaders

namespace draw_state = rex::gpu::draw_state;
namespace xenos = rex::xenos;
using rex::i32;
using rex::u32;
using rex::u8;
using rex::test::ConsoleRecords;
using rex::test::ReadConsoleRecords;
using rex::test::WARPDevice;
using rex::test::WARPDispatch;

constexpr u32 kTileWidth = xenos::kEDRAMTileWidthSamples;
constexpr u32 kTileHeight = xenos::kEDRAMTileHeightSamples;

struct Scale {
  u32 x = 1;
  u32 y = 1;
};

/** A resolve of a rectangle at the start of the EDRAM to a texture of the same size. */
struct Resolve {
  u32 width = 64;
  u32 height = 8;
  Scale scale;
  xenos::MSAASamples msaa_samples = xenos::MSAASamples::k4X;
  bool is_depth = false;
  u32 edram_format = 0;
  xenos::ColorFormat dest_format = xenos::ColorFormat::k_8_8_8_8;
  xenos::CopySampleSelect sample_select = xenos::CopySampleSelect::k0;
  u32 dest_dwords_per_pixel = 1;
  bool swap = false;

  bool IsScaled() const { return scale.x > 1 || scale.y > 1; }
  u32 GetPitchTiles() const {
    return ((width << u32{msaa_samples >= xenos::MSAASamples::k4X}) + kTileWidth - 1) / kTileWidth;
  }
  u32 GetEDRAMDwords() const {
    const u32 rows =
        ((height << u32{msaa_samples >= xenos::MSAASamples::k2X}) + kTileHeight - 1) / kTileHeight;
    return GetPitchTiles() * rows * kTileWidth * kTileHeight * scale.x * scale.y;
  }

  /** The dword of a sample of a host pixel. */
  u32 GetEDRAMDword(u32 x, u32 y, u32 sample) const {
    x = (x << u32{msaa_samples >= xenos::MSAASamples::k4X}) + (sample >> 1);
    y = (y << u32{msaa_samples >= xenos::MSAASamples::k2X}) + (sample & 1);
    const u32 tile_width = kTileWidth * scale.x;
    const u32 tile_height = kTileHeight * scale.y;
    const u32 tile = y / tile_height * GetPitchTiles() + x / tile_width;
    x %= tile_width;
    if (is_depth) {
      x = (x + tile_width / 2) % tile_width;
    }
    return (tile * tile_height + y % tile_height) * tile_width + x;
  }

  /** The dword of a host pixel in a texture of 32 bits per pixel. A run of 4 pixels is next to each
   * other. */
  u32 GetDestDword(u32 x, u32 y) const {
    const u32 run = x / 4;
    const i32 guest_x = static_cast<i32>(run / scale.x * 4);
    const i32 guest_y = static_cast<i32>(y / scale.y);
    const u32 guest_dword =
        static_cast<u32>(rex::xenos::GetTiledOffset2D(guest_x, guest_y, width, 2)) / 4;
    return guest_dword * scale.x * scale.y + (run % scale.x * scale.y + y % scale.y) * 4 + x % 4;
  }

  /** Returns the texture after the resolve. */
  std::vector<u32> Run(WARPDevice& device, std::span<const u8> code, const std::vector<u32>& edram,
                       bool is_fast) const {
    draw_state::ResolveCopyShaderConstants constants = {};
    draw_state::ResolveEDRAMLayout& edram_info = constants.dest_relative.edram_info;
    edram_info.pitch_tiles = GetPitchTiles();
    edram_info.msaa_samples = msaa_samples;
    edram_info.is_depth = is_depth;
    edram_info.format = edram_format;
    draw_state::ResolveCoordinates& coordinates = constants.dest_relative.coordinate_info;
    coordinates.width_div_8 = width / 8;
    coordinates.draw_resolution_scale_x = scale.x;
    coordinates.draw_resolution_scale_y = scale.y;
    constants.dest_relative.dest_info.copy_dest_format = dest_format;
    constants.dest_relative.dest_info.copy_dest_swap = swap;
    draw_state::ResolveCopyDestCoordinates& dest = constants.dest_relative.dest_coordinate_info;
    dest.pitch_aligned_div_32 = width / 32;
    dest.height_aligned_div_32 = 1;
    dest.copy_sample_select = sample_select;

    const u32 pixels_per_group_x = is_fast ? 64 : 32;
    WARPDispatch dispatch;
    dispatch.groups = {(width * scale.x + pixels_per_group_x - 1) / pixels_per_group_x,
                       height * scale.y / 8, 1};
    const u32 constant_count = IsScaled() ? 4 : 5;
    dispatch.b0_constants.resize(constant_count);
    std::memcpy(dispatch.b0_constants.data(), &constants, constant_count * sizeof(u32));
    dispatch.source = edram;
    if (is_fast) {
      dispatch.source_format = DXGI_FORMAT_R32G32B32A32_UINT;
      dispatch.source_format_dwords = 4;
    }
    dispatch.buffer.resize(size_t{width} * 32 * dest_dwords_per_pixel * scale.x * scale.y);
    dispatch.buffer_format = DXGI_FORMAT_R32G32B32A32_UINT;
    dispatch.buffer_format_dwords = 4;
    device.Dispatch(code, dispatch);
    return dispatch.buffer;
  }
};

template <size_t Size>
std::span<const u8> GetCode(const BYTE (&code)[Size]) {
  return {reinterpret_cast<const u8*>(code), Size};
}

u32 SwapRedBlue(u32 value, bool is_2_10_10_10) {
  if (is_2_10_10_10) {
    return (value & 0xC00FFC00) | ((value & 0x3FF) << 20) | ((value >> 20) & 0x3FF);
  }
  return (value & 0xFF00FF00) | ((value & 0xFF) << 16) | ((value >> 16) & 0xFF);
}

}  // namespace

REX_TEST_CASE("A resolve of 16_16 keeps the range of the render target like the console", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const ConsoleRecords records = ReadConsoleRecords("E-FIXED16.txt");
  Resolve resolve;
  resolve.msaa_samples = xenos::MSAASamples::k1X;
  resolve.edram_format = static_cast<u32>(xenos::ColorRenderTargetFormat::k_16_16);
  resolve.dest_format = xenos::ColorFormat::k_32_32_FLOAT;
  resolve.dest_dwords_per_pixel = 2;
  REQUIRE(records.count == size_t{resolve.width} * resolve.height);
  std::vector<u32> edram(resolve.GetEDRAMDwords());
  for (u32 i = 0; i < records.count; ++i) {
    edram[resolve.GetEDRAMDword(i % resolve.width, i / resolve.width, 0)] = records.GetRecord(i)[0];
  }
  const std::vector<u32> texture =
      resolve.Run(device, GetCode(shaders::kResolveFull64BPPCS), edram, false);
  // The console divides by 1024 and the shader by 32767 / 32.
  constexpr float kTolerance = 0.001f;
  for (u32 i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const i32 x = static_cast<i32>(i % resolve.width);
    const i32 y = static_cast<i32>(i / resolve.width);
    const u32 dword =
        static_cast<u32>(rex::xenos::GetTiledOffset2D(x, y, resolve.width, 3)) / sizeof(u32);
    for (u32 component = 0; component < 2; ++component) {
      const float expected = std::bit_cast<float>(record[1 + component]);
      const float result = std::bit_cast<float>(texture[dword + component]);
      CAPTURE(record[0], component, expected, result);
      CHECK(std::abs(result - expected) <= kTolerance);
    }
  }
}

REX_TEST_CASE("A resolve that averages samples cuts the average of 10 bits like the console",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const ConsoleRecords records = ReadConsoleRecords("E-AVERAGE.txt");
  std::map<std::tuple<u32, u32, u32>, std::vector<std::span<const u32>>> cases;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    cases[{record[0], record[1], record[2]}].push_back(record);
  }
  CHECK(cases.size() == 12);
  for (const Scale scale : {Scale{1, 1}, Scale{2, 2}}) {
    for (const auto& [key, case_records] : cases) {
      const auto [format, samples, choice] = key;
      const bool is_2_10_10_10 = format != 0;
      Resolve resolve;
      resolve.scale = scale;
      resolve.msaa_samples = samples == 4 ? xenos::MSAASamples::k4X : xenos::MSAASamples::k2X;
      resolve.edram_format = format;
      resolve.dest_format =
          is_2_10_10_10 ? xenos::ColorFormat::k_2_10_10_10 : xenos::ColorFormat::k_8_8_8_8;
      resolve.sample_select = draw_state::SanitizeCopySampleSelect(
          static_cast<xenos::CopySampleSelect>(choice), resolve.msaa_samples, false);
      std::vector<u32> edram(resolve.GetEDRAMDwords());
      for (size_t i = 0; i < case_records.size(); ++i) {
        const u32 x = static_cast<u32>(i % resolve.width);
        const u32 y = static_cast<u32>(i / resolve.width);
        for (u32 sample = 0; sample < samples; ++sample) {
          edram[resolve.GetEDRAMDword(x, y, sample)] = case_records[i][3 + sample];
        }
      }
      const std::span<const u8> code = resolve.IsScaled()
                                           ? GetCode(shaders::kResolveFull32BPPScaledCS)
                                           : GetCode(shaders::kResolveFull32BPPCS);
      for (const bool swap : {false, true}) {
        resolve.swap = swap;
        const std::vector<u32> texture = resolve.Run(device, code, edram, false);
        for (size_t i = 0; i < case_records.size(); ++i) {
          const u32 average = case_records[i][7];
          CAPTURE(format, samples, choice, scale.x, swap, i);
          CHECK(texture[resolve.GetDestDword(static_cast<u32>(i % resolve.width),
                                             static_cast<u32>(i / resolve.width))] ==
                (swap ? SwapRedBlue(average, is_2_10_10_10) : average));
        }
      }
    }
  }
}
