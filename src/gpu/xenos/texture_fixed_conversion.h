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

/**
 * The console truncates texture coordinates toward zero to this fraction of a texel of the base
 * level before it picks the texels and the weights of linear filtering.
 */
constexpr f32 kTextureCoordinateFractions = 64.0f;
/**
 * Error of the host's interpolation in a normalized coordinate, added to its magnitude before the
 * truncation so coordinates at texel centers don't blend 1/64 of the previous texel.
 */
constexpr f32 kTextureCoordinateInterpolationError = 1.0f / static_cast<f32>(1 << 21);
/** Texel coordinates are clamped to it with their sign. NaN becomes it with the sign of the NaN. */
constexpr f32 kTextureCoordinateMax = static_cast<f32>(1 << 24);
/** mip_filter of fetch constant word 3. */
constexpr u32 kTextureMipFilterShift = 23;
constexpr u32 kTextureMipFilterBits = 2;

/** In the packed conversion, set for a fixed-point format fetched with a fraction num_format. */
constexpr u32 kTextureConversionFractionBit = UINT32_C(1) << 24;
/**
 * In the packed conversion, set for point sampled fractions of 4 to 6 bits, which hosts may decode
 * as 8 bits, and of 10 and 11 bits, which may be loaded as 16. The console expands the stored
 * value.
 */
constexpr u32 kTextureConversionSnapBit = UINT32_C(1) << 25;
/**
 * In the packed conversion of an integer fetch, set when the flagged components are gamma
 * components that the texture cache loaded as linear, whose integer is the field bits times
 * 2^(8 - field). Clear, they are signed components that the cache fetched as unsigned, whose
 * integer is the two's complement of the field bits.
 */
constexpr u32 kTextureConversionLoadedGammaBit = kTextureConversionSnapBit;
/** The flags of the 4 result components in the packed conversion of an integer fetch. */
constexpr u32 kTextureConversionComponentFlagShift = 28;
constexpr u32 kTextureConversionComponentFlagMask = UINT32_C(0xF)
                                                    << kTextureConversionComponentFlagShift;
/**
 * In the packed conversion, set for a point sampled fetch constant where the integers of single
 * texels are whole.
 */
constexpr u32 kTextureConversionPointSampledBit = UINT32_C(1) << 26;
/**
 * In the packed conversion of a format that is not fixed-point, set if the exponent bias is added
 * to the exponent field, as a product could be too small or too large for a float.
 */
constexpr u32 kTextureConversionAddExponentBit = UINT32_C(1) << 27;
/** The bits that equal kTextureConversionAddExponentBit then. Fractions have others in its place.
 */
constexpr u32 kTextureConversionAddExponentMask =
    kTextureConversionAddExponentBit | kTextureConversionFractionBit;
/** The fields of the 4 result components in the packed conversion, 6 bits each. */
constexpr u32 kTextureConversionFieldBits = 6;
constexpr u32 kTextureConversionFieldMask = (UINT32_C(1) << kTextureConversionFieldBits) - 1;
/** The least field of every component in a fraction, in the highest 5 bits. */
constexpr u32 kTextureConversionMinFieldShift = 27;
/** The least field of a fraction that may be filtered. */
constexpr u32 kTextureConversionFilteredMinField = 7;
/** In the packed conversion, the bits of a least field above kTextureConversionFilteredMinField. */
constexpr u32 kTextureConversionHighMinFieldMask = ~kTextureConversionFilteredMinField
                                                   << kTextureConversionMinFieldShift;
static_assert((kTextureConversionFilteredMinField & (kTextureConversionFilteredMinField + 1)) == 0);
/** The least field that rounds no fraction of 10 to 16 bits. */
constexpr u32 kTextureConversionExactMinField = 20;
/** The least field of integers loaded as fractions of 2^n, not of 2^n - 1. */
constexpr u32 kTextureConversionWideField = 23;

