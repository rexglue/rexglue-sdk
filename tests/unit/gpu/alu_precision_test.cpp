/**
 * @file        tests/unit/gpu/alu_precision_test.cpp
 * @brief       The console's ALU scalar estimates, toward zero sums and products, and the vertex
 *              shader results they apply to.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <memory>
#include <random>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "alu_precision_scope.h"
#include "fake_title_context.h"
#include "gpu/xenos/pipeline/shader/alu_precision.h"
#include "gpu/xenos/pipeline/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::f64;
using rex::u32;
using rex::u64;
namespace alu = rex::gpu::alu;
namespace corpus = rex::test::ucode_corpus_detail;
using Vector = rex::xenos::ucode::AluVectorOpcode;
using Scalar = rex::xenos::ucode::AluScalarOpcode;

u32 Bits(f32 value) {
  return std::bit_cast<u32>(value);
}

/** Error of an estimate in units in the last place of the exact value. */
f64 UlpError(f32 estimate, f64 exact) {
  int exponent;
  std::frexp(exact, &exponent);
  return std::abs(static_cast<f64>(estimate) - exact) / std::ldexp(1.0, exponent - 24);
}

/** A normal double truncated to a float by dropping mantissa bits, independent of rounding. */
f32 TruncateToFloat(f64 value) {
  const u64 bits = std::bit_cast<u64>(value);
  const u32 sign = static_cast<u32>(bits >> 63);
  const i32 exponent = static_cast<i32>((bits >> 52) & 0x7FF) - 1023 + 127;
  REQUIRE(exponent > 0);
  REQUIRE(exponent < 255);
  return std::bit_cast<f32>((sign << 31) | (static_cast<u32>(exponent) << 23) |
                            static_cast<u32>((bits & ((u64{1} << 52) - 1)) >> 29));
}

REX_TEST_CASE("The console's RCP, RSQ, SQRT, EXP and LOG keep exact results exact",
              "[gpu][alu_precision]") {
  CHECK(alu::Rcp(1.0f) == 1.0f);
  CHECK(alu::Rcp(4.0f) == 0.25f);
  CHECK(alu::Rcp(0.25f) == 4.0f);
  CHECK(alu::Rcp(-8.0f) == -0.125f);
  CHECK(alu::Rsq(1.0f) == 1.0f);
  CHECK(alu::Rsq(4.0f) == 0.5f);
  CHECK(alu::Rsq(0.25f) == 2.0f);
  CHECK(alu::Sqrt(1.0f) == 1.0f);
  CHECK(alu::Sqrt(4.0f) == 2.0f);
  CHECK(alu::Sqrt(0.25f) == 0.5f);
  CHECK(alu::Exp(0.0f) == 1.0f);
  CHECK(alu::Exp(3.0f) == 8.0f);
  CHECK(alu::Exp(-2.0f) == 0.25f);
  CHECK(alu::Log(1.0f) == 0.0f);
  CHECK(alu::Log(8.0f) == 3.0f);
  CHECK(alu::Log(4.0f) == 2.0f);
}

REX_TEST_CASE("The console's RCP, RSQ, SQRT, EXP and LOG give their own inexact results",
              "[gpu][alu_precision]") {
  // Not the host results rounded to 21 mantissa bits.
  CHECK(Bits(alu::Rcp(3.0f)) == 0x3EAAAAAAu);
  CHECK(Bits(alu::Rcp(10.0f)) == 0x3DCCCCCCu);
  CHECK(Bits(alu::Rsq(3.0f)) == 0x3F13CD3Au);
  CHECK(Bits(alu::Sqrt(3.0f)) == 0x3FDDB3D7u);
  CHECK(Bits(alu::Exp(0.25f)) == 0x3F9837F0u);
  CHECK(Bits(alu::Exp(-0.5f)) == 0x3F3504F2u);
  CHECK(Bits(alu::Log(3.0f)) == 0x3FCAE00Du);
  // A negative logarithm is the ones' complement of the positive one, a unit below.
  CHECK(Bits(alu::Log(0.5f)) == 0xBF7FFFFFu);
  CHECK(Bits(alu::Log(0.25f)) == 0xBFFFFFFFu);
}

