/**
 * @file        shadergen/hlsl_alu_code_emitter.h
 * @brief       The code emitter of the HLSL back end and the console arithmetic functions it writes
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <bit>
#include <deque>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "shadergen/hlsl_translator.h"
#include "shadergen/point_size_code.h"
#include "xenos/shader/alu_estimate_code.h"
#include "xenos/shader/alu_flush_code.h"
#include "xenos/shader/alu_precision_code.h"
#include "xenos/shader/alu_saturate_code.h"
#include "xenos/shader/float16_code.h"
#include "xenos/shader/shader.h"

namespace rex::gpu {

/**
 * Emits the high 32 bits of an unsigned 32 by 32 bit product from the four products of the 16 bit
 * halves, for a target with no instruction for it.
 *
 * @tparam Emitter An emitter of alu_precision_code.h with
 *     `Value MultiplyLow(Value, Value)`, the low 32 bits of the product.
 * @param e The emitter.
 * @param a The first factor.
 * @param b The second factor.
 * @return The high 32 bits.
 */
template <typename Emitter>
Emitter::Value EmitMultiplyHigh(Emitter& e, const typename Emitter::Value& a,
                                const typename Emitter::Value& b) {
  using Value = Emitter::Value;
  using alu::IntOp;
  const auto low_half = [&e](const Value& value) {
    return e.Int(IntOp::kAnd, value, e.Constant(0xFFFF));
  };
  const auto high_half = [&e](const Value& value) {
    return e.Int(IntOp::kShiftRight, value, e.Constant(16));
  };
  const Value a_low = low_half(a);
  const Value a_high = high_half(a);
  const Value b_low = low_half(b);
  const Value b_high = high_half(b);
  const Value low_low = e.MultiplyLow(a_low, b_low);
  const Value low_high = e.MultiplyLow(a_low, b_high);
  const Value high_low = e.MultiplyLow(a_high, b_low);
  const Value high_high = e.MultiplyLow(a_high, b_high);
  const Value low_low_carry = high_half(low_low);
  const Value low_high_low = low_half(low_high);
  const Value high_low_low = low_half(high_low);
  const Value middle_partial = e.Int(IntOp::kAdd, low_low_carry, low_high_low);
  const Value middle = e.Int(IntOp::kAdd, middle_partial, high_low_low);
  const Value low_high_high = high_half(low_high);
  const Value high_low_high = high_half(high_low);
  const Value middle_carry = high_half(middle);
  const Value sum = e.Int(IntOp::kAdd, high_high, low_high_high);
  const Value sum_high_low = e.Int(IntOp::kAdd, sum, high_low_high);
  return e.Int(IntOp::kAdd, sum_high_low, middle_carry);
}

/**
 * Emits the rounding of a host result to fewer mantissa bits, to nearest with halfway values away
 * from zero. Infinity and NaN keep their bits, and a result that would round to infinity keeps its
 * truncated value.
 *
 * @tparam Emitter An emitter of alu_precision_code.h.
 * @param e The emitter.
 * @param bits The float bits of the host result.
 * @param mantissa_bits The mantissa bits to keep, 1 to 22.
 * @return The float bits of the rounded result.
 */
