/**
 * @file        tests/unit/gpu/resolve_copy_test.cpp
 * @brief       The resolve copy shaders run on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "d3d12_warp_draw.h"
#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/render_target/fixed16_edram.h"
#include "gpu/xenos/pipeline/texture/resolve_downscale.h"

namespace {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_compare_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_downscale_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_1x2xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_4xmsaa_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_32bpp_4xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_64bpp_1x2xmsaa_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_64bpp_1x2xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_64bpp_4xmsaa_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_fast_64bpp_4xmsaa_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_128bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_128bpp_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_16bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_16bpp_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_32bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_32bpp_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_64bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_64bpp_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_8bpp_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/resolve_full_8bpp_scaled_cs.h"
}  // namespace shaders

using rex::f32;
using rex::i16;
using rex::i32;
using rex::u16;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::WARPDevice;
using rex::test::WARPDispatch;
namespace xenos = rex::xenos;
namespace draw_state = rex::gpu::draw_state;

struct Scale {
  u32 x = 1, y = 1;
};

/** A copy of a few tiles of EDRAM, some of them past its end. */
struct Copy {
  Scale scale;
  xenos::MSAASamples msaa = xenos::MSAASamples::k1X;
  xenos::CopySampleSelect sample_select = xenos::CopySampleSelect::k0;
  bool is_depth = false;
  bool is_64bpp = false;
  u32 format = 0;
  u32 dest_bpp_log2 = 2;
  xenos::ColorFormat dest_format = xenos::ColorFormat::k_8_8_8_8;
  xenos::SurfaceNumberFormat dest_number = xenos::SurfaceNumberFormat::kUnsignedRepeatingFraction;
  i32 exp_bias = 0;
  bool dest_swap = false;
  bool average_integers = false;
  bool is_array = false;
  bool fixed16_s5_10 = false;
};

constexpr u32 kWidth = 96;
constexpr u32 kHeight = 24;
constexpr u32 kEDRAMOffsetX = 16;
constexpr u32 kDestOffsetX = 40;
constexpr u32 kDestOffsetY = 8;
constexpr u32 kDestPitch = 160;
constexpr u32 kDestHeight = 32;
constexpr u32 kDestLayer = 2;
constexpr u32 kDestBase = 0x1000;
constexpr u32 kEDRAMBaseTiles = xenos::kEDRAMTileCount - 3;
constexpr u32 kUnwritten = 0xCDCDCDCD;

template <size_t N>
std::span<const u8> Bytes(const BYTE (&code)[N]) {
  return {reinterpret_cast<const u8*>(code), N};
}

u32 PitchTiles(const Copy& copy) {
  return ((kWidth + kEDRAMOffsetX) << static_cast<u32>(copy.msaa >= xenos::MSAASamples::k4X)) /
             (80u >> static_cast<u32>(copy.is_64bpp)) +
         1;
}

/** The dword of a sample counted the way the render targets are laid out. */
u32 SampleDword(const Copy& copy, u32 pixel_x, u32 pixel_y, u32 sample) {
  const u32 tile_width = (copy.is_64bpp ? 40 : 80) * copy.scale.x;
  const u32 tile_height = 16 * copy.scale.y;
  u32 x = pixel_x + kEDRAMOffsetX * copy.scale.x;
  u32 y = pixel_y;
  if (copy.msaa >= xenos::MSAASamples::k4X) {
    x = x * 2 + (sample >> 1);
  }
  if (copy.msaa >= xenos::MSAASamples::k2X) {
    y = y * 2 + (sample & 1);
  }
  const u32 tile = (kEDRAMBaseTiles + y / tile_height * PitchTiles(copy) + x / tile_width) %
                   xenos::kEDRAMTileCount;
  u32 tile_x = x % tile_width;
  if (copy.is_depth) {
    tile_x = (tile_x + tile_width / 2) % tile_width;
  }
  return tile * 80 * 16 * copy.scale.x * copy.scale.y +
         ((y % tile_height * tile_width + tile_x) << static_cast<u32>(copy.is_64bpp));
}