REX_TEST_CASE("The console's RCP, RSQ, SQRT, EXP and LOG handle zeros, denormals and infinities",
              "[gpu][alu_precision]") {
  const f32 denormal = std::bit_cast<f32>(u32{1});
  const f32 nan = std::bit_cast<f32>(0x7FC12345u);
  for (f32 (*op)(f32) : {alu::Rcp, alu::Rsq, alu::Sqrt, alu::Exp, alu::Log}) {
    CHECK(Bits(op(nan)) == 0x7FC12345u);
  }
  CHECK(Bits(alu::Rcp(denormal)) == 0x7F800000u);
  CHECK(Bits(alu::Rcp(-0.0f)) == 0xFF800000u);
  CHECK(Bits(alu::Rcp(-INFINITY)) == 0x80000000u);
  CHECK(alu::Rcp(0x1p126f) == 0x1p-126f);
  // Below the normal range is +0 whatever the sign.
  CHECK(Bits(alu::Rcp(-0x1p127f)) == 0u);
  CHECK(Bits(alu::Rsq(0.0f)) == 0x7F800000u);
  CHECK(Bits(alu::Rsq(-1.0f)) == 0xFFC00000u);
  CHECK(Bits(alu::Rsq(INFINITY)) == 0u);
  CHECK(Bits(alu::Sqrt(-0.0f)) == 0x80000000u);
  CHECK(Bits(alu::Sqrt(-1.0f)) == 0xFFC00000u);
  CHECK(Bits(alu::Sqrt(INFINITY)) == 0x7F800000u);
  CHECK(alu::Exp(denormal) == 1.0f);
  CHECK(Bits(alu::Exp(200.0f)) == 0x7F800000u);
  CHECK(Bits(alu::Exp(-200.0f)) == 0u);
  CHECK(Bits(alu::Log(0.0f)) == 0xFF800000u);
  CHECK(Bits(alu::Log(-0.0f)) == 0xFF800000u);
  CHECK(Bits(alu::Log(-1.0f)) == 0xFFC00000u);
  CHECK(Bits(alu::Log(INFINITY)) == 0x7F800000u);
}

REX_TEST_CASE("The console's RCP, RSQ, SQRT, EXP and LOG are within 3 units of the exact result",
              "[gpu][alu_precision]") {
  f64 max_error[alu::kScalarEstimateOpCount] = {};
  for (u32 mantissa = 0; mantissa < (u32{1} << 23); mantissa += 61) {
    const f32 x = std::bit_cast<f32>(0x3F800000u | mantissa);
    const f32 x2 = x * 2.0f;
    max_error[0] = std::max(max_error[0], UlpError(alu::Rcp(x), 1.0 / x));
    max_error[1] = std::max({max_error[1], UlpError(alu::Rsq(x), 1.0 / std::sqrt(f64{x})),
                             UlpError(alu::Rsq(x2), 1.0 / std::sqrt(f64{x2}))});
    max_error[2] = std::max({max_error[2], UlpError(alu::Sqrt(x), std::sqrt(f64{x})),
                             UlpError(alu::Sqrt(x2), std::sqrt(f64{x2}))});
    const f32 fraction = x - 1.0f;
    max_error[3] = std::max(max_error[3], UlpError(alu::Exp(fraction), std::exp2(f64{fraction})));
    // Absolute for LOG, whose result crosses 0, in units of 2^-23.
    max_error[4] = std::max(max_error[4], std::abs(f64{alu::Log(x)} - std::log2(f64{x})) * 0x1p23);
  }
  for (f64 error : max_error) {
    CHECK(error < 3.0);
  }
}

REX_TEST_CASE("The scalar estimate tables match the ops that use them", "[gpu][alu_precision]") {
  CHECK(&alu::GetScalarEstimate(alu::ScalarEstimateOp::kRcp) == &alu::kRcpEstimate);
  CHECK(&alu::GetScalarEstimate(alu::ScalarEstimateOp::kRsq) == &alu::kRsqEstimate);
  CHECK(&alu::GetScalarEstimate(alu::ScalarEstimateOp::kSqrt) == &alu::kSqrtEstimate);
  CHECK(&alu::GetScalarEstimate(alu::ScalarEstimateOp::kExp) == &alu::kExpEstimate);
  CHECK(&alu::GetScalarEstimate(alu::ScalarEstimateOp::kLog) == &alu::kLogEstimate);
  CHECK(alu::ScalarEstimateResult(alu::ScalarEstimateOp::kRsq, 3.0f) == alu::Rsq(3.0f));
  CHECK(alu::ScalarEstimateResult(alu::ScalarEstimateOp::kLog, 3.0f) == alu::Log(3.0f));
}

