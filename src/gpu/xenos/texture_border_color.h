/**
 * @file        gpu/xenos/texture_border_color.h
 * @brief       Host border color of a texture fetch constant.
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
#include <utility>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/texture_lacking_components.h"
#include "xenos/shader/texture_border_code.h"

namespace rex::gpu {

/** What the host sampler holds for a border color component of the byte b and w channel bits. */
enum class TextureBorderValue : u8 {
  kUnsigned,              /**< The unsigned fraction of b. */
  kZero,                  /**< 0. */
  kBiasedZero,            /**< 2^(w-1) / (2^w - 1), and 0.5 for 1 bit. */
  kGammaStored,           /**< The stored value that the gamma curve makes b / 255. */
  kTwosComplementMaximum, /**< (2^(w-1) - 1) / (2^w - 1). */
  kGammaInteger,          /**< b * 2^(w-8) / (2^w - 1). */
  kOne,                   /**< 1. */
};

/** The bits of each component in the packed values of GetTextureBorderValues. */
constexpr u32 kTextureBorderValueBits = 8;
/** The bits of the TextureBorderValue in the bits of a component. The width is above them. */
constexpr u32 kTextureBorderValueRuleBits = 3;

/** Returns the byte of a border color component, 255 for a W that the fetch constant forces. */
constexpr u32 GetTextureBorderByte(xenos::BorderColor border_color, bool force_w_to_max,
                                   u32 component) {
  if (force_w_to_max && component == 3) {
    return 255;
  }
  return fetch::kBorderColors8[std::to_underlying(border_color)][component];
}

/**
 * Returns the packed TextureBorderValue and width of one border color component, 0 where the host
 * value is the unsigned fraction.
 *
 * @param byte The byte of the border color component.
 * @param sign The sign mode that the shader applies to the component.
 * @param integer True for an integer num_format.
 * @param width The bits of the channel, 0 for a format with no fixed-point channel.
 * @param twos_complement True for a signed component that is sampled as unsigned.
 * @param gamma_integer True for a gamma component of 10 or 11 bits that is loaded as linear and
 *     fetched as an integer.
 */
constexpr u32 GetTextureBorderComponentValue(u32 byte, xenos::TextureSign sign, bool integer,
                                             u32 width, bool twos_complement, bool gamma_integer) {
  const auto pack = [](TextureBorderValue value, u32 value_width = 0) {
    return std::to_underlying(value) | (value_width << kTextureBorderValueRuleBits);
  };
  // A width of 32 has the values of 31 in float32.
  const u32 sized_width = std::clamp(width, u32{1}, u32{31});
  const u32 zero = byte ? pack(TextureBorderValue::kZero) : pack(TextureBorderValue::kUnsigned);
  switch (sign) {
    case xenos::TextureSign::kSigned:
      if (byte != 255) {
        return zero;
      }
      if (twos_complement) {
        return pack(TextureBorderValue::kTwosComplementMaximum, sized_width);
      }
      return integer && width == 1 ? pack(TextureBorderValue::kZero)
                                   : pack(TextureBorderValue::kUnsigned);
    case xenos::TextureSign::kUnsignedBiased:
      // A 1 bit integer is the value less 1, which is 0 for both bytes.
      if (integer && width == 1) {
        return byte == 255 ? pack(TextureBorderValue::kUnsigned) : pack(TextureBorderValue::kOne);
      }
      return byte == 255 ? pack(TextureBorderValue::kUnsigned)
                         : pack(TextureBorderValue::kBiasedZero, sized_width);
    case xenos::TextureSign::kGamma:
      return byte == 0 || byte == 255 ? pack(TextureBorderValue::kUnsigned)
                                      : pack(TextureBorderValue::kGammaStored);
    default:
      return gamma_integer && byte ? pack(TextureBorderValue::kGammaInteger, sized_width)
                                   : pack(TextureBorderValue::kUnsigned);
  }
}