template <typename Emitter>
Emitter::Value EmitReduceFloatPrecision(Emitter& e, const typename Emitter::Value& bits,
                                        u32 mantissa_bits) {
  using Value = Emitter::Value;
  using alu::IntCompare;
  using alu::IntOp;
  const u32 truncate_bits = 23 - mantissa_bits;
  const u32 discarded_mask = (u32{1} << truncate_bits) - 1;
  const u32 round_bit = u32{1} << (truncate_bits - 1);
  const Value exponent_mask = e.Constant(UINT32_C(0x7F800000));
  const Value truncated = e.Int(IntOp::kAnd, bits, e.Constant(~discarded_mask));
  const Value rounded_up = e.Int(IntOp::kAdd, truncated, e.Constant(u32{1} << truncate_bits));
  const Value rounded_up_exponent = e.Int(IntOp::kAnd, rounded_up, exponent_mask);
  const Value is_rounded_up_special =
      e.Compare(IntCompare::kEqual, rounded_up_exponent, exponent_mask);
  const Value rounded = e.Select(is_rounded_up_special, truncated, rounded_up);
  const Value discarded = e.Int(IntOp::kAnd, bits, e.Constant(discarded_mask));
  const Value is_half_or_more =
      e.Compare(IntCompare::kGreater, discarded, e.Constant(round_bit - 1));
  const Value nearest = e.Select(is_half_or_more, rounded, truncated);
  const Value exponent = e.Int(IntOp::kAnd, bits, exponent_mask);
  const Value is_special = e.Compare(IntCompare::kEqual, exponent, exponent_mask);
  return e.Select(is_special, bits, nearest);
}

/**
 * Emits the limit of the RCPC and RSQC results. An infinity becomes the largest finite value of its
 * sign.
 *
 * @tparam Emitter An emitter of alu_precision_code.h.
 * @param e The emitter.
 * @param bits The float bits of the result.
 * @return The float bits of the limited result.
 */
template <typename Emitter>
Emitter::Value EmitLimitInfinity(Emitter& e, const typename Emitter::Value& bits) {
  using Value = Emitter::Value;
  const Value magnitude = e.Int(alu::IntOp::kAnd, bits, e.Constant(UINT32_C(0x7FFFFFFF)));
  const Value is_infinity =
      e.Compare(alu::IntCompare::kEqual, magnitude, e.Constant(UINT32_C(0x7F800000)));
  const Value limited = e.Int(alu::IntOp::kSubtract, bits, e.Constant(1));
  return e.Select(is_infinity, limited, bits);
}

/**
 * Emits the limit of the LOGC result. Negative infinity becomes the most negative finite value.
 *
 * @tparam Emitter An emitter of alu_precision_code.h.
 * @param e The emitter.
 * @param bits The float bits of the result.
 * @return The float bits of the limited result.
 */
template <typename Emitter>
Emitter::Value EmitLimitNegativeInfinity(Emitter& e, const typename Emitter::Value& bits) {
  using Value = Emitter::Value;
  const Value is_negative_infinity =
      e.Compare(alu::IntCompare::kEqual, bits, e.Constant(UINT32_C(0xFF800000)));
  return e.Select(is_negative_infinity, e.Constant(UINT32_C(0xFF7FFFFF)), bits);
}

/**
 * Emits the zero of the RCPF and RSQF results. An infinity becomes a zero of its sign.
 *
 * @tparam Emitter An emitter of alu_precision_code.h.
 * @param e The emitter.
 * @param bits The float bits of the result.
 * @return The float bits of the result, or of the zero.
 */
template <typename Emitter>
Emitter::Value EmitZeroInfinity(Emitter& e, const typename Emitter::Value& bits) {
  using Value = Emitter::Value;
  const Value magnitude = e.Int(alu::IntOp::kAnd, bits, e.Constant(UINT32_C(0x7FFFFFFF)));
  const Value is_infinity =
      e.Compare(alu::IntCompare::kEqual, magnitude, e.Constant(UINT32_C(0x7F800000)));
  const Value sign = e.Int(alu::IntOp::kAnd, bits, e.Constant(UINT32_C(0x80000000)));
  return e.Select(is_infinity, sign, bits);
}

/**
 * Writes the steps of alu_precision_code.h as HLSL statements. A value is the name of a `uint` or
 * `bool` temporary, a parameter or a literal, and every step declares one temporary on a line of
 * its own. The emitter holds the text of the values it returns.
 */
class HLSLShaderTranslator::ALUCodeEmitter {
 public:
  using Value = std::string_view;
  /** The name of a `float` temporary, a parameter or a literal. */
  using Float = std::string_view;