REX_TEST_CASE("Sums and products toward zero drop the bits past the mantissa",
              "[gpu][alu_precision]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(1);
  std::uniform_int_distribution<u32> mantissa(0, (u32{1} << 23) - 1);
  std::uniform_int_distribution<u32> exponent(127 - 10, 127 + 10);
  std::uniform_int_distribution<u32> sign(0, 1);
  auto random_float = [&] {
    return std::bit_cast<f32>((sign(random) << 31) | (exponent(random) << 23) | mantissa(random));
  };
  u32 sums_rounded_away = 0, products_rounded_away = 0;
  for (u32 i = 0; i < 20000; ++i) {
    const f32 a = random_float(), b = random_float();
    // Both are exact as doubles with these exponents.
    const f64 sum = f64{a} + f64{b};
    if (sum != 0.0 && std::abs(sum) >= 0x1p-126) {
      CHECK(Bits(alu::AddTowardZero(a, b)) == Bits(TruncateToFloat(sum)));
      CHECK(Bits(alu::SubtractTowardZero(a, -b)) == Bits(TruncateToFloat(sum)));
      sums_rounded_away += static_cast<u32>(std::abs(f64{a + b}) > std::abs(sum));
    }
    const f64 product = f64{a} * f64{b};
    CHECK(Bits(alu::MultiplyTowardZero(a, b)) == Bits(TruncateToFloat(product)));
    products_rounded_away += static_cast<u32>(std::abs(f64{a * b}) > std::abs(product));
  }
  // Rounding to nearest went away from zero often enough for the check to mean something.
  CHECK(sums_rounded_away > 1000);
  CHECK(products_rounded_away > 1000);
}

REX_TEST_CASE("Sums and products toward zero saturate overflow and keep exact results",
              "[gpu][alu_precision]") {
  CHECK(alu::AddTowardZero(1.0f, 0x1.8p-24f) == 1.0f);
  CHECK(1.0f + 0x1.8p-24f == 0x1.000002p0f);
  CHECK(alu::AddTowardZero(-1.0f, -0x1.8p-24f) == -1.0f);
  CHECK(alu::AddTowardZero(1.5f, 2.25f) == 3.75f);
  CHECK(Bits(alu::AddTowardZero(1.0f, -1.0f)) == 0u);
  CHECK(alu::AddTowardZero(FLT_MAX, FLT_MAX) == FLT_MAX);
  CHECK(alu::SubtractTowardZero(-FLT_MAX, FLT_MAX) == -FLT_MAX);
  CHECK(alu::AddTowardZero(INFINITY, 1.0f) == INFINITY);
  CHECK(alu::AddTowardZero(-INFINITY, 1.0f) == -INFINITY);
  CHECK(alu::AddTowardZero(1.0f, -INFINITY) == -INFINITY);
  CHECK(alu::AddTowardZero(-INFINITY, -INFINITY) == -INFINITY);
  CHECK(alu::SubtractTowardZero(-INFINITY, 1.0f) == -INFINITY);
  CHECK(std::isnan(alu::AddTowardZero(INFINITY, -INFINITY)));
  CHECK(alu::MultiplyTowardZero(-FLT_MAX, 2.0f) == -FLT_MAX);
  CHECK(alu::MultiplyTowardZero(INFINITY, 2.0f) == INFINITY);
  CHECK(alu::MultiplyTowardZero(3.0f, 0.5f) == 1.5f);
  CHECK(std::isnan(alu::MultiplyTowardZero(NAN, 2.0f)));
}

/**
 * Runs the shader code steps on the CPU. A zero's highest bit is -1 as SPIR-V FindUMsb gives it,
 * or 32 as 31 XOR DXBC firstbit_hi gives it.
 */
class CPUCodeEmitter {
 public:
  using Value = u32;

