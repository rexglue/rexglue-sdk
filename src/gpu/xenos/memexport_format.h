/**
 * @file        gpu/xenos/memexport_format.h
 * @brief       CPU reference for the format conversion of memory export data.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/format.h>

// Mirrors what the DXBC and SPIR-V ExportToMemory emit, and shares the constants of the console
// conversion with them.
namespace rex::gpu::memexport {

/** The format fields of eA.z, GPU_MEMEXPORT_STREAM_CONSTANT in d3d9gpu.h. */
struct StreamFormat {
  xenos::Endian128 endian = xenos::Endian128::kNone;
  /** GPUCOLORFORMAT. */
  u32 format = 0;
  /** GPUSURFACENUMBER: bit 0 signed, bit 1 integer (UREPEAT, SREPEAT, UINTEGER, SINTEGER). */
  u32 numeric_type = 0;
  /** GPUSURFACESWAP_LOW_BLUE. */
  bool swap_red_blue = false;

  constexpr bool IsSigned() const { return (numeric_type & 0b01) != 0; }
  constexpr bool IsInteger() const { return (numeric_type & 0b10) != 0; }
};

constexpr StreamFormat DecodeStreamFormat(u32 ea_z) {
  StreamFormat stream_format;
  stream_format.endian = static_cast<xenos::Endian128>(ea_z & 0b111);
  stream_format.format = (ea_z >> 8) & 0b111111;
  stream_format.numeric_type = (ea_z >> 16) & 0b111;
  stream_format.swap_red_blue = ((ea_z >> 19) & 1) != 0;
  return stream_format;
}

constexpr u32 EncodeStreamFormat(const StreamFormat& stream_format) {
  return std::to_underlying(stream_format.endian) | (stream_format.format << 8) |
         (stream_format.numeric_type << 16) | (u32{stream_format.swap_red_blue} << 19) |
         (u32{0x4B0} << 20);
}

enum class ChannelKind : u8 {
  kFixed,
  kFloat16,
  kFloat32,
};

/** How an export format is packed. Fixed channel widths are without holes, X first. */
struct FormatLayout {
  std::array<u32, 4> widths{};
  u32 element_bytes_log2 = 0;
  ChannelKind kind = ChannelKind::kFixed;

  constexpr u32 ChannelCount() const {
    u32 count = 0;
    while (count < 4 && widths[count]) {
      ++count;
    }
    return count;
  }
};

/** The layout of a GPUCOLORFORMAT, or nothing for a format the shaders do not store. */
constexpr std::optional<FormatLayout> GetFormatLayout(u32 format) {
  using xenos::ColorFormat;
  auto fixed = [](std::array<u32, 4> widths, u32 bytes_log2) {
    return FormatLayout{widths, bytes_log2, ChannelKind::kFixed};
  };
  switch (static_cast<ColorFormat>(format)) {
    case ColorFormat::k_8:
    case ColorFormat::k_8_A:
    case ColorFormat::k_8_B:
      return fixed({8}, 0);
    case ColorFormat::k_1_5_5_5:
      return fixed({5, 5, 5, 1}, 1);
    case ColorFormat::k_5_6_5:
      return fixed({5, 6, 5}, 1);
    case ColorFormat::k_6_5_5:
      return fixed({5, 5, 6}, 1);
    case ColorFormat::k_8_8_8_8:
    case ColorFormat::k_8_8_8_8_A:
    case ColorFormat::k_8_8_8_8_AS_16_16_16_16:
      return fixed({8, 8, 8, 8}, 2);
    case ColorFormat::k_2_10_10_10:
    case ColorFormat::k_2_10_10_10_AS_16_16_16_16:
      return fixed({10, 10, 10, 2}, 2);
    case ColorFormat::k_8_8:
      return fixed({8, 8}, 1);
    case ColorFormat::k_4_4_4_4:
      return fixed({4, 4, 4, 4}, 1);
    case ColorFormat::k_10_11_11:
    case ColorFormat::k_10_11_11_AS_16_16_16_16:
      return fixed({11, 11, 10}, 2);
    case ColorFormat::k_11_11_10:
    case ColorFormat::k_11_11_10_AS_16_16_16_16:
      return fixed({10, 11, 11}, 2);
    case ColorFormat::k_16:
      return fixed({16}, 1);
    case ColorFormat::k_16_16:
      return fixed({16, 16}, 2);
    case ColorFormat::k_16_16_16_16:
      return fixed({16, 16, 16, 16}, 3);
    case ColorFormat::k_16_FLOAT:
      return FormatLayout{{16}, 1, ChannelKind::kFloat16};
    case ColorFormat::k_16_16_FLOAT:
      return FormatLayout{{16, 16}, 2, ChannelKind::kFloat16};
    case ColorFormat::k_16_16_16_16_FLOAT:
      return FormatLayout{{16, 16, 16, 16}, 3, ChannelKind::kFloat16};
    case ColorFormat::k_32_FLOAT:
      return FormatLayout{{32}, 2, ChannelKind::kFloat32};
    case ColorFormat::k_32_32_FLOAT:
      return FormatLayout{{32, 32}, 3, ChannelKind::kFloat32};
    case ColorFormat::k_32_32_32_32_FLOAT:
      return FormatLayout{{32, 32, 32, 32}, 4, ChannelKind::kFloat32};
    default:
      return std::nullopt;
  }
}