/** The byte of a pixel in the destination. */
u32 DestByte(const Copy& copy, u32 pixel_x, u32 pixel_y) {
  const u32 x = pixel_x + kDestOffsetX * copy.scale.x;
  const u32 y = pixel_y + kDestOffsetY * copy.scale.y;
  const u32 run = copy.dest_bpp_log2 ? 16u >> copy.dest_bpp_log2 : 8u;
  const u32 guest_x = x / run / copy.scale.x * run;
  const u32 guest_y = y / copy.scale.y;
  const u32 tiled = static_cast<u32>(
      copy.is_array
          ? xenos::GetTiledOffset3D(static_cast<i32>(guest_x), static_cast<i32>(guest_y),
                                    kDestLayer, kDestPitch, kDestHeight, copy.dest_bpp_log2)
          : xenos::GetTiledOffset2D(static_cast<i32>(guest_x), static_cast<i32>(guest_y),
                                    kDestPitch, copy.dest_bpp_log2));
  const u32 host_run = x / run % copy.scale.x * copy.scale.y + y % copy.scale.y;
  const u32 base = copy.scale.x * copy.scale.y == 1 ? kDestBase : 0;
  return base + tiled * copy.scale.x * copy.scale.y +
         ((host_run * run + x % run) << copy.dest_bpp_log2);
}

/** Runs the copy and returns the destination. */
std::vector<u32> Run(WARPDevice& device, std::span<const u8> shader, u32 thread_pixels,
                     const Copy& copy, std::span<const u32> edram) {
  const bool scaled = copy.scale.x * copy.scale.y != 1;
  draw_state::ResolveCopyShaderConstants constants = {};
  auto& edram_info = constants.dest_relative.edram_info;
  edram_info.pitch_tiles = PitchTiles(copy);
  edram_info.msaa_samples = copy.msaa;
  edram_info.is_depth = copy.is_depth;
  edram_info.base_tiles = kEDRAMBaseTiles;
  edram_info.format = copy.format;
  edram_info.format_is_64bpp = copy.is_64bpp;
  edram_info.fixed16_s5_10 = copy.fixed16_s5_10;
  auto& coordinates = constants.dest_relative.coordinate_info;
  coordinates.edram_offset_x_div_8 = kEDRAMOffsetX / 8;
  coordinates.width_div_8 = kWidth / 8;
  coordinates.draw_resolution_scale_x = copy.scale.x;
  coordinates.draw_resolution_scale_y = copy.scale.y;
  coordinates.average_integers = copy.average_integers;
  auto& dest_info = constants.dest_relative.dest_info;
  dest_info.copy_dest_array = copy.is_array;
  dest_info.copy_dest_layer = copy.is_array ? kDestLayer : 0;
  dest_info.copy_dest_format = copy.dest_format;
  dest_info.copy_dest_number = copy.dest_number;
  dest_info.copy_dest_exp_bias = copy.exp_bias;
  dest_info.copy_dest_swap = copy.dest_swap;
  auto& dest_coordinates = constants.dest_relative.dest_coordinate_info;
  dest_coordinates.pitch_aligned_div_32 = kDestPitch / 32;
  dest_coordinates.height_aligned_div_32 = kDestHeight / 32;
  dest_coordinates.offset_x_div_8 = kDestOffsetX / 8;
  dest_coordinates.offset_y_div_8 = kDestOffsetY / 8;
  dest_coordinates.copy_sample_select = copy.sample_select;
  constants.dest_base = kDestBase;

  WARPDispatch dispatch;
  const u32 group_width = thread_pixels * 8;
  dispatch.groups = {(kWidth * copy.scale.x + group_width - 1) / group_width,
                     kHeight * copy.scale.y / 8, 1};
  dispatch.b0_constants.resize((scaled ? sizeof(constants.dest_relative) : sizeof(constants)) /
                               sizeof(u32));
  std::memcpy(dispatch.b0_constants.data(), &constants, dispatch.b0_constants.size() * sizeof(u32));
  dispatch.source.assign(edram.begin(), edram.end());
  dispatch.buffer.assign(
      (kDestBase +
       ((kDestPitch * kDestHeight * (copy.is_array ? 4 : 2) * copy.scale.x * copy.scale.y)
        << copy.dest_bpp_log2)) /
          sizeof(u32),
      kUnwritten);
  device.Dispatch(shader, dispatch);
  return std::move(dispatch.buffer);
}

std::vector<u32> MakeEDRAM(Scale scale) {
  std::vector<u32> edram(xenos::kEDRAMTileCount * 80 * 16 * scale.x * scale.y);
  for (u32 i = 0; i < edram.size(); ++i) {
    edram[i] = i * 2654435761u ^ i >> 3;
  }
  return edram;
}