/** Whether the fetch constant samples a single texel: point filters and mips, no anisotropy. */
constexpr bool IsTextureFetchPointSampled(const xenos::TextureFetch& fetch) {
  return fetch.mag_filter == xenos::TextureFilter::kPoint &&
         fetch.min_filter == xenos::TextureFilter::kPoint &&
         (fetch.mip_filter == xenos::TextureFilter::kPoint ||
          fetch.mip_filter == xenos::TextureFilter::kBaseMap) &&
         fetch.aniso_filter == xenos::AnisoFilter::kDisabled;
}

/** Whether a component is gamma. */
constexpr bool HasTextureGamma(const xenos::TextureFetch& fetch) {
  return fetch.sign_x == xenos::TextureSign::kGamma || fetch.sign_y == xenos::TextureSign::kGamma ||
         fetch.sign_z == xenos::TextureSign::kGamma || fetch.sign_w == xenos::TextureSign::kGamma;
}

/**
 * Whether the integers of single texels are fractional on the console: what DXT5A, DXN and CTX1
 * interpolate, and the linear values of gamma components of other formats than those with up to 8
 * bits per component.
 */
constexpr bool HasTextureFractionalIntegers(const xenos::TextureFetch& fetch) {
  const bool has_gamma = HasTextureGamma(fetch);
  switch (fetch.format) {
    case xenos::TextureFormat::k_DXT5A:
    case xenos::TextureFormat::k_DXN:
    case xenos::TextureFormat::k_CTX1:
      return true;
    case xenos::TextureFormat::k_DXT3A:
    case xenos::TextureFormat::k_24_8:
    case xenos::TextureFormat::k_16:
    case xenos::TextureFormat::k_16_INTERLACED:
    case xenos::TextureFormat::k_16_MPEG:
    case xenos::TextureFormat::k_16_16_MPEG:
    case xenos::TextureFormat::k_16_MPEG_INTERLACED:
    case xenos::TextureFormat::k_16_16_MPEG_INTERLACED:
    case xenos::TextureFormat::k_16_16:
    case xenos::TextureFormat::k_16_16_16_16:
    case xenos::TextureFormat::k_32:
    case xenos::TextureFormat::k_32_32:
    case xenos::TextureFormat::k_32_32_32_32:
      return has_gamma;
    default:
      return has_gamma && xenos::IsExpandedTo16Format(fetch.format);
  }
}

/**
 * Packs how the shader converts the host samples of a fixed-point texture to the console's values,
 * after the signs and before the exponent bias, 0 in bits 0:25 for other formats. Bits 0:23 hold a
 * field per result component:
 * - For a fraction, half the fractional bits that the result is rounded to, at least the field in
 *   the highest bits.
 * - For an integer, the n of the 2^n - 1 that the normalized value is multiplied by.
 * Both are the width minus 1 for unsigned-biased components.
 *
 * An integer fetch of a component that the cache read as unsigned has the component's flag in bits
 * 28:31 and its field is the width. These are a gamma component of 10 or 11 bits that the cache
 * loaded as linear, with kTextureConversionLoadedGammaBit set, and a signed component of 1 to 16
 * bits, with it clear.
 *
 * @param swizzled_signs Signs after the swizzle, 2 bits per component, from xenos::SwizzleSigns.
 * @param unsigned_mask The result components whose sign the cache replaced with unsigned, 1 bit
 *     each. A gamma component loaded as linear and a signed one are never in it together.
 */