/**
 * Returns the packed values of the four components of the border color of a fetch constant, in the
 * order of the stored components, for GetTextureBorderColor. 0 where every host value is the
 * unsigned fraction.
 *
 * @param swizzled_signs The sign modes of the result components, 2 bits each, unsigned for gamma
 *     components that are loaded as linear.
 * @param twos_complement_components The result components that are signed and sampled as unsigned,
 *     1 bit each.
 */
inline u32 GetTextureBorderValues(const xenos::TextureFetch& fetch, u8 swizzled_signs,
                                  u32 twos_complement_components) {
  const bool is_float = fetch.format == xenos::TextureFormat::k_16_16_16_16_FLOAT;
  const xenos::FormatInfo& format_info = *xenos::FormatInfo::Get(fetch.format);
  const bool integer = fetch.num_format != 0;
  u32 values = 0;
  for (u32 i = 0; i < 4; ++i) {
    const u32 source_component = (fetch.swizzle >> (i * 3)) & 0b111;
    if (source_component >= 4) {
      continue;
    }
    const u32 component = GetStoredTextureComponent(fetch.format, source_component);
    const xenos::TextureSign guest_sign = xenos::GetComponentSign(fetch, source_component);
    auto sign = static_cast<xenos::TextureSign>((swizzled_signs >> (i * 2)) & 0b11);
    // A float component reads 1 for a byte of 255 and 0 for any other in every mode but gamma.
    if (is_float && guest_sign != xenos::TextureSign::kGamma) {
      sign = xenos::TextureSign::kSigned;
    }
    u32 width = format_info.component_bits[component];
    if (!width) {
      width = format_info.component_bits[0];
    }
    const bool gamma_integer = integer && guest_sign == xenos::TextureSign::kGamma &&
                               sign == xenos::TextureSign::kUnsigned &&
                               !xenos::IsExpandedTo16Format(fetch.format) &&
                               (width == 10 || width == 11);
    const u32 value = GetTextureBorderComponentValue(
        GetTextureBorderByte(fetch.border_color, fetch.force_bc_w_to_max != 0, component), sign,
        integer, width, ((twos_complement_components >> i) & 1) != 0, gamma_integer);
    values |= value << (component * kTextureBorderValueBits);
  }
  return values;
}

/**
 * Host RGBA of a border color. force_w_to_max is the fetch constant's ForceBCWToMax bit
 * (D3DSAMP_WHITEBORDERCOLORW), which overrides W with white.
 *
 * @param values GetTextureBorderValues, 0 for the unsigned fractions.
 */
constexpr std::array<f32, 4> GetTextureBorderColor(xenos::BorderColor border_color,
                                                   bool force_w_to_max, u32 values = 0) {
  // Just below the stored value 192, where the curve jumps from 128 to 129 of 255.
  constexpr f32 kGammaStored128 = 192.0f - 1.0f / 256.0f - 1.0f / 4096.0f;
  std::array<f32, 4> color = {};
  for (u32 component = 0; component < 4; ++component) {
    const u32 byte = GetTextureBorderByte(border_color, force_w_to_max, component);
    const u32 value = values >> (component * kTextureBorderValueBits);
    const u32 width =
        (value & ((1u << kTextureBorderValueBits) - 1)) >> kTextureBorderValueRuleBits;
    const f32 highest = static_cast<f32>((u32{1} << width) - 1);
    switch (static_cast<TextureBorderValue>(value & ((1u << kTextureBorderValueRuleBits) - 1))) {
      case TextureBorderValue::kUnsigned:
        color[component] = std::bit_cast<f32>(
            byte == 255 ? fetch::kBorderColorBits[1][component]
                        : fetch::kBorderColorBits[std::to_underlying(border_color)][component]);
        break;
      case TextureBorderValue::kZero:
        color[component] = 0.0f;
        break;
      case TextureBorderValue::kOne:
        color[component] = 1.0f;
        break;
      case TextureBorderValue::kBiasedZero:
        color[component] = width == 1 ? 0.5f : static_cast<f32>(u32{1} << (width - 1)) / highest;
        break;
      case TextureBorderValue::kGammaStored:
        color[component] = (byte == 16 ? 64.0f : kGammaStored128) / 255.0f;
        break;
      case TextureBorderValue::kTwosComplementMaximum:
        color[component] = static_cast<f32>((u32{1} << (width - 1)) - 1) / highest;
        break;
      case TextureBorderValue::kGammaInteger:
        color[component] = static_cast<f32>(byte << (width - 8)) / highest;
        break;
    }
  }
  return color;
}