/** Counts the pixels that differ from expected(x, y, component dword), and stray writes. */
template <typename Expected>
u32 CountMismatches(const Copy& copy, std::span<const u32> dest, const Expected& expected) {
  std::vector<u8> reference(dest.size_bytes());
  std::memset(reference.data(), 0xCD, reference.size());
  const u32 pixel_bytes = 1u << copy.dest_bpp_log2;
  for (u32 y = 0; y < kHeight * copy.scale.y; ++y) {
    for (u32 x = 0; x < kWidth * copy.scale.x; ++x) {
      const std::array<u32, 4> pixel = expected(x, y);
      const u32 byte = DestByte(copy, x, y);
      REQUIRE(byte + pixel_bytes <= reference.size());
      std::memcpy(reference.data() + byte, pixel.data(), pixel_bytes);
    }
  }
  const auto* bytes = reinterpret_cast<const u8*>(dest.data());
  u32 mismatches = 0;
  for (size_t i = 0; i < reference.size(); i += pixel_bytes) {
    mismatches += std::memcmp(bytes + i, reference.data() + i, pixel_bytes) != 0;
  }
  return mismatches;
}

constexpr Scale kScales[] = {{1, 1}, {1, 2}, {2, 2}, {3, 1}};

}  // namespace

REX_TEST_CASE("Fast resolve copies take the selected sample of every pixel",
              "[gpu][resolve][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  for (Scale scale : kScales) {
    const std::vector<u32> edram = MakeEDRAM(scale);
    const bool scaled = scale.x * scale.y != 1;
    for (xenos::MSAASamples msaa :
         {xenos::MSAASamples::k1X, xenos::MSAASamples::k2X, xenos::MSAASamples::k4X}) {
      const bool is_4x = msaa == xenos::MSAASamples::k4X;
      for (u32 kind = 0; kind < 3; ++kind) {
        for (u32 sample = 0; sample < u32{1} << static_cast<u32>(msaa); ++sample) {
          Copy copy;
          copy.scale = scale;
          copy.msaa = msaa;
          copy.sample_select = static_cast<xenos::CopySampleSelect>(sample);
          copy.is_depth = kind == 1;
          copy.is_64bpp = kind == 2;
          copy.dest_bpp_log2 = copy.is_64bpp ? 3 : 2;
          copy.is_array = sample & 1;
          std::span<const u8> shader;
          if (copy.is_64bpp) {
            copy.format = static_cast<u32>(xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT);
            shader = is_4x ? (scaled ? Bytes(shaders::kResolveFast64BPP4xMSAAScaledCS)
                                     : Bytes(shaders::kResolveFast64BPP4xMSAACS))
                           : (scaled ? Bytes(shaders::kResolveFast64BPP1x2xMSAAScaledCS)
                                     : Bytes(shaders::kResolveFast64BPP1x2xMSAACS));
          } else {
            shader = is_4x ? (scaled ? Bytes(shaders::kResolveFast32BPP4xMSAAScaledCS)
                                     : Bytes(shaders::kResolveFast32BPP4xMSAACS))
                           : (scaled ? Bytes(shaders::kResolveFast32BPP1x2xMSAAScaledCS)
                                     : Bytes(shaders::kResolveFast32BPP1x2xMSAACS));
          }
          const std::vector<u32> dest = Run(device, shader, copy.is_64bpp ? 4 : 8, copy, edram);
          INFO("scale " << scale.x << "x" << scale.y << " msaa " << static_cast<u32>(msaa)
                        << " depth " << copy.is_depth << " 64bpp " << copy.is_64bpp << " sample "
                        << sample);
          CHECK(CountMismatches(copy, dest, [&](u32 x, u32 y) {
                  const u32 dword = SampleDword(copy, x, y, sample);
                  return std::array<u32, 4>{edram[dword], copy.is_64bpp ? edram[dword + 1] : 0, 0,
                                            0};
                }) == 0);
        }
      }
    }
  }
}

