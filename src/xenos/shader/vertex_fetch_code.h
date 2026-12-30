/**
 * @file        xenos/shader/vertex_fetch_code.h
 * @brief       Number conversions of vertex fetches, written once for the shader translators and
 * the shader interpreter.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>
#include <bit>
#include <string_view>

#include <rex/assert.h>
#include <rex/types.h>
#include <rex/xenos/format.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu::fetch {

/** A vertex format that the shader layout takes. */
struct VertexFormatInfo {
  xenos::VertexFormat format;
  std::string_view name;
  u32 component_count;
  /** The bits of one component, or 0 for a format whose components differ in bits. */
  u32 component_bits;
  bool is_float;
};

inline constexpr std::array<VertexFormatInfo, 15> kVertexFormats = {{
    {xenos::VertexFormat::k_8_8_8_8, "8_8_8_8", 4, 8, false},
    {xenos::VertexFormat::k_2_10_10_10, "2_10_10_10", 4, 0, false},
    {xenos::VertexFormat::k_10_11_11, "10_11_11", 3, 0, false},
    {xenos::VertexFormat::k_11_11_10, "11_11_10", 3, 0, false},
    {xenos::VertexFormat::k_16_16, "16_16", 2, 16, false},
    {xenos::VertexFormat::k_16_16_16_16, "16_16_16_16", 4, 16, false},
    {xenos::VertexFormat::k_16_16_FLOAT, "16_16_FLOAT", 2, 16, true},
    {xenos::VertexFormat::k_16_16_16_16_FLOAT, "16_16_16_16_FLOAT", 4, 16, true},
    {xenos::VertexFormat::k_32, "32", 1, 32, false},
    {xenos::VertexFormat::k_32_32, "32_32", 2, 32, false},
    {xenos::VertexFormat::k_32_32_32_32, "32_32_32_32", 4, 32, false},
    {xenos::VertexFormat::k_32_FLOAT, "32_FLOAT", 1, 32, true},
    {xenos::VertexFormat::k_32_32_FLOAT, "32_32_FLOAT", 2, 32, true},
    {xenos::VertexFormat::k_32_32_32_32_FLOAT, "32_32_32_32_FLOAT", 4, 32, true},
    {xenos::VertexFormat::k_32_32_32_FLOAT, "32_32_32_FLOAT", 3, 32, true},
}};

/** @return The format, or null for a format the shader layout does not take. */
constexpr const VertexFormatInfo* FindVertexFormatInfo(xenos::VertexFormat format) {
  for (const VertexFormatInfo& info : kVertexFormats) {
    if (info.format == format) {
      return &info;
    }
  }
  return nullptr;
}

/**
 * Builds the type word of a vertex element of the title without its byte order.
 *
 * @param format The vertex format.
 * @param is_signed The components are signed.
 * @param is_integer The components are not fractions.
 * @param selectors Four characters from x, y, z, w, 0 and 1.
 * @return The type word.
 */
constexpr u32 MakeVertexTypeWord(xenos::VertexFormat format, bool is_signed, bool is_integer,
                                 std::string_view selectors) {
  u32 word = static_cast<u32>(format) | (u32{is_signed} << 8) | (u32{is_integer} << 9);
  for (u32 i = 0; i < 4; ++i) {
    word |= static_cast<u32>(std::string_view("xyzw01").find(selectors[i])) << (10 + 3 * i);
  }
  return word;
}

/**
 * The type words that rexDecodeVertexInput converts without the selection of the format and of the
 * components, with the selectors of the uploaded words.
 */
inline constexpr std::array<u32, 14> kDecodedVertexTypes = {
    MakeVertexTypeWord(xenos::VertexFormat::k_32_FLOAT, true, true, "x001"),
    MakeVertexTypeWord(xenos::VertexFormat::k_32_32_FLOAT, true, true, "xy01"),
    MakeVertexTypeWord(xenos::VertexFormat::k_32_32_32_FLOAT, true, true, "xyz1"),
    MakeVertexTypeWord(xenos::VertexFormat::k_32_32_32_32_FLOAT, true, true, "xyzw"),
    MakeVertexTypeWord(xenos::VertexFormat::k_8_8_8_8, false, false, "zyxw"),
    MakeVertexTypeWord(xenos::VertexFormat::k_8_8_8_8, false, false, "xyzw"),
    MakeVertexTypeWord(xenos::VertexFormat::k_8_8_8_8, true, false, "xyzw"),
    MakeVertexTypeWord(xenos::VertexFormat::k_8_8_8_8, false, true, "xyzw"),
    MakeVertexTypeWord(xenos::VertexFormat::k_16_16, true, false, "yx01"),
    MakeVertexTypeWord(xenos::VertexFormat::k_16_16_16_16, true, false, "yxwz"),
    MakeVertexTypeWord(xenos::VertexFormat::k_16_16, false, false, "yx01"),
    MakeVertexTypeWord(xenos::VertexFormat::k_16_16_16_16, false, false, "yxwz"),
    MakeVertexTypeWord(xenos::VertexFormat::k_16_16_FLOAT, true, true, "yx01"),
    MakeVertexTypeWord(xenos::VertexFormat::k_16_16_16_16_FLOAT, true, true, "yxwz"),
};