inline u32 GetTextureConversionBits(const xenos::TextureFetch& fetch, u8 swizzled_signs,
                                    u32 unsigned_mask = 0) {
  const bool point_sampled = IsTextureFetchPointSampled(fetch);
  u32 bits =
      point_sampled && !HasTextureFractionalIntegers(fetch) ? kTextureConversionPointSampledBit : 0;
  const xenos::FormatInfo& format_info = *xenos::FormatInfo::Get(fetch.format);
  if (!format_info.fixed) {
    const bool is_32_bit_float = fetch.format == xenos::TextureFormat::k_32_FLOAT ||
                                 fetch.format == xenos::TextureFormat::k_32_32_FLOAT ||
                                 fetch.format == xenos::TextureFormat::k_32_32_32_FLOAT ||
                                 fetch.format == xenos::TextureFormat::k_32_32_32_32_FLOAT;
    if (is_32_bit_float && fetch.exp_adjust) {
      bits |= kTextureConversionAddExponentBit;
    }
    return bits;
  }
  u32 stored_components = 1;
  bool has_4_bits = false, has_5_or_6_bits = false, has_10_or_11_bits = false,
       has_over_8_bits = false;
  const bool is_expanded = xenos::IsExpandedTo16Format(fetch.format);
  for (u32 i = 0; i < 4; ++i) {
    const u32 width = format_info.component_bits[i];
    if (width) {
      stored_components = i + 1;
    }
    has_4_bits |= width == 4;
    has_5_or_6_bits |= width == 5 || width == 6;
    has_10_or_11_bits |= width == 10 || width == 11;
  }
  has_over_8_bits = has_10_or_11_bits && !is_expanded;
  const bool fraction = !fetch.num_format;
  for (u32 i = 0; i < 4; ++i) {
    const u32 source_component = (fetch.swizzle >> (i * 3)) & 0b111;
    u32 field;
    if (source_component >= xenos::REXGPU_SWIZZLE_0) {
      // 0 and 1 stay.
      field = fraction ? kTextureConversionExactMinField : 1;
    } else {
      const u32 width = format_info.component_bits[source_component % stored_components];
      switch (static_cast<xenos::TextureSign>((swizzled_signs >> (i * 2)) & 0b11)) {
        case xenos::TextureSign::kSigned:
          // 1 and 4 bits are loaded as 8.
          field = width == 1 || (fraction && width == 4) ? 7 : width - 1;
          has_over_8_bits |= width == 16;
          if (!fraction && width <= 16 && ((unsigned_mask >> i) & 1)) {
            field = width;
            bits |= UINT32_C(1) << (kTextureConversionComponentFlagShift + i);
          }
          break;
        case xenos::TextureSign::kUnsignedBiased:
          field = width - 1;
          has_over_8_bits |= width == 16;
          break;
        case xenos::TextureSign::kGamma:
          // The bytes of 10 and 11 bits are converted, but the fraction is that of the whole field.
          field = fraction && !is_expanded && (width == 10 || width == 11) ? width : 8;
          if (!fraction && !is_expanded && (width == 10 || width == 11) &&
              ((unsigned_mask >> i) & 1)) {
            field = width;
            bits |= kTextureConversionLoadedGammaBit |
                    (UINT32_C(1) << (kTextureConversionComponentFlagShift + i));
          }
          break;
        default:
          if (!fraction || (point_sampled && (width == 5 || width == 6))) {
            field = width;
          } else if (is_expanded && width == 2) {
            // The 2 bit channel rounds on the grid of the 10 bit channels.
            field = 10;
          } else {
            field = std::max(width, 8u);
          }
          break;
      }
    }
    bits |= field << (i * kTextureConversionFieldBits);
  }
  if (fraction) {
    bits |= kTextureConversionFractionBit;
    if (point_sampled && (has_4_bits || has_5_or_6_bits ||
                          (has_10_or_11_bits && !(is_expanded && HasTextureGamma(fetch))))) {
      bits |= kTextureConversionSnapBit;
    }
    const u32 min_field = has_over_8_bits                    ? kTextureConversionExactMinField
                          : has_5_or_6_bits && point_sampled ? 0
                                                             : kTextureConversionFilteredMinField;
    bits |= min_field << kTextureConversionMinFieldShift;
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
 * A gamma component that the host filtered as it is stored, as the console converts 8 bits: to
 * 255ths, whole ones for a single texel.
 */
inline f32 ConvertTextureGamma(f32 value, bool point_sampled) {
  const f32 stored = value * 255.0f;
  // Hosts may not decode the first value of a piece exactly, and the pieces do not meet at 192.
  const f32 piece = stored + 1.0f / 256.0f;
  const f32 scale =
      piece >= 96.0f ? (piece >= 192.0f ? 2.0f : 1.0f) : (piece >= 64.0f ? 0.5f : 0.25f);
  const f32 offset =
      piece >= 96.0f ? (piece >= 192.0f ? -255.0f : -64.0f) : (piece >= 64.0f ? -16.0f : 0.0f);
  f32 linear = stored * scale + offset;
  if (point_sampled) {
    linear = std::floor(linear + (0.5f + 1.0f / 256.0f));
  }
  return linear / 255.0f;
}

/**
 * The fraction of a component with its field, rounded and clamped to -1.
 *
 * @param snap Whether the fetch instruction may sample a single texel and
 *     kTextureConversionSnapBit is set, for a multiple of 1 / (2^field - 1) before the rounding.
 * @param min_field The least field, at least kTextureConversionFilteredMinField where the fetch
 *     instruction can't sample a single texel.
 */
inline f32 ConvertTextureFraction(f32 value, u32 field, u32 min_field, bool snap) {
  if (snap && min_field <= kTextureConversionFilteredMinField) {
    // The snap field is the grid field k. With d = 2^k - 1, the stored value s is at
    // s * (2^k + 1) + s / d on the grid of 2^-2k, and s / d rounds to 0 below half of d and to the
    // sign of s from there. Every step is exact in float32, with no float quotient of s and d.
    const int k = static_cast<int>(std::max({field, min_field, u32{1}}));
    const f32 steps = std::ldexp(1.0f, k) - 1.0f;
    const f32 stored = RoundTextureConversionEven(value * steps);
    const f32 carry = std::trunc(std::ldexp(stored, 1 - k));
    const f32 inverse = std::ldexp(1.0f, -k);
    return std::max(((stored + carry) * inverse + stored) * inverse, -1.0f);
  }
  if (snap) {
    const u32 snap_field = std::max(field, std::min(min_field, kTextureConversionFilteredMinField));
    const f32 steps = std::max(std::ldexp(1.0f, static_cast<int>(snap_field)) - 1.0f, 1.0f);
    value = RoundTextureConversionEven(value * steps) / steps;
  }
  const f32 scale = std::ldexp(1.0f, static_cast<int>(2 * std::max(field, min_field)));
  return std::max(RoundTextureConversionEven(value * scale) / scale, -1.0f);
}

/**
 * The integer of a component with its field: scaled by 2^field - 1, or 0.5 with an offset of -0.5
 * for 1 bit unsigned-biased, then rounded when point sampled. From kTextureConversionWideField up,
 * scaled by 2^field, truncated when point sampled, and at most what 2^field - 1 is truncated to.
 *
 * @param point_sampled Whether the fetch instruction may and the fetch constant does sample a
 *     single texel.
 * @param loaded_gamma Whether the component is a gamma component that the cache loaded as linear,
 *     for the result multiplied by 2^(8 - field) after the clamp.
 * @param twos_complement Whether the component is a signed one that the cache fetched as unsigned,
 *     for 2^field subtracted from a result of at least 2^(field - 1) after the clamp.
 */
inline f32 ConvertTextureInteger(f32 value, u32 field, bool point_sampled,
                                 bool loaded_gamma = false, bool twos_complement = false) {
  const bool is_wide = field >= kTextureConversionWideField;
  f32 scale = std::ldexp(1.0f, static_cast<int>(field)) - (is_wide ? 0.0f : 1.0f);
  const f32 offset = std::min(scale, 0.5f) - 0.5f;
  scale = std::max(scale, 0.5f);
  const f32 scaled = value * scale;
  f32 result = scaled + offset;
  if (point_sampled) {
    result = is_wide ? std::trunc(result) : RoundTextureConversionEven(result);
  }
  result = std::min(result, is_wide ? std::trunc(std::nextafter(scale, 0.0f)) : scale);
  if (twos_complement) {
    const f32 range = std::ldexp(1.0f, static_cast<int>(field));
    return result >= range * 0.5f ? result - range : result;
  }
  return loaded_gamma ? result * std::ldexp(1.0f, 8 - static_cast<int>(field)) : result;
}

}  // namespace rex::gpu