REX_TEST_CASE("Comparing resolve copies write a bit for each component of a guest pixel",
              "[gpu][resolve][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  // Less, less or equal, equal and greater or equal. Only green ignores the low bits.
  constexpr u32 kFunctions = 0x6231;
  constexpr u32 kReferences = 0x80604020;
  constexpr u32 kMask = 0xFFFFF0FF;
  constexpr u32 kDestOffsetX4x4 = kDestOffsetX / 4, kDestOffsetY4x4 = kDestOffsetY / 4;
  for (Scale scale : kScales) {
    const std::vector<u32> edram = MakeEDRAM(scale);
    for (xenos::MSAASamples msaa :
         {xenos::MSAASamples::k1X, xenos::MSAASamples::k2X, xenos::MSAASamples::k4X}) {
      const u32 sample = static_cast<u32>(msaa);
      Copy copy;
      copy.scale = scale;
      copy.msaa = msaa;
      draw_state::ResolveCopyShaderConstants constants = {};
      constants.dest_relative.edram_info.pitch_tiles = PitchTiles(copy);
      constants.dest_relative.edram_info.msaa_samples = msaa;
      constants.dest_relative.edram_info.base_tiles = kEDRAMBaseTiles;
      constants.dest_relative.coordinate_info.edram_offset_x_div_8 = kEDRAMOffsetX / 8;
      constants.dest_relative.coordinate_info.width_div_8 = kWidth / 8;
      constants.dest_relative.coordinate_info.draw_resolution_scale_x = scale.x;
      constants.dest_relative.coordinate_info.draw_resolution_scale_y = scale.y;
      constants.dest_relative.dest_info.copy_dest_endian = xenos::Endian128::k8in16;
      constants.dest_relative.dest_coordinate_info.pitch_aligned_div_32 = kDestPitch / 32;
      constants.dest_relative.dest_coordinate_info.offset_x_div_8 = kDestOffsetX / 8;
      constants.dest_relative.dest_coordinate_info.offset_y_div_8 = kDestOffsetY / 8;
      constants.dest_relative.dest_coordinate_info.copy_sample_select =
          static_cast<xenos::CopySampleSelect>(sample);
      constants.dest_base = kDestBase;
      constants.compare_functions = kFunctions;
      constants.compare_references = kReferences;
      constants.compare_mask = kMask;
      WARPDispatch dispatch;
      dispatch.groups = {(kWidth + 127) / 128, kHeight / 8, 1};
      dispatch.b0_constants.resize(sizeof(constants) / sizeof(u32));
      std::memcpy(dispatch.b0_constants.data(), &constants, sizeof(constants));
      dispatch.source = edram;
      dispatch.buffer.assign((kDestBase + kDestPitch * 32 * 8) / sizeof(u32), kUnwritten);
      std::vector<u32> expected = dispatch.buffer;
      for (u32 y = 0; y < kHeight; ++y) {
        for (u32 x = 0; x < kWidth; ++x) {
          const u32 color = edram[SampleDword(copy, x * scale.x + scale.x / 2,
                                              y * scale.y + scale.y / 2, sample)];
          const std::array<u32, 4> c = {color & 0xFF, color >> 8 & 0xF0, color >> 16 & 0xFF,
                                        color >> 24};
          const u32 bits = static_cast<u32>(0x20 < c[0]) | static_cast<u32>(0x40 <= c[1]) << 1 |
                           static_cast<u32>(0x60 == c[2]) << 2 |
                           static_cast<u32>(0x80 >= c[3]) << 3;
          const u32 block =
              kDestBase + static_cast<u32>(xenos::GetTiledOffset2D(
                              static_cast<i32>(x / 4 + kDestOffsetX4x4),
                              static_cast<i32>(y / 4 + kDestOffsetY4x4), kDestPitch, 3));
          // Rows of 16 bits with swapped bytes.
          auto* row = reinterpret_cast<u8*>(expected.data()) + block + y % 4 * 2;
          u8& byte = row[x % 4 < 2 ? 1 : 0];
          const u32 shift = x % 2 * 4;
          byte = static_cast<u8>((byte & ~(0xFu << shift)) | bits << shift);
        }
      }
      device.Dispatch(Bytes(shaders::kResolveCompareCS), dispatch);
      INFO("scale " << scale.x << "x" << scale.y << " msaa " << static_cast<u32>(msaa));
      CHECK(dispatch.buffer == expected);
    }
  }
}

