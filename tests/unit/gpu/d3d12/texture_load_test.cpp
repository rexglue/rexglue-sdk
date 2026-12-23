/**
 * @file        tests/unit/gpu/d3d12/texture_load_test.cpp
 * @brief       A texture load shader run on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/d3d12_warp_draw.h"
#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <span>
#include <vector>

#include <rex/types.h>

namespace {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_32_float_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_32bpb_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_64bpb_cs.h"
}  // namespace shaders

using rex::f32;
using rex::f64;
using rex::i32;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::WARPDevice;
using rex::test::WARPDispatch;

// The bits of TextureCache::LoadConstants::conversion that the shader takes.
constexpr u32 kTwoComponents = 1, kSigned = 1 << 2, k24Bits = 1 << 5, kGammaX = 1 << 20;

constexpr u32 kWidth = 64;
constexpr u32 kHeight = 32;

std::vector<u32> MakeTexels() {
  std::vector<u32> texels = {0,          1,          0xFF,       0x100,      0x952E00,
                             0x952EFF,   0x3FFFFFFF, 0x40000000, 0x7FFFFEFF, 0x7FFFFF00,
                             0x7FFFFFFF, 0x80000000, 0x80000001, 0x800000FF, 0x800001FF,
                             0x9D2BA7FF, 0xFFFFFE00, 0xFFFFFF00, 0xFFFFFFFE, 0xFFFFFFFF};
  for (u32 i = 0; texels.size() < size_t{kWidth} * kHeight; ++i) {
    texels.push_back((i * 2654435761u) >> (i % 24));
  }
  return texels;
}

/** Loads a linear texture of one or two components of 32 bits a texel. */
std::vector<f32> Load(WARPDevice& device, std::span<const u32> texels, u32 conversion) {
  const u32 width = conversion & kTwoComponents ? kWidth / 2 : kWidth;
  WARPDispatch dispatch;
  dispatch.groups = {kWidth / 16, kHeight / 32, 1};
  dispatch.b0_constants = {0, 0, kWidth * sizeof(u32), 0,       width,     kHeight,
                           1, 0, kWidth * sizeof(u32), kHeight, conversion};
  dispatch.source.assign(texels.begin(), texels.end());
  dispatch.buffer.resize(texels.size());
  const auto* code = reinterpret_cast<const u8*>(shaders::kTextureLoad32FloatCS);
  device.Dispatch(std::span<const u8>(code, sizeof(shaders::kTextureLoad32FloatCS)), dispatch);
  std::vector<f32> result(texels.size());
  std::ranges::transform(dispatch.buffer, result.begin(),
                         [](u32 bits) { return std::bit_cast<f32>(bits); });
  return result;
}

/** The magnitude of n bits divided by 2^n - 1, rounded at 2^-bits and truncated to a float. */
f64 ExpectedMagnitude(u64 magnitude, u32 n, u32 bits) {
  const u64 divisor = (u64{1} << n) - 1;
  // The quotient's whole part with the bits is below 2^33.
  const u64 scaled = std::min(magnitude, divisor) << bits;
  u64 rounded = scaled / divisor;
  rounded += (scaled % divisor) * 2 >= divisor;
  const int excess = std::max(std::bit_width(rounded) - 24, 0);
  rounded = rounded >> excess << excess;
  return std::ldexp(static_cast<f64>(rounded), -static_cast<int>(bits));
}

/** Gamma of 8 bits to linear. */
u32 ToLinear8(u32 gamma) {
  const f64 value = gamma;
  const f64 linear = gamma < 64    ? value / 4
                     : gamma < 96  ? value / 2 - 16
                     : gamma < 192 ? value - 64
                                   : value * 2 - 255;
  return static_cast<u32>(std::floor(linear + 0.5));
}

}  // namespace

REX_TEST_CASE("Textures of 24 and 32-bit integers are loaded as the floats of the console",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const std::vector<u32> texels = MakeTexels();
  for (u32 conversion : {0u, kTwoComponents, k24Bits}) {
    const u32 integer_bits = conversion & k24Bits ? 24 : 32;
    const std::vector<f32> loaded = Load(device, texels, conversion);
    const std::vector<f32> loaded_signed = Load(device, texels, conversion | kSigned);
    for (size_t i = 0; i < texels.size(); ++i) {
      CAPTURE(conversion, texels[i]);
      CHECK(loaded[i] == ExpectedMagnitude(texels[i] >> (32 - integer_bits), integer_bits, 32));
      const i32 value = static_cast<i32>(texels[i]) >> (32 - integer_bits);
      const u64 magnitude = value < 0 ? u64{0} - static_cast<u64>(static_cast<rex::i64>(value))
                                      : static_cast<u64>(value);
      const f64 expected = ExpectedMagnitude(magnitude, integer_bits - 1, 31);
      CHECK(loaded_signed[i] == (value < 0 ? -expected : expected));
    }
  }
}

