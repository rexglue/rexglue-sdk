/**
 * @file        shadergen/hlsl_folding_code_emitter.h
 * @brief       The code emitter of the HLSL back end for steps whose inputs are partly constant
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/types.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu {

/**
 * Writes the shader code steps as HLSL statements, as HLSLShaderTranslator::ALUCodeEmitter does,
 * for values that can be known when the text is written. A step of known values gives a known value
 * and no statement, and so does a step whose result one known operand decides. A select with a
 * known condition gives one of its operands. GetText leaves out the statements whose results
 * nothing reads.
 */
class FoldingCodeEmitter {
 public:
  /** A constant, or a name that the text of the function declares. */
  struct Value {
    Value() = default;
    /** A parameter of the function, or a name that a statement of Write declares. */
    explicit Value(std::string_view name) : text(name) {}

    std::string_view text;
    /** The bits of a constant. A bool is 0 or 1. */
    std::optional<u32> known;
    /** The result of the emitter that holds the value, 0 for every other value. */
    u32 result = 0;
  };

  Value Constant(u32 value) { return MakeKnown(emitter_.Constant(value), value); }
  /** A bool constant. */
  static Value Bool(bool value) { return MakeKnown(value ? "true" : "false", value ? 1 : 0); }

  Value Int(alu::IntOp op, const Value& a, const Value& b) {
    if (a.known && b.known) {
      return Constant(constants_.Int(op, *a.known, *b.known));
    }
    if (const std::optional<Value> folded = FoldInt(op, a, b)) {
      return *folded;
    }
    if (op == alu::IntOp::kMultiplyHigh) {
      return EmitMultiplyHigh(*this, a, b);
    }
    return Add({a, b}, emitter_.Int(op, a.text, b.text));
  }
  /** The low 32 bits of the unsigned product. */
  Value MultiplyLow(const Value& a, const Value& b) {
    if (a.known && b.known) {
      return Constant(constants_.MultiplyLow(*a.known, *b.known));
    }
    if (a.known == 0 || b.known == 1) {
      return a;
    }
    if (b.known == 0 || a.known == 1) {
      return b;
    }
    return Add({a, b}, emitter_.MultiplyLow(a.text, b.text));
  }
  Value Compare(alu::IntCompare op, const Value& a, const Value& b) {
    if (a.known && b.known) {
      return Bool(constants_.Compare(op, *a.known, *b.known) != 0);
    }
    return Add({a, b}, emitter_.Compare(op, a.text, b.text));
  }
  Value Select(const Value& condition, const Value& if_true, const Value& if_false) {
    if (condition.known) {
      return *condition.known ? if_true : if_false;
    }
    if (if_true.text == if_false.text) {
      return if_true;
    }
    return Add({condition, if_true, if_false},
               emitter_.Select(condition.text, if_true.text, if_false.text));
  }
  Value HighestBit(const Value& value) {
    if (value.known) {
      return Constant(constants_.HighestBit(*value.known));
    }
    return Add({value}, emitter_.HighestBit(value.text));
  }
  Value Logical(alu::BoolOp op, const Value& a, const Value& b) {
    // The value of an operand that leaves the other one as the result.
    const u32 neutral = op == alu::BoolOp::kAnd ? 1 : 0;
    if (a.known) {
      return *a.known == neutral ? b : a;
    }
    if (b.known) {
      return *b.known == neutral ? a : b;
    }
    return Add({a, b}, emitter_.Logical(op, a.text, b.text));
  }
  /**
   * Writes the call of a function that returns a `uint` and has no other effect.
   *
   * @param function The name of the function.
   * @param arguments The arguments in order.
   * @return The temporary that holds the result.
   */
  Value Call(std::string_view function, std::span<const Value> arguments) {
    std::vector<std::string_view> texts;
    texts.reserve(arguments.size());
    for (const Value& argument : arguments) {
      texts.push_back(argument.text);
    }
    return Add(arguments, emitter_.Call(function, texts));
  }

  /**
   * Declares a `uint` that Assign can set.
   *
   * @param name The name, which outlives the emitter.
   * @param start The first value.
   * @return The variable.
   */
  Value Variable(std::string_view name, const Value& start) {
    Value variable(name);
    variable.result = ++result_count_;
    statements_.push_back(
        {std::string("\tuint ").append(name).append(" = ").append(start.text) + ";\n",
         variable.result,
         {start.result}});
    return variable;
  }