REX_TEST_CASE("Full resolve copies average the selected samples and convert them",
              "[gpu][resolve][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  struct Dest {
    u32 bpp_log2;
    xenos::ColorFormat format;
    std::span<const u8> unscaled, scaled;
  };
  const Dest dests[] = {
      {0, xenos::ColorFormat::k_8, Bytes(shaders::kResolveFull8BPPCS),
       Bytes(shaders::kResolveFull8BPPScaledCS)},
      {1, xenos::ColorFormat::k_5_6_5, Bytes(shaders::kResolveFull16BPPCS),
       Bytes(shaders::kResolveFull16BPPScaledCS)},
      {2, xenos::ColorFormat::k_8_8_8_8, Bytes(shaders::kResolveFull32BPPCS),
       Bytes(shaders::kResolveFull32BPPScaledCS)},
      {3, xenos::ColorFormat::k_16_16_16_16, Bytes(shaders::kResolveFull64BPPCS),
       Bytes(shaders::kResolveFull64BPPScaledCS)},
      {4, xenos::ColorFormat::k_32_32_32_32_FLOAT, Bytes(shaders::kResolveFull128BPPCS),
       Bytes(shaders::kResolveFull128BPPScaledCS)},
  };
  struct Source {
    xenos::MSAASamples msaa;
    xenos::CopySampleSelect sample_select;
    std::vector<u32> samples;
  };
  const Source sources[] = {
      {xenos::MSAASamples::k1X, xenos::CopySampleSelect::k0, {0}},
      {xenos::MSAASamples::k2X, xenos::CopySampleSelect::k01, {0, 1}},
      {xenos::MSAASamples::k4X, xenos::CopySampleSelect::k23, {2, 3}},
      {xenos::MSAASamples::k4X, xenos::CopySampleSelect::k0123, {0, 1, 2, 3}},
  };
  for (Scale scale : kScales) {
    const std::vector<u32> edram = MakeEDRAM(scale);
    for (const Dest& dest_info : dests) {
      for (const Source& source : sources) {
        Copy copy;
        copy.scale = scale;
        copy.msaa = source.msaa;
        copy.sample_select = source.sample_select;
        copy.format = static_cast<u32>(xenos::ColorRenderTargetFormat::k_8_8_8_8);
        copy.dest_bpp_log2 = dest_info.bpp_log2;
        copy.dest_format = dest_info.format;
        copy.exp_bias = 1;
        const u32 thread_pixels = dest_info.bpp_log2 == 0 ? 8 : dest_info.bpp_log2 == 4 ? 2 : 4;
        const std::vector<u32> dest =
            Run(device, scale.x * scale.y != 1 ? dest_info.scaled : dest_info.unscaled,
                thread_pixels, copy, edram);
        INFO("scale " << scale.x << "x" << scale.y << " bytes " << (1u << dest_info.bpp_log2)
                      << " samples " << source.samples.size());
        CHECK(CountMismatches(copy, dest, [&](u32 x, u32 y) {
                std::array<f32, 4> color = {};
                for (u32 c = 0; c < 4; ++c) {
                  for (u32 sample : source.samples) {
                    color[c] +=
                        static_cast<f32>(edram[SampleDword(copy, x, y, sample)] >> (8 * c) & 0xFF) *
                        (1.0f / 255.0f);
                  }
                  color[c] *= 2.0f / static_cast<f32>(source.samples.size());
                }
                const auto unorm = [&](u32 c, u32 max) {
                  return static_cast<u32>(std::min(color[c], 1.0f) * static_cast<f32>(max) + 0.5f);
                };
                switch (dest_info.format) {
                  case xenos::ColorFormat::k_8:
                    return std::array<u32, 4>{unorm(0, 255)};
                  case xenos::ColorFormat::k_5_6_5:
                    return std::array<u32, 4>{unorm(0, 31) | unorm(1, 63) << 5 |
                                              unorm(2, 31) << 11};
                  case xenos::ColorFormat::k_8_8_8_8:
                    return std::array<u32, 4>{unorm(0, 255) | unorm(1, 255) << 8 |
                                              unorm(2, 255) << 16 | unorm(3, 255) << 24};
                  case xenos::ColorFormat::k_16_16_16_16:
                    return std::array<u32, 4>{unorm(0, 65535) | unorm(1, 65535) << 16,
                                              unorm(2, 65535) | unorm(3, 65535) << 16};
                  default:
                    return std::bit_cast<std::array<u32, 4>>(color);
                }
              }) == 0);
      }
    }
  }
}

REX_TEST_CASE("Full resolve copies read 16-bit fixed components with their fraction bits",
              "[gpu][resolve][fixed16_edram][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  namespace fixed16 = rex::gpu::fixed16;
  std::vector<u32> edram = MakeEDRAM({1, 1});
  for (const bool is_64bpp : {false, true}) {
    for (const bool s5_10 : {false, true}) {
      Copy copy;
      copy.is_64bpp = is_64bpp;
      copy.format = static_cast<u32>(is_64bpp ? xenos::ColorRenderTargetFormat::k_16_16_16_16
                                              : xenos::ColorRenderTargetFormat::k_16_16);
      copy.dest_bpp_log2 = 4;
      copy.dest_format = xenos::ColorFormat::k_32_32_32_32_FLOAT;
      copy.fixed16_s5_10 = s5_10;
      edram[SampleDword(copy, 0, 0, 0)] = 0x7FFF8000;
      const std::vector<u32> dest =
          Run(device, Bytes(shaders::kResolveFull128BPPCS), 2, copy, edram);
      INFO("64bpp " << is_64bpp << " s5.10 " << s5_10);
      CHECK(CountMismatches(copy, dest, [&](u32 x, u32 y) {
              std::array<f32, 4> color = {};
              const u32 dword = SampleDword(copy, x, y, 0);
              for (u32 c = 0; c < (is_64bpp ? 4u : 2u); ++c) {
                const u16 bits = static_cast<u16>(edram[dword + c / 2] >> (16 * (c & 1)));
                color[c] =
                    s5_10 ? fixed16::UnpackS5Point10(bits)
                          : std::max(static_cast<f32>(static_cast<i16>(bits)) * (32.0f / 32767.0f),
                                     -32.0f);
              }
              return std::bit_cast<std::array<u32, 4>>(color);
            }) == 0);
    }
  }
}

