/**
 * @file        shadergen/point_size_code.h
 * @brief       The shader code steps of the point size a vertex shader writes.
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

namespace rex::gpu {

/**
 * Emits the limits of a written point size in integers. The size is a diameter in pixels. Cut down
 * to a whole 1/8 pixel and above the maximum, it gives the maximum. Otherwise, cut down and below
 * the minimum, it gives the minimum. Any other size goes to the nearest 1/8 pixel, ties up, and
 * not above the maximum. A positive NaN and positive infinity give the maximum, and every value
 * with the sign bit set gives the minimum.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 * @param e The emitter.
 * @param bits The float bits of the size.
 * @param minimum The smallest size in 1/8 pixel, 0 to 0xFFFF.
 * @param maximum The largest size in 1/8 pixel, 0 to 0xFFFF.
 * @return The size in 1/8 pixel.
 */
template <typename Emitter>
Emitter::Value EmitPointSizeEighths(Emitter& e, const typename Emitter::Value& bits,
                                    const typename Emitter::Value& minimum,
                                    const typename Emitter::Value& maximum) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  using alu::IntOp;
  const Value magnitude = e.Int(IntOp::kAnd, bits, e.Constant(UINT32_C(0x7FFFFFFF)));
  const Value exponent = e.Int(IntOp::kShiftRight, magnitude, e.Constant(23));
  const Value fraction = e.Int(IntOp::kAnd, magnitude, e.Constant(UINT32_C(0x007FFFFF)));
  const Value significand = e.Int(IntOp::kOr, fraction, e.Constant(UINT32_C(0x00800000)));
  // The size in 1/16 pixel, cut down, is the significand shifted right by 146 minus the exponent.
  const Value distance = e.Int(IntOp::kSubtract, e.Constant(146), exponent);
  const Value shift = e.Int(IntOp::kMin, distance, e.Constant(31));
  const Value halves = e.Int(IntOp::kShiftRight, significand, shift);
  const Value cut = e.Int(IntOp::kShiftRight, halves, e.Constant(1));
  const Value raised = e.Int(IntOp::kAdd, halves, e.Constant(1));
  const Value nearest = e.Int(IntOp::kShiftRight, raised, e.Constant(1));
  // From 8192 pixels, with exponent 140, the size is above every maximum.
  const Value is_large = e.Compare(IntCompare::kGreater, exponent, e.Constant(139));
  const Value compared = e.Select(is_large, e.Constant(UINT32_MAX), cut);
  const Value is_above = e.Compare(IntCompare::kGreater, compared, maximum);
  const Value is_below = e.Compare(IntCompare::kLess, compared, minimum);
  const Value capped = e.Int(IntOp::kMin, nearest, maximum);
  const Value inside = e.Select(is_below, minimum, capped);
  const Value positive = e.Select(is_above, maximum, inside);
  const Value sign = e.Int(IntOp::kShiftRight, bits, e.Constant(31));
  const Value is_negative = e.Compare(IntCompare::kNotEqual, sign, e.Constant(0));
  return e.Select(is_negative, minimum, positive);
}

}  // namespace rex::gpu
