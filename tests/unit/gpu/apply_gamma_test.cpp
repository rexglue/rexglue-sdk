/**
 * @file        tests/unit/gpu/apply_gamma_test.cpp
 * @brief       The gamma ramp shaders run on the software Direct3D 12 device.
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
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

#include <DirectXPackedVector.h>

#include <rex/types.h>
#include <rex/xenos/state.h>

namespace {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/apply_gamma_pwl_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/apply_gamma_pwl_fxaa_luma_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/apply_gamma_table_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/apply_gamma_table_fxaa_luma_cs.h"
}  // namespace shaders

using rex::f32;
using rex::f64;
using rex::u16;
using rex::u32;
using rex::u8;
using rex::test::WARPDevice;
using rex::test::WARPDispatch;
namespace xenos = rex::xenos;
using Color = std::array<f64, 3>;

constexpr u32 kWidth = 40;
constexpr u32 kHeight = 20;

struct Pass {
  bool pwl = false;
  bool fxaa_luma = false;
  /** The part of the output to write. */
  u32 width = 37, height = 18;
  bool swap_red_blue = false;
  /** Where the source starts. */
  u32 x = 0, y = 0;
  xenos::FrontBufferColorSpace color_space = xenos::FrontBufferColorSpace::kRGB;
};

/** An entry of 10 bits for a channel of the 256 entry table, red in the highest bits. */
u32 TableEntry(u32 value, u32 channel) {
  return (value * value / 64 + 5 * channel) & 1023;
}

/** The base and the delta of a segment. */
std::array<u32, 2> PWLEntry(u32 segment, u32 channel) {
  return {segment * 500, 200 + segment * 4 + channel * 40};
}

f64 Ramp(const Pass& pass, f64 source, u32 channel) {
  if (!pass.pwl) {
    return TableEntry(static_cast<u32>(source * 255 + 0.5), channel) / 1023.0;
  }
  const u32 value = static_cast<u32>(source * 1023 + 0.5);
  const std::array<u32, 2> entry = PWLEntry(value / 8, channel);
  return std::min(1.0, (entry[0] + entry[1] * (value % 8) / 8.0) / (64 * 1023));
}

/** Runs the shader and counts the pixels away from expected(x, y). */
template <typename Expected>
u32 CountMismatches(WARPDevice& device, const Pass& pass, std::span<const u32> texels,
                    const Expected& expected, f64 tolerance = 0.6 / 1023) {
  WARPDispatch dispatch;
  dispatch.groups = {(pass.width + 15) / 16, (pass.height + 7) / 8, 1};
  dispatch.b0_constants = {pass.width, pass.height,        pass.x,
                           pass.y,     pass.swap_red_blue, static_cast<u32>(pass.color_space)};
  if (pass.pwl) {
    dispatch.source_format = DXGI_FORMAT_R16G16_UINT;
    for (u32 i = 0; i < 128 * 3; ++i) {
      const std::array<u32, 2> entry = PWLEntry(i / 3, i % 3);
      dispatch.source.push_back(entry[0] | entry[1] << 16);
    }
  } else {
    dispatch.source_format = DXGI_FORMAT_R10G10B10A2_UNORM;
    for (u32 i = 0; i < 256; ++i) {
      dispatch.source.push_back(TableEntry(i, 0) << 20 | TableEntry(i, 1) << 10 | TableEntry(i, 2));
    }
  }
  dispatch.texture_format = pass.pwl ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
  dispatch.texture_width = kWidth;
  dispatch.texture_height = kHeight;
  dispatch.texels.resize(texels.size_bytes());
  std::memcpy(dispatch.texels.data(), texels.data(), texels.size_bytes());
  dispatch.dest_texture_format =
      pass.fxaa_luma ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
  const u32 pixel_dwords = pass.fxaa_luma ? 2 : 1;
  dispatch.buffer.resize(size_t{kWidth} * kHeight * pixel_dwords);
  std::span<const u8> shader;
  auto bytes = [](const BYTE* code, size_t size) {
    return std::span<const u8>(reinterpret_cast<const u8*>(code), size);
  };
  if (pass.pwl) {
    shader = pass.fxaa_luma ? bytes(shaders::kApplyGammaPWLFXAALumaCS,
                                    sizeof(shaders::kApplyGammaPWLFXAALumaCS))
                            : bytes(shaders::kApplyGammaPWLCS, sizeof(shaders::kApplyGammaPWLCS));
  } else {
    shader = pass.fxaa_luma
                 ? bytes(shaders::kApplyGammaTableFXAALumaCS,
                         sizeof(shaders::kApplyGammaTableFXAALumaCS))
                 : bytes(shaders::kApplyGammaTableCS, sizeof(shaders::kApplyGammaTableCS));
  }
  device.Dispatch(shader, dispatch);

  u32 mismatches = 0;
  for (u32 y = 0; y < kHeight; ++y) {
    for (u32 x = 0; x < kWidth; ++x) {
      const u32* pixel = &dispatch.buffer[(size_t{y} * kWidth + x) * pixel_dwords];
      if (x >= pass.width || y >= pass.height) {
        mismatches +=
            std::any_of(pixel, pixel + pixel_dwords, [](u32 dword) { return dword != 0; });
        continue;
      }
      const Color source = expected(pass.x + x, pass.y + y);
      std::array<f64, 4> color = {Ramp(pass, source[0], 0), Ramp(pass, source[1], 1),
                                  Ramp(pass, source[2], 2), 1.0};
      if (pass.fxaa_luma) {
        color[3] = color[0] * 0.299 + color[1] * 0.587 + color[2] * 0.114;
      }
      bool same = true;
      for (u32 i = 0; i < 4; ++i) {
        f64 value;
        if (pass.fxaa_luma) {
          value = DirectX::PackedVector::XMConvertHalfToFloat(
              static_cast<u16>(pixel[i / 2] >> (i % 2 * 16)));
        } else {
          value = i < 3 ? (pixel[0] >> (i * 10) & 1023) / 1023.0 : (pixel[0] >> 30) / 3.0;
        }
        same &= std::abs(value - color[i]) < tolerance;
      }
      mismatches += !same;
    }
  }
  return mismatches;
}