  /**
   * Creates an emitter.
   *
   * @param lines Receives the statements, each indented by one tab.
   */
  explicit ALUCodeEmitter(std::string& lines) : lines_(lines) {}

  Value Constant(u32 value) { return values_.emplace_back(std::format("0x{:08X}u", value)); }
  Value Int(alu::IntOp op, const Value& a, const Value& b) {
    switch (op) {
      case alu::IntOp::kAnd:
        return Declare("uint", std::format("{} & {}", a, b));
      case alu::IntOp::kOr:
        return Declare("uint", std::format("{} | {}", a, b));
      case alu::IntOp::kXor:
        return Declare("uint", std::format("{} ^ {}", a, b));
      case alu::IntOp::kShiftLeft:
        return Declare("uint", std::format("{} << {}", a, b));
      case alu::IntOp::kShiftRight:
        return Declare("uint", std::format("{} >> {}", a, b));
      case alu::IntOp::kAdd:
        return Declare("uint", std::format("{} + {}", a, b));
      case alu::IntOp::kSubtract:
        return Declare("uint", std::format("{} - {}", a, b));
      case alu::IntOp::kMultiplyHigh:
        return EmitMultiplyHigh(*this, a, b);
      case alu::IntOp::kMin:
        return Declare("uint", std::format("min({}, {})", a, b));
      case alu::IntOp::kMax:
        return Declare("uint", std::format("max({}, {})", a, b));
      case alu::IntOp::kSignedShiftRight:
        return Declare("uint", std::format("(uint)((int){} >> (int){})", a, b));
      case alu::IntOp::kSignedMax:
        return Declare("uint", std::format("(uint)max((int){}, (int){})", a, b));
    }
    return {};
  }
  /** The low 32 bits of the unsigned product. */
  Value MultiplyLow(const Value& a, const Value& b) {
    return Declare("uint", std::format("{} * {}", a, b));
  }
  Value Compare(alu::IntCompare op, const Value& a, const Value& b) {
    switch (op) {
      case alu::IntCompare::kEqual:
        return Declare("bool", std::format("{} == {}", a, b));
      case alu::IntCompare::kNotEqual:
        return Declare("bool", std::format("{} != {}", a, b));
      case alu::IntCompare::kLess:
        return Declare("bool", std::format("{} < {}", a, b));
      case alu::IntCompare::kGreater:
        return Declare("bool", std::format("{} > {}", a, b));
      case alu::IntCompare::kSignedGreaterEqual:
        return Declare("bool", std::format("(int){} >= (int){}", a, b));
    }
    return {};
  }
  Value Select(const Value& condition, const Value& if_true, const Value& if_false) {
    return Declare("uint", std::format("{} ? {} : {}", condition, if_true, if_false));
  }
  Value HighestBit(const Value& value) {
    return Declare("uint", std::format("(uint)firstbithigh({})", value));
  }
  /**
   * Writes the call of a function that returns a `uint`.
   *
   * @param function The name of the function.
   * @param arguments The arguments in order.
   * @return The temporary that holds the result.
   */
  Value Call(std::string_view function, std::span<const Value> arguments) {
    std::string list;
    for (const Value& argument : arguments) {
      if (!list.empty()) {
        list += ", ";
      }
      list += argument;
    }
    return Declare("uint", std::format("{}({})", function, list));
  }
  Value Logical(alu::BoolOp op, const Value& a, const Value& b) {
    switch (op) {
      case alu::BoolOp::kAnd:
        return Declare("bool", std::format("{} && {}", a, b));
      case alu::BoolOp::kOr:
        return Declare("bool", std::format("{} || {}", a, b));
    }
    return {};
  }

