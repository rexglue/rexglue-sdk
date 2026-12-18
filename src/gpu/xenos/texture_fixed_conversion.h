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
/** Texel coordinates are clamped to it. NaN becomes it, as positive NaN and infinity are alike. */
constexpr f32 kTextureCoordinateMax = static_cast<f32>(1 << 24);

/** In the packed conversion, set for a fixed-point format fetched with a fraction num_format. */
constexpr u32 kTextureConversionFractionBit = UINT32_C(1) << 24;
/**
 * In the packed conversion, set for point sampled fractions of 4 to 6 bits, which hosts may decode
 * as 8 bits, and of 10 and 11 bits, which may be loaded as 16. The console expands the stored
 * value.
 */
constexpr u32 kTextureConversionSnapBit = UINT32_C(1) << 25;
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
/** The least field that rounds no fraction of 10 to 16 bits. */
constexpr u32 kTextureConversionExactMinField = 20;
/** The fields of fractions with kTexturePlainSteps and kTexturePlainSignedSteps. */
constexpr u32 kTextureConversionPlainField = 8;
constexpr u32 kTextureConversionPlainSignedField = 7;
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

/** Whether all components are unsigned or gamma, with the signs from xenos::SwizzleSigns. */
constexpr bool AreTextureComponentsUnsignedOrGamma(u8 swizzled_signs) {
  return !((swizzled_signs ^ (swizzled_signs >> 1)) & 0b01010101);
}

/** The field that a fraction of the packed conversion is rounded with. */
constexpr u32 GetTextureFractionField(u32 bits, u32 component) {
  return std::max((bits >> (component * kTextureConversionFieldBits)) & kTextureConversionFieldMask,
                  bits >> kTextureConversionMinFieldShift);
}

/**
 * Packs how the shader converts the host samples of a fixed-point texture to the console's values,
 * after the signs and before the exponent bias, 0 in bits 0:25 for other formats and for unsigned
 * and gamma fractions that aren't rounded. Bits 0:23 hold a field per result component:
 * - For a fraction, half the fractional bits that the result is rounded to, at least the field in
 *   the highest bits.
 * - For an integer, the n of the 2^n - 1 that the normalized value is multiplied by.
 * Both are the width minus 1 for unsigned-biased components.
 *
 * @param swizzled_signs Signs after the swizzle, 2 bits per component, from xenos::SwizzleSigns.
 */
inline u32 GetTextureConversionBits(const xenos::TextureFetch& fetch, u8 swizzled_signs) {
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
          break;
        case xenos::TextureSign::kUnsignedBiased:
          field = width - 1;
          has_over_8_bits |= width == 16;
          break;
        case xenos::TextureSign::kGamma:
          // The bytes of 10 and 11 bits are converted, but the fraction is that of the whole field.
          field = fraction && !is_expanded && (width == 10 || width == 11) ? width : 8;
          break;
        default:
          field = !fraction || (point_sampled && (width == 5 || width == 6)) ? width
                                                                             : std::max(width, 8u);
          break;
      }
    }
    bits |= field << (i * kTextureConversionFieldBits);
  }
  if (fraction) {
    const u32 unconverted = bits & kTextureConversionPointSampledBit;
    bits |= kTextureConversionFractionBit;
    if (point_sampled && (has_4_bits || has_5_or_6_bits ||
                          (has_10_or_11_bits && !(is_expanded && HasTextureGamma(fetch))))) {
      bits |= kTextureConversionSnapBit;
    }
    const u32 min_field = has_over_8_bits                    ? kTextureConversionExactMinField
                          : has_5_or_6_bits && point_sampled ? 0
                                                             : kTextureConversionFilteredMinField;
    bits |= min_field << kTextureConversionMinFieldShift;
    bool is_exact =
        AreTextureComponentsUnsignedOrGamma(swizzled_signs) && !(bits & kTextureConversionSnapBit);
    for (u32 i = 0; i < 4 && is_exact; ++i) {
      is_exact = ((fetch.swizzle >> (i * 3)) & 0b111) >= xenos::REXGPU_SWIZZLE_0 ||
                 GetTextureFractionField(bits, i) >= kTextureConversionExactMinField;
    }
    if (is_exact) {
      return unconverted;
    }
  }
  return bits;
}

