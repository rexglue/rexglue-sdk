/**
 * @file        tests/unit/gpu/d3d12/texture_load_test.cpp
 * @brief       Texture load shaders run on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/d3d12_warp_draw.h"
#include "gpu/xenos/pipeline/texture/cache.h"
#include "rex_test.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <span>
#include <vector>

#include <rex/types.h>

namespace {

namespace shaders {
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_16bpb_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_16bpb_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_32_float_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_32bpb_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_64bpb_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_8bpb_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_8bpb_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_bytes_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_bytes_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_float_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_float_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_mpeg_expand_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_mpeg_expand_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_reorder_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_reorder_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_to_8_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_to_8_scaled_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_words_cs.h"
#include "gpu/xenos/shaders/bytecode/d3d12_5_1/texture_load_convert_words_scaled_cs.h"
}  // namespace shaders

using rex::f32;
using rex::f64;
using rex::i32;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::WARPDevice;
using rex::test::WARPDispatch;

struct LoadInfo : rex::gpu::TextureCache {
  using TextureCache::GetLoadConvertGroup;
  using TextureCache::GetLoadShaderInfo;
  using TextureCache::IsConvertLoadShader;
  using TextureCache::LoadConvertGroup;
};

template <size_t N>
std::span<const u8> Code(const rex::u8 (&code)[N]) {
  return {code, N};
}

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

/** The linear value of 10 bits of piecewise linear gamma, in 16ths of 8 bits. */
u32 GammaToLinear10(u32 gamma) {
  if (gamma < 384) {
    return gamma < 256 ? gamma : gamma * 2 - 255;
  }
  return (gamma < 768 ? gamma * 4 - 1020 : gamma * 8 - 4080) & 0xFFF;
}

u32 GammaByte(u32 gamma) {
  return (GammaToLinear10(gamma << 2) + 8) >> 4;
}

u32 GammaBytes(u32 value, u32 mask) {
  for (u32 i = 0; i < 4; ++i) {
    if (mask & (1u << i)) {
      const u32 byte = GammaByte((value >> (i * 8)) & 0xFF);
      value = (value & ~(0xFFu << (i * 8))) | (byte << (i * 8));
    }
  }
  return value;
}

u32 FractionToUNorm16(u32 fraction) {
  return std::min(fraction, 65536u) - u32{fraction > 32768};
}

/** The 16 bits of a component after the conversion of a kind, before any change to float16. */
u32 Convert16(u32 kind, u32 value, u32 bytes_log2, bool is_gamma) {
  if (kind == 4) {
    if (!is_gamma) {
      return static_cast<u32>(std::clamp<i32>(static_cast<rex::i16>(value), -256, 255)) & 0xFFFF;
    }
    const u32 bytes = ((value >> 15) & 1) * 0xFF00 + ((value >> 7) & 1) * 0xFF;
    return FractionToUNorm16(bytes + (bytes >> 8) + u32{bytes != 0});
  }
  if (kind == 6) {
    const u32 exponent = (value >> 10) & 31;
    if (exponent >= 30) {
      return (value & 0x8000) | 0x7800;
    }
    return exponent < 9 ? value & ~((1u << (9 - std::max(exponent, 1u))) - 1) : value;
  }
  if (is_gamma) {
    if (bytes_log2 == 3) {
      const u32 linear = GammaToLinear10(value >> 6);
      value = kind == 5 ? linear << 4
                        : FractionToUNorm16((linear * 257 + (linear >= 2048 ? 16 : 8)) >> 4);
    } else if (kind == 5) {
      value = GammaBytes(value, 3);
    } else {
      const u32 high = GammaByte(value >> 8);
      const u32 low = GammaByte(value & 0xFF);
      value = FractionToUNorm16(high * 257 + low + ((high | low) >> 7));
    }
  }
  if (kind == 5 && (value & 0x7C00) == 0x7C00) {
    value = (value & 0x8000) | 0x7BFF;
  }
  return value;
}

/** 2 texels of 16 bits with their components in another order, kinds 11 to 15. */
u32 Reorder(u32 kind, u32 value) {
  switch (kind) {
    case 11:
      return (value & 0x83E083E0) | ((value & 0x001F001F) << 10) | ((value >> 10) & 0x001F001F);
    case 12:
      return (value & 0x07E007E0) | ((value & 0x001F001F) << 11) | ((value >> 11) & 0x001F001F);
    case 13:
      return ((value >> 5) & 0x07FF07FF) | ((value & 0x001F001F) << 11);
    case 14:
      return (value & 0xF0F0F0F0) | ((value & 0x000F000F) << 8) | ((value >> 8) & 0x000F000F);
    default:
      return ((value & 0x0FFF0FFF) << 4) | ((value >> 12) & 0x000F000F);
  }
}