/** The first bit of the decode path in a type word. The element is in the bits below. */
inline constexpr u32 kVertexDecodePathShift = 22;

/**
 * Sets the decode path of a type word, which is 1 past the index of its element in
 * kDecodedVertexTypes, or 0 for any other element.
 *
 * @param type A type word with the selectors of the uploaded words.
 * @return The word with its element and its decode path.
 */
constexpr u32 SetVertexDecodePath(u32 type) {
  constexpr u32 kByteOrderBits = 3u << 6;
  type &= (u32{1} << kVertexDecodePathShift) - 1;
  for (u32 i = 0; i < kDecodedVertexTypes.size(); ++i) {
    if (kDecodedVertexTypes[i] == (type & ~kByteOrderBits)) {
      return type | ((i + 1) << kVertexDecodePathShift);
    }
  }
  return type;
}

/**
 * Constants of value / max for max = 2^bits - 1, rounded toward zero. The quotient repeats the
 * value's bits without end, so it is value * scale, the first 24 or fewer bits, plus what the mask
 * leaves of the value's float bits * rest_scale. Both products and the sum are exact, so a host
 * may round or fuse them in any way.
 */
struct NormConstants {
  f32 max = 0.0f;
  f32 scale = 0.0f;
  /** 0 if scale has all 24 bits. */
  f32 rest_scale = 0.0f;
  u32 rest_mask = 0;
};

/** @param bits 1 to 16, without the sign. */
constexpr NormConstants GetNormConstants(u32 bits) {
  REX_ASSERT(bits >= 1 && bits <= 16);
  NormConstants constants;
  constants.max = static_cast<f32>((u32{1} << bits) - 1);
  u32 repeat = 0, scale_bits = 0;
  for (; scale_bits + bits <= 24; scale_bits += bits) {
    repeat |= u32{1} << scale_bits;
  }
  constants.scale = static_cast<f32>(repeat) / static_cast<f32>(u32{1} << scale_bits);
  if (scale_bits < 24) {
    constants.rest_scale = 1.0f / static_cast<f32>(u64{1} << (scale_bits + bits));
    constants.rest_mask = UINT32_MAX << scale_bits;
  }
  return constants;
}

/** Returns the value with the bits removed that a conversion to float would round. */
constexpr u32 TruncateToFloatPrecision(u32 value) {
  return value & ~(value >> 24);
}

/** Converts a sign extended or zero extended component. */
inline f32 FixedToFloat(u32 value, u32 width, bool is_signed, bool is_normalized) {
  const bool is_negative = is_signed && (value >> 31);
  const u32 magnitude = is_negative ? 0u - value : value;
  const u32 bits = width - (is_signed ? 1 : 0);
  f32 result;
  if (is_normalized && magnitude >= (u64{1} << bits) - 1) {
    result = 1.0f;
  } else if (width == 32) {
    result = static_cast<f32>(TruncateToFloatPrecision(magnitude));
    if (is_normalized) {
      result *= is_signed ? 0x1.0p-31f : 0x1.0p-32f;
    }
  } else {
    result = static_cast<f32>(magnitude);
    if (is_normalized) {
      const NormConstants constants = GetNormConstants(bits);
      result = result * constants.scale +
               std::bit_cast<f32>(std::bit_cast<u32>(result) & constants.rest_mask) *
                   constants.rest_scale;
    }
  }
  return is_negative ? -result : result;
}

/**
 * Returns whether the exponent bias of a format is a multiplication, as no component becomes too
 * small or too large for a float.
 */
constexpr bool IsExponentBiasExact(xenos::VertexFormat format) {
  return format != xenos::VertexFormat::k_32_FLOAT &&
         format != xenos::VertexFormat::k_32_32_FLOAT &&
         format != xenos::VertexFormat::k_32_32_32_FLOAT &&
         format != xenos::VertexFormat::k_32_32_32_32_FLOAT;
}

/**
 * Emits the exponent bias of a fetch for float bits. It is added to the exponent field and the
 * mantissa is kept. Zero, denormals, infinity and NaN are not changed, a sum below 1 gives exponent
 * 0 and one above 255 gives 254.
 *
 * @param bias_exponent Returns the limited sum for an exponent field.
 */
