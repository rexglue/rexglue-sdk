/**
 * @file        shadergen/texture_video_code.h
 * @brief       The shader code steps of the channels of the Xenos MPEG texture formats.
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
 * Emits the steps that turn a 16 bit channel of an MPEG format into the channel that the 16 bit
 * rules read.
 *
 * The emitter provides, for 32-bit unsigned values and bools:
 * - Value Constant(u32);
 * - Value Int(alu::IntOp, Value, Value);
 * - Value Compare(alu::IntCompare, Value, Value), a bool;
 * - Value Select(Value condition, Value if_true, Value if_false).
 *
 * The steps use alu::IntOp kAnd, kOr, kXor, kSubtract and kSignedMax, and alu::IntCompare
 * kNotEqual and kSignedGreaterEqual. No step is a float operation.
 *
 * @tparam Emitter The emitter of a shader translator, or one that calculates on the CPU.
 */
template <typename Emitter>
class TextureVideoCodeEmitter {
 public:
  using Value = Emitter::Value;

  /**
   * Creates the steps for an emitter.
   *
   * @param emitter Receives the steps. It outlives this object.
   */
  explicit TextureVideoCodeEmitter(Emitter& emitter) : e_(emitter) {}

  /**
   * Emits the clamp of the unsigned, signed and biased sign modes.
   *
   * @param channel The 16 bits of the channel.
   * @return The channel read as a signed 16 bit value and clamped to -256 to 255, as 16 bits.
   */
  Value ClampMPEG(Value channel) {
    const Value flipped = With(alu::IntOp::kXor, channel, 0x8000);
    const Value value = With(alu::IntOp::kSubtract, flipped, 0x8000);
    const Value above_lowest = With(alu::IntOp::kSignedMax, value, UINT32_C(0xFFFFFF00));
    const Value highest = e_.Constant(255);
    const Value past_highest = e_.Constant(256);
    const Value is_past =
        e_.Compare(alu::IntCompare::kSignedGreaterEqual, above_lowest, past_highest);
    const Value clamped = e_.Select(is_past, highest, above_lowest);
    return With(alu::IntOp::kAnd, clamped, 0xFFFF);
  }

  /**
   * Emits the bytes of the gamma sign mode. The high byte is 255 when bit 15 of the channel is
   * set, the low byte 255 when bit 7 is set, and each is 0 otherwise.
   *
   * @param channel The 16 bits of the channel.
   * @return The two bytes, the high one in bits 8 to 15.
   */
  Value GammaBytesMPEG(Value channel) {
    const Value zero = e_.Constant(0);
    const Value high_bit = With(alu::IntOp::kAnd, channel, 0x8000);
    const Value has_high = e_.Compare(alu::IntCompare::kNotEqual, high_bit, zero);
    const Value high_byte = e_.Constant(0xFF00);
    const Value high = e_.Select(has_high, high_byte, zero);
    const Value low_bit = With(alu::IntOp::kAnd, channel, 0x80);
    const Value has_low = e_.Compare(alu::IntCompare::kNotEqual, low_bit, zero);
    const Value low_byte = e_.Constant(0xFF);
    const Value low = e_.Select(has_low, low_byte, zero);
    return e_.Int(alu::IntOp::kOr, high, low);
  }

 private:
  Value With(alu::IntOp op, Value a, u32 b) {
    const Value constant = e_.Constant(b);
    return e_.Int(op, a, constant);
  }

  Emitter& e_;
};

}  // namespace rex::gpu::fetch