REX_TEST_CASE("Full resolve copies convert to the number format of the destination",
              "[gpu][resolve][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  using Number = xenos::SurfaceNumberFormat;
  const std::vector<u32> edram = MakeEDRAM({1, 1});
  struct Dest {
    xenos::ColorFormat format;
    u32 bpp_log2;
    std::array<u32, 4> bits;
    std::span<const u8> shader;
  };
  const Dest dests[] = {
      {xenos::ColorFormat::k_8, 0, {8}, Bytes(shaders::kResolveFull8BPPCS)},
      {xenos::ColorFormat::k_5_6_5, 1, {5, 6, 5}, Bytes(shaders::kResolveFull16BPPCS)},
      {xenos::ColorFormat::k_8_8_8_8, 2, {8, 8, 8, 8}, Bytes(shaders::kResolveFull32BPPCS)},
      {xenos::ColorFormat::k_2_10_10_10, 2, {10, 10, 10, 2}, Bytes(shaders::kResolveFull32BPPCS)},
      {xenos::ColorFormat::k_16_16, 2, {16, 16}, Bytes(shaders::kResolveFull32BPPCS)},
      {xenos::ColorFormat::k_16_16_16_16, 3, {16, 16, 16, 16}, Bytes(shaders::kResolveFull64BPPCS)},
  };
  for (const Dest& dest_info : dests) {
    for (Number number : {Number::kUnsignedRepeatingFraction, Number::kSignedRepeatingFraction,
                          Number::kUnsignedInteger, Number::kSignedInteger, Number::kFloat}) {
      // Values from -32 to 32, then out of the range of the fractions.
      for (i32 exp_bias : {-5, 2}) {
        Copy copy;
        copy.is_64bpp = true;
        copy.format = static_cast<u32>(xenos::ColorRenderTargetFormat::k_16_16_16_16);
        copy.dest_bpp_log2 = dest_info.bpp_log2;
        copy.dest_format = dest_info.format;
        copy.dest_number = number;
        copy.exp_bias = exp_bias;
        const std::vector<u32> dest =
            Run(device, dest_info.shader, dest_info.bpp_log2 ? 4 : 8, copy, edram);
        INFO("format " << static_cast<u32>(dest_info.format) << " number "
                       << static_cast<u32>(number) << " exponent bias " << exp_bias);
        CHECK(CountMismatches(copy, dest, [&](u32 x, u32 y) {
                const u32 dword = SampleDword(copy, x, y, 0);
                std::array<u32, 4> packed = {};
                u32 offset = 0;
                for (u32 c = 0; c < 4 && dest_info.bits[c]; ++c) {
                  const f32 value = std::max(static_cast<f32>(static_cast<i16>(
                                                 edram[dword + c / 2] >> (16 * (c & 1)))) *
                                                 (32.0f / 32767.0f),
                                             -32.0f) *
                                    std::ldexp(1.0f, exp_bias);
                  const u32 mask = (u32{1} << dest_info.bits[c]) - 1;
                  const f32 max_signed = static_cast<f32>(mask >> 1);
                  f32 scaled;
                  switch (number) {
                    case Number::kSignedRepeatingFraction:
                      scaled = std::clamp(value, -1.0f, 1.0f) * max_signed;
                      break;
                    case Number::kUnsignedInteger:
                      scaled = std::clamp(value, 0.0f, static_cast<f32>(mask));
                      break;
                    case Number::kSignedInteger:
                      scaled = std::clamp(value, -max_signed - 1.0f, max_signed);
                      break;
                    default:
                      scaled = std::clamp(value, 0.0f, 1.0f) * static_cast<f32>(mask);
                      break;
                  }
                  packed[offset / 32] |=
                      (static_cast<u32>(static_cast<i32>(std::floor(scaled + 0.5f))) & mask)
                      << (offset % 32);
                  offset += dest_info.bits[c];
                }
                return packed;
              }) == 0);
      }
    }
  }
}