REX_TEST_CASE("The gamma of 24 and 32-bit integers is converted in the highest 3 bytes", "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  const std::vector<u32> texels = MakeTexels();
  for (u32 conversion : {0u, k24Bits}) {
    const std::vector<f32> loaded = Load(device, texels, conversion | kGammaX);
    for (size_t i = 0; i < texels.size(); ++i) {
      const u32 bytes[] = {ToLinear8(texels[i] >> 24), ToLinear8((texels[i] >> 16) & 0xFF),
                           ToLinear8((texels[i] >> 8) & 0xFF)};
      f64 fraction = bytes[0] * 257.0 + bytes[1];
      for (u32 byte : bytes) {
        fraction += byte >= 128 ? 0.5 : 0.0;
      }
      CAPTURE(conversion, texels[i]);
      CHECK(loaded[i] == std::min(std::floor(fraction + 0.5), 65536.0) / 65536.0);
    }
  }
  // 10 of each 16 bits are converted with 2 components, the first of which is gamma here.
  std::vector<u32> pairs(texels.size());
  pairs[0] = 0x80000000;
  pairs[1] = 0x80000000;
  pairs[2] = 0xC0000000;
  pairs[4] = 0xC040F000;
  const std::vector<f32> loaded = Load(device, pairs, kTwoComponents | kGammaX);
  CHECK(loaded[0] == 16512.0f / 65536.0f);
  CHECK(loaded[1] == 0.5f);
  CHECK(loaded[2] == 33154.0f / 65536.0f);
  CHECK(loaded[4] == 33283.0f / 65536.0f);
}

REX_TEST_CASE("The 32 and 64-bit copy loads swap the bytes of each 32-bit word for every endian",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  struct CopyShader {
    std::span<const u8> code;
    u32 bytes_per_block;
    u32 blocks_per_group_x;
  };
  const CopyShader copy_shaders[] = {
      {{reinterpret_cast<const u8*>(shaders::kTextureLoad32BPBCS),
        sizeof(shaders::kTextureLoad32BPBCS)},
       4,
       32},
      {{reinterpret_cast<const u8*>(shaders::kTextureLoad64BPBCS),
        sizeof(shaders::kTextureLoad64BPBCS)},
       8,
       16},
  };
  const std::vector<u32> words = MakeTexels();
  for (const CopyShader& shader : copy_shaders) {
    const u32 width = kWidth * 4 / shader.bytes_per_block;
    const u32 pitch = width * shader.bytes_per_block;
    for (u32 endian = 0; endian < 4; ++endian) {
      WARPDispatch dispatch;
      dispatch.groups = {width / shader.blocks_per_group_x, kHeight / 32, 1};
      dispatch.b0_constants = {endian << 2, 0, pitch, 0, width, kHeight, 1, 0, pitch, kHeight, 0};
      dispatch.source = words;
      dispatch.source_format = DXGI_FORMAT_R32G32B32A32_UINT;
      dispatch.source_format_dwords = 4;
      dispatch.buffer.resize(words.size());
      dispatch.buffer_format = DXGI_FORMAT_R32G32B32A32_UINT;
      dispatch.buffer_format_dwords = 4;
      device.Dispatch(shader.code, dispatch);
      // Mode 1 reads byte a ^ 1, mode 2 byte a ^ 3 and mode 3 byte a ^ 2.
      constexpr u32 kByteXor[] = {0, 1, 3, 2};
      for (size_t i = 0; i < words.size(); ++i) {
        u32 expected = 0;
        for (u32 byte = 0; byte < 4; ++byte) {
          expected |= ((words[i] >> ((byte ^ kByteXor[endian]) * 8)) & 0xFF) << (byte * 8);
        }
        CAPTURE(shader.bytes_per_block, endian, i, words[i]);
        CHECK(dispatch.buffer[i] == expected);
      }
    }
  }
}
