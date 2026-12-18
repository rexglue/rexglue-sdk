/**
 * @file        tests/unit/gpu/alu_precision_test.cpp
 * @brief       The console's toward zero sums, products and dot products of vertex shaders.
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
#include <cmath>
#include <iterator>
#include <memory>
#include <random>
#include <span>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "fake_title_context.h"
#include "gpu/xenos/pipeline/shader/alu_precision.h"
#include "gpu/xenos/pipeline/shader/alu_precision_code.h"
#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "test_memory.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;
using rex::u64;
namespace alu = rex::gpu::alu;
using Scalar = rex::xenos::ucode::AluScalarOpcode;

enum class Op : rex::u8 { kAdd, kAdds, kSubs, kSubsPrev, kAddsPrev, kMul, kMuls, kMulsPrev, kMad };

/** A console result. For the scalar operations a is src0.x, b is src0.y and c is ps. */
struct Record {
  Op op;
  u32 a, b, c;
  u32 result;
};

/**
 * Console results of the xg01-alu capture. The rounding ones differ from rounding to nearest, and
 * the others cover infinities, NaNs, zeros and denormals.
 */
constexpr Record kRecords[] = {
    {Op::kAdd, 0xA02F5AB0u, 0x9A188B12u, 0x00000000u, 0xA02F6438u},
    {Op::kAdd, 0x20213283u, 0x276E35F8u, 0x00000000u, 0x276E387Cu},
    {Op::kAdd, 0xE1DB6898u, 0x578497EEu, 0x00000000u, 0xE1DB688Fu},
    {Op::kAdds, 0xC18DA9C7u, 0x3C7FC9ECu, 0x00000000u, 0xC18D89CDu},
    {Op::kAdds, 0xA3573ACBu, 0xAD9071E8u, 0x00000000u, 0xAD9071EEu},
    {Op::kAdds, 0xEC8B2B28u, 0xE7DB76CFu, 0x00000000u, 0xEC8B6205u},
    {Op::kSubs, 0x9E0DC786u, 0x9F2FFA39u, 0x00000000u, 0x1F0C8857u},
    {Op::kSubs, 0xFF6BB187u, 0x77FB4938u, 0x00000000u, 0xFF6BB37Du},
    {Op::kSubs, 0xB73269D4u, 0xB5024722u, 0x00000000u, 0xB72A4561u},
    {Op::kMul, 0xE1E96AC2u, 0xEE49D82Du, 0x00000000u, 0x7F7FFFFFu},
    {Op::kMul, 0xFECAC8C3u, 0xF6D96C3Eu, 0x00000000u, 0x7F7FFFFFu},
    {Op::kMul, 0xA013FE54u, 0x9F303962u, 0x00000000u, 0x00000000u},
    {Op::kMuls, 0xA02F5AB0u, 0x9A188B12u, 0x00000000u, 0x00000000u},
    {Op::kMuls, 0xE1A68FF0u, 0xE2328E29u, 0x00000000u, 0x7F7FFFFFu},
    {Op::kMuls, 0xFEC45D7Du, 0x7F55EC4Au, 0x00000000u, 0xFF7FFFFFu},
    {Op::kMulsPrev, 0xFED17FF7u, 0xF2339908u, 0xFED17FF6u, 0x7F7FFFFFu},
    {Op::kMulsPrev, 0x9E7F4DF6u, 0x1D3127B7u, 0x9E95CBF1u, 0x00000000u},
    {Op::kMulsPrev, 0xD099F136u, 0x54AB1C66u, 0xD4ABB657u, 0x65CE8389u},
    {Op::kMad, 0xA02F5AB0u, 0x9A188B12u, 0x0051431Du, 0x00000000u},
    {Op::kMad, 0xE1A68FF0u, 0xE2328E29u, 0x7F1BC63Au, 0x7F7FFFFFu},
    {Op::kMad, 0xFEC45D7Du, 0x7F55EC4Au, 0x7F53E7CAu, 0xFF7FFFFFu},
    {Op::kMad, 0x7ED74B30u, 0xFBFB7917u, 0xFF222FD6u, 0xFF7FFFFFu},
    {Op::kAdd, 0x7F800000u, 0x00000000u, 0xFF7FFFFFu, 0x7F800000u},
    {Op::kAdd, 0x7F800000u, 0x80000000u, 0x7F800000u, 0x7F800000u},
    {Op::kSubs, 0x00000000u, 0x7F800000u, 0x7F800000u, 0xFF800000u},
    {Op::kSubs, 0x00000000u, 0xFF800000u, 0xFF800000u, 0x7F800000u},
    {Op::kSubsPrev, 0x00000000u, 0x7F800000u, 0x7F800000u, 0xFF800000u},
    {Op::kSubsPrev, 0x00000000u, 0xFF800000u, 0xFF800000u, 0x7F800000u},
    {Op::kMul, 0x7F800000u, 0x00000000u, 0xFF7FFFFFu, 0x00000000u},
    {Op::kMul, 0x7F800000u, 0x80000000u, 0x7F800000u, 0x00000000u},
    {Op::kMad, 0x7F800000u, 0x00000000u, 0xFF7FFFFFu, 0xFF7FFFFFu},
    {Op::kMad, 0x7F800000u, 0x80000000u, 0x7F800000u, 0x7F800000u},
    {Op::kMul, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {Op::kMul, 0x3F800000u, 0x00000000u, 0x807FFFFFu, 0x00000000u},
    {Op::kMad, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {Op::kMad, 0x3F800000u, 0x00000000u, 0x807FFFFFu, 0x00000000u},
    {Op::kAdd, 0x00000001u, 0x7F800001u, 0x3EAAAAABu, 0x7F800001u},
    {Op::kAdd, 0x80000001u, 0x7F800001u, 0x358637BDu, 0x7F800001u},
    {Op::kAddsPrev, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u},
    {Op::kAddsPrev, 0x00000000u, 0x80000001u, 0x80000001u, 0x00000000u},
    {Op::kMul, 0xA02F5AB0u, 0x9A188B12u, 0x00000000u, 0x00000000u},
    {Op::kMul, 0xA025538Eu, 0x1772C5BEu, 0x00000000u, 0x80000000u},
};

/** Console dot products of the xg01-alu capture, of the first count terms. */
struct DotRecord {
  u32 count;
  std::array<u32, 4> a, b;
  u32 result;
};

constexpr DotRecord kDotRecords[] = {
    {4,
     {0x395C50D5u, 0x3C13D621u, 0x3902895Eu, 0x3CF57F8Du},
     {0x389C6824u, 0xBCAE1C81u, 0x39E9D6EEu, 0x3A9B7179u},
     0xB923C0A1u},
    {4,
     {0xC59518C3u, 0xC6667513u, 0x459518C3u, 0x465040BCu},
     {0x481FDB18u, 0xC6D5FA50u, 0x481FDB16u, 0x45BC9E87u},
     0x4DE6FCDAu},
    {4,
     {0x427455DCu, 0x446C8CB5u, 0xC618F9DCu, 0x454CA929u},
     {0x4539C692u, 0x43A70DE5u, 0x420A60AEu, 0x45D02C42u},
     0x4BA7A360u},
    {4,
     {0x3A88810Eu, 0x3B92916Au, 0xBA88810Eu, 0x3AD1484Eu},
     {0xBBD13510u, 0x3BB7CC5Eu, 0xBBD13512u, 0xBAF3C098u},
     0x37B98D45u},
    {3,
     {0x395C50D5u, 0x3C13D621u, 0x3902895Eu, 0x3CF57F8Du},
     {0x389C6824u, 0xBCAE1C81u, 0x39E9D6EEu, 0x3A9B7179u},
     0xB94904E4u},
    {3,
     {0xC59518C3u, 0xC6667513u, 0x459518C3u, 0x465040BCu},
     {0x481FDB18u, 0xC6D5FA50u, 0x481FDB16u, 0x45BC9E87u},
     0x4DC0A0BAu},
    {3,
     {0x427455DCu, 0x446C8CB5u, 0xC618F9DCu, 0x454CA929u},
     {0x4539C692u, 0x43A70DE5u, 0x420A60AEu, 0x45D02C42u},
     0x481B46F9u},
    {3,
     {0x3A88810Eu, 0x3B92916Au, 0xBA88810Eu, 0x3AD1484Eu},
     {0xBBD13510u, 0x3BB7CC5Eu, 0xBBD13512u, 0xBAF3C098u},
     0x37D275E8u},
};

u32 Bits(f32 value) {
  return std::bit_cast<u32>(value);
}

u32 Evaluate(const Record& record) {
  constexpr u32 kSign = UINT32_C(0x80000000);
  switch (record.op) {
    case Op::kAdd:
    case Op::kAdds:
      return alu::AddBits(record.a, record.b);
    case Op::kSubs:
      return alu::AddBits(record.a, record.b ^ kSign);
    case Op::kAddsPrev:
      return alu::AddBits(record.a, record.c);
    case Op::kSubsPrev:
      return alu::AddBits(record.a, record.c ^ kSign);
    case Op::kMul:
    case Op::kMuls:
      return alu::MultiplyBits(record.a, record.b);
    case Op::kMulsPrev:
      return alu::MultiplyBits(record.a, record.c);
    case Op::kMad:
      return alu::MultiplyAddBits(record.a, record.b, record.c);
  }
  return 0;
}

REX_TEST_CASE("Sums and products give the console's results", "[gpu]") {
  for (const Record& record : kRecords) {
    CAPTURE(std::to_underlying(record.op), record.a, record.b, record.c);
    CHECK(Evaluate(record) == record.result);
  }
}

REX_TEST_CASE("Dot products give the console's results", "[gpu]") {
  for (const DotRecord& record : kDotRecords) {
    CAPTURE(record.count, record.a, record.b);
    CHECK(alu::DotBits(std::span(record.a).first(record.count),
                       std::span(record.b).first(record.count)) == record.result);
  }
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
      case alu::IntOp::kMultiplyHigh:
        return static_cast<u32>((u64{a} * b) >> 32);
      case alu::IntOp::kMin:
        return std::min(a, b);
      case alu::IntOp::kMax:
        return std::max(a, b);
      case alu::IntOp::kSignedShiftRight:
        misused_ |= b >= 32;
        return static_cast<u32>(static_cast<i32>(a) >> (b & 31));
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
  Value Logical(alu::BoolOp op, u32 a, u32 b) {
    switch (op) {
      case alu::BoolOp::kAnd:
        return a & b;
      case alu::BoolOp::kOr:
        return a | b;
    }
    return 0;
  }

 private:
  bool zero_highest_bit_32_;
  bool misused_ = false;
};

REX_TEST_CASE("The shader code steps of sums and products give the console's results", "[gpu]") {
  for (const bool zero_highest_bit_32 : {false, true}) {
    CPUCodeEmitter emitter(zero_highest_bit_32);
    alu::SumCodeEmitter sums(emitter);
    for (const Record& record : kRecords) {
      CAPTURE(std::to_underlying(record.op), record.a, record.b, record.c);
      constexpr u32 kSign = UINT32_C(0x80000000);
      u32 result = 0;
      switch (record.op) {
        case Op::kAdd:
        case Op::kAdds:
          result = sums.Add(record.a, record.b);
          break;
        case Op::kSubs:
          result = sums.Add(record.a, record.b ^ kSign);
          break;
        case Op::kAddsPrev:
          result = sums.Add(record.a, record.c);
          break;
        case Op::kSubsPrev:
          result = sums.Add(record.a, record.c ^ kSign);
          break;
        case Op::kMul:
        case Op::kMuls:
          result = sums.Multiply(record.a, record.b);
          break;
        case Op::kMulsPrev:
          result = sums.Multiply(record.a, record.c);
          break;
        case Op::kMad:
          result = sums.MultiplyAdd(record.a, record.b, record.c);
          break;
      }
      CHECK(result == record.result);
    }
    for (const DotRecord& record : kDotRecords) {
      CAPTURE(record.count, record.a, record.b);
      CHECK(sums.Dot(std::span<const u32>(record.a).first(record.count),
                     std::span<const u32>(record.b).first(record.count), nullptr) == record.result);
    }
    CHECK_FALSE(emitter.IsMisused());
  }
}

REX_TEST_CASE("The shader code steps of sums and products give the CPU results", "[gpu]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(2);
  std::uniform_int_distribution<u32> any(0, UINT32_MAX);
  std::uniform_int_distribution<u32> percent(0, 99);
  std::uniform_int_distribution<i32> offset(-30, 30);
  constexpr u32 kSpecial[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u,
                              0x80800000u, 0x3F800000u, 0xBF800000u, 0x3F800001u, 0x7F7FFFFFu,
                              0xFF7FFFFFu, 0x7F000001u, 0xFEFFFFFFu, 0x7F800000u, 0xFF800000u,
                              0x7FC00000u, 0xFFC12345u, 0x7F800001u, 0x0D000001u, 0x8C7FFFFFu};
  u32 mismatches[4] = {};
  bool misused = false;
  for (u32 i = 0; i < 20000; ++i) {
    // Exponents near each other, or anywhere with special values in between.
    const bool is_near = (i & 1) != 0;
    auto random_float = [&] {
      if (!is_near) {
        return percent(random) < 20 ? kSpecial[any(random) % std::size(kSpecial)] : any(random);
      }
      return (any(random) & 0x807FFFFFu) | (static_cast<u32>(127 + offset(random) / 2) << 23);
    };
    std::array<u32, 4> a, b;
    for (u32 j = 0; j < 4; ++j) {
      a[j] = random_float();
      b[j] = random_float();
    }
    // Often two products that nearly cancel.
    if (percent(random) < 40) {
      const u32 from = any(random) & 3, to = any(random) & 3;
      a[to] = a[from] ^ 0x80000000u;
      b[to] = b[from] + (any(random) & 3);
    }
    const u32 c = random_float();
    CPUCodeEmitter emitter((i & 2) != 0);
    alu::SumCodeEmitter sums(emitter);
    mismatches[0] += static_cast<u32>(sums.Add(a[0], b[0]) != alu::AddBits(a[0], b[0]));
    mismatches[1] += static_cast<u32>(sums.Multiply(a[0], b[0]) != alu::MultiplyBits(a[0], b[0]));
    mismatches[2] +=
        static_cast<u32>(sums.MultiplyAdd(a[0], b[0], c) != alu::MultiplyAddBits(a[0], b[0], c));
    for (size_t count = 2; count <= 4; ++count) {
      const auto a_terms = std::span<const u32>(a).first(count);
      const auto b_terms = std::span<const u32>(b).first(count);
      const u32* addend = count == 2 ? &c : nullptr;
      if (sums.Dot(a_terms, b_terms, addend) !=
          alu::DotBits(a_terms, b_terms, addend ? *addend : 0)) {
        if (++mismatches[3] <= 4) {
          UNSCOPED_INFO("dot " << count << std::hex << " " << a[0] << " " << a[1] << " " << a[2]
                               << " " << a[3] << " . " << b[0] << " " << b[1] << " " << b[2] << " "
                               << b[3] << " + " << c);
        }
      }
    }
    misused |= emitter.IsMisused();
  }
  CHECK(mismatches[0] == 0);
  CHECK(mismatches[1] == 0);
  CHECK(mismatches[2] == 0);
  CHECK(mismatches[3] == 0);
  CHECK_FALSE(misused);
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

REX_TEST_CASE("The interpreter cuts vertex shader products toward zero", "[gpu]") {
  // A square that rounds away from zero to nearest.
  f32 operand = 1.1f;
  while (alu::MultiplyBits(Bits(operand), Bits(operand)) == Bits(operand * operand)) {
    operand = std::nextafter(operand, 2.0f);
  }
  CHECK(InterpretScalar(rex::xenos::ShaderType::kVertex, Scalar::kMuls, operand) ==
        alu::MultiplyBits(Bits(operand), Bits(operand)));
  CHECK(InterpretScalar(rex::xenos::ShaderType::kPixel, Scalar::kMuls, operand) ==
        Bits(operand * operand));
}

}  // namespace