  explicit CPUCodeEmitter(bool zero_highest_bit_32 = false)
      : zero_highest_bit_32_(zero_highest_bit_32) {}

  /** Whether a shift was by 32 or more, or a select was of a value that is not a bool. */
  bool IsMisused() const { return misused_; }

  Value Constant(u32 value) { return value; }
  Value Int(alu::IntOp op, u32 a, u32 b) {
    switch (op) {
      case alu::IntOp::kAnd:
        return a & b;
      case alu::IntOp::kOr:
        return a | b;
      case alu::IntOp::kXor:
        return a ^ b;
      case alu::IntOp::kShiftLeft:
        misused_ |= b >= 32;
        return a << (b & 31);
      case alu::IntOp::kShiftRight:
        misused_ |= b >= 32;
        return a >> (b & 31);
      case alu::IntOp::kAdd:
        return a + b;
      case alu::IntOp::kSubtract:
        return a - b;
      case alu::IntOp::kMultiply:
        return a * b;
      case alu::IntOp::kMin:
        return std::min(a, b);
      case alu::IntOp::kMax:
        return std::max(a, b);
      case alu::IntOp::kSignedMax:
        return static_cast<u32>(std::max(static_cast<i32>(a), static_cast<i32>(b)));
    }
    return 0;
  }
  Value Compare(alu::IntCompare op, u32 a, u32 b) {
    switch (op) {
      case alu::IntCompare::kEqual:
        return a == b;
      case alu::IntCompare::kNotEqual:
        return a != b;
      case alu::IntCompare::kLess:
        return a < b;
      case alu::IntCompare::kGreaterEqual:
        return a >= b;
      case alu::IntCompare::kGreater:
        return a > b;
      case alu::IntCompare::kSignedGreaterEqual:
        return static_cast<i32>(a) >= static_cast<i32>(b);
    }
    return 0;
  }
  Value Select(u32 condition, u32 if_true, u32 if_false) {
    misused_ |= condition > 1;
    return condition ? if_true : if_false;
  }
  Value HighestBit(u32 value) const {
    if (!value) {
      return zero_highest_bit_32_ ? 32 : UINT32_MAX;
    }
    return 31 - static_cast<u32>(std::countl_zero(value));
  }
  std::array<Value, 4> Coefficients(alu::ScalarEstimateOp op, u32 segment) {
    misused_ |= segment >= 32;
    segment &= 31;
    const u32* row = alu::GetScalarEstimate(op).coefficients[segment];
    return {row[0], row[1], row[2], row[3]};
  }

  Value FloatConstant(f32 value) { return Bits(value); }
  Value Float(alu::FloatOp op, u32 a, u32 b) {
    const f32 a_float = std::bit_cast<f32>(a), b_float = std::bit_cast<f32>(b);
    switch (op) {
      case alu::FloatOp::kAdd:
        return Bits(a_float + b_float);
      case alu::FloatOp::kSubtract:
        return Bits(a_float - b_float);
      case alu::FloatOp::kMultiply:
        return Bits(a_float * b_float);
    }
    return 0;
  }
  Value Absolute(u32 a) { return a & 0x7FFFFFFF; }
  Value Compare(alu::FloatCompare op, u32 a, u32 b) {
    const f32 a_float = std::bit_cast<f32>(a), b_float = std::bit_cast<f32>(b);
    switch (op) {
      case alu::FloatCompare::kEqual:
        return a_float == b_float;
      case alu::FloatCompare::kNotEqual:
        return std::islessgreater(a_float, b_float);
      case alu::FloatCompare::kLess:
        return std::isless(a_float, b_float);
    }
    return 0;
  }
  Value Logical(alu::BoolOp op, u32 a, u32 b) {
    switch (op) {
      case alu::BoolOp::kAnd:
        return a & b;
      case alu::BoolOp::kOr:
        return a | b;
      case alu::BoolOp::kNotEqual:
        return a ^ b;
    }
    return 0;
  }
  Value StepDown(u32 a) { return a - 1; }

 private:
  bool zero_highest_bit_32_;
  bool misused_ = false;
};

u32 EmittedScalarEstimate(alu::ScalarEstimateOp op, u32 bits, bool zero_highest_bit_32,
                          bool& misused) {
  CPUCodeEmitter emitter(zero_highest_bit_32);
  const u32 result = alu::EmitScalarEstimate(emitter, op, bits);
  misused |= emitter.IsMisused();
  return result;
}

