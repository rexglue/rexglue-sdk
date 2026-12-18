/**
 * @file        gpu/xenos/texture_fixed_conversion.h
 * @brief       Fixed-point texture fetch results converted to the values the console returns.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/texture.h>

namespace rex::gpu {

/** Texel fraction added to fetch coordinates so the host picks the texel the console truncates to.
 */
constexpr f32 kTextureCoordinateRoundingOffset = 1.5f / 1024.0f;

/** In the packed conversion, set for a fixed-point format fetched with a normalized num_format. */
constexpr u32 kTextureConversionNormalizedBit = UINT32_C(1) << 24;
/** In the packed conversion, set for a point sampled fetch constant. */
constexpr u32 kTextureConversionPointSampledBit = UINT32_C(1) << 26;
/** The fields of the 4 result components in the packed conversion, 6 bits each. */
constexpr u32 kTextureConversionFieldBits = 6;
constexpr u32 kTextureConversionComponentMask = (UINT32_C(1) << 24) - 1;

/** Whether the fetch constant samples a single texel: point filters and mips, no anisotropy. */
constexpr bool IsTextureFetchPointSampled(const xenos::TextureFetch& fetch) {
  return fetch.mag_filter == xenos::TextureFilter::kPoint &&
         fetch.min_filter == xenos::TextureFilter::kPoint &&
         (fetch.mip_filter == xenos::TextureFilter::kPoint ||
          fetch.mip_filter == xenos::TextureFilter::kBaseMap) &&
         fetch.aniso_filter == xenos::AnisoFilter::kDisabled;
}

/**
 * Packs how the shader converts the host samples of a fixed-point texture to the console's values,
 * after the signs and before the exponent bias. Bits 0:23 hold a 6 bit field per result component:
 * bits 0:3 the bit count of its source component minus 1, bits 4:5 its xenos::TextureSign. The
 * source follows the guest swizzle, clamped to the last stored component as the host formats
 * expand them. Constant components and components over 16 bits have no field. Gamma components
 * have one only with a normalized num_format, with no bit count. Unsigned components of a
 * normalized num_format carry the bit count only when 4 to 6 bits and point sampled. Bit 24 is
 * set for a normalized num_format of a fixed-point format, and bit 26 for a point sampled fetch
 * constant of any format.
 *
 * @param swizzled_signs Signs after the swizzle, 2 bits per component, from xenos::SwizzleSigns.
 */
inline u32 GetTextureFixedConversionBits(const xenos::TextureFetch& fetch, u8 swizzled_signs) {
  const bool point_sampled = IsTextureFetchPointSampled(fetch);
  u32 bits = point_sampled ? kTextureConversionPointSampledBit : 0;
  const xenos::FormatInfo& format_info = *xenos::FormatInfo::Get(fetch.format);
  if (!format_info.fixed) {
    return bits;
  }
  if (!fetch.num_format) {
    bits |= kTextureConversionNormalizedBit;
  }
  u32 last_stored_component = 0;
  for (u32 i = 1; i < 4; ++i) {
    if (format_info.component_bits[i]) {
      last_stored_component = i;
    }
  }
  for (u32 i = 0; i < 4; ++i) {
    u32 source_component = (fetch.swizzle >> (i * 3)) & 0b111;
    if (source_component >= xenos::REXGPU_SWIZZLE_0) {
      continue;
    }
    source_component = std::min(source_component, last_stored_component);
    const auto sign = static_cast<xenos::TextureSign>((swizzled_signs >> (i * 2)) & 0b11);
    const u32 width = format_info.component_bits[source_component];
    if (!width || width > 16) {
      continue;
    }
    bool has_width = true;
    if (sign == xenos::TextureSign::kGamma) {
      if (fetch.num_format) {
        continue;
      }
      has_width = false;
    } else if (!fetch.num_format && sign == xenos::TextureSign::kUnsigned) {
      has_width = point_sampled && width >= 4 && width <= 6;
    }
    u32 field = static_cast<u32>(std::to_underlying(sign)) << 4;
    if (has_width) {
      field |= width - 1;
    }
    bits |= field << (i * kTextureConversionFieldBits);
  }
  return bits;
}

/** Round to nearest even, as GLSL roundEven. */
inline f32 RoundTextureConversionEven(f32 value) {
  return std::nearbyint(value);
}

