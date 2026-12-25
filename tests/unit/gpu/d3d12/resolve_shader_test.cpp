/**
 * @file        tests/unit/gpu/d3d12/resolve_shader_test.cpp
 * @brief       The resolve shaders run on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/console_records.h"
#include "gpu/d3d12_warp_draw.h"
#include "rex_test.h"

#include <array>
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
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_1x2xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_4xmsaa_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_4xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_32bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_32bpp_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_64bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_64bpp_scaled_cs.h"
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
  bool is_convert = false;
  bool swap = false;
  i32 exp_bias = 0;

  bool IsScaled() const { return scale.x > 1 || scale.y > 1; }
  bool Is64BPP() const {
    return !is_depth && xenos::IsColorRenderTargetFormat64bpp(
                            static_cast<xenos::ColorRenderTargetFormat>(edram_format));
  }
  u32 GetPitchTiles() const {
    const u32 dwords_log2 = u32{msaa_samples >= xenos::MSAASamples::k4X} + u32{Is64BPP()};
    return ((width << dwords_log2) + kTileWidth - 1) / kTileWidth;
  }
  u32 GetEDRAMDwords() const {
    const u32 rows =
        ((height << u32{msaa_samples >= xenos::MSAASamples::k2X}) + kTileHeight - 1) / kTileHeight;
    return GetPitchTiles() * rows * kTileWidth * kTileHeight * scale.x * scale.y;
  }

  /** The first dword of a sample of a host pixel. */
  u32 GetEDRAMDword(u32 x, u32 y, u32 sample) const {
    x = (x << u32{msaa_samples >= xenos::MSAASamples::k4X}) + (sample >> 1);
    y = (y << u32{msaa_samples >= xenos::MSAASamples::k2X}) + (sample & 1);
    x <<= u32{Is64BPP()};
    const u32 tile_width = kTileWidth * scale.x;
    const u32 tile_height = kTileHeight * scale.y;
    const u32 tile = y / tile_height * GetPitchTiles() + x / tile_width;
    x %= tile_width;
    if (is_depth) {
      x = (x + tile_width / 2) % tile_width;
    }
    return (tile * tile_height + y % tile_height) * tile_width + x;
  }

  /** The first dword of a host pixel in a texture of 32 or 64 bits per pixel. A run of pixels of
   * 16 bytes is next to each other. */
  u32 GetDestDword(u32 x, u32 y) const {
    const u32 run_pixels = 4 / dest_dwords_per_pixel;
    const u32 run = x / run_pixels;
    const i32 guest_x = static_cast<i32>(run / scale.x * run_pixels);
    const i32 guest_y = static_cast<i32>(y / scale.y);
    const u32 guest_dword = static_cast<u32>(rex::xenos::GetTiledOffset2D(
                                guest_x, guest_y, width, 1 + dest_dwords_per_pixel)) /
                            4;
    return guest_dword * scale.x * scale.y + (run % scale.x * scale.y + y % scale.y) * 4 +
           x % run_pixels * dest_dwords_per_pixel;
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
    edram_info.format_is_64bpp = Is64BPP();
    draw_state::ResolveCoordinates& coordinates = constants.dest_relative.coordinate_info;
    coordinates.width_div_8 = width / 8;
    coordinates.draw_resolution_scale_x = scale.x;
    coordinates.draw_resolution_scale_y = scale.y;
    constants.dest_relative.dest_info.copy_dest_format = dest_format;
    constants.dest_relative.dest_info.copy_dest_swap = swap;
    constants.dest_relative.dest_info.copy_dest_exp_bias = exp_bias;
    draw_state::ResolveCopyDestCoordinates& dest = constants.dest_relative.dest_coordinate_info;
    dest.pitch_aligned_div_32 = width / 32;
    dest.height_aligned_div_32 = 1;
    dest.copy_sample_select = sample_select;
    dest.is_copy_command_convert = is_convert;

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
  const std::array<ConsoleRecords, 2> fixtures = {ReadConsoleRecords("E-AVERAGE.txt"),
                                                  ReadConsoleRecords("O-RESOLVE-TENBIT.txt")};
  std::map<std::tuple<u32, u32, u32>, std::vector<std::span<const u32>>> cases;
  for (const ConsoleRecords& records : fixtures) {
    for (size_t i = 0; i < records.count; ++i) {
      const std::span<const u32> record = records.GetRecord(i);
      cases[{record[0], record[1], record[2]}].push_back(record);
    }
  }
  CHECK(cases.size() == 16);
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

REX_TEST_CASE("A resolve converts and averages gamma samples like the console", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const ConsoleRecords records = ReadConsoleRecords("O-RESOLVE-GAMMA.txt");
  std::map<u32, std::vector<std::span<const u32>>> cases;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    cases[record[0]].push_back(record);
  }
  CHECK(cases.size() == 16);
  for (const Scale scale : {Scale{1, 1}, Scale{2, 2}}) {
    for (const auto& [key, case_records] : cases) {
      const u32 samples = key >> 20;
      Resolve resolve;
      resolve.scale = scale;
      resolve.msaa_samples =
          samples == 4 ? xenos::MSAASamples::k4X
                       : (samples == 2 ? xenos::MSAASamples::k2X : xenos::MSAASamples::k1X);
      resolve.edram_format = static_cast<u32>(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA);
      resolve.sample_select = draw_state::SanitizeCopySampleSelect(
          static_cast<xenos::CopySampleSelect>((key >> 16) & 0xF), resolve.msaa_samples, false);
      resolve.is_convert = ((key >> 12) & 0xF) != 0;
      resolve.swap = ((key >> 8) & 0xF) != 0;
      resolve.dest_format = static_cast<xenos::ColorFormat>(key & 0xFF);
      REQUIRE(case_records.size() <= size_t{resolve.width} * resolve.height);
      std::vector<u32> edram(resolve.GetEDRAMDwords());
      for (size_t i = 0; i < case_records.size(); ++i) {
        for (u32 sample = 0; sample < samples; ++sample) {
          edram[resolve.GetEDRAMDword(static_cast<u32>(i % resolve.width),
                                      static_cast<u32>(i / resolve.width), sample)] =
              case_records[i][1 + sample];
        }
      }
      const bool is_fast =
          !resolve.is_convert && xenos::IsSingleCopySampleSelected(resolve.sample_select);
      std::span<const u8> code = resolve.IsScaled() ? GetCode(shaders::kResolveFull32BPPScaledCS)
                                                    : GetCode(shaders::kResolveFull32BPPCS);
      if (is_fast && samples == 4) {
        code = resolve.IsScaled() ? GetCode(shaders::kResolveFast32BPP4xMSAAScaledCS)
                                  : GetCode(shaders::kResolveFast32BPP4xMSAACS);
      } else if (is_fast) {
        code = resolve.IsScaled() ? GetCode(shaders::kResolveFast32BPP1x2xMSAAScaledCS)
                                  : GetCode(shaders::kResolveFast32BPP1x2xMSAACS);
      }
      // The alpha of 2_10_10_10 does not follow the console.
      const u32 mask = resolve.dest_format == xenos::ColorFormat::k_2_10_10_10 ? 0x3FFFFFFF : ~0u;
      const std::vector<u32> texture = resolve.Run(device, code, edram, is_fast);
      for (size_t i = 0; i < case_records.size(); ++i) {
        CAPTURE(key, scale.x, i);
        CHECK((texture[resolve.GetDestDword(static_cast<u32>(i % resolve.width),
                                            static_cast<u32>(i / resolve.width))] &
               mask) == (case_records[i][5] & mask));
      }
    }
  }
}

