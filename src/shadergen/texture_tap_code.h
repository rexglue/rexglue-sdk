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
#include "xenos/shader/texture_coordinate_code.h"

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
    return {index, is_border};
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

/** What the two taps of a linear fetch read along one axis. */
template <typename Emitter>
struct LinearAxisTaps {
  TapIndexCodeEmitter<Emitter>::TapTexel first;
  TapIndexCodeEmitter<Emitter>::TapTexel second;
  /** The weight of the first tap in 64ths, 1 to 64. */
  Emitter::Value first_weight;
  /** The weight of the second tap in 64ths, 0 to 63. */
  Emitter::Value second_weight;
};

/**
 * Emits the two taps of a linear fetch along one axis, from the coordinate of the fetch
 * instruction to the texels that the taps read, by the steps of TexelCoordinateCodeEmitter and
 * TapIndexCodeEmitter.
 *
 * @tparam Emitter An emitter with what the two classes take.
 * @param e The emitter.
 * @param bits The float32 bits of the coordinate that the fetch instruction reads.
 * @param size The texel count of the axis, 1 to 2^24.
 * @param clamp_mode The clamp mode of the axis, 0 to 7.
 * @param is_unnormalized True when the fetch instruction takes unnormalized coordinates.
 * @return The texels, the border marks and the weights of the two taps.
 */
template <typename Emitter>
LinearAxisTaps<Emitter> EmitLinearAxisTaps(Emitter& e, typename Emitter::Value bits,
                                           typename Emitter::Value size,
                                           typename Emitter::Value clamp_mode,
                                           bool is_unnormalized) {
  TexelCoordinateCodeEmitter<Emitter> coordinates(e);
  TapIndexCodeEmitter<Emitter> taps(e);
  const auto coordinate = coordinates.Coordinate(bits, size, clamp_mode, is_unnormalized);
  const auto linear = coordinates.LinearTaps(coordinate, size, clamp_mode);
  const auto first = taps.Index(linear.first, size, clamp_mode, true);
  const auto second = taps.Index(linear.second, size, clamp_mode, true);
  return {first, second, linear.first_weight, linear.second_weight};
}

}  // namespace rex::gpu::fetch