REX_TEST_CASE("The shader code steps of the console's estimates give the CPU results",
              "[gpu][alu_precision]") {
  constexpr alu::ScalarEstimateOp kOps[] = {
      alu::ScalarEstimateOp::kRcp, alu::ScalarEstimateOp::kRsq, alu::ScalarEstimateOp::kSqrt,
      alu::ScalarEstimateOp::kExp, alu::ScalarEstimateOp::kLog};
  std::vector<u32> inputs = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u,
                             0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F800000u,
                             0xFF800000u, 0x7FC00000u, 0xFFC12345u, 0x7F800001u, 0x43000000u,
                             0xC3000000u, 0x42FC0000u, 0xC2FC0000u, 0x3F000000u, 0xBF000000u,
                             0x4B000000u, 0xCB7FFFFFu, 0x34000000u, 0xB4000000u};
  // Every exponent, segment and many offsets, and both signs.
  for (u32 bits = 0; bits < UINT32_C(0x80000000); bits += 4093) {
    inputs.push_back(bits);
    inputs.push_back(bits | UINT32_C(0x80000000));
  }
  for (alu::ScalarEstimateOp op : kOps) {
    u32 mismatches = 0;
    bool misused = false;
    for (u32 bits : inputs) {
      const u32 expected = Bits(alu::ScalarEstimateResult(op, std::bit_cast<f32>(bits)));
      if (EmittedScalarEstimate(op, bits, false, misused) != expected ||
          EmittedScalarEstimate(op, bits, true, misused) != expected) {
        if (++mismatches <= 4) {
          UNSCOPED_INFO("op " << static_cast<u32>(op) << " input " << std::hex << bits);
        }
      }
    }
    CHECK(mismatches == 0);
    CHECK_FALSE(misused);
  }
}