REX_TEST_CASE("A resolve averages the codes of 16 bit float samples like the console", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const ConsoleRecords records = ReadConsoleRecords("O-RESOLVE-HALF.txt");
  std::map<u32, std::vector<std::span<const u32>>> cases;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    cases[record[0]].push_back(record);
  }
  CHECK(cases.size() == 14);
  for (const Scale scale : {Scale{1, 1}, Scale{2, 2}}) {
    for (const auto& [key, case_records] : cases) {
      const u32 samples = (key >> 8) & 0xF;
      Resolve resolve;
      resolve.scale = scale;
      resolve.msaa_samples = samples == 4 ? xenos::MSAASamples::k4X : xenos::MSAASamples::k2X;
      resolve.dest_format = static_cast<xenos::ColorFormat>(key >> 12);
      const bool is_64bpp = resolve.dest_format == xenos::ColorFormat::k_16_16_16_16_FLOAT;
      resolve.edram_format =
          static_cast<u32>(is_64bpp ? xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT
                                    : xenos::ColorRenderTargetFormat::k_16_16_FLOAT);
      resolve.dest_dwords_per_pixel = is_64bpp ? 2 : 1;
      resolve.swap = (key & 0xF) != 0;
      resolve.sample_select = draw_state::SanitizeCopySampleSelect(
          static_cast<xenos::CopySampleSelect>((key >> 4) & 0xF), resolve.msaa_samples, false);
      const u32 pixel_dwords = resolve.dest_dwords_per_pixel;
      REQUIRE(case_records.size() <= size_t{resolve.width} * resolve.height * pixel_dwords);
      std::vector<u32> edram(resolve.GetEDRAMDwords());
      for (size_t i = 0; i < case_records.size(); ++i) {
        const size_t pixel = i / pixel_dwords;
        for (u32 sample = 0; sample < samples; ++sample) {
          edram[resolve.GetEDRAMDword(static_cast<u32>(pixel % resolve.width),
                                      static_cast<u32>(pixel / resolve.width), sample) +
                i % pixel_dwords] = case_records[i][1 + sample];
        }
      }
      std::span<const u8> code = resolve.IsScaled() ? GetCode(shaders::kResolveFull32BPPScaledCS)
                                                    : GetCode(shaders::kResolveFull32BPPCS);
      if (is_64bpp) {
        code = resolve.IsScaled() ? GetCode(shaders::kResolveFull64BPPScaledCS)
                                  : GetCode(shaders::kResolveFull64BPPCS);
      }
      const std::vector<u32> texture = resolve.Run(device, code, edram, false);
      for (size_t i = 0; i < case_records.size(); ++i) {
        const size_t pixel = i / pixel_dwords;
        CAPTURE(key, scale.x, i);
        CHECK(texture[resolve.GetDestDword(static_cast<u32>(pixel % resolve.width),
                                           static_cast<u32>(pixel / resolve.width)) +
                      i % pixel_dwords] == case_records[i][5]);
      }
    }
  }
}

