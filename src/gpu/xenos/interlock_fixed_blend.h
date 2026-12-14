/**
 * @file        gpu/xenos/interlock_fixed_blend.h
 * @brief       10-bit integer blending of the fixed point color formats, on the CPU.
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

#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

/**
 * The interlock render backend's blending of 8_8_8_8, 8_8_8_8_GAMMA, 2_10_10_10 and
 * 2_10_10_10_AS_10_10_10_10, as SPIRVShaderTranslator emits it with
 * SetInterlockFixedPointBlend. Every operand is widened to 10 bits, gamma to linear, each factor x
 * applies as x + (x >> 9) so 1023 is 1.0, and the sum of the products is shifted right by 10 once.
 */
namespace rex::gpu::interlock_fixed_blend {

/** 10-bit operands of a color, RGBA. */
using Fixed10 = std::array<u32, 4>;

/** Reports whether the format blends in 10-bit integers rather than floats. */
constexpr bool IsFixed10Format(xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return true;
    default:
      return false;
  }
}

/** Reports whether an IsFixed10Format format stores 8-bit fields rather than 10:10:10:2. */
constexpr bool Is8bpc(xenos::ColorRenderTargetFormat format) {
  return format == xenos::ColorRenderTargetFormat::k_8_8_8_8 ||
         format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA;
}

/**
 * Converts a float to an unorm of the bit count: clamped to [0, 1], truncated to 23 fraction bits,
 * then rounded half up. NaN converts by its sign like an infinity.
 */
inline u32 FloatToUnorm(f32 value, u32 bits) {
  if (std::isnan(value)) {
    value = (std::bit_cast<u32>(value) >> 31) ? 0.0f : 1.0f;
  }
  const u32 truncated = static_cast<u32>(std::clamp(value, 0.0f, 1.0f) * 8388608.0f);
  const u32 max_value = (UINT32_C(1) << bits) - 1;
  // floor(truncated * max_value / 2^23 + 1/2) in 32 bits, truncated split at bit 12.
  const u32 high = (truncated >> 12) * max_value;
  const u32 low = ((truncated & 0xFFF) * max_value + (UINT32_C(1) << 22)) >> 12;
  return (high + low) >> 11;
}

/** Widens an 8-bit unorm to 10 bits by bit replication. */
constexpr u32 Widen8To10(u32 value) {
  return (value << 2) | (value >> 6);
}

/** 10-bit linear to 8-bit gamma, the piecewise linear curve of the render target. */
constexpr u32 LinearToGamma8(u32 linear) {
  if (linear < 64) {
    return linear;
  }
  if (linear < 128) {
    return (linear >> 1) + 32;
  }
  if (linear < 512) {
    return (linear >> 2) + 64;
  }
  return (linear >> 3) + 128;
}

/** 8-bit gamma to 10-bit linear: each segment scaled back, plus the bits the shift dropped. */
constexpr u32 Gamma8ToLinear10(u32 gamma) {
  u32 shift;
  u32 offset;
  if (gamma < 64) {
    shift = 0;
    offset = 0;
  } else if (gamma < 96) {
    shift = 1;
    offset = 64;
  } else if (gamma < 192) {
    shift = 2;
    offset = 256;
  } else {
    shift = 3;
    offset = 1024;
  }
  const u32 linear = (gamma << shift) - offset;
  return linear + ((linear << shift) >> 10);
}

/** The blending operands of an exported color, quantized to what the format stores first. */
inline Fixed10 SourceToFixed10(const std::array<f32, 4>& color,
                               xenos::ColorRenderTargetFormat format) {
  Fixed10 result;
  for (u32 i = 0; i < 3; ++i) {
    switch (format) {
      case xenos::ColorRenderTargetFormat::k_8_8_8_8:
        result[i] = Widen8To10(FloatToUnorm(color[i], 8));
        break;
      case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
        result[i] = Gamma8ToLinear10(LinearToGamma8(FloatToUnorm(color[i], 10)));
        break;
      default:
        result[i] = FloatToUnorm(color[i], 10);
        break;
    }
  }
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      result[3] = Widen8To10(FloatToUnorm(color[3], 8));
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      result[3] = FloatToUnorm(color[3], 2) * 0x155;
      break;
    default:
      // AS_10_10_10_10 keeps the source alpha at 10 bits.
      result[3] = FloatToUnorm(color[3], 10);
      break;
  }
  return result;
}

/** The blending operands of a stored pixel. */
constexpr Fixed10 UnpackToFixed10(u32 packed, xenos::ColorRenderTargetFormat format) {
  const bool is_8bpc = Is8bpc(format);
  const u32 width = is_8bpc ? 8 : 10;
  Fixed10 result = {};
  for (u32 i = 0; i < 3; ++i) {
    const u32 field = (packed >> (width * i)) & ((UINT32_C(1) << width) - 1);
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
      result[i] = Gamma8ToLinear10(field);
    } else {
      result[i] = is_8bpc ? Widen8To10(field) : field;
    }
  }
  result[3] = is_8bpc ? Widen8To10(packed >> 24) : (packed >> 30) * 0x155;
  return result;
}

