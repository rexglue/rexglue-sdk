/**
 * @file        tests/unit/gpu/memexport_format_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

#include "gpu/xenos/memexport_format.h"

using namespace rex;
using namespace rex::gpu;
using namespace rex::gpu::memexport;
using rex::xenos::ColorFormat;
using rex::xenos::Endian128;

namespace {

// GPUSURFACENUMBER in d3d9gpu.h.
constexpr u32 kUnorm = 0;
constexpr u32 kSnorm = 1;
constexpr u32 kUint = 2;
constexpr u32 kSint = 3;

StreamFormat Format(ColorFormat format, u32 numeric_type, bool swap_red_blue = false) {
  StreamFormat stream_format;
  stream_format.format = std::to_underlying(format);
  stream_format.numeric_type = numeric_type;
  stream_format.swap_red_blue = swap_red_blue;
  return stream_format;
}

std::array<u32, 4> Pack(ColorFormat format, u32 numeric_type, std::array<f32, 4> value,
                        bool swap_red_blue = false) {
  const std::optional<PackedElement> packed =
      PackElement(Format(format, numeric_type, swap_red_blue), value);
  if (!packed) {
    FAIL("the format is not packed");
  }
  return packed->dwords;
}

u32 Channel(f32 value, u32 width, u32 numeric_type) {
  return ConvertFixedChannel(value, width, (numeric_type & 1) != 0, (numeric_type & 2) != 0);
}

u32 Bits(f32 value) {
  return std::bit_cast<u32>(value);
}

}  // namespace

REX_TEST_CASE("Memexport stream format fields follow the XDK stream constant", "[gpu][memexport]") {
  // EndianSwap 0:2, Format 8:13, NumericType 16:18, ComponentSwap 19, 0x4B0 20:31.
  const StreamFormat decoded =
      DecodeStreamFormat(0x4B0u << 20 | 1u << 19 | 3u << 16 | 26u << 8 | 5u);
  CHECK(decoded.endian == Endian128::k8in128);
  CHECK(decoded.format == std::to_underlying(ColorFormat::k_16_16_16_16));
  CHECK(decoded.numeric_type == kSint);
  CHECK(decoded.IsSigned());
  CHECK(decoded.IsInteger());
  CHECK(decoded.swap_red_blue);
  CHECK(EncodeStreamFormat(decoded) == (0x4B0u << 20 | 1u << 19 | 3u << 16 | 26u << 8 | 5u));

  const StreamFormat snorm = DecodeStreamFormat(0x4B0u << 20 | kSnorm << 16);
  CHECK(snorm.IsSigned());
  CHECK_FALSE(snorm.IsInteger());
  const StreamFormat uint = DecodeStreamFormat(0x4B0u << 20 | kUint << 16);
  CHECK_FALSE(uint.IsSigned());
  CHECK(uint.IsInteger());
}

REX_TEST_CASE("Every memexport color format has a packing layout", "[gpu][memexport]") {
  // GPUCOLORFORMAT in d3d9gpu.h, except 2_10_10_10_FLOAT which is for EDRAM only.
  constexpr std::array<std::pair<u32, u32>, 21> kXdkFormats = {{
      {2, 0},  {3, 1},  {4, 1},  {5, 1},  {6, 2},  {7, 2},  {8, 0},
      {9, 0},  {10, 1}, {14, 2}, {15, 1}, {16, 2}, {17, 2}, {24, 1},
      {25, 2}, {26, 3}, {30, 1}, {31, 2}, {32, 3}, {36, 2}, {37, 3},
  }};
  for (const auto& [format, bytes_log2] : kXdkFormats) {
    INFO("format " << format);
    const std::optional<FormatLayout> layout = GetFormatLayout(format);
    if (!layout) {
      FAIL("the format has no layout");
    }
    CHECK(layout->element_bytes_log2 == bytes_log2);
    u32 bits = 0;
    for (u32 width : layout->widths) {
      bits += width;
    }
    CHECK(bits == 8u << bytes_log2);
  }
  const std::optional<FormatLayout> layout_38 = GetFormatLayout(38);
  if (!layout_38) {
    FAIL("format 38 has no layout");
  }
  CHECK(layout_38->element_bytes_log2 == 4);
  for (u32 format : {0u, 1u, 11u, 12u, 13u, 62u, 63u}) {
    CHECK_FALSE(GetFormatLayout(format).has_value());
    CHECK_FALSE(
        PackElement(StreamFormat{Endian128::kNone, format, 0, false}, {1, 1, 1, 1}).has_value());
  }
}

REX_TEST_CASE("Memexport signed channels round away from zero by half a step", "[gpu][memexport]") {
  // Losing the bias makes all of these 0.
  CHECK(Channel(-1.0f, 8, kSnorm) == 0x81);
  CHECK(Channel(-0.5f, 8, kSnorm) == 0xC0);
  CHECK(Channel(0.5f, 8, kSnorm) == 0x40);
  CHECK(Channel(1.0f, 8, kSnorm) == 0x7F);
  CHECK(Channel(-2.5f, 8, kSint) == 0xFD);
  CHECK(Channel(2.5f, 8, kSint) == 0x03);
  CHECK(Channel(-0.0f, 8, kSnorm) == 0);
  CHECK(Channel(1.0f, 16, kSnorm) == 0x7FFF);
  CHECK(Channel(-1.0f, 16, kSnorm) == 0x8001);
  CHECK(Channel(0.5f, 16, kSnorm) == 0x4000);
  CHECK(Channel(-0.5f, 10, kSnorm) == 0x300);
  // 1 bit signed normalized has a scale of 0, 2 bit a scale of 1.
  CHECK(Channel(-1.0f, 1, kSnorm) == 0);
  CHECK(Channel(1.0f, 1, kSnorm) == 0);
  CHECK(Channel(-1.0f, 2, kSnorm) == 0b11);
  CHECK(Channel(1.0f, 2, kSnorm) == 0b01);
}

REX_TEST_CASE("Memexport unsigned channels round half up and saturate", "[gpu][memexport]") {
  CHECK(Channel(1.0f, 8, kUnorm) == 0xFF);
  CHECK(Channel(0.5f, 8, kUnorm) == 0x80);
  CHECK(Channel(-1.0f, 8, kUnorm) == 0);
  CHECK(Channel(2.0f, 8, kUnorm) == 0xFF);
  CHECK(Channel(1.0f, 1, kUnorm) == 1);
  CHECK(Channel(300.0f, 8, kUint) == 0xFF);
  CHECK(Channel(-5.0f, 8, kUint) == 0);
  CHECK(Channel(70000.0f, 16, kUint) == 0xFFFF);
  CHECK(Channel(200.0f, 8, kSint) == 0x7F);
  CHECK(Channel(-200.0f, 8, kSint) == 0x80);
  CHECK(Channel(-40000.0f, 16, kSint) == 0x8000);
  const f32 nan = std::numeric_limits<f32>::quiet_NaN();
  for (u32 numeric_type : {kUnorm, kSnorm, kUint, kSint}) {
    CHECK(Channel(nan, 8, numeric_type) == 0);
    CHECK(Channel(-nan, 8, numeric_type) == 0);
  }
}

REX_TEST_CASE("Memexport packs fixed channels from X up", "[gpu][memexport]") {
  CHECK(Pack(ColorFormat::k_8_8_8_8, kUnorm, {1.0f, 0.0f, 0.5f, 1.0f})[0] == 0xFF8000FFu);
  CHECK(Pack(ColorFormat::k_8_8_8_8, kUnorm, {1.0f, 0.0f, 0.5f, 1.0f}, true)[0] == 0xFFFF0080u);
  CHECK(Pack(ColorFormat::k_5_6_5, kUnorm, {1.0f, 1.0f, 0.0f, 0.0f})[0] == 0x7FFu);
  CHECK(Pack(ColorFormat::k_6_5_5, kUnorm, {0.0f, 0.0f, 1.0f, 0.0f})[0] == 0xFC00u);
  CHECK(Pack(ColorFormat::k_1_5_5_5, kUnorm, {0.0f, 0.0f, 0.0f, 1.0f})[0] == 0x8000u);
  CHECK(Pack(ColorFormat::k_2_10_10_10, kUnorm, {0.0f, 0.0f, 1.0f, 1.0f})[0] == 0xFFF00000u);
  CHECK(Pack(ColorFormat::k_10_11_11, kUnorm, {1.0f, 0.0f, 1.0f, 0.0f})[0] == 0xFFC007FFu);
  CHECK(Pack(ColorFormat::k_11_11_10, kUnorm, {1.0f, 0.0f, 0.0f, 0.0f})[0] == 0x3FFu);
  CHECK(Pack(ColorFormat::k_4_4_4_4, kUint, {1.0f, 2.0f, 3.0f, 20.0f})[0] == 0xF321u);
  CHECK(Pack(ColorFormat::k_8_8, kSint, {-1.0f, 1.0f, 0.0f, 0.0f})[0] == 0x01FFu);
  CHECK(Pack(ColorFormat::k_16, kSnorm, {-1.0f, 0.0f, 0.0f, 0.0f})[0] == 0x8001u);
  CHECK(Pack(ColorFormat::k_16_16, kUnorm, {0.0f, 1.0f, 0.0f, 0.0f})[0] == 0xFFFF0000u);
  const std::array<u32, 4> fixed16 =
      Pack(ColorFormat::k_16_16_16_16, kSnorm, {1.0f, -1.0f, 0.0f, 0.5f});
  CHECK(fixed16[0] == 0x80017FFFu);
  CHECK(fixed16[1] == 0x40000000u);
  CHECK(fixed16[2] == 0);
  CHECK(fixed16[3] == 0);
}

REX_TEST_CASE("Memexport packs float channels", "[gpu][memexport]") {
  CHECK(Pack(ColorFormat::k_16_FLOAT, kUnorm, {1.0f, 2.0f, 3.0f, 4.0f})[0] == 0x3C00u);
  CHECK(Pack(ColorFormat::k_16_16_FLOAT, kUnorm, {1.0f, -2.0f, 3.0f, 4.0f})[0] == 0xC0003C00u);
  const std::array<u32, 4> half4 =
      Pack(ColorFormat::k_16_16_16_16_FLOAT, kUnorm, {0.5f, 1.0f, -1.0f, 0.0f});
  CHECK(half4[0] == 0x3C003800u);
  CHECK(half4[1] == 0x0000BC00u);
  CHECK(FloatToIEEEHalf(65504.0f) == 0x7BFFu);
  CHECK(FloatToIEEEHalf(65520.0f) == 0x7C00u);
  CHECK(FloatToIEEEHalf(0x1p-24f) == 0x0001u);
  CHECK(FloatToIEEEHalf(0x1p-25f) == 0x0000u);
  CHECK(FloatToIEEEHalf(-0x1p-14f) == 0x8400u);
  const std::array<u32, 4> float4 =
      Pack(ColorFormat::k_32_32_32_32_FLOAT, kUnorm, {1.0f, 2.0f, 3.0f, 4.0f});
  CHECK(float4 == std::array<u32, 4>{Bits(1.0f), Bits(2.0f), Bits(3.0f), Bits(4.0f)});
}

REX_TEST_CASE("Memexport swap_rb on float formats swaps red and blue", "[gpu][memexport]") {
  const std::array<f32, 4> rgba = {1.0f, 2.0f, 3.0f, 4.0f};
  CHECK(Pack(ColorFormat::k_32_FLOAT, 0, rgba, true)[0] == Bits(3.0f));
  CHECK(Pack(ColorFormat::k_32_32_FLOAT, 0, rgba, true)[1] == Bits(2.0f));
}

REX_TEST_CASE("Memexport endian swaps work on dwords of the element", "[gpu][memexport]") {
  const std::array<u32, 4> value = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
  CHECK(SwapEndian128(value, Endian128::kNone) == value);
  CHECK(SwapEndian128(value, Endian128::k8in16)[0] == 0x22114433u);
  CHECK(SwapEndian128(value, Endian128::k8in32)[0] == 0x44332211u);
  CHECK(SwapEndian128(value, Endian128::k16in32)[0] == 0x33441122u);
  CHECK(SwapEndian128(value, Endian128::k8in64) ==
        std::array<u32, 4>{0x88776655u, 0x44332211u, 0x00FFEEDDu, 0xCCBBAA99u});
  CHECK(SwapEndian128(value, Endian128::k8in128) ==
        std::array<u32, 4>{0x00FFEEDDu, 0xCCBBAA99u, 0x88776655u, 0x44332211u});
}