std::vector<u32> MakeTexels() {
  std::vector<u32> texels(size_t{kWidth} * kHeight);
  for (u32 i = 0; i < texels.size(); ++i) {
    texels[i] = i * 2654435761u ^ i << 7;
  }
  return texels;
}

Color GetTexel(const Pass& pass, std::span<const u32> texels, u32 x, u32 y) {
  const u32 texel = texels[size_t{y} * kWidth + x];
  const u32 bits = pass.pwl ? 10 : 8;
  const u32 mask = (1u << bits) - 1;
  Color color = {(texel & mask) / f64(mask), (texel >> bits & mask) / f64(mask),
                 (texel >> bits * 2 & mask) / f64(mask)};
  if (pass.swap_red_blue) {
    std::swap(color[0], color[2]);
  }
  return color;
}

}  // namespace

REX_TEST_CASE("The gamma ramp is applied to each channel of the front buffer",
              "[gpu][swap][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const std::vector<u32> texels = MakeTexels();
  for (u32 i = 0; i < 8; ++i) {
    Pass pass;
    pass.pwl = i & 1;
    pass.fxaa_luma = i & 2;
    pass.swap_red_blue = i & 4;
    if (pass.swap_red_blue) {
      pass.x = 11;
      pass.y = 5;
      pass.width = 20;
      pass.height = 14;
    }
    INFO("pwl " << pass.pwl << " fxaa " << pass.fxaa_luma << " swap " << pass.swap_red_blue);
    CHECK(CountMismatches(device, pass, texels,
                          [&](u32 x, u32 y) { return GetTexel(pass, texels, x, y); }) == 0);
  }
}

REX_TEST_CASE("YCbCr front buffers are converted to RGB before the gamma ramp",
              "[gpu][swap][dxbc][warp]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  struct Primary {
    u32 y, cb, cr;
    Color rgb;
  };
  // The colors of the standards in 8 bits: white, black, and the primaries at full strength.
  constexpr Primary k601[] = {{235, 128, 128, {1, 1, 1}}, {16, 128, 128, {0, 0, 0}},
                              {81, 90, 240, {1, 0, 0}},   {145, 54, 34, {0, 1, 0}},
                              {41, 240, 110, {0, 0, 1}},  {255, 128, 128, {1, 1, 1}}};
  constexpr Primary k709[] = {{235, 128, 128, {1, 1, 1}}, {16, 128, 128, {0, 0, 0}},
                              {63, 102, 240, {1, 0, 0}},  {173, 42, 26, {0, 1, 0}},
                              {32, 240, 118, {0, 0, 1}},  {0, 128, 128, {0, 0, 0}}};
  for (u32 i = 0; i < 8; ++i) {
    Pass pass;
    pass.pwl = i & 1;
    pass.swap_red_blue = i & 2;
    const bool is_709 = i & 4;
    pass.color_space =
        is_709 ? xenos::FrontBufferColorSpace::kYCbCr709 : xenos::FrontBufferColorSpace::kYCbCr601;
    const std::span<const Primary> primaries = is_709 ? std::span(k709) : std::span(k601);
    std::vector<u32> texels(size_t{kWidth} * kHeight);
    for (u32 j = 0; j < texels.size(); ++j) {
      const Primary& primary = primaries[j % kWidth % primaries.size()];
      const u32 first = pass.swap_red_blue ? primary.cb : primary.cr;
      const u32 third = pass.swap_red_blue ? primary.cr : primary.cb;
      texels[j] = pass.pwl ? first << 2 | primary.y << 12 | third << 22
                           : first | primary.y << 8 | third << 16;
    }
    INFO("pwl " << pass.pwl << " swap " << pass.swap_red_blue << " 709 " << is_709);
    CHECK(CountMismatches(
              device, pass, texels, [&](u32 x, u32) { return primaries[x % primaries.size()].rgb; },
              0.012) == 0);
  }
}