/** A texel of 16 bits as 8 bits per component, kinds 7 to 10. */
u32 To8(u32 kind, u32 value) {
  const auto expand = [value](u32 shift, u32 bits) {
    const u32 component = (value >> shift) & ((1u << bits) - 1);
    return bits == 1 ? component * 255 : component * 255 / ((1u << bits) - 1);
  };
  const auto repeat = [value](u32 shift, u32 bits) {
    const u32 component = (value >> shift) & ((1u << bits) - 1);
    return (component << (8 - bits)) | (component >> (2 * bits - 8));
  };
  u32 x, y, z, w;
  if (kind == 10) {
    x = expand(0, 4), y = expand(4, 4), z = expand(8, 4), w = expand(12, 4);
  } else if (kind == 8) {
    x = repeat(0, 5), y = repeat(5, 6), z = repeat(11, 5), w = z;
  } else if (kind == 9) {
    x = repeat(0, 5), y = repeat(5, 5), z = repeat(10, 6), w = z;
  } else {
    x = repeat(0, 5), y = repeat(5, 5), z = repeat(10, 5), w = expand(15, 1);
  }
  return x | (y << 8) | (z << 16) | (w << 24);
}

f64 FromHalf(u32 half) {
  const i32 exponent = static_cast<i32>((half >> 10) & 31);
  const u32 mantissa = half & 0x3FF;
  const f64 magnitude =
      exponent ? std::ldexp(f64{1024.0} + mantissa, exponent - 25) : std::ldexp(f64(mantissa), -24);
  return half & 0x8000 ? -magnitude : magnitude;
}