template <typename Emitter, typename BiasExponent>
Emitter::Value EmitExponentBias(Emitter& e, typename Emitter::Value bits,
                                const BiasExponent& bias_exponent) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  using alu::IntOp;
  const Value shifted = e.Int(IntOp::kShiftRight, bits, e.Constant(23));
  const Value exponent = e.Int(IntOp::kAnd, shifted, e.Constant(0xFF));
  const Value biased = bias_exponent(exponent);
  const Value kept = e.Int(IntOp::kAnd, bits, e.Constant(UINT32_C(0x807FFFFF)));
  const Value biased_bits = e.Int(IntOp::kShiftLeft, biased, e.Constant(23));
  const Value result = e.Int(IntOp::kOr, kept, biased_bits);
  // Exponents 1 to 254.
  const Value offset = e.Int(IntOp::kSubtract, exponent, e.Constant(1));
  const Value is_normal = e.Compare(IntCompare::kLess, offset, e.Constant(254));
  return e.Select(is_normal, result, bits);
}

/** Emits the exponent bias of a vertex fetch instruction. */
template <typename Emitter>
Emitter::Value EmitVertexExponentBias(Emitter& e, typename Emitter::Value bits, i32 bias) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  using alu::IntOp;
  return EmitExponentBias(e, bits, [&](const Value& exponent) {
    if (bias >= 0) {
      const Value sum = e.Int(IntOp::kAdd, exponent, e.Constant(static_cast<u32>(bias)));
      const Value is_overflow = e.Compare(IntCompare::kGreater, sum, e.Constant(255));
      const Value limit = e.Constant(254);
      return e.Select(is_overflow, limit, sum);
    }
    const Value amount = e.Constant(static_cast<u32>(-bias));
    return e.Int(IntOp::kSubtract, e.Int(IntOp::kMax, exponent, amount), amount);
  });
}

/**
 * Emits the exponent bias of a texture fetch constant.
 *
 * @param bias Signed, a value for each component.
 */
template <typename Emitter>
Emitter::Value EmitTextureExponentBias(Emitter& e, typename Emitter::Value bits,
                                       typename Emitter::Value bias) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  using alu::IntOp;
  return EmitExponentBias(e, bits, [&](const Value& exponent) {
    const Value biased = e.Int(IntOp::kAdd, exponent, bias);
    const Value sum = e.Int(IntOp::kSignedMax, biased, e.Constant(0));
    const Value is_overflow = e.Compare(IntCompare::kGreater, sum, e.Constant(255));
    const Value limit = e.Constant(254);
    return e.Select(is_overflow, limit, sum);
  });
}

/** Calculates the steps above for one component on the CPU. */
class HostCodeEmitter {
 public:
  using Value = u32;

  Value Constant(u32 value) const { return value; }
  Value Int(alu::IntOp op, Value a, Value b) const {
    switch (op) {
      case alu::IntOp::kAnd:
        return a & b;
      case alu::IntOp::kOr:
        return a | b;
      case alu::IntOp::kXor:
        return a ^ b;
      case alu::IntOp::kShiftLeft:
        REX_ASSERT(b < 32);
        return a << (b & 31);
      case alu::IntOp::kShiftRight:
        REX_ASSERT(b < 32);
        return a >> (b & 31);
      case alu::IntOp::kAdd:
        return a + b;
      case alu::IntOp::kSubtract:
        return a - b;
      case alu::IntOp::kMultiplyHigh:
        return static_cast<u32>((static_cast<u64>(a) * b) >> 32);
      case alu::IntOp::kMin:
        return a < b ? a : b;
      case alu::IntOp::kMax:
        return a > b ? a : b;
      case alu::IntOp::kSignedShiftRight:
        REX_ASSERT(b < 32);
        return static_cast<u32>(static_cast<i32>(a) >> (b & 31));
      case alu::IntOp::kSignedMax:
        return static_cast<i32>(a) > static_cast<i32>(b) ? a : b;
    }
    return 0;
  }
  /** The low 32 bits of the unsigned product. */
  Value MultiplyLow(Value a, Value b) const { return a * b; }
  Value Compare(alu::IntCompare op, Value a, Value b) const {
    switch (op) {
      case alu::IntCompare::kEqual:
        return a == b;
      case alu::IntCompare::kNotEqual:
        return a != b;
      case alu::IntCompare::kLess:
        return a < b;
      case alu::IntCompare::kGreater:
        return a > b;
      case alu::IntCompare::kSignedGreaterEqual:
        return static_cast<i32>(a) >= static_cast<i32>(b);
    }
    return 0;
  }
  Value Select(Value condition, Value if_true, Value if_false) const {
    return condition ? if_true : if_false;
  }
  Value HighestBit(Value value) const { return static_cast<u32>(31 - std::countl_zero(value)); }
  Value Logical(alu::BoolOp op, Value a, Value b) const {
    return op == alu::BoolOp::kAnd ? a & b : a | b;
  }
};

}  // namespace rex::gpu::fetch