/**
 * Which textures the tfetch instructions of a translation can fetch: any, or with
 * kTextureFetchPlainBit only those that need little conversion. They have no exponent bias, no
 * clamp mode applied in the shader, and no unsigned-biased components, and signed and gamma ones
 * only with the bits for these. Fixed-point ones are fractions, not rounded if
 * kTextureConversionFractionBit is clear, and otherwise to 1 / kTexturePlainSteps, or 1 /
 * kTexturePlainSignedSteps if signed.
 */
constexpr u32 kTextureFetchPlainBit = UINT32_C(1) << 0;
constexpr u32 kTextureFetchPlainSignedBit = UINT32_C(1) << 1;
constexpr u32 kTextureFetchPlainGammaBit = UINT32_C(1) << 2;
constexpr u32 kTextureFetchVariantBits = 3;
constexpr f32 kTexturePlainSteps = 65536.0f;
constexpr f32 kTexturePlainSignedSteps = 16384.0f;

/** The variant that can fetch the textures of both. */
constexpr u32 CombineTextureFetchVariants(u32 a, u32 b) {
  return a && b ? a | b : 0;
}

/**
 * The variant for a texture.
 *
 * @param swizzled_signs From xenos::SwizzleSigns, possibly with gamma components made unsigned.
 * @param conversion_bits From GetTextureConversionBits.
 */
inline u32 GetTextureFetchVariant(const xenos::TextureFetch& fetch, u8 swizzled_signs,
                                  u32 conversion_bits) {
  const auto is_clamped_in_shader = [](xenos::ClampMode clamp_mode) {
    return clamp_mode == xenos::ClampMode::kClampToHalfway ||
           clamp_mode == xenos::ClampMode::kMirrorClampToHalfway ||
           clamp_mode == xenos::ClampMode::kMirrorClampToBorder;
  };
  if (fetch.exp_adjust || is_clamped_in_shader(fetch.clamp_x) ||
      is_clamped_in_shader(fetch.clamp_y) ||
      (fetch.dimension == xenos::DataDimension::k3D && is_clamped_in_shader(fetch.clamp_z))) {
    return 0;
  }
  const bool is_converted = (conversion_bits & (kTextureConversionPointSampledBit - 1)) != 0;
  if (is_converted && (!(conversion_bits & kTextureConversionFractionBit) ||
                       (conversion_bits & kTextureConversionSnapBit))) {
    return 0;
  }
  u32 variant = kTextureFetchPlainBit;
  for (u32 i = 0; i < 4; ++i) {
    u32 field = kTextureConversionPlainField;
    switch (static_cast<xenos::TextureSign>((swizzled_signs >> (i * 2)) & 0b11)) {
      case xenos::TextureSign::kUnsignedBiased:
        return 0;
      case xenos::TextureSign::kSigned:
        variant |= kTextureFetchPlainSignedBit;
        field = kTextureConversionPlainSignedField;
        break;
      case xenos::TextureSign::kGamma:
        variant |= kTextureFetchPlainGammaBit;
        break;
      default:
        break;
    }
    if (is_converted && ((fetch.swizzle >> (i * 3)) & 0b111) < xenos::REXGPU_SWIZZLE_0 &&
        GetTextureFractionField(conversion_bits, i) != field) {
      return 0;
    }
  }
  return variant;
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
 */
inline f32 DecodeTextureUnsignedBiased(f32 unsigned_value, u32 width_minus_1, bool normalized) {
  if (!width_minus_1) {
    const f32 doubled = unsigned_value * 2.0f;
    return doubled + -1.0f;
  }
  const f32 half = static_cast<f32>(UINT32_C(1) << width_minus_1);
  const f32 stored = RoundTextureConversionEven(unsigned_value * (half * 2.0f - 1.0f));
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
 */
inline f32 ConvertTextureInteger(f32 value, u32 field, bool point_sampled) {
  const bool is_wide = field >= kTextureConversionWideField;
  f32 scale = std::ldexp(1.0f, static_cast<int>(field)) - (is_wide ? 0.0f : 1.0f);
  const f32 offset = std::min(scale, 0.5f) - 0.5f;
  scale = std::max(scale, 0.5f);
  const f32 scaled = value * scale;
  f32 result = scaled + offset;
  if (point_sampled) {
    result = is_wide ? std::trunc(result) : RoundTextureConversionEven(result);
  }
  return std::min(result, is_wide ? std::trunc(std::nextafter(scale, 0.0f)) : scale);
}

}  // namespace rex::gpu