  /**
   * The float steps of the host sampler reads. Every temporary is precise, so that dxc keeps the
   * order of the operations.
   */
  Float FloatConstant(f32 value) {
    return values_.emplace_back(std::format("asfloat(0x{:08X}u)", std::bit_cast<u32>(value)));
  }
  Float FloatAdd(const Float& a, const Float& b) {
    return Declare("precise float", std::format("{} + {}", a, b));
  }
  Float FloatSubtract(const Float& a, const Float& b) {
    return Declare("precise float", std::format("{} - {}", a, b));
  }
  Float FloatMultiply(const Float& a, const Float& b) {
    return Declare("precise float", std::format("{} * {}", a, b));
  }
  Float FloatDivide(const Float& a, const Float& b) {
    return Declare("precise float", std::format("{} / {}", a, b));
  }
  Float FloatMin(const Float& a, const Float& b) {
    return Declare("precise float", std::format("min({}, {})", a, b));
  }
  Float FloatMax(const Float& a, const Float& b) {
    return Declare("precise float", std::format("max({}, {})", a, b));
  }
  Float FloatAbs(const Float& a) { return Declare("precise float", std::format("abs({})", a)); }
  Float FloatFloor(const Float& a) { return Declare("precise float", std::format("floor({})", a)); }
  Float FloatTruncate(const Float& a) {
    return Declare("precise float", std::format("trunc({})", a));
  }
  Float CopySign(const Float& magnitude, const Float& sign) {
    return Declare("precise float",
                   std::format("asfloat((asuint({}) & 0x7FFFFFFFu) | (asuint({}) & 0x80000000u))",
                               magnitude, sign));
  }
  Value FloatLess(const Float& a, const Float& b) {
    return Declare("bool", std::format("{} < {}", a, b));
  }
  Value FloatGreaterEqual(const Float& a, const Float& b) {
    return Declare("bool", std::format("{} >= {}", a, b));
  }
  Float FloatSelect(const Value& condition, const Float& if_true, const Float& if_false) {
    return Declare("precise float", std::format("{} ? {} : {}", condition, if_true, if_false));
  }

 private:
  Value Declare(std::string_view type, const std::string& expression) {
    const Value name = values_.emplace_back(std::format("t{}", count_++));
    lines_ += std::format("\t{} {} = {};\n", type, name, expression);
    return name;
  }

  std::string& lines_;
  std::deque<std::string> values_;
  u32 count_ = 0;
};

/**
 * Writes the HLSL functions of the console arithmetic, generated from the steps of
 * alu_precision_code.h and of this file.
 * - `rexAddBits`, `rexMulBits` and `rexMadBits` take and return float bits, as `uint` or for each
 * component of a `uint4`.
 * - `rexFrcBits` takes and returns float bits, as `uint` or for each component of a `uint4`.
 * - `rexDot2Bits`, `rexDot3Bits` and `rexDot4Bits` take the bits of two vectors, `rexDot2Bits` an
 * addend too, and return the bits of the sum.
 * - `rexReduceFloatPrecision` rounds a host result to kTranscendentalMantissaBits.
 * - `rexLogc`, `rexRcpc`, `rexRcpf`, `rexRsq`, `rexRsqc` and `rexRsqf` return the rounded result
 *   of the operation with its infinity rule.
 * - `rexRcpBits`, `rexRsqBits`, `rexSqrtBits`, `rexLogBits` and `rexExpBits` take the float bits
 *   of the operand and of the host result, and return the bits of the console result by the steps
 *   of alu_estimate_code.h.
 * - `rexFlushBits` takes the float bits of a compare operand, as `uint` or for each component of a
 *   `uint4`, and returns the bits a compare reads, by the steps of alu_flush_code.h. `rexFlush`
 *   does the same for a `float` or a `float4`.
 * - `rexSaturateBits` takes and returns the float bits of a result, as `uint` or for each component
 *   of a `uint4`, by the steps of alu_saturate_code.h. `rexSaturate` does the same for a `float` or
 *   a `float4`.
 * - `rexPointSizeEighths` takes the float bits of a point size and its limits in 1/8 pixel and
 *   returns the size in 1/8 pixel, by the steps of point_size_code.h.
 * - `rexFloat16DecodeBits` takes a 16 bit float in the low bits of a `uint`, or of each component
 *   of a `uint4`, and returns the float bits of its value by the steps of float16_code.h.
 *
 * @return The text, inside an include guard of its own.
 */