/** True if a stacked texture layer outside the texture takes the border color in a clamp mode. */
constexpr bool CanTextureLayerTakeBorder(xenos::ClampMode clamp_z) {
  return clamp_z >= xenos::ClampMode::kClampToHalfway;
}

/**
 * Returns the border color of a stacked texture layer that the shader takes, in the order of the
 * result components, with the fetch swizzle and its constants applied.
 *
 * @param values GetTextureBorderValues.
 */
inline std::array<f32, 4> GetTextureLayerBorderColor(const xenos::TextureFetch& fetch, u32 values) {
  const std::array<f32, 4> stored =
      GetTextureBorderColor(fetch.border_color, fetch.force_bc_w_to_max != 0, values);
  std::array<f32, 4> color = {};
  for (u32 i = 0; i < 4; ++i) {
    const u32 source_component = (fetch.swizzle >> (i * 3)) & 0b111;
    if (source_component < 4) {
      color[i] = stored[GetStoredTextureComponent(fetch.format, source_component)];
    } else {
      color[i] = source_component == 5 ? 1.0f : 0.0f;
    }
  }
  return color;
}

/**
 * Returns a layer border color in the order of the host channels, for a host that swizzles the
 * sampled value in the shader.
 *
 * @param color The color in the order of the result components.
 * @param host_swizzle The host channel or constant of each result component, 3 bits each.
 */
constexpr std::array<f32, 4> GetTextureLayerBorderHostChannels(const std::array<f32, 4>& color,
                                                               u32 host_swizzle) {
  std::array<f32, 4> channels = {};
  for (u32 i = 0; i < 4; ++i) {
    const u32 channel = (host_swizzle >> (i * 3)) & 0b111;
    if (channel < 4) {
      channels[channel] = color[i];
    }
  }
  return channels;
}

/** Host border colors that need no custom border color support. */
enum class BuiltinTextureBorderColor : u8 {
  kTransparentBlack,
  kOpaqueBlack,
  kOpaqueWhite,
  kNone,
};

/** The built-in border color equal to the color, or kNone if a custom one is needed. */
constexpr BuiltinTextureBorderColor GetBuiltinTextureBorderColor(xenos::BorderColor border_color,
                                                                 bool force_w_to_max,
                                                                 u32 values = 0) {
  std::array<f32, 4> color = GetTextureBorderColor(border_color, force_w_to_max, values);
  if (color[0] != color[1] || color[1] != color[2]) {
    return BuiltinTextureBorderColor::kNone;
  }
  if (color[0] == 0.0f) {
    return color[3] == 0.0f ? BuiltinTextureBorderColor::kTransparentBlack
                            : BuiltinTextureBorderColor::kOpaqueBlack;
  }
  return color[0] == 1.0f && color[3] == 1.0f ? BuiltinTextureBorderColor::kOpaqueWhite
                                              : BuiltinTextureBorderColor::kNone;
}

/** Built-in color used when a custom border color is needed but unavailable, keeping W. */
constexpr BuiltinTextureBorderColor GetFallbackTextureBorderColor(bool force_w_to_max) {
  return force_w_to_max ? BuiltinTextureBorderColor::kOpaqueBlack
                        : BuiltinTextureBorderColor::kTransparentBlack;
}

}  // namespace rex::gpu