  /** Writes the assignment of a value to a result of Variable. */
  void Assign(const Value& variable, const Value& value) {
    statements_.push_back(
        {std::string("\t").append(variable.text).append(" = ").append(value.text) + ";\n",
         variable.result,
         {value.result}});
  }

  /**
   * Writes a text that GetText always keeps.
   *
   * @param text The text with its line ends.
   * @param values The values whose names it holds.
   */
  void Write(std::string text, std::initializer_list<Value> values = {}) {
    std::vector<u32> operands;
    for (const Value& value : values) {
      operands.push_back(value.result);
    }
    statements_.push_back({std::move(text), 0, std::move(operands)});
  }

  /** Returns every statement that a text of Write needs, in order. */
  std::string GetText() const {
    std::vector<bool> is_read(result_count_ + 1, false);
    is_read[0] = true;
    // A loop reads the variables of the round before, which can add statements above the read.
    for (bool has_new = true; has_new;) {
      has_new = false;
      for (size_t i = statements_.size(); i-- > 0;) {
        const Statement& statement = statements_[i];
        if (!is_read[statement.result]) {
          continue;
        }
        for (const u32 operand : statement.operands) {
          has_new |= !is_read[operand];
          is_read[operand] = true;
        }
      }
    }
    std::string text;
    for (const Statement& statement : statements_) {
      if (is_read[statement.result]) {
        text += statement.text;
      }
    }
    return text;
  }

 private:
  /** A text and the results it reads. */
  struct Statement {
    std::string text;
    /** The result that the text sets, 0 for a text of Write. */
    u32 result = 0;
    std::vector<u32> operands;
  };

  static Value MakeKnown(std::string_view text, u32 known) {
    Value value(text);
    value.known = known;
    return value;
  }

  /** The result of a step with one known operand that needs no statement. */
  std::optional<Value> FoldInt(alu::IntOp op, const Value& a, const Value& b) {
    constexpr u32 kAllBits = UINT32_C(0xFFFFFFFF);
    switch (op) {
      case alu::IntOp::kAnd:
        if (a.known == 0 || b.known == kAllBits) {
          return a;
        }
        if (b.known == 0 || a.known == kAllBits) {
          return b;
        }
        return std::nullopt;
      case alu::IntOp::kOr:
      case alu::IntOp::kXor:
      case alu::IntOp::kAdd:
      case alu::IntOp::kMax:
        if (a.known == 0) {
          return b;
        }
        return b.known == 0 ? std::optional(a) : std::nullopt;
      case alu::IntOp::kSubtract:
        return b.known == 0 ? std::optional(a) : std::nullopt;
      case alu::IntOp::kShiftLeft:
      case alu::IntOp::kShiftRight:
      case alu::IntOp::kSignedShiftRight:
        return a.known == 0 || b.known == 0 ? std::optional(a) : std::nullopt;
      case alu::IntOp::kMultiplyHigh:
      case alu::IntOp::kMin:
        if (a.known == 0) {
          return a;
        }
        return b.known == 0 ? std::optional(b) : std::nullopt;
      case alu::IntOp::kSignedMax:
        return std::nullopt;
    }
    return std::nullopt;
  }

  /** Takes the statement that emitter_ wrote for a result. */
  Value Add(std::span<const Value> operands, std::string_view name) {
    std::vector<u32> results;
    results.reserve(operands.size());
    for (const Value& operand : operands) {
      results.push_back(operand.result);
    }
    Value value(name);
    value.result = ++result_count_;
    statements_.push_back({std::exchange(line_, {}), value.result, std::move(results)});
    return value;
  }
  Value Add(std::initializer_list<Value> operands, std::string_view name) {
    return Add(std::span<const Value>(operands.begin(), operands.size()), name);
  }

  fetch::HostCodeEmitter constants_;
  std::string line_;
  HLSLShaderTranslator::ALUCodeEmitter emitter_{line_};
  std::vector<Statement> statements_;
  u32 result_count_ = 0;
};

}  // namespace rex::gpu