REX_TEST_CASE("The shader code steps of toward zero sums and products give the CPU results",
              "[gpu][alu_precision]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(2);
  std::uniform_int_distribution<u32> mantissa(0, (u32{1} << 23) - 1);
  std::uniform_int_distribution<u32> exponent(127 - 30, 127 + 30);
  std::uniform_int_distribution<u32> sign(0, 1);
  auto random_float = [&] {
    return (sign(random) << 31) | (exponent(random) << 23) | mantissa(random);
  };
  u32 sum_mismatches = 0, product_mismatches = 0;
  for (u32 i = 0; i < 50000; ++i) {
    const u32 a = random_float(), b = random_float();
    CPUCodeEmitter emitter;
    if (alu::EmitAddTowardZero(emitter, a, b) !=
        Bits(alu::AddTowardZero(std::bit_cast<f32>(a), std::bit_cast<f32>(b)))) {
      ++sum_mismatches;
    }
    if (alu::EmitMultiplyTowardZero(emitter, a, b) !=
        Bits(alu::MultiplyTowardZero(std::bit_cast<f32>(a), std::bit_cast<f32>(b)))) {
      ++product_mismatches;
    }
  }
  CHECK(sum_mismatches == 0);
  CHECK(product_mismatches == 0);

  // Every normal exponent, skipping products below the normal range.
  std::uniform_int_distribution<u32> any_exponent(1, 254);
  u32 wide_sum_mismatches = 0, wide_product_mismatches = 0, wide_products_rounded_away = 0;
  for (u32 i = 0; i < 50000; ++i) {
    const u32 a = (sign(random) << 31) | (any_exponent(random) << 23) | mantissa(random);
    const u32 b = (sign(random) << 31) | (any_exponent(random) << 23) | mantissa(random);
    const f32 a_float = std::bit_cast<f32>(a), b_float = std::bit_cast<f32>(b);
    CPUCodeEmitter emitter;
    if (alu::EmitAddTowardZero(emitter, a, b) != Bits(alu::AddTowardZero(a_float, b_float))) {
      ++wide_sum_mismatches;
    }
    const f64 exact = f64{a_float} * f64{b_float};
    if (std::abs(exact) < 0x1p-126) {
      continue;
    }
    if (alu::EmitMultiplyTowardZero(emitter, a, b) !=
        Bits(alu::MultiplyTowardZero(a_float, b_float))) {
      if (++wide_product_mismatches <= 4) {
        UNSCOPED_INFO("product " << std::hex << a << " " << b);
      }
    }
    wide_products_rounded_away += static_cast<u32>(
        std::abs(f64{a_float * b_float}) > std::abs(exact) && std::abs(exact) > 0x1p100);
  }
  CHECK(wide_sum_mismatches == 0);
  CHECK(wide_product_mismatches == 0);
  CHECK(wide_products_rounded_away > 100);

  // Overflow saturates, infinity and NaN operands pass through.
  CPUCodeEmitter emitter;
  CHECK(alu::EmitMultiplyTowardZero(emitter, Bits(0x1p100f), Bits(-0x1p100f)) == Bits(-FLT_MAX));
  CHECK(alu::EmitAddTowardZero(emitter, Bits(FLT_MAX), Bits(FLT_MAX)) == Bits(FLT_MAX));
  CHECK(alu::EmitAddTowardZero(emitter, Bits(INFINITY), Bits(1.0f)) == Bits(INFINITY));
  CHECK(alu::EmitMultiplyTowardZero(emitter, Bits(-INFINITY), Bits(2.0f)) == Bits(-INFINITY));
  CHECK(std::isnan(std::bit_cast<f32>(alu::EmitAddTowardZero(emitter, Bits(NAN), Bits(1.0f)))));
  CHECK(alu::EmitAddTowardZero(emitter, Bits(1.0f), Bits(-1.0f)) == 0u);
  CHECK(alu::EmitAddTowardZero(emitter, Bits(1.0f), Bits(0x1.8p-24f)) == Bits(1.0f));

  // Every pair of special and extreme operands.
  const u32 special[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u,
                         0x80800000u, 0x3F800000u, 0xBF800000u, 0x3F800001u, 0x7F7FFFFFu,
                         0xFF7FFFFFu, 0x7F000001u, 0xFEFFFFFFu, 0x7F800000u, 0xFF800000u,
                         0x7FC00000u, 0xFFC12345u, 0x0D000001u, 0x8C7FFFFFu};
  u32 special_mismatches = 0;
  for (u32 a : special) {
    for (u32 b : special) {
      const u32 sum = alu::EmitAddTowardZero(emitter, a, b);
      const u32 expected = Bits(alu::AddTowardZero(std::bit_cast<f32>(a), std::bit_cast<f32>(b)));
      if (sum != expected &&
          !(std::isnan(std::bit_cast<f32>(sum)) && std::isnan(std::bit_cast<f32>(expected)))) {
        ++special_mismatches;
        UNSCOPED_INFO("sum " << std::hex << a << " " << b);
      }
      const f64 exact = f64{std::bit_cast<f32>(a)} * f64{std::bit_cast<f32>(b)};
      if (exact != 0.0 && std::abs(exact) < 0x1p-126) {
        continue;
      }
      const u32 product = alu::EmitMultiplyTowardZero(emitter, a, b);
      const u32 expected_product =
          Bits(alu::MultiplyTowardZero(std::bit_cast<f32>(a), std::bit_cast<f32>(b)));
      if (product != expected_product && !(std::isnan(std::bit_cast<f32>(product)) &&
                                           std::isnan(std::bit_cast<f32>(expected_product)))) {
        ++special_mismatches;
        UNSCOPED_INFO("product " << std::hex << a << " " << b);
      }
    }
  }
  CHECK(special_mismatches == 0);

  // A large operand still steps a product that rounded away from zero.
  const f32 large = 0x1.8p120f;
  f32 multiplier = 1.0f;
  while (std::abs(f64{large * multiplier}) <= std::abs(f64{large} * f64{multiplier})) {
    multiplier = std::nextafter(multiplier, 2.0f);
  }
  CHECK(alu::EmitMultiplyTowardZero(emitter, Bits(large), Bits(multiplier)) ==
        Bits(std::nextafter(large * multiplier, 0.0f)));
  CHECK(alu::EmitMultiplyTowardZero(emitter, Bits(-large), Bits(multiplier)) ==
        Bits(std::nextafter(-large * multiplier, 0.0f)));
}