enum class Conversion : u8 {
  /** Direct3D rules: NaN to 0, scale in float, add 0.5 away from zero and truncate. */
  kHost,
  /**
   * The console model: NaN saturates by sign, normalized channels go through 23 bit fixed point
   * and round half up, integer channels round half up with a wider negative threshold, and
   * swap_rb makes 32_FLOAT export alpha and 32_32_FLOAT export red and alpha.
   */
  kConsole,
};

/** The fixed point fraction bits of the console normalized conversion. */
inline constexpr u32 kNormFractionBits = 23;
/** The console NaN replacement, ORed with the sign bit of the NaN. */
inline constexpr u32 kNaNSaturateBits = 0x7F800000;

/** Magnitude bits of a normalized channel, 2^m - 1 being its scale. */
constexpr u32 NormMagnitudeBits(u32 width, bool is_signed) {
  return width - u32{is_signed};
}

/** Right shift from the fixed point value to the quotient of its scale. */
constexpr u32 NormQuotientShift(u32 width, bool is_signed) {
  return kNormFractionBits - NormMagnitudeBits(width, is_signed);
}

constexpr u32 NormRemainderMask(u32 width, bool is_signed) {
  return (u32{1} << NormQuotientShift(width, is_signed)) - 1;
}

/** Fraction from which a negative integer channel steps away from zero in the console model. */
constexpr f32 NegativeRoundThreshold(u32 width) {
  return 0.5f + static_cast<f32>(u32{1} << width) * 0x1p-24f;
}

constexpr f32 IntegerMin(u32 width, bool is_signed) {
  return is_signed ? -static_cast<f32>(u32{1} << (width - 1)) : 0.0f;
}

constexpr f32 IntegerMax(u32 width, bool is_signed) {
  return static_cast<f32>((u32{1} << (width - u32{is_signed})) - 1);
}

/**
 * round(q * (2^m - 1) / 2^23), ties toward +infinity, in 32 bit integers as the shaders compute
 * it, splitting q into a quotient and a remainder of 2^(23 - m).
 */
constexpr i32 NormalizeFixedSplit(i32 q, u32 width, bool is_signed) {
  const u32 magnitude_bits = NormMagnitudeBits(width, is_signed);
  const i32 quotient = q >> NormQuotientShift(width, is_signed);
  const i32 remainder = q & static_cast<i32>(NormRemainderMask(width, is_signed));
  const i32 correction =
      ((remainder << magnitude_bits) - q + (i32{1} << (kNormFractionBits - 1))) >>
      kNormFractionBits;
  return quotient + correction;
}

/** The same rounding in 64 bit integers, for checking NormalizeFixedSplit. */
constexpr i64 NormalizeFixedExact(i32 q, u32 width, bool is_signed) {
  const i64 scale = (i64{1} << NormMagnitudeBits(width, is_signed)) - 1;
  const i64 numerator = i64{q} * scale + (i64{1} << (kNormFractionBits - 1));
  // Floor division by 2^23.
  return numerator >> kNormFractionBits;
}

/** The console NaN handling, an infinity of the sign of the NaN. */
inline f32 SaturateNaN(f32 value) {
  if (!std::isnan(value)) {
    return value;
  }
  return std::bit_cast<f32>((std::bit_cast<u32>(value) & 0x80000000u) | kNaNSaturateBits);
}

/** The console integer rounding of a value already in the range of the channel. */
inline f32 RoundIntegerConsole(f32 value, u32 width, bool is_signed) {
  const f32 integral = std::trunc(value);
  const f32 fraction = std::abs(value - integral);
  const bool negative = is_signed && value < 0.0f;
  const f32 threshold = negative ? NegativeRoundThreshold(width) : 0.5f;
  if (fraction >= threshold) {
    return integral + (negative ? -1.0f : 1.0f);
  }
  return integral;
}

/** Converts one fixed point channel to its two's complement bits, masked to width. */
inline u32 ConvertFixedChannel(f32 value, u32 width, bool is_signed, bool is_integer,
                               Conversion conversion) {
  const bool console = conversion == Conversion::kConsole;
  if (std::isnan(value)) {
    value = console ? SaturateNaN(value) : 0.0f;
  }
  if (is_integer) {
    value = std::clamp(value, IntegerMin(width, is_signed), IntegerMax(width, is_signed));
    if (console) {
      value = RoundIntegerConsole(value, width, is_signed);
    }
  } else {
    value = std::clamp(value, is_signed ? -1.0f : 0.0f, 1.0f);
    if (console) {
      const auto q = static_cast<i32>(value * 0x1p23f);
      value = static_cast<f32>(NormalizeFixedSplit(q, width, is_signed));
    } else {
      value *= IntegerMax(width, is_signed);
    }
  }
  // Both models end with the bias away from zero and a truncation, which keeps integral values.
  i32 integer;
  if (is_signed) {
    const f32 biased = value + std::copysign(0.5f, value);
    integer = static_cast<i32>(biased);
  } else {
    const f32 biased = value + 0.5f;
    integer = static_cast<i32>(static_cast<u32>(biased));
  }
  const u32 mask = width >= 32 ? ~u32{0} : (u32{1} << width) - 1;
  return static_cast<u32>(integer) & mask;
}

