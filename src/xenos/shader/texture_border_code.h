/**
 * @file        xenos/shader/texture_border_code.h
 * @brief       The Xenos border colors of a texture fetch and the shader code steps that select
 * one, written once for the shader translators.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu::fetch {

/**
 * The four border colors of a texture with 8 bit channels, components x to w of the fetch result
 * in 255ths. A border tap takes these values in place of the decoded channels of a texel.
 */
inline constexpr std::array<std::array<u32, 4>, 4> kBorderColors8 = {{
    {0, 0, 0, 0},
    {255, 255, 255, 255},
    {128, 16, 128, 0},
    {16, 128, 128, 0},
}};

/**
 * Emits one component of the border color of a texture with 8 bit channels.
 *
 * The bit of the fetch constant that forces the alpha of the border gives w the value 255.
 *
 * The emitter provides `Value Constant(u32)`, `Value Compare(alu::IntCompare, Value, Value)` and
 * `Value Select(Value condition, Value if_true, Value if_false)`. The steps use alu::IntCompare
 * kEqual and kNotEqual.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param border_color The border color field of the fetch constant, 0 to 3.
 * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
 * @param component The component of the fetch result, 0 to 3 for x to w.
 * @return The value of the component in 255ths.
 */
template <typename Emitter>
Emitter::Value EmitBorderColor8(Emitter& e, typename Emitter::Value border_color,
                                typename Emitter::Value force_alpha, u32 component) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  Value color = e.Constant(kBorderColors8[3][component]);
  for (u32 index = 3; index-- > 0;) {
    const Value number = e.Constant(index);
    const Value is_color = e.Compare(IntCompare::kEqual, border_color, number);
    const Value value = e.Constant(kBorderColors8[index][component]);
    color = e.Select(is_color, value, color);
  }
  if (component != 3) {
    return color;
  }
  const Value zero = e.Constant(0);
  const Value is_forced = e.Compare(IntCompare::kNotEqual, force_alpha, zero);
  const Value full = e.Constant(255);
  return e.Select(is_forced, full, color);
}

/** The border color of a fetch in bytes, component i of the fetch result in byte i. */
template <typename Value>
struct BorderBytes {
  /** The four components in 255ths. */
  Value color;
  /** 255 in each byte whose component is 255, and 0 in the other bytes. */
  Value full;
};

/**
 * Emits the border color of a fetch in bytes.
 *
 * The bit of the fetch constant that forces the alpha of the border gives w the value 255.
 *
 * The emitter provides `Value Constant(u32)`, `Value Int(alu::IntOp, Value, Value)`,
 * `Value Compare(alu::IntCompare, Value, Value)` and `Value Select(Value condition, Value if_true,
 * Value if_false)`. The steps use alu::IntOp kOr and alu::IntCompare kEqual and kNotEqual.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param border_color The border color field of the fetch constant, 0 to 3.
 * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
 * @return The bytes.
 */
template <typename Emitter>
BorderBytes<typename Emitter::Value> EmitBorderBytes(Emitter& e,
                                                     typename Emitter::Value border_color,
                                                     typename Emitter::Value force_alpha) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  using alu::IntOp;
  Value color = e.Constant(0);
  Value full = e.Constant(0);
  for (u32 index = 0; index < 4; ++index) {
    u32 color_bytes = 0;
    u32 full_bytes = 0;
    for (u32 component = 0; component < 4; ++component) {
      const u32 value = kBorderColors8[index][component];
      color_bytes |= value << (component * 8);
      const u32 full_value = value == 255 ? 255 : 0;
      full_bytes |= full_value << (component * 8);
    }
    const Value number = e.Constant(index);
    const Value is_color = e.Compare(IntCompare::kEqual, border_color, number);
    const Value index_color = e.Constant(color_bytes);
    const Value index_full = e.Constant(full_bytes);
    color = e.Select(is_color, index_color, color);
    full = e.Select(is_color, index_full, full);
  }
  const Value zero = e.Constant(0);
  const Value is_forced = e.Compare(IntCompare::kNotEqual, force_alpha, zero);
  const Value alpha = e.Constant(UINT32_C(0xFF000000));
  const Value forced = e.Select(is_forced, alpha, zero);
  const Value forced_color = e.Int(IntOp::kOr, color, forced);
  const Value forced_full = e.Int(IntOp::kOr, full, forced);
  return {forced_color, forced_full};
}

namespace detail {

/** The float32 bits of an 8 bit unsigned fraction channel, value / 255 on the 2^-16 grid. */
constexpr u32 GetFraction8Bits(u32 value) {
  const u32 number = value * 257 + (value >> 7);
  if (number == 0) {
    return 0;
  }
  u32 highest_bit = 16;
  while (!(number >> highest_bit)) {
    --highest_bit;
  }
  return ((127 - 16 + highest_bit) << 23) | ((number << (23 - highest_bit)) & 0x7FFFFF);
}

constexpr std::array<std::array<u32, 4>, 4> MakeBorderColorBits() {
  std::array<std::array<u32, 4>, 4> bits = {};
  for (u32 color = 0; color < 4; ++color) {
    for (u32 component = 0; component < 4; ++component) {
      bits[color][component] = GetFraction8Bits(kBorderColors8[color][component]);
    }
  }
  return bits;
}

}  // namespace detail

/**
 * The four border colors as the float32 bits of components x to w of the fetch result, each the
 * unsigned fraction of its 8 bit value. A border tap of a point fetch takes these bits in place of
 * the decoded components of a texel, in every sign mode and number mode.
 */
inline constexpr std::array<std::array<u32, 4>, 4> kBorderColorBits = detail::MakeBorderColorBits();

/**
 * Emits one component of the border color as float32 bits.
 *
 * The bit of the fetch constant that forces the alpha of the border gives w the value 1.
 *
 * The emitter provides what EmitBorderColor8 takes.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param border_color The border color field of the fetch constant, 0 to 3.
 * @param force_alpha The force alpha field of the fetch constant, 0 or 1.
 * @param component The component of the fetch result, 0 to 3 for x to w.
 * @return The float32 bits of the component, before the exponent bias.
 */
template <typename Emitter>
Emitter::Value EmitBorderColorBits(Emitter& e, typename Emitter::Value border_color,
                                   typename Emitter::Value force_alpha, u32 component) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  Value color = e.Constant(kBorderColorBits[3][component]);
  for (u32 index = 3; index-- > 0;) {
    const Value number = e.Constant(index);
    const Value is_color = e.Compare(IntCompare::kEqual, border_color, number);
    const Value value = e.Constant(kBorderColorBits[index][component]);
    color = e.Select(is_color, value, color);
  }
  if (component != 3) {
    return color;
  }
  const Value zero = e.Constant(0);
  const Value is_forced = e.Compare(IntCompare::kNotEqual, force_alpha, zero);
  const Value full = e.Constant(kBorderColorBits[1][3]);
  return e.Select(is_forced, full, color);
}

}  // namespace rex::gpu::fetch