/**
 * An unsigned-biased component as signed offset binary, (n - 2^(w-1)) / (2^(w-1) - 1) for the
 * stored value n of w bits, from the host's unsigned n / (2^w - 1). With no bit count or 1 bit,
 * 2u - 1.
 *
 * @param normalized A normalized num_format, which clamps the value to -1 and rounds an 8 bit
 * component half up to a multiple of 2^-14.
 * @param point_sampled A fetch with point mag and min filters in its instruction. Its sample is
 * one texel, rounded to the stored value. A filtered sample keeps the value between texels.
 */
inline f32 DecodeTextureUnsignedBiased(f32 unsigned_value, u32 width_minus_1, bool normalized,
                                       bool point_sampled) {
  if (!width_minus_1) {
    const f32 doubled = unsigned_value * 2.0f;
    return doubled + -1.0f;
  }
  const f32 half = static_cast<f32>(UINT32_C(1) << width_minus_1);
  const f32 scaled = unsigned_value * (half * 2.0f - 1.0f);
  const f32 stored = point_sampled ? RoundTextureConversionEven(scaled) : scaled;
  const f32 offset_binary = stored - half;
  const f32 value = offset_binary / (half - 1.0f);
  if (!normalized) {
    return value;
  }
  if (width_minus_1 != 7) {
    return std::max(value, -1.0f);
  }
  return std::floor(std::max(value, -1.0f) * 16384.0f + 0.5f) * (1.0f / 16384.0f);
}

/**
 * A point sampled unsigned component of w bits as the console expands it, n * (2^w + 1) / 2^(2w),
 * repeating its bits twice, from the host's n / (2^w - 1).
 */
inline f32 ExpandTexturePointSampledUnsigned(f32 unsigned_value, u32 width_minus_1) {
  const f32 pow2_width = static_cast<f32>(UINT32_C(2) << width_minus_1);
  const f32 texel = RoundTextureConversionEven(unsigned_value * (pow2_width - 1.0f));
  return texel * (pow2_width + 1.0f) / (pow2_width * pow2_width);
}

/** An unsigned normalized result rounded to 16 fractional bits. */
inline f32 RoundTextureUnsignedToQ16(f32 value) {
  return RoundTextureConversionEven(value * 65536.0f) * (1.0f / 65536.0f);
}

/**
 * The normalized num_format conversion of a component with its packed field: point sampled 4 to 6
 * bit unsigned components expanded, unsigned ones rounded to 16 fractional bits, and
 * unsigned-biased ones clamped to -1.
 *
 * @param point_sampling_possible Whether the fetch instruction may sample a single texel.
 */
inline f32 ConvertTextureNormalized(f32 value, u32 field, bool point_sampling_possible) {
  const u32 sign = field >> 4;
  if (point_sampling_possible && field - 1 < 15) {
    value = ExpandTexturePointSampledUnsigned(value, field & 0xF);
  }
  if (sign == std::to_underlying(xenos::TextureSign::kUnsigned)) {
    value = RoundTextureUnsignedToQ16(value);
  } else if (sign == std::to_underlying(xenos::TextureSign::kUnsignedBiased)) {
    value = std::max(value, -1.0f);
  }
  return value;
}

/**
 * The integer num_format conversion of a component with its packed field: scaled by 2^w - 1 when
 * unsigned and 2^(w-1) - 1 when signed or unsigned-biased, 1 bit unsigned-biased by 0.5 and offset
 * by -0.5, then rounded when point sampled.
 *
 * @param point_sampled Whether the fetch instruction may and the fetch constant does sample a
 *     single texel.
 */
inline f32 ConvertTextureInteger(f32 value, u32 field, bool point_sampled) {
  u32 shift = (field & 0xF) + 1;
  if ((field >> 4) - 1 < 2) {
    --shift;
  }
  f32 scale = static_cast<f32>((UINT32_C(1) << shift) - 1);
  const f32 offset = std::min(scale, 0.5f) - 0.5f;
  scale = std::max(scale, 0.5f);
  const f32 scaled = value * scale;
  const f32 result = scaled + offset;
  return point_sampled ? RoundTextureConversionEven(result) : result;
}

}  // namespace rex::gpu
