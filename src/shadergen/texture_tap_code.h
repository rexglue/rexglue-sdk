/**
 * @file        shadergen/texture_tap_code.h
 * @brief       The shader code steps of the texel that a tap of a Xenos texture fetch reads under
 * a clamp mode.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

#include "xenos/shader/alu_precision_code.h"

namespace rex::gpu::fetch {

/**
 * Emits the texel that a tap reads along one axis under the clamp mode of the axis, in integers,
 * so the texel doesn't depend on the address modes of the host sampler.
 *
 * With t the tap and n the texel count of the axis, the console reads:
 * - clamp mode 0, texel t modulo n
 * - clamp mode 1, texel t modulo 2 n, and for 2 n - 1 - t from texel n on
 * - clamp modes 2 and 3, the nearest texel of the axis
 * - clamp modes 6 and 7, the border color outside the axis
 * - clamp modes 4 and 5, the nearest texel of the axis for a point fetch and the border color
 *   outside the axis for a linear fetch
 *
 * Under clamp modes 3, 5 and 7 a tap below 0 reads as the tap -1 - t first.
 *
 * A texture with the border size bit holds a border of one texel on each side of an axis, texels -1
 * and n. Where a tap reads the border color without the bit, it reads the border texel on its side.
 * Under clamp mode 0 the second tap of a linear fetch reads the texel after the one of the first
 * tap, the border texel n after texel n - 1. An axis of one texel and the depth of a 3D texture
 * read no border texel under clamp mode 0.
 *
 * Under clamp modes 0 and 1 the tap comes from a coordinate of TexelCoordinateCodeEmitter, which
 * is at most one period outside the axis, so the modulo needs no division.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false);
 * - Value Logical(alu::BoolOp, Value, Value) for bools.
 *
 * The steps use alu::IntOp kAnd, kXor, kShiftLeft, kShiftRight, kAdd, kSubtract, kMin and
 * kSignedMax, and alu::IntCompare kEqual, kNotEqual, kLess, kGreater and kSignedGreaterEqual. Every
 * shift is below 32, and no step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class TapIndexCodeEmitter {
 public:
  using Value = Emitter::Value;

  /** What one tap reads along one axis. */
  struct TapTexel {
    /** The texel of the axis, 0 to the texel count less 1, for a border tap too. */
    Value index;
    /** A bool, true when the tap reads the border color. */
    Value is_border;
    /** A bool, true for a border tap below the axis. Unused for the other taps. */
    Value is_below;
  };

  /** Where the texel of a tap is in a host view whose elements are units of texels. */
  struct TapUnit {
    /** The unit along the axis, the index of the view element to load. */
    Value index;
    /** The texel in the unit along the axis, counted from 0. */
    Value position;
  };

  /**
   * Creates the tap steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TapIndexCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the texel of one tap.
   *
   * @param tap The tap, a signed texel number.
   * @param size The texel count of the axis, 1 to 2^24.
   * @param clamp_mode The clamp mode of the axis, 0 to 7.
   * @param is_linear True for a tap of a linear fetch, false for the tap of a point fetch.
   * @return The texel and the border mark.
   */
  TapTexel Index(Value tap, Value size, Value clamp_mode, bool is_linear) {
    // One step for each statement, so every compiler emits the steps in the same order.
    const Value last = With(alu::IntOp::kSubtract, size, 1);
    const Value is_above_repeat = IsWith(alu::IntCompare::kGreater, clamp_mode, 1);
    const Value mode_bit_0 = With(alu::IntOp::kAnd, clamp_mode, 1);
    const Value is_odd = IsWith(alu::IntCompare::kNotEqual, mode_bit_0, 0);
    const Value mirrors_once = e_.Logical(alu::BoolOp::kAnd, is_above_repeat, is_odd);
    const Value is_tap_negative = IsWith(alu::IntCompare::kGreater, tap, kHighestPositive);
    const Value is_mirrored = e_.Logical(alu::BoolOp::kAnd, mirrors_once, is_tap_negative);
    const Value mirrored = With(alu::IntOp::kXor, tap, UINT32_C(0xFFFFFFFF));
    const Value texel = e_.Select(is_mirrored, mirrored, tap);

    // Clamp modes 0 and 1. The texel is at most one period below 0 or above the period.
    const Value doubled = With(alu::IntOp::kShiftLeft, size, 1);
    const Value is_mode_1 = IsWith(alu::IntCompare::kEqual, clamp_mode, 1);
    const Value period = e_.Select(is_mode_1, doubled, size);
    const Value raised = RaiseNegative(texel, period);
    const Value raised_twice = RaiseNegative(raised, period);
    const Value is_past_period =
        e_.Compare(alu::IntCompare::kSignedGreaterEqual, raised_twice, period);
    const Value lowered = e_.Int(alu::IntOp::kSubtract, raised_twice, period);
    const Value in_period = e_.Select(is_past_period, lowered, raised_twice);
    const Value is_second_half = e_.Compare(alu::IntCompare::kGreater, in_period, last);
    const Value period_last = With(alu::IntOp::kSubtract, period, 1);
    const Value reflected = e_.Int(alu::IntOp::kSubtract, period_last, in_period);
    const Value repeated = e_.Select(is_second_half, reflected, in_period);

    const Value zero = e_.Constant(0);
    const Value not_below = e_.Int(alu::IntOp::kSignedMax, texel, zero);
    const Value nearest = e_.Int(alu::IntOp::kMin, not_below, last);
    const Value is_repeated = IsWith(alu::IntCompare::kLess, clamp_mode, 2);
    const Value selected = e_.Select(is_repeated, repeated, nearest);
    const Value index = e_.Int(alu::IntOp::kMin, selected, last);
    // An unsigned compare, so a texel below 0 is outside too.
    const Value is_outside = e_.Compare(alu::IntCompare::kGreater, texel, last);
    const Value has_border =
        IsWith(alu::IntCompare::kGreater, clamp_mode, is_linear ? u32{3} : u32{5});
    const Value is_border = e_.Logical(alu::BoolOp::kAnd, has_border, is_outside);
    const Value is_below = IsWith(alu::IntCompare::kGreater, texel, kHighestPositive);
    return {index, is_border, is_below};
  }

  /**
   * Emits the texel of a tap in a texture that can hold a border.
   *
   * @param texel The result of Index.
   * @param size The texel count of the axis without the border.
   * @param border_size 1 for a texture that holds a border of one texel along the axis, else 0.
   * @return The texel counted from the first one that the texture holds, and the border mark, false
   *     in a texture that holds a border.
   */
  TapTexel InBorder(const TapTexel& texel, Value size, Value border_size) {
    const Value zero = e_.Constant(0);
    const Value has_texels = e_.Compare(alu::IntCompare::kNotEqual, border_size, zero);
    const Value has_color = e_.Compare(alu::IntCompare::kEqual, border_size, zero);
    const Value past = With(alu::IntOp::kAdd, size, 1);
    const Value border = e_.Select(texel.is_below, zero, past);
    const Value is_border_texel = e_.Logical(alu::BoolOp::kAnd, texel.is_border, has_texels);
    const Value inside = e_.Int(alu::IntOp::kAdd, texel.index, border_size);
    const Value index = e_.Select(is_border_texel, border, inside);
    const Value is_border = e_.Logical(alu::BoolOp::kAnd, texel.is_border, has_color);
    return {index, is_border, texel.is_below};
  }

  /**
   * Emits the second tap of a linear fetch along x or y in a texture that can hold a border.
   *
   * @param first The result of InBorder for the first tap.
   * @param second The result of InBorder for the second tap.
   * @param size The texel count of the axis without the border.
   * @param clamp_mode The clamp mode of the axis, 0 to 7.
   * @param border_size The border size that InBorder takes.
   * @return The second tap.
   */
  TapTexel NextInBorder(const TapTexel& first, const TapTexel& second, Value size, Value clamp_mode,
                        Value border_size) {
    const Value is_mode_0 = IsWith(alu::IntCompare::kEqual, clamp_mode, 0);
    const Value has_texels = IsWith(alu::IntCompare::kNotEqual, border_size, 0);
    const Value has_more = IsWith(alu::IntCompare::kGreater, size, 1);
    const Value is_long = e_.Logical(alu::BoolOp::kAnd, has_texels, has_more);
    const Value is_next = e_.Logical(alu::BoolOp::kAnd, is_mode_0, is_long);
    const Value next = With(alu::IntOp::kAdd, first.index, 1);
    const Value index = e_.Select(is_next, next, second.index);
    return {index, second.is_border, second.is_below};
  }

  /**
   * Emits the unit that holds a texel along one axis. A format with one texel for each view
   * element has a unit shift of 0, which gives the texel and position 0.
   *
   * @param texel TapTexel::index of the tap.
   * @param unit_shift The binary logarithm of the texels of a unit along the axis, 0 to 5.
   * @return The unit and the position of the texel in it.
   */
  TapUnit Unit(Value texel, Value unit_shift) {
    const Value index = e_.Int(alu::IntOp::kShiftRight, texel, unit_shift);
    const Value one = e_.Constant(1);
    const Value unit_size = e_.Int(alu::IntOp::kShiftLeft, one, unit_shift);
    const Value mask = With(alu::IntOp::kSubtract, unit_size, 1);
    const Value position = e_.Int(alu::IntOp::kAnd, texel, mask);
    return {index, position};
  }

  /**
   * Emits the block that a texel of a 1D texture of a block format reads. With x the texel, it is
   * bit 3 of x plus 2 times bit 5 of x for blocks of 8 bytes, and bit 3 of x for blocks of 16
   * bytes.
   *
   * @param texel TapTexel::index of the tap.
   * @param is_wide_block A bool, true for blocks of 16 bytes.
   * @return The block along x.
   */
  Value BlockIndex1D(Value texel, Value is_wide_block) {
    const Value low_at_0 = With(alu::IntOp::kShiftRight, texel, 3);
    const Value low = With(alu::IntOp::kAnd, low_at_0, 1);
    const Value high_at_1 = With(alu::IntOp::kShiftRight, texel, 4);
    const Value high = With(alu::IntOp::kAnd, high_at_1, 2);
    const Value both = e_.Int(alu::IntOp::kAdd, low, high);
    return e_.Select(is_wide_block, low, both);
  }

 private:
  static constexpr u32 kHighestPositive = 0x7FFFFFFF;

  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Value IsWith(alu::IntCompare op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Compare(op, a, constant);
  }

  /** Adds the period to a texel below 0. */
  Value RaiseNegative(Value texel, Value period) {
    const Value zero = e_.Constant(0);
    const Value is_not_negative = e_.Compare(alu::IntCompare::kSignedGreaterEqual, texel, zero);
    const Value raised = e_.Int(alu::IntOp::kAdd, texel, period);
    return e_.Select(is_not_negative, texel, raised);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