REX_TEST_CASE("Swapped 8 bit resolve copies take alpha", "[gpu][resolve][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const std::vector<u32> edram = MakeEDRAM({1, 1});
  using Format = xenos::ColorRenderTargetFormat;
  for (Format format : {Format::k_8_8_8_8, Format::k_2_10_10_10, Format::k_16_16}) {
    for (bool swap : {false, true}) {
      Copy copy;
      copy.format = static_cast<u32>(format);
      copy.dest_bpp_log2 = 0;
      copy.dest_format = xenos::ColorFormat::k_8;
      copy.dest_swap = swap;
      const std::vector<u32> dest = Run(device, Bytes(shaders::kResolveFull8BPPCS), 8, copy, edram);
      INFO("format " << static_cast<u32>(format) << " swap " << swap);
      CHECK(CountMismatches(copy, dest, [&](u32 x, u32 y) {
              const u32 value = edram[SampleDword(copy, x, y, 0)];
              f32 component;
              if (format == Format::k_8_8_8_8) {
                component = static_cast<f32>(swap ? value >> 24 : value & 0xFF) * (1.0f / 255.0f);
              } else if (format == Format::k_2_10_10_10) {
                component = swap ? static_cast<f32>(value >> 30) * (1.0f / 3.0f)
                                 : static_cast<f32>(value & 0x3FF) * (1.0f / 1023.0f);
              } else {
                // Alpha that is not stored is 1.
                component =
                    swap ? 1.0f : static_cast<f32>(static_cast<i16>(value)) * (32.0f / 32767.0f);
              }
              return std::array<u32, 4>{
                  static_cast<u32>(std::clamp(component, 0.0f, 1.0f) * 255.0f + 0.5f)};
            }) == 0);
    }
  }
}

REX_TEST_CASE("Integer resolve averages truncate sums of 10 bits per component",
              "[gpu][resolve][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  for (Scale scale : {Scale{1, 1}, Scale{2, 2}}) {
    const std::vector<u32> edram = MakeEDRAM(scale);
    for (bool is_2_10_10_10 : {false, true}) {
      for (bool is_4x : {false, true}) {
        Copy copy;
        copy.scale = scale;
        copy.msaa = is_4x ? xenos::MSAASamples::k4X : xenos::MSAASamples::k2X;
        copy.sample_select = is_4x ? xenos::CopySampleSelect::k0123 : xenos::CopySampleSelect::k01;
        copy.format = static_cast<u32>(is_2_10_10_10 ? xenos::ColorRenderTargetFormat::k_2_10_10_10
                                                     : xenos::ColorRenderTargetFormat::k_8_8_8_8);
        copy.dest_format =
            is_2_10_10_10 ? xenos::ColorFormat::k_2_10_10_10 : xenos::ColorFormat::k_8_8_8_8;
        copy.dest_swap = is_4x;
        copy.average_integers = true;
        const std::vector<u32> dest = Run(device,
                                          scale.x != 1 ? Bytes(shaders::kResolveFull32BPPScaledCS)
                                                       : Bytes(shaders::kResolveFull32BPPCS),
                                          4, copy, edram);
        INFO("scale " << scale.x << " 2_10_10_10 " << is_2_10_10_10 << " 4x " << is_4x);
        CHECK(CountMismatches(copy, dest, [&](u32 x, u32 y) {
                std::array<u32, 4> sum = {};
                const u32 samples = is_4x ? 4 : 2;
                for (u32 sample = 0; sample < samples; ++sample) {
                  const u32 value = edram[SampleDword(copy, x, y, sample)];
                  for (u32 c = 0; c < 4; ++c) {
                    if (!is_2_10_10_10) {
                      const u32 byte = value >> (8 * c) & 0xFF;
                      sum[c] += byte * 4 + byte / 64;
                    } else {
                      sum[c] += c == 3 ? (value >> 30) * 341 : value >> (10 * c) & 0x3FF;
                    }
                  }
                }
                if (copy.dest_swap) {
                  std::swap(sum[0], sum[2]);
                }
                u32 packed = 0;
                for (u32 c = 0; c < 4; ++c) {
                  const u32 average = sum[c] / samples;
                  packed |= is_2_10_10_10 ? (c == 3 ? average >> 8 : average) << (10 * c)
                                          : (average >> 2) << (8 * c);
                }
                return std::array<u32, 4>{packed};
              }) == 0);
      }
    }
  }
}

