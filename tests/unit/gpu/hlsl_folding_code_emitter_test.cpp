#include "rex_test.h"

#include <algorithm>
#include <string>

#include <rex/types.h>

#include "shadergen/hlsl_folding_code_emitter.h"

namespace {

namespace alu = rex::gpu::alu;
using rex::gpu::FoldingCodeEmitter;
using Value = FoldingCodeEmitter::Value;

}  // namespace

REX_TEST_CASE("The folding emitter writes no statement for a known result", "[gpu][hlsl]") {
  FoldingCodeEmitter e;
  const Value x("x");
  const Value y("y");
  const Value zero = e.Constant(0);
  const Value one = e.Constant(1);

  CHECK(e.Int(alu::IntOp::kAdd, e.Constant(2), e.Constant(3)).known == 5);
  CHECK(e.Int(alu::IntOp::kMultiplyHigh, e.Constant(0x80000000), e.Constant(6)).known == 3);
  CHECK(e.MultiplyLow(e.Constant(0x10000), e.Constant(0x10001)).known == 0x10000);
  CHECK(e.Compare(alu::IntCompare::kSignedGreaterEqual, zero, e.Constant(0xFFFFFFFF)).known == 1);
  CHECK(e.HighestBit(e.Constant(0x100)).known == 8);
  CHECK(e.Select(FoldingCodeEmitter::Bool(false), x, y).text == "y");
  CHECK(e.Select(x, y, y).text == "y");
  CHECK(e.Logical(alu::BoolOp::kAnd, x, FoldingCodeEmitter::Bool(false)).known == 0);
  CHECK(e.Logical(alu::BoolOp::kOr, FoldingCodeEmitter::Bool(false), x).text == "x");
  for (const alu::IntOp op : {alu::IntOp::kOr, alu::IntOp::kXor, alu::IntOp::kAdd,
                              alu::IntOp::kSubtract, alu::IntOp::kMax, alu::IntOp::kShiftLeft,
                              alu::IntOp::kShiftRight, alu::IntOp::kSignedShiftRight}) {
    CAPTURE(static_cast<int>(op));
    CHECK(e.Int(op, x, zero).text == "x");
  }
  for (const alu::IntOp op : {alu::IntOp::kAnd, alu::IntOp::kMin, alu::IntOp::kMultiplyHigh}) {
    CAPTURE(static_cast<int>(op));
    CHECK(e.Int(op, x, zero).known == 0);
    CHECK(e.Int(op, zero, x).known == 0);
  }
  CHECK(e.MultiplyLow(x, one).text == "x");
  CHECK(e.MultiplyLow(zero, x).known == 0);
  // Every step above has a known result or gives an operand.
  CHECK(e.GetText().empty());
}

REX_TEST_CASE("The folding emitter leaves out the statements that nothing reads", "[gpu][hlsl]") {
  FoldingCodeEmitter e;
  const Value x("x");
  const Value unused = e.Int(alu::IntOp::kXor, x, e.Constant(7));
  CHECK_FALSE(unused.known);
  const Value total = e.Variable("total", e.Constant(0));
  const Value round = e.Variable("round", e.Constant(1));
  e.Write("loop\n");
  const Value next = e.Int(alu::IntOp::kAdd, total, round);
  const Value next_round = e.MultiplyLow(round, x);
  e.Assign(total, next);
  // The next pass of the loop reads this value.
  e.Assign(round, next_round);
  e.Write("result = " + std::string(total.text) + ";\n", {total});
  const std::string text = e.GetText();
  CAPTURE(text);
  CHECK(text.find('^') == std::string::npos);
  CHECK(std::ranges::count(text, '\n') == 8);
  CHECK(text.find("round = " + std::string(next_round.text)) != std::string::npos);
}