REX_TEST_CASE("A resolve of 8_8_8_8 applies the exponent bias to 8 bits like the console",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  struct Texel {
    std::array<u32, 4> samples;
    u32 result;
  };
  // By the samples per pixel, copy_sample_select and the exponent bias.
  std::map<std::tuple<u32, u32, i32>, std::vector<Texel>> cases;
  for (const char* name : {"E-BIAS.txt", "O-RESOLVE-BIAS.txt"}) {
    const ConsoleRecords averages = ReadConsoleRecords(name);
    for (size_t i = 0; i < averages.count; ++i) {
      const std::span<const u32> record = averages.GetRecord(i);
      cases[{record[0], record[1], static_cast<i32>(record[2])}].push_back(
          {{record[3], record[4], record[5], record[6]}, record[7]});
    }
  }
  const ConsoleRecords range = ReadConsoleRecords("E-BIASRANGE.txt");
  for (size_t i = 0; i < range.count; ++i) {
    const std::span<const u32> record = range.GetRecord(i);
    cases[{1, 0, static_cast<i32>(record[0])}].push_back({{record[1]}, record[2]});
  }
  CHECK(cases.size() == 18);
  for (const Scale scale : {Scale{1, 1}, Scale{2, 2}}) {
    for (const auto& [key, texels] : cases) {
      const auto [samples, choice, exp_bias] = key;
      Resolve resolve;
      resolve.scale = scale;
      resolve.msaa_samples =
          samples == 4 ? xenos::MSAASamples::k4X
                       : (samples == 2 ? xenos::MSAASamples::k2X : xenos::MSAASamples::k1X);
      resolve.sample_select = draw_state::SanitizeCopySampleSelect(
          static_cast<xenos::CopySampleSelect>(choice), resolve.msaa_samples, false);
      resolve.exp_bias = exp_bias;
      REQUIRE(texels.size() <= size_t{resolve.width} * resolve.height);
      std::vector<u32> edram(resolve.GetEDRAMDwords());
      for (size_t i = 0; i < texels.size(); ++i) {
        for (u32 sample = 0; sample < samples; ++sample) {
          edram[resolve.GetEDRAMDword(static_cast<u32>(i % resolve.width),
                                      static_cast<u32>(i / resolve.width), sample)] =
              texels[i].samples[sample];
        }
      }
      const std::span<const u8> code = resolve.IsScaled()
                                           ? GetCode(shaders::kResolveFull32BPPScaledCS)
                                           : GetCode(shaders::kResolveFull32BPPCS);
      for (const bool swap : {false, true}) {
        resolve.swap = swap;
        const std::vector<u32> texture = resolve.Run(device, code, edram, false);
        for (size_t i = 0; i < texels.size(); ++i) {
          CAPTURE(samples, choice, exp_bias, scale.x, swap, i);
          CHECK(texture[resolve.GetDestDword(static_cast<u32>(i % resolve.width),
                                             static_cast<u32>(i / resolve.width))] ==
                (swap ? SwapRedBlue(texels[i].result, false) : texels[i].result));
        }
      }
    }
  }
}