/** IEEE half with round to nearest even, as f32tof16 and packHalf2x16 give for exact inputs. */
inline u32 FloatToIEEEHalf(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 sign = (bits >> 16) & 0x8000u;
  const u32 abs_bits = bits & 0x7FFFFFFFu;
  if (abs_bits > 0x7F800000u) {
    return sign | 0x7E00u;
  }
  if (abs_bits >= 0x477FF000u) {
    return sign | 0x7C00u;
  }
  if (abs_bits < 0x38800000u) {
    // Denormal or zero. Below 2^-25 the result is 0.
    const u32 shift = 126 - (abs_bits >> 23);
    if (shift > 24) {
      return sign;
    }
    const u32 mantissa = (abs_bits & 0x7FFFFFu) | 0x800000u;
    u32 half = mantissa >> shift;
    const u32 rest = mantissa & ((u32{1} << shift) - 1);
    const u32 halfway = u32{1} << (shift - 1);
    if (rest > halfway || (rest == halfway && (half & 1))) {
      ++half;
    }
    return sign | half;
  }
  u32 half = (abs_bits - 0x38000000u) >> 13;
  const u32 rest = abs_bits & 0x1FFFu;
  if (rest > 0x1000u || (rest == 0x1000u && (half & 1))) {
    ++half;
  }
  return sign | half;
}

/** A packed element before the endian swap. Only the element size of it is stored. */
struct PackedElement {
  std::array<u32, 4> dwords{};
  u32 element_bytes_log2 = 0;
};

/** Packs one eM value, or nothing for a format that is not stored. */
inline std::optional<PackedElement> PackElement(const StreamFormat& stream_format,
                                                std::array<f32, 4> value, Conversion conversion) {
  const std::optional<FormatLayout> layout = GetFormatLayout(stream_format.format);
  if (!layout) {
    return std::nullopt;
  }
  const bool console = conversion == Conversion::kConsole;
  const std::array<f32, 4> original = value;
  if (stream_format.swap_red_blue) {
    std::swap(value[0], value[2]);
  }
  PackedElement packed;
  packed.element_bytes_log2 = layout->element_bytes_log2;
  switch (layout->kind) {
    case ChannelKind::kFixed: {
      if (layout->widths[0] == 16 && layout->ChannelCount() == 4) {
        for (u32 i = 0; i < 4; ++i) {
          packed.dwords[i >> 1] |= ConvertFixedChannel(value[i], 16, stream_format.IsSigned(),
                                                       stream_format.IsInteger(), conversion)
                                   << ((i & 1) * 16);
        }
        break;
      }
      u32 offset = 0;
      for (u32 i = 0; i < layout->ChannelCount(); ++i) {
        packed.dwords[0] |=
            ConvertFixedChannel(value[i], layout->widths[i], stream_format.IsSigned(),
                                stream_format.IsInteger(), conversion)
            << offset;
        offset += layout->widths[i];
      }
    } break;
    case ChannelKind::kFloat16:
      for (u32 i = 0; i < layout->ChannelCount(); ++i) {
        packed.dwords[i >> 1] |= FloatToIEEEHalf(value[i]) << ((i & 1) * 16);
      }
      break;
    case ChannelKind::kFloat32:
      if (console && stream_format.swap_red_blue && layout->ChannelCount() < 4) {
        // Red stays in X, and the last channel takes alpha.
        value = original;
        value[layout->ChannelCount() - 1] = original[3];
      }
      for (u32 i = 0; i < layout->ChannelCount(); ++i) {
        packed.dwords[i] = std::bit_cast<u32>(value[i]);
      }
      break;
  }
  return packed;
}

/** The endian swap of a packed element, in dwords of the element and bytes of each dword. */
inline std::array<u32, 4> SwapEndian128(std::array<u32, 4> dwords, xenos::Endian128 endian) {
  if (endian == xenos::Endian128::k8in64) {
    dwords = {dwords[1], dwords[0], dwords[3], dwords[2]};
    endian = xenos::Endian128::k8in32;
  } else if (endian == xenos::Endian128::k8in128) {
    dwords = {dwords[3], dwords[2], dwords[1], dwords[0]};
    endian = xenos::Endian128::k8in32;
  }
  for (u32& dword : dwords) {
    if (endian == xenos::Endian128::k8in16 || endian == xenos::Endian128::k8in32) {
      dword = ((dword & 0x00FF00FFu) << 8) | ((dword >> 8) & 0x00FF00FFu);
    }
    if (endian == xenos::Endian128::k8in32 || endian == xenos::Endian128::k16in32) {
      dword = (dword << 16) | (dword >> 16);
    }
  }
  return dwords;
}

}  // namespace rex::gpu::memexport