/** Runs one scalar operation on r0.w, or r0.wx for two operands, its result written to r1.x. */
u32 InterpretScalar(rex::xenos::ShaderType type, Scalar opcode, f32 operand) {
  constexpr u32 kExecEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kExecEnd);
  std::array<u32, 6> ucode{};
  ucode[0] = 1 | (1 << 12);
  ucode[1] = kExecEnd << 12;
  ucode[3] = (1 << 8) | (0b0001 << 20) | (std::to_underlying(opcode) << 26);
  ucode[5] = u32{1} << 29;
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 4, operand);
  interpreter.SetShader(type, ucode.data());
  interpreter.Execute();
  return Bits(interpreter.GetTempRegisters()[4]);
}

REX_TEST_CASE("The interpreter gives the console's estimates in vertex shaders with the setting",
              "[gpu][shader][interpreter][alu_precision]") {
  constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
  // Off, the host result rounded to 21 mantissa bits.
  CHECK(InterpretScalar(kVertex, Scalar::kRcp, 3.0f) == 0x3EAAAAACu);
  rex::test::ScopedAluPrecision scope(true, false);
  CHECK(InterpretScalar(kVertex, Scalar::kRcp, 3.0f) == 0x3EAAAAAAu);
  CHECK(InterpretScalar(kVertex, Scalar::kRcpc, 3.0f) == 0x3EAAAAAAu);
  CHECK(InterpretScalar(kVertex, Scalar::kRsq, 3.0f) == 0x3F13CD3Au);
  CHECK(InterpretScalar(kVertex, Scalar::kSqrt, 3.0f) == 0x3FDDB3D7u);
  CHECK(InterpretScalar(kVertex, Scalar::kExp, 0.25f) == 0x3F9837F0u);
  CHECK(InterpretScalar(kVertex, Scalar::kLog, 3.0f) == 0x3FCAE00Du);
  CHECK(InterpretScalar(rex::xenos::ShaderType::kPixel, Scalar::kRcp, 3.0f) == 0x3EAAAAACu);
}

REX_TEST_CASE("The interpreter rounds vertex shader products toward zero with the setting",
              "[gpu][shader][interpreter][alu_precision]") {
  constexpr auto kVertex = rex::xenos::ShaderType::kVertex;
  // A square that rounds away from zero to nearest.
  f32 operand = 1.1f;
  while (Bits(alu::MultiplyTowardZero(operand, operand)) == Bits(operand * operand)) {
    operand = std::nextafter(operand, 2.0f);
  }
  CHECK(InterpretScalar(kVertex, Scalar::kMuls, operand) == Bits(operand * operand));
  rex::test::ScopedAluPrecision scope(false, true);
  CHECK(InterpretScalar(kVertex, Scalar::kMuls, operand) ==
        Bits(alu::MultiplyTowardZero(operand, operand)));
  CHECK(InterpretScalar(rex::xenos::ShaderType::kPixel, Scalar::kMuls, operand) ==
        Bits(operand * operand));
  // frc is x - floor(x), stepped toward zero.
  CHECK(InterpretScalar(kVertex, Scalar::kFrcs, -0x1p-30f) == Bits(0x1.fffffep-1f));
}

/** A vertex shader analyzed with the given precision. */
struct AnalyzedVertexShader {
  rex::gpu::Shader shader;

  AnalyzedVertexShader(const std::vector<u32>& ucode, const alu::Precision& precision)
      : shader(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
               std::endian::native) {
    rex::test::ScopedAluPrecision scope(precision);
    rex::string::StringBuffer disassembly;
    shader.AnalyzeUcode(disassembly, "");
  }
};

constexpr alu::Precision kExact{true, false, false};
constexpr u32 kPosition = std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition);
constexpr u32 kInterpolator0 =
    std::to_underlying(rex::xenos::ucode::ExportRegister::kVSInterpolator0);

/** The ALU instructions of AssembleExecs start after one control flow pair per two execs. */
constexpr u32 kFirstAddress = 1;