REX_TEST_CASE("A resolve of 4x depth reads the samples that the console reads", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const ConsoleRecords records = ReadConsoleRecords("E-DEPTH4X.txt");
  Resolve resolve;
  resolve.is_depth = true;
  resolve.dest_format = static_cast<xenos::ColorFormat>(xenos::TextureFormat::k_24_8);
  std::vector<u32> edram(resolve.GetEDRAMDwords());
  for (u32 sample = 0; sample < 4; ++sample) {
    for (u32 i = 0; i < resolve.width * resolve.height; ++i) {
      const rex::u64 depth = i + sample * 2048 + 1;
      edram[resolve.GetEDRAMDword(i % resolve.width, i / resolve.width, sample)] =
          (static_cast<u32>((depth * 0xFFFFFF + 0x8000) >> 16) << 8) | (0x41 + sample);
    }
  }
  std::array<std::vector<u32>, 4> textures;
  for (u32 sample = 0; sample < 4; ++sample) {
    resolve.sample_select = static_cast<xenos::CopySampleSelect>(sample);
    textures[sample] =
        resolve.Run(device, GetCode(shaders::kResolveFast32BPP4xMSAACS), edram, true);
  }
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    CAPTURE(record[0], record[1], record[2]);
    CHECK(textures[record[0]][resolve.GetDestDword(record[1], record[2])] == record[3]);
  }
}

REX_TEST_CASE("A resolve of 4x samples reads its own sample at every resolution scale", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  for (const Scale scale : {Scale{1, 1}, Scale{2, 1}, Scale{3, 1}, Scale{3, 2}, Scale{5, 1},
                            Scale{1, 3}, Scale{7, 1}}) {
    for (const bool is_depth : {false, true}) {
      Resolve resolve;
      resolve.width = 160;
      resolve.scale = scale;
      resolve.is_depth = is_depth;
      if (is_depth) {
        resolve.dest_format = static_cast<xenos::ColorFormat>(xenos::TextureFormat::k_24_8);
      }
      const u32 width = resolve.width * scale.x;
      const u32 height = resolve.height * scale.y;
      std::vector<u32> edram(resolve.GetEDRAMDwords());
      for (u32 sample = 0; sample < 4; ++sample) {
        for (u32 i = 0; i < width * height; ++i) {
          edram[resolve.GetEDRAMDword(i % width, i / width, sample)] = (sample << 28) | i;
        }
      }
      const std::span<const u8> code = resolve.IsScaled()
                                           ? GetCode(shaders::kResolveFast32BPP4xMSAAScaledCS)
                                           : GetCode(shaders::kResolveFast32BPP4xMSAACS);
      for (u32 sample = 0; sample < 4; ++sample) {
        resolve.sample_select = static_cast<xenos::CopySampleSelect>(sample);
        const std::vector<u32> texture = resolve.Run(device, code, edram, true);
        u32 wrong = 0;
        for (u32 i = 0; i < width * height; ++i) {
          wrong += texture[resolve.GetDestDword(i % width, i / width)] != ((sample << 28) | i);
        }
        CAPTURE(scale.x, scale.y, is_depth, sample);
        CHECK(wrong == 0);
      }
    }
  }
}