std::span<const u8> ConvertCode(LoadInfo::LoadConvertGroup group, bool scaled) {
  switch (group) {
    case LoadInfo::LoadConvertGroup::kBytes:
      return scaled ? Code(shaders::kTextureLoadConvertBytesScaledCS)
                    : Code(shaders::kTextureLoadConvertBytesCS);
    case LoadInfo::LoadConvertGroup::kWords:
      return scaled ? Code(shaders::kTextureLoadConvertWordsScaledCS)
                    : Code(shaders::kTextureLoadConvertWordsCS);
    case LoadInfo::LoadConvertGroup::kFloat:
      return scaled ? Code(shaders::kTextureLoadConvertFloatScaledCS)
                    : Code(shaders::kTextureLoadConvertFloatCS);
    case LoadInfo::LoadConvertGroup::kMPEGExpand:
      return scaled ? Code(shaders::kTextureLoadConvertMPEGExpandScaledCS)
                    : Code(shaders::kTextureLoadConvertMPEGExpandCS);
    case LoadInfo::LoadConvertGroup::kTo8:
      return scaled ? Code(shaders::kTextureLoadConvertTo8ScaledCS)
                    : Code(shaders::kTextureLoadConvertTo8CS);
    default:
      return scaled ? Code(shaders::kTextureLoadConvertReorderScaledCS)
                    : Code(shaders::kTextureLoadConvertReorderCS);
  }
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

REX_TEST_CASE("The 8 to 64-bit copy loads swap the bytes of each 32-bit word for every endian",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  struct CopyShader {
    std::span<const u8> code;
    u32 bytes_per_block;
    u32 blocks_per_group_x;
    DXGI_FORMAT format;
    u32 format_dwords;
  };
  const CopyShader copy_shaders[] = {
      {Code(shaders::kTextureLoad8BPBCS), 1, 64, DXGI_FORMAT_R32G32_UINT, 2},
      {Code(shaders::kTextureLoad16BPBCS), 2, 64, DXGI_FORMAT_R32G32B32A32_UINT, 4},
      {Code(shaders::kTextureLoad32BPBCS), 4, 32, DXGI_FORMAT_R32G32B32A32_UINT, 4},
      {Code(shaders::kTextureLoad64BPBCS), 8, 16, DXGI_FORMAT_R32G32B32A32_UINT, 4},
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
      dispatch.source_format = shader.format;
      dispatch.source_format_dwords = shader.format_dwords;
      dispatch.buffer.resize(words.size());
      dispatch.buffer_format = shader.format;
      dispatch.buffer_format_dwords = shader.format_dwords;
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

REX_TEST_CASE("The 8 and 16-bit copy loads write what the converting load writes without gamma",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  struct Layout {
    bool tiled;
    u32 depth;
    u32 scale;
  };
  std::vector<u32> source(size_t{1} << 16);
  for (size_t i = 0; i < source.size(); ++i) {
    source[i] = static_cast<u32>(i) * 2654435761u;
  }
  for (const u32 bytes_log2 : {0u, 1u}) {
    const auto index =
        bytes_log2 ? LoadInfo::kLoadShaderIndexRG8Gamma : LoadInfo::kLoadShaderIndexR8Gamma;
    const u32 conversion = LoadInfo::GetLoadShaderInfo(index).conversion;
    for (const Layout& layout : {Layout{false, 1, 1}, Layout{true, 1, 1}, Layout{true, 4, 1},
                                 Layout{true, 1, 2}, Layout{true, 1, 3}}) {
      const u32 width = kWidth * layout.scale;
      const u32 height = kHeight * layout.scale;
      const u32 guest_pitch = layout.tiled ? kWidth : 256;
      const u32 host_pitch = width << bytes_log2;
      const u32 control = u32{layout.tiled} | (u32{layout.depth > 1} << 1) | (1u << 2) |
                          (layout.scale << 4) | (layout.scale << 7);
      const auto load = [&](std::span<const u8> code, u32 blocks_per_group, DXGI_FORMAT format,
                            u32 format_dwords) {
        WARPDispatch dispatch;
        dispatch.groups = {width / blocks_per_group, height / 32, layout.depth};
        dispatch.b0_constants = {control,      0, guest_pitch, kHeight, width,     height,
                                 layout.depth, 0, host_pitch,  height,  conversion};
        dispatch.source = source;
        dispatch.source_format = format;
        dispatch.source_format_dwords = format_dwords;
        dispatch.buffer.resize(size_t{host_pitch} * height * layout.depth / 4);
        dispatch.buffer_format = format;
        dispatch.buffer_format_dwords = format_dwords;
        device.Dispatch(code, dispatch);
        return dispatch.buffer;
      };
      const bool scaled = layout.scale > 1;
      std::span<const u8> converting = scaled ? Code(shaders::kTextureLoadConvertBytesScaledCS)
                                              : Code(shaders::kTextureLoadConvertBytesCS);
      std::span<const u8> copy = bytes_log2 ? (scaled ? Code(shaders::kTextureLoad16BPBScaledCS)
                                                      : Code(shaders::kTextureLoad16BPBCS))
                                            : (scaled ? Code(shaders::kTextureLoad8BPBScaledCS)
                                                      : Code(shaders::kTextureLoad8BPBCS));
      CAPTURE(bytes_log2, layout.tiled, layout.depth, layout.scale);
      CHECK(load(copy, 64, bytes_log2 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32_UINT,
                 bytes_log2 ? 4 : 2) == load(converting, 32, DXGI_FORMAT_UNKNOWN, 1));
    }
  }
}

REX_TEST_CASE("Each converting load shader does the conversions of its load shader indices",
              "[gpu]") {
  WARPDevice device;
  if (!device.IsAvailable()) {
    SKIP("no software Direct3D 12 device");
  }
  constexpr u32 kRowBytes = 512;
  struct Scale {
    u32 x;
    u32 y;
  };
  constexpr Scale kScales[] = {{1, 1}, {2, 2}, {3, 2}};
  std::vector<u32> source(size_t{kRowBytes / 4} * kHeight * 3 * 2);
  for (size_t i = 0; i < source.size(); ++i) {
    source[i] = static_cast<u32>(i + 1) * 2654435761u;
  }
  for (u32 i = 0; i < LoadInfo::kLoadShaderCount; ++i) {
    const auto index = static_cast<LoadInfo::LoadShaderIndex>(i);
    if (!LoadInfo::IsConvertLoadShader(index)) {
      continue;
    }
    for (const Scale& scale : kScales) {
      const bool scaled = scale.x > 1;
      const u32 width = kWidth * scale.x;
      const u32 height = kHeight * scale.y;
      const u32 host_pitch = kRowBytes * scale.x;
      const size_t dword_count = size_t{host_pitch / 4} * height;
      for (const u32 linear_components : {0u, 0x5u, 0xFu}) {
        // The conversions do not depend on the scale.
        if (scaled && linear_components != 0x5u) {
          continue;
        }
        const u32 conversion =
            LoadInfo::GetLoadShaderInfo(index).conversion | (linear_components << 20);
        const u32 kind = conversion & 31;
        const u32 bytes_log2 = (conversion >> 5) & 3;
        const bool is_signed = conversion & (1u << 17);
        const bool to_float16 = conversion & (1u << 18);
        const bool to_8 = kind >= 7 && kind <= 10;
        const u32 threads_log2 = to_8 ? 2 : std::min(3u, 4 - bytes_log2);
        WARPDispatch dispatch;
        dispatch.groups = {width >> (2 + threads_log2), height / 32, 1};
        // 8 in 16 endian.
        const u32 control = (1u << 2) | (scale.x << 4) | (scale.y << 7);
        dispatch.b0_constants = {control, 0, kRowBytes,  0,      width,     height,
                                 1,       0, host_pitch, height, conversion};
        dispatch.source.assign_range(std::span(source).first(dword_count));
        dispatch.buffer.resize(dword_count);
        device.Dispatch(ConvertCode(LoadInfo::GetLoadConvertGroup(index), scaled), dispatch);
        const u32 row_dwords = (width << bytes_log2) / 4;
        // Scaled resolves keep each run of guest blocks as scale.x * scale.y runs, down first.
        const u32 run_bytes = bytes_log2 ? 16 : 8;
        for (u32 y = 0; y < height; ++y) {
          for (u32 x = 0; x < row_dwords; ++x) {
            const u32 run = x * 4 / run_bytes;
            const u32 guest_byte =
                (y / scale.y * kRowBytes + run / scale.x * run_bytes) * scale.x * scale.y +
                (run % scale.x * scale.y + y % scale.y) * run_bytes + x * 4 % run_bytes;
            const u32 raw = source[guest_byte / 4];
            const u32 value = ((raw & 0x00FF00FF) << 8) | ((raw & 0xFF00FF00) >> 8);
            const u32* loaded = &dispatch.buffer[y * (host_pitch / 4) + (to_8 ? x * 2 : x)];
            const auto check = [&](auto result, auto expected, bool matches) {
              if (!matches) {
                CAPTURE(i, kind, bytes_log2, linear_components, scale.x, scale.y, x, y, value);
                CAPTURE(result, expected);
                FAIL_CHECK("the loaded texel differs");
              }
            };
            const auto check_equal = [&](u32 result, u32 expected) {
              check(result, expected, result == expected);
            };
            if (to_8) {
              check_equal(loaded[0], GammaBytes(To8(kind, value & 0xFFFF), linear_components));
              check_equal(loaded[1], GammaBytes(To8(kind, value >> 16), linear_components));
            } else if (kind >= 11) {
              check_equal(loaded[0], Reorder(kind, value));
            } else if (kind <= 1) {
              u32 bytes = linear_components;
              if (bytes_log2 < 2) {
                bytes = bytes_log2 == 0 ? (bytes & 1) * 15 : (bytes & 3) * 5;
              }
              u32 expected = GammaBytes(value, bytes);
              if (kind == 1 && bytes) {
                expected = ((expected & 0xFF) << 2) | ((expected & 0xFF00) << 4) |
                           ((expected & 0xFF0000) << 6) | (expected & 0xC0000000);
              }
              check_equal(loaded[0], expected);
            } else {
              const u32 component = bytes_log2 == 3 ? (x & 1) * 2 : 0;
              for (u32 half = 0; half < 2; ++half) {
                const u32 gamma_component = half && bytes_log2 != 1 ? component + 1 : component;
                const u32 converted =
                    Convert16(kind, half ? value >> 16 : value & 0xFFFF, bytes_log2,
                              (linear_components >> gamma_component) & 1);
                const u32 result = half ? loaded[0] >> 16 : loaded[0] & 0xFFFF;
                if (!to_float16) {
                  check_equal(result, converted);
                  continue;
                }
                const f64 number = is_signed
                                       ? std::max(static_cast<rex::i16>(converted) / 32767.0, -1.0)
                                       : converted / 65535.0;
                const f64 half_number = FromHalf(result);
                check(half_number, number,
                      std::abs(half_number - number) <=
                          std::abs(number) / 1024.0 + std::ldexp(1.0, -24));
              }
            }
          }
        }
      }
    }
  }
}