inline std::string RenderALUFunctions() {
  using Emitter = HLSLShaderTranslator::ALUCodeEmitter;
  std::string out =
      "\n#ifndef REXGLUE_SHADER_ALU_FUNCTIONS\n#define REXGLUE_SHADER_ALU_FUNCTIONS\n";
  const auto add_function = [&out](std::string_view signature, const auto& emit) {
    std::string lines;
    Emitter emitter(lines);
    const std::string result(emit(emitter));
    out += std::format("\n{}\n{{\n{}\treturn {};\n}}\n", signature, lines, result);
  };
  const auto add_component_function = [&out](std::string_view name, std::string_view parameters) {
    std::string components;
    for (const char component : std::string_view("xyzw")) {
      std::string arguments;
      for (const char parameter : parameters) {
        arguments += std::format("{}{}.{}", arguments.empty() ? "" : ", ", parameter, component);
      }
      components += std::format("{}{}({})", components.empty() ? "" : ", ", name, arguments);
    }
    std::string signature;
    for (const char parameter : parameters) {
      signature += std::format("{}uint4 {}", signature.empty() ? "" : ", ", parameter);
    }
    out +=
        std::format("\nuint4 {}({})\n{{\n\treturn uint4({});\n}}\n", name, signature, components);
  };

  add_function("uint rexAddBits(uint a, uint b)",
               [](Emitter& e) { return alu::SumCodeEmitter(e).Add("a", "b"); });
  add_component_function("rexAddBits", "ab");
  add_function("uint rexMulBits(uint a, uint b)",
               [](Emitter& e) { return alu::SumCodeEmitter(e).Multiply("a", "b"); });
  add_component_function("rexMulBits", "ab");
  add_function("uint rexMadBits(uint a, uint b, uint c)",
               [](Emitter& e) { return alu::SumCodeEmitter(e).MultiplyAdd("a", "b", "c"); });
  add_component_function("rexMadBits", "abc");
  add_function("uint rexFrcBits(uint a)",
               [](Emitter& e) { return alu::SumCodeEmitter(e).Fraction("a"); });
  add_component_function("rexFrcBits", "a");

  const std::array<Emitter::Value, 4> a = {"a.x", "a.y", "a.z", "a.w"};
  const std::array<Emitter::Value, 4> b = {"b.x", "b.y", "b.z", "b.w"};
  const Emitter::Value addend = "c";
  for (size_t count = 2; count <= 4; ++count) {
    add_function(std::format("uint rexDot{0}Bits(uint{0} a, uint{0} b{1})", count,
                             count == 2 ? ", uint c" : ""),
                 [&](Emitter& e) {
                   return alu::SumCodeEmitter(e).Dot(std::span(a).first(count),
                                                     std::span(b).first(count),
                                                     count == 2 ? &addend : nullptr);
                 });
  }

  add_function("uint rexReduceFloatPrecisionBits(uint a)", [](Emitter& e) {
    return EmitReduceFloatPrecision(e, "a", kTranscendentalMantissaBits);
  });
  add_function("uint rexLimitInfinityBits(uint a)",
               [](Emitter& e) { return EmitLimitInfinity(e, "a"); });
  add_function("uint rexLimitNegativeInfinityBits(uint a)",
               [](Emitter& e) { return EmitLimitNegativeInfinity(e, "a"); });
  add_function("uint rexZeroInfinityBits(uint a)",
               [](Emitter& e) { return EmitZeroInfinity(e, "a"); });
  using Estimates = alu::EstimateCodeEmitter<Emitter>;
  add_function("uint rexRcpBits(uint a, uint b)",
               [](Emitter& e) { return Estimates(e).Reciprocal("a", "b"); });
  add_function("uint rexRsqBits(uint a, uint b)",
               [](Emitter& e) { return Estimates(e).ReciprocalSquareRoot("a", "b"); });
  add_function("uint rexSqrtBits(uint a, uint b)",
               [](Emitter& e) { return Estimates(e).SquareRoot("a", "b"); });
  add_function("uint rexLogBits(uint a, uint b)",
               [](Emitter& e) { return Estimates(e).Logarithm("a", "b"); });
  add_function("uint rexExpBits(uint a, uint b)",
               [](Emitter& e) { return Estimates(e).Exponent("a", "b"); });
  add_function("uint rexFloat16DecodeBits(uint a)",
               [](Emitter& e) { return float16::DecodeCodeEmitter(e).Decode("a"); });
  add_component_function("rexFloat16DecodeBits", "a");

  add_function("uint rexPointSizeEighths(uint bits, uint minimum, uint maximum)",
               [](Emitter& e) { return EmitPointSizeEighths(e, "bits", "minimum", "maximum"); });

  add_function("uint rexFlushBits(uint a)",
               [](Emitter& e) { return alu::FlushCodeEmitter(e).Flush("a"); });
  add_component_function("rexFlushBits", "a");
  add_function("uint rexSaturateBits(uint a)",
               [](Emitter& e) { return alu::SaturateCodeEmitter(e).Saturate("a"); });
  add_component_function("rexSaturateBits", "a");

  out +=
      "\nfloat rexFlush(float a)\n"
      "{\n"
      "\treturn asfloat(rexFlushBits(asuint(a)));\n"
      "}\n"
      "\nfloat4 rexFlush(float4 a)\n"
      "{\n"
      "\treturn asfloat(rexFlushBits(asuint(a)));\n"
      "}\n"
      "\nfloat rexSaturate(float a)\n"
      "{\n"
      "\treturn asfloat(rexSaturateBits(asuint(a)));\n"
      "}\n"
      "\nfloat4 rexSaturate(float4 a)\n"
      "{\n"
      "\treturn asfloat(rexSaturateBits(asuint(a)));\n"
      "}\n"
      "\nfloat rexReduceFloatPrecision(float a)\n"
      "{\n"
      "\treturn asfloat(rexReduceFloatPrecisionBits(asuint(a)));\n"
      "}\n"
      "\nfloat rexLogc(float a)\n"
      "{\n"
      "\treturn "
      "asfloat(rexLimitNegativeInfinityBits(rexReduceFloatPrecisionBits(asuint(log2(a)))));\n"
      "}\n"
      "\nfloat rexRcpc(float a)\n"
      "{\n"
      "\tprecise float result = 1.0 / a;\n"
      "\treturn asfloat(rexLimitInfinityBits(rexReduceFloatPrecisionBits(asuint(result))));\n"
      "}\n"
      "\nfloat rexRcpf(float a)\n"
      "{\n"
      "\tprecise float result = 1.0 / a;\n"
      "\treturn asfloat(rexZeroInfinityBits(rexReduceFloatPrecisionBits(asuint(result))));\n"
      "}\n"
      "\nfloat rexRsq(float a)\n"
      "{\n"
      "\tprecise float root = sqrt(a);\n"
      "\tprecise float result = 1.0 / root;\n"
      "\treturn rexReduceFloatPrecision(result);\n"
      "}\n"
      "\nfloat rexRsqc(float a)\n"
      "{\n"
      "\treturn asfloat(rexLimitInfinityBits(asuint(rexRsq(a))));\n"
      "}\n"
      "\nfloat rexRsqf(float a)\n"
      "{\n"
      "\treturn asfloat(rexZeroInfinityBits(asuint(rexRsq(a))));\n"
      "}\n";

  out += "\n#endif\n";
  return out;
}

}  // namespace rex::gpu