REX_TEST_CASE("Only resolves of every sample to the same format average as integers",
              "[gpu][resolve]") {
  using Source = xenos::ColorRenderTargetFormat;
  using Dest = xenos::ColorFormat;
  using Samples = xenos::CopySampleSelect;
  xenos::reg::RB_COPY_DEST_INFO dest_info{};
  dest_info.copy_dest_format = Dest::k_8_8_8_8;
  const auto can = [&](Source source, xenos::MSAASamples msaa, Samples samples) {
    return draw_state::CanAverageResolveAsIntegers(source, msaa, samples, dest_info);
  };
  CHECK(can(Source::k_8_8_8_8, xenos::MSAASamples::k2X, Samples::k01));
  CHECK(can(Source::k_8_8_8_8, xenos::MSAASamples::k4X, Samples::k0123));
  CHECK_FALSE(can(Source::k_8_8_8_8, xenos::MSAASamples::k4X, Samples::k01));
  CHECK_FALSE(can(Source::k_8_8_8_8, xenos::MSAASamples::k1X, Samples::k0));
  CHECK_FALSE(can(Source::k_8_8_8_8_GAMMA, xenos::MSAASamples::k4X, Samples::k0123));
  CHECK_FALSE(can(Source::k_2_10_10_10, xenos::MSAASamples::k4X, Samples::k0123));
  dest_info.copy_dest_exp_bias = 1;
  CHECK_FALSE(can(Source::k_8_8_8_8, xenos::MSAASamples::k4X, Samples::k0123));
  dest_info.copy_dest_exp_bias = 0;
  dest_info.copy_dest_number = xenos::SurfaceNumberFormat::kUnsignedInteger;
  CHECK_FALSE(can(Source::k_8_8_8_8, xenos::MSAASamples::k4X, Samples::k0123));
  dest_info.copy_dest_number = xenos::SurfaceNumberFormat::kUnsignedRepeatingFraction;
  dest_info.copy_dest_format = Dest::k_2_10_10_10;
  CHECK(can(Source::k_2_10_10_10, xenos::MSAASamples::k4X, Samples::k0123));
  CHECK_FALSE(can(Source::k_2_10_10_10_FLOAT, xenos::MSAASamples::k4X, Samples::k0123));
}

REX_TEST_CASE("The downscale shader keeps the planned sample of every pixel size",
              "[gpu][shader][resolve][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  for (u32 pixel_size_log2 = 0; pixel_size_log2 <= 4; ++pixel_size_log2) {
    for (const Scale scale : {Scale{2, 2}, Scale{3, 3}, Scale{3, 1}, Scale{1, 2}}) {
      for (const bool center : {false, true}) {
        const rex::gpu::ResolveDownscaleSetup setup =
            rex::gpu::GetResolveDownscaleSetup(pixel_size_log2, scale.x, scale.y, center);
        const u32 area = scale.x * scale.y;
        const u32 tile_size = rex::gpu::GetResolveDownscaleTileSize(setup.pixel_size_log2);
        constexpr u32 kTiles = 2;
        std::vector<u32> scaled(kTiles * tile_size * area / sizeof(u32));
        for (u32 i = 0; i < scaled.size(); ++i) {
          scaled[i] = i * 2654435761u ^ i >> 3;
        }

        WARPDispatch dispatch;
        dispatch.groups = {kTiles, 1, 1};
        dispatch.b0_constants = {setup.scale_x, setup.scale_y, setup.pixel_size_log2, kTiles,
                                 setup.half_pixel_offset};
        // The driver binds the source from the offset of the setup.
        dispatch.source.assign(scaled.begin() + setup.source_offset / sizeof(u32), scaled.end());
        dispatch.buffer.assign(kTiles * tile_size / sizeof(u32), 0xCDCDCDCD);
        device.Dispatch(shaders::kResolveDownscaleCS, dispatch);

        const u32 sample_x = center ? rex::gpu::GetResolveDownscaleCenterSample(scale.x) : 0;
        const u32 sample_y = center ? rex::gpu::GetResolveDownscaleCenterSample(scale.y) : 0;
        const auto* source = reinterpret_cast<const u8*>(scaled.data());
        const auto* dest = reinterpret_cast<const u8*>(dispatch.buffer.data());
        const u32 pixel_size = u32{1} << pixel_size_log2;
        u32 mismatches = 0;
        for (u32 offset = 0; offset < kTiles * tile_size; offset += pixel_size) {
          const u32 tile = offset / tile_size * tile_size;
          const u32 from = tile * area + rex::gpu::GetResolveDownscaleSourceOffset(
                                             offset - tile, pixel_size_log2, scale.x, scale.y,
                                             sample_x, sample_y);
          mismatches += std::memcmp(dest + offset, source + from, pixel_size) != 0;
        }
        CAPTURE(pixel_size_log2, scale.x, scale.y, center);
        CHECK(mismatches == 0);
      }
    }
  }
}