/** A blend factor of 10-bit operands for component (3 for the alpha), before widening. */
constexpr u32 BlendFactor(xenos::BlendFactor factor, u32 component, const Fixed10& source,
                          const Fixed10& dest, const Fixed10& constant) {
  switch (factor) {
    case xenos::BlendFactor::kZero:
      return 0;
    case xenos::BlendFactor::kSrcColor:
      return source[component];
    case xenos::BlendFactor::kOneMinusSrcColor:
      return 1023 - source[component];
    case xenos::BlendFactor::kSrcAlpha:
      return source[3];
    case xenos::BlendFactor::kOneMinusSrcAlpha:
      return 1023 - source[3];
    case xenos::BlendFactor::kDstColor:
      return dest[component];
    case xenos::BlendFactor::kOneMinusDstColor:
      return 1023 - dest[component];
    case xenos::BlendFactor::kDstAlpha:
      return dest[3];
    case xenos::BlendFactor::kOneMinusDstAlpha:
      return 1023 - dest[3];
    case xenos::BlendFactor::kConstantColor:
      return constant[component];
    case xenos::BlendFactor::kOneMinusConstantColor:
      return 1023 - constant[component];
    case xenos::BlendFactor::kConstantAlpha:
      return constant[3];
    case xenos::BlendFactor::kOneMinusConstantAlpha:
      return 1023 - constant[3];
    case xenos::BlendFactor::kSrcAlphaSaturate:
      // For the alpha too.
      return std::min(source[3], 1023 - dest[3]);
    default:
      // kOne and anything unknown.
      return 1023;
  }
}

/** One component of a blend of 10-bit operands, 10 bits. */
constexpr u32 BlendComponent(u32 component, const Fixed10& source, const Fixed10& dest,
                             const Fixed10& constant, xenos::BlendOp op,
                             xenos::BlendFactor source_factor, xenos::BlendFactor dest_factor) {
  auto term = [&](const Fixed10& value, xenos::BlendFactor factor) {
    const u32 factor_10 = BlendFactor(factor, component, source, dest, constant);
    return static_cast<i32>(value[component] * (factor_10 + (factor_10 >> 9)));
  };
  const i32 source_term = term(source, source_factor);
  const i32 dest_term = term(dest, dest_factor);
  i32 result;
  switch (op) {
    case xenos::BlendOp::kSubtract:
      result = source_term - dest_term;
      break;
    case xenos::BlendOp::kRevSubtract:
      result = dest_term - source_term;
      break;
    case xenos::BlendOp::kMin:
      // The factors apply before MIN and MAX too.
      result = std::min(source_term, dest_term);
      break;
    case xenos::BlendOp::kMax:
      result = std::max(source_term, dest_term);
      break;
    default:
      // kAdd and anything unknown.
      result = source_term + dest_term;
      break;
  }
  return static_cast<u32>(std::clamp(result >> 10, 0, 1023));
}

/** Packs color fields and an alpha field, at the widths the format stores. */
constexpr u32 PackFields(const std::array<u32, 3>& rgb, u32 alpha,
                         xenos::ColorRenderTargetFormat format) {
  const u32 width = Is8bpc(format) ? 8 : 10;
  return rgb[0] | (rgb[1] << width) | (rgb[2] << (width * 2)) | (alpha << (width * 3));
}

/** Narrows a 10-bit blend result to the fields of the format and packs it. */
constexpr u32 PackFixed10(const Fixed10& value, xenos::ColorRenderTargetFormat format) {
  const bool is_8bpc = Is8bpc(format);
  std::array<u32, 3> rgb;
  for (u32 i = 0; i < 3; ++i) {
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
      rgb[i] = LinearToGamma8(value[i]);
    } else {
      rgb[i] = is_8bpc ? value[i] >> 2 : value[i];
    }
  }
  return PackFields(rgb, value[3] >> (is_8bpc ? 2 : 8), format);
}

/**
 * Blends an exported color into a stored pixel of an IsFixed10Format format and returns the
 * packed result.
 */
inline u32 Blend(const std::array<f32, 4>& color, u32 dest_packed,
                 const std::array<f32, 4>& blend_constant, xenos::ColorRenderTargetFormat format,
                 xenos::BlendOp color_op, xenos::BlendFactor color_source_factor,
                 xenos::BlendFactor color_dest_factor, xenos::BlendOp alpha_op,
                 xenos::BlendFactor alpha_source_factor, xenos::BlendFactor alpha_dest_factor) {
  const Fixed10 source = SourceToFixed10(color, format);
  const Fixed10 dest = UnpackToFixed10(dest_packed, format);
  Fixed10 constant;
  for (u32 i = 0; i < 4; ++i) {
    constant[i] = FloatToUnorm(blend_constant[i], 10);
  }
  Fixed10 result;
  for (u32 i = 0; i < 3; ++i) {
    result[i] =
        BlendComponent(i, source, dest, constant, color_op, color_source_factor, color_dest_factor);
  }
  result[3] =
      BlendComponent(3, source, dest, constant, alpha_op, alpha_source_factor, alpha_dest_factor);
  return PackFixed10(result, format);
}

/** Converts and packs an unblended color into an IsFixed10Format format. */
inline u32 PackColor(const std::array<f32, 4>& color, xenos::ColorRenderTargetFormat format) {
  std::array<u32, 3> rgb;
  for (u32 i = 0; i < 3; ++i) {
    switch (format) {
      case xenos::ColorRenderTargetFormat::k_8_8_8_8:
        rgb[i] = FloatToUnorm(color[i], 8);
        break;
      case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
        // Rounded to 10-bit linear first, then through the curve.
        rgb[i] = LinearToGamma8(FloatToUnorm(color[i], 10));
        break;
      default:
        rgb[i] = FloatToUnorm(color[i], 10);
        break;
    }
  }
  u32 alpha;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      alpha = FloatToUnorm(color[3], 8);
      break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
      alpha = FloatToUnorm(color[3], 2);
      break;
    default:
      // AS_10_10_10_10 converts the alpha to 10 bits and stores the top 2.
      alpha = FloatToUnorm(color[3], 10) >> 8;
      break;
  }
  return PackFields(rgb, alpha, format);
}

}  // namespace rex::gpu::interlock_fixed_blend