REX_TEST_CASE("Only vertex shader results that reach a fetch index are rounding-sensitive",
              "[gpu][alu_precision]") {
  // r2.x = r0 + r1 indexes the fetch, r3 = r0 * r1 only reaches an interpolator.
  const std::vector<u32> ucode = corpus::AssembleExecs({
      corpus::Alu(Vector::kAdd, 2, false, 0b0001, {0, true}, {1, true}, {0, true}),
      corpus::Alu(Vector::kMul, 3, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::VertexFetchPosition(4, 2),
      corpus::Export(kPosition, 4),
      corpus::Export(kInterpolator0, 3),
  });
  const AnalyzedVertexShader analyzed(ucode, kExact);
  CHECK(analyzed.shader.IsAluVectorResultRoundingSensitive(kFirstAddress));
  CHECK_FALSE(analyzed.shader.IsAluVectorResultRoundingSensitive(kFirstAddress + 1));
  CHECK_FALSE(analyzed.shader.IsAluScalarResultRoundingSensitive(kFirstAddress));

  // With the settings off the analysis is skipped.
  const AnalyzedVertexShader off(ucode, alu::Precision{});
  CHECK_FALSE(off.shader.IsAluVectorResultRoundingSensitive(kFirstAddress));
}

REX_TEST_CASE("Results that reach the position's Z or W are rounding-sensitive, X and Y are not",
              "[gpu][alu_precision]") {
  for (const auto& [position_mask, sensitive] :
       {std::pair{0b0011u, false}, std::pair{0b0100u, true}, std::pair{0b1000u, true}}) {
    const std::vector<u32> ucode = corpus::AssembleExecs({
        corpus::Alu(Vector::kAdd, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
        corpus::Alu(Vector::kMax, kPosition, true, position_mask, {2, true}, {2, true}, {0, true}),
    });
    const AnalyzedVertexShader analyzed(ucode, kExact);
    CAPTURE(position_mask);
    CHECK(analyzed.shader.IsAluVectorResultRoundingSensitive(kFirstAddress) == sensitive);
    CHECK(analyzed.shader.IsAluVectorResultRoundingSensitive(kFirstAddress + 1) == sensitive);
  }
}

REX_TEST_CASE("Results that reach a floor or the address register through ps are sensitive",
              "[gpu][alu_precision]") {
  // rcp r0.w into ps only, then muls_prev into r5.x, floor r5 into r6, and r6 to an interpolator.
  const std::vector<u32> ucode = corpus::AssembleExecs({
      corpus::Alu(Vector::kMax, 0, false, 0, {0, true}, {0, true}, {0, true}, Scalar::kRcp, 0, 0),
      corpus::Alu(Vector::kMax, 0, false, 0, {0, true}, {0, true}, {1, true}, Scalar::kMulsPrev, 5,
                  0b0001),
      corpus::Alu(Vector::kFloor, 6, false, 0b0001, {5, true}, {5, true}, {0, true}),
      corpus::Export(kInterpolator0, 6),
      // An unrelated rcp only reaching an interpolator.
      corpus::Alu(Vector::kMax, 0, false, 0, {0, true}, {0, true}, {3, true}, Scalar::kRcp, 7,
                  0b0001),
      corpus::Export(kInterpolator0 + 1, 7),
  });
  const AnalyzedVertexShader analyzed(ucode, kExact);
  CHECK(analyzed.shader.IsAluScalarResultRoundingSensitive(kFirstAddress));
  CHECK(analyzed.shader.IsAluScalarResultRoundingSensitive(kFirstAddress + 1));
  // The floor itself is exact.
  CHECK_FALSE(analyzed.shader.IsAluVectorResultRoundingSensitive(kFirstAddress + 2));
  CHECK_FALSE(analyzed.shader.IsAluScalarResultRoundingSensitive(kFirstAddress + 4));
}

REX_TEST_CASE("Results that reach a memory export are rounding-sensitive", "[gpu][alu_precision]") {
  constexpr u32 kExportData0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kExportData0);
  const std::vector<u32> ucode = corpus::AssembleExecs({
      corpus::Alu(Vector::kMul, 2, false, 0b1111, {0, true}, {1, true}, {0, true}),
      corpus::Alu(Vector::kMax, kExportData0, true, 0b1111, {2, true}, {2, true}, {0, true}),
  });
  const AnalyzedVertexShader analyzed(ucode, kExact);
  CHECK(analyzed.shader.IsAluVectorResultRoundingSensitive(kFirstAddress));
}

}  // namespace
