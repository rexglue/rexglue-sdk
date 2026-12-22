/**
 * @file        shadergen/hlsl_translator_alu.cpp
 * @brief       ALU instructions of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Plain mode follows the DXBC run-time rules. Exact mode adds the console sums in
 *              both stages. Parts of this file derive from XenosRecomp (hedge-dev and
 *              contributors, 2025, MIT license).
 */

#include <algorithm>
#include <format>

#include "shadergen/hlsl_translator.h"

namespace rex::gpu {

namespace {

using xenos::ucode::AluScalarOpcode;
using xenos::ucode::AluVectorOpcode;

const char* GetCompareOperator(AluVectorOpcode opcode) {
  switch (opcode) {
    case AluVectorOpcode::kSeq:
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kKillEq:
      return "==";
    case AluVectorOpcode::kSgt:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kKillGt:
      return ">";
    case AluVectorOpcode::kSge:
    case AluVectorOpcode::kSetpGePush:
    case AluVectorOpcode::kKillGe:
      return ">=";
    default:
      return "!=";
  }
}

const char* GetCompareOperator(AluScalarOpcode opcode) {
  switch (opcode) {
    case AluScalarOpcode::kSeqs:
    case AluScalarOpcode::kSetpEq:
    case AluScalarOpcode::kKillsEq:
      return "==";
    case AluScalarOpcode::kSgts:
    case AluScalarOpcode::kSetpGt:
    case AluScalarOpcode::kKillsGt:
      return ">";
    case AluScalarOpcode::kSges:
    case AluScalarOpcode::kSetpGe:
    case AluScalarOpcode::kKillsGe:
      return ">=";
    default:
      return "!=";
  }
}

/** The float bits of an operand with its absolute value and negation applied to the bits. */
std::string WithBitModifiers(std::string bits, const InstructionOperand& operand) {
  if (operand.is_absolute_value) {
    bits = std::format("({} & 0x7FFFFFFFu)", bits);
  }
  if (operand.is_negated) {
    bits = std::format("({} ^ 0x80000000u)", bits);
  }
  return bits;
}

InstructionOperand WithoutModifiers(InstructionOperand operand) {
  operand.is_absolute_value = false;
  operand.is_negated = false;
  return operand;
}

std::string NegateBits(const std::string& bits) {
  return std::format("({} ^ 0x80000000u)", bits);
}

}  // namespace

std::string HLSLShaderTranslator::GetOperandBits(const InstructionOperand& operand,
                                                 u32 component_count) {
  return WithBitModifiers(
      std::format("asuint({})", GetOperand(WithoutModifiers(operand), component_count)), operand);
}

std::string HLSLShaderTranslator::GetOperandComponentBits(const InstructionOperand& operand,
                                                          u32 index) {
  return WithBitModifiers(
      std::format("asuint({})", GetOperandComponent(WithoutModifiers(operand), index)), operand);
}

void HLSLShaderTranslator::AddKill(const char* condition, std::vector<std::string>& lines) {
  if (!is_pixel_) {
    return;
  }
  kills_pixel_ = true;
  lines.push_back(std::format("if ({})", condition));
  lines.push_back("{");
  lines.push_back("#ifdef __spirv__");
  lines.push_back("\tpixelKilled = true;");
  lines.push_back("#else");
  lines.push_back("\tdiscard;");
  lines.push_back("#endif");
  lines.push_back("}");
}

std::string HLSLShaderTranslator::CompareOperand(const std::string& value) const {
  return flushes_compares_ ? std::format("rexFlush({})", value) : value;
}

std::string HLSLShaderTranslator::AddressFrom(const std::string& value, bool add_half) const {
  if (!add_half) {
    return std::format("rexAddress(floor({}))", value);
  }
  if (is_exact_) {
    return std::format("rexAddress(floor(asfloat(rexAddBits(asuint({}), 0x3F000000u))))", value);
  }
  return std::format("rexAddress(floor({} + 0.5))", value);
}

namespace {

/** True when a component of the result in the mask takes its value from the operation. */
bool HasSourceComponent(const InstructionResult& result, u32 mask) {
  for (u32 i = 0; i < 4; ++i) {
    if ((mask & (1u << i)) && result.components[i] >= SwizzleSource::kX &&
        result.components[i] <= SwizzleSource::kW) {
      return true;
    }
  }
  return false;
}

/** True for a scalar operation that changes the predicate, the address register or the pixel. */
bool HasScalarSideEffect(AluScalarOpcode opcode) {
  switch (opcode) {
    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
    case AluScalarOpcode::kSetpEq:
    case AluScalarOpcode::kSetpNe:
    case AluScalarOpcode::kSetpGt:
    case AluScalarOpcode::kSetpGe:
    case AluScalarOpcode::kSetpInv:
    case AluScalarOpcode::kSetpPop:
    case AluScalarOpcode::kSetpClr:
    case AluScalarOpcode::kSetpRstr:
    case AluScalarOpcode::kKillsEq:
    case AluScalarOpcode::kKillsGt:
    case AluScalarOpcode::kKillsGe:
    case AluScalarOpcode::kKillsNe:
    case AluScalarOpcode::kKillsOne:
      return true;
    default:
      return false;
  }
}

/** True for a vector operation that the host adds or multiplies in the shader text. */
bool HasHostArithmetic(AluVectorOpcode opcode, bool integer_sums) {
  switch (opcode) {
    case AluVectorOpcode::kAdd:
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad:
    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add:
      return !integer_sums;
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush:
    case AluVectorOpcode::kDst:
      return true;
    default:
      return false;
  }
}

/** True for a scalar operation that the host adds, multiplies or divides in the shader text. */
bool HasHostArithmetic(AluScalarOpcode opcode, bool integer_sums) {
  switch (opcode) {
    case AluScalarOpcode::kAdds:
    case AluScalarOpcode::kAddsPrev:
    case AluScalarOpcode::kSubs:
    case AluScalarOpcode::kSubsPrev:
    case AluScalarOpcode::kMuls:
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2:
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      return !integer_sums;
    case AluScalarOpcode::kExp:
    case AluScalarOpcode::kLogc:
    case AluScalarOpcode::kLog:
    case AluScalarOpcode::kRcpc:
    case AluScalarOpcode::kRcpf:
    case AluScalarOpcode::kRcp:
    case AluScalarOpcode::kRsqc:
    case AluScalarOpcode::kRsqf:
    case AluScalarOpcode::kRsq:
    case AluScalarOpcode::kSqrt:
    case AluScalarOpcode::kSetpPop:
      return true;
    default:
      return false;
  }
}

/** The expression of a line that reads `<name> = <expression>;`, or empty. */
std::string GetAssignedExpression(const std::string& text, std::string_view name) {
  const std::string prefix = std::string(name) + " = ";
  if (text.size() <= prefix.size() + 1 || text.compare(0, prefix.size(), prefix) != 0 ||
      text.back() != ';') {
    return {};
  }
  return text.substr(prefix.size(), text.size() - prefix.size() - 1);
}

}  // namespace

void HLSLShaderTranslator::ProcessALUInstruction(const ParsedALUInstruction& instr,
                                                 u8 /*memexport_em_potentially_written_before*/) {
  ++instruction_address_;
  TrackVertexIndexWrite(instr.vector_and_constant_result);
  TrackVertexIndexWrite(instr.scalar_result);
  if (instr.IsNop()) {
    return;
  }

  // A half that writes nothing and changes no state is skipped. The compiler leaves such halves
  // reading register 0 or constant 0 as filler. When trimming, a half whose results nothing reads
  // is skipped as well.
  const bool trim = layout_.trim_output;
  const InstructionResult& vector_result = instr.vector_and_constant_result;
  const InstructionResult& scalar_result = instr.scalar_result;
  const u32 vector_live = trim ? GetLiveMask(vector_result) : vector_result.GetUsedWriteMask();
  const u32 scalar_live = trim ? GetLiveMask(scalar_result) : scalar_result.GetUsedWriteMask();
  const bool keeps_previous_scalar = !trim || !hints_ || hints_->reads_previous_scalar;
  const bool vector_active =
      HasSourceComponent(vector_result, vector_live) ||
      !!xenos::ucode::GetAluVectorOpcodeTraits(instr.vector_opcode).changed_state;
  const bool scalar_active = instr.scalar_opcode != AluScalarOpcode::kRetainPrev &&
                             (!trim || HasSourceComponent(scalar_result, scalar_live) ||
                              HasScalarSideEffect(instr.scalar_opcode) || keeps_previous_scalar);

  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);

  std::vector<std::string> commit;
  const size_t first_line = nodes_.back().lines.size();
  if (vector_active) {
    EmitVectorOperation(instr, commit);
  }
  const auto vector_commit_count = static_cast<std::ptrdiff_t>(commit.size());
  if (scalar_active) {
    EmitScalarOperation(instr, commit);
  }
  if (instr.BothOperationsWritePredicate()) {
    const auto removed =
        std::remove_if(commit.begin() + vector_commit_count, commit.end(),
                       [](const std::string& statement) { return statement.starts_with("p0 = "); });
    commit.erase(removed, commit.end());
  }

  // One half that writes one value through a temporary the result takes straight from the
  // expression. Host arithmetic keeps its precise temporary to prevent a fused multiply and add.
  std::vector<OutputLine>& lines = nodes_.back().lines;
  std::string direct_vector;
  std::string direct_scalar;
  const bool is_precise = vector_active ? HasHostArithmetic(instr.vector_opcode, integer_sums_)
                                        : HasHostArithmetic(instr.scalar_opcode, integer_sums_);
  const bool direct = trim && !is_precise && commit.empty() && vector_active != scalar_active &&
                      lines.size() == first_line + 2;
  if (direct && vector_active) {
    direct_vector = GetAssignedExpression(lines[first_line + 1].text, "v");
  } else if (direct && scalar_active) {
    direct_scalar = GetAssignedExpression(lines[first_line + 1].text, "s");
  }

  if (!direct_vector.empty() || !direct_scalar.empty()) {
    lines.resize(first_line);
    if (!direct_vector.empty()) {
      StoreResult(vector_result, direct_vector);
      StoreResult(scalar_result, "ps", true);
      if (scalar_live) {
        NotePreviousScalarRead();
      }
    } else {
      StoreResult(vector_result, "");
      if (keeps_previous_scalar) {
        uses_previous_scalar_ = true;
        Line(std::format("ps = {};", direct_scalar));
        StoreResult(scalar_result, "ps", true);
      } else {
        StoreResult(scalar_result, direct_scalar, true);
      }
    }
  } else {
    const bool block = vector_active || scalar_active;
    if (block) {
      // The operations were emitted at the indent of the instruction. They move into a block.
      for (size_t i = first_line; i < lines.size(); ++i) {
        ++lines[i].indent;
      }
      lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(first_line), {indent_, "{"});
      ++indent_;
    }
    StoreResult(vector_result, vector_active ? "v" : "");
    if (scalar_active) {
      StoreResult(scalar_result, "s", true);
      if (keeps_previous_scalar) {
        uses_previous_scalar_ = true;
        Line("ps = s;");
      }
    } else {
      StoreResult(scalar_result, "ps", true);
      if (scalar_live) {
        NotePreviousScalarRead();
      }
    }
    for (const std::string& statement : commit) {
      Line(statement);
    }
    if (block) {
      --indent_;
      Line("}");
    }
  }
  for (const std::string& statement : commit) {
    if (statement.rfind("p0 = ", 0) == 0) {
      uses_predicate_ = true;
    } else if (statement.rfind("a0 = ", 0) == 0) {
      uses_address_ = true;
    }
  }

  EndInstructionPredicate(instr.is_predicated);

  for (const InstructionResult* result : {&vector_result, &scalar_result}) {
    if (result->storage_target == InstructionStorageTarget::kRegister) {
      ForgetCompareTaps(result->storage_index, result->GetUsedWriteMask());
    }
  }
}

void HLSLShaderTranslator::NotePreviousScalarRead() {
  usage_.reads_previous_scalar = true;
  uses_previous_scalar_ = true;
}

void HLSLShaderTranslator::EmitVectorOperation(const ParsedALUInstruction& instr,
                                               std::vector<std::string>& commit) {
  const char* const float4_type =
      HasHostArithmetic(instr.vector_opcode, integer_sums_) ? "precise float4" : "float4";
  const auto& operands = instr.vector_operands;
  const char* op = GetCompareOperator(instr.vector_opcode);

  Line(std::format("{} v;", float4_type));
  switch (instr.vector_opcode) {
    case AluVectorOpcode::kAdd:
      if (integer_sums_) {
        Line(std::format("v = asfloat(rexAddBits({}, {}));", GetOperandBits(operands[0], 4),
                         GetOperandBits(operands[1], 4)));
      } else {
        Line(std::format("v = {} + {};", GetOperand(operands[0], 4), GetOperand(operands[1], 4)));
      }
      break;
    case AluVectorOpcode::kMul:
      if (integer_sums_) {
        Line(std::format("v = asfloat(rexMulBits({}, {}));", GetOperandBits(operands[0], 4),
                         GetOperandBits(operands[1], 4)));
      } else {
        Line(std::format("v = rexMul({}, {});", GetOperand(operands[0], 4),
                         GetOperand(operands[1], 4)));
      }
      break;
    case AluVectorOpcode::kMax:
    case AluVectorOpcode::kMin:
      if (flushes_compares_) {
        Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
        Line(std::format("float4 vb = {};", GetOperand(operands[1], 4)));
        Line(std::format("v = select(rexFlush(va) {} rexFlush(vb), va, vb);",
                         instr.vector_opcode == AluVectorOpcode::kMax ? ">=" : "<"));
        break;
      }
      Line(std::format("v = {}({}, {});",
                       instr.vector_opcode == AluVectorOpcode::kMax ? "rexMax" : "rexMin",
                       GetOperand(operands[0], 4), GetOperand(operands[1], 4)));
      break;
    case AluVectorOpcode::kSgt:
    case AluVectorOpcode::kSge:
      if (TryEmitCompareFetch(instr)) {
        break;
      }
      [[fallthrough]];
    case AluVectorOpcode::kSeq:
    case AluVectorOpcode::kSne:
      Line(std::format("v = float4({} {} {});", CompareOperand(GetOperand(operands[0], 4)), op,
                       CompareOperand(GetOperand(operands[1], 4))));
      break;
    case AluVectorOpcode::kFrc:
      Line(std::format("v = frac({});", CompareOperand(GetOperand(operands[0], 4))));
      break;
    case AluVectorOpcode::kTrunc:
      Line(std::format("v = trunc({});", GetOperand(operands[0], 4)));
      break;
    case AluVectorOpcode::kFloor:
      Line(std::format("v = floor({});", CompareOperand(GetOperand(operands[0], 4))));
      break;
    case AluVectorOpcode::kMad: {
      if (integer_sums_) {
        Line(std::format("v = asfloat(rexMadBits({}, {}, {}));", GetOperandBits(operands[0], 4),
                         GetOperandBits(operands[1], 4), GetOperandBits(operands[2], 4)));
        break;
      }
      const std::string a = GetOperand(operands[0], 4);
      const std::string b = GetOperand(operands[1], 4);
      const std::string c = GetOperand(operands[2], 4);
      Line(std::format("precise float4 m = rexMul({}, {});", a, b));
      Line(std::format("v = m + {};", c));
      break;
    }
    case AluVectorOpcode::kCndEq:
    case AluVectorOpcode::kCndGe:
    case AluVectorOpcode::kCndGt: {
      const char* condition = instr.vector_opcode == AluVectorOpcode::kCndEq
                                  ? "=="
                                  : (instr.vector_opcode == AluVectorOpcode::kCndGe ? ">=" : ">");
      Line(std::format("v = select({} {} 0.0, {}, {});", CompareOperand(GetOperand(operands[0], 4)),
                       condition, GetOperand(operands[1], 4), GetOperand(operands[2], 4)));
      break;
    }
    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add: {
      const u32 count = instr.vector_opcode == AluVectorOpcode::kDp4
                            ? 4
                            : (instr.vector_opcode == AluVectorOpcode::kDp3 ? 3 : 2);
      if (integer_sums_) {
        const std::string addend = instr.vector_opcode == AluVectorOpcode::kDp2Add
                                       ? ", " + GetOperandBits(operands[2], 1)
                                       : std::string();
        Line(std::format("v = asfloat(rexDot{}Bits({}, {}{})).xxxx;", count,
                         GetOperandBits(operands[0], count), GetOperandBits(operands[1], count),
                         addend));
        break;
      }
      const std::string a = GetOperand(operands[0], count);
      const std::string b = GetOperand(operands[1], count);
      const std::string c = instr.vector_opcode == AluVectorOpcode::kDp2Add
                                ? GetOperand(operands[2], 1)
                                : std::string();
      Line(std::format("precise float{} p = rexMul({}, {});", count, a, b));
      std::string sum = "p.x + p.y";
      if (count > 2) {
        sum += " + p.z";
      }
      if (count > 3) {
        sum += " + p.w";
      }
      if (!c.empty()) {
        sum += " + " + c;
      }
      Line(std::format("v = ({}).xxxx;", sum));
      break;
    }
    case AluVectorOpcode::kCube:
      if (flushes_compares_) {
        // The compares read the flushed components and the results the components as they are.
        Line(std::format("float4 va = float4(({}).zwx, 0.0);", GetOperand(operands[0], 4)));
        Line(std::format("v = cube(va, rexFlush(va), {});",
                         is_exact_ ? "asfloat(rexMulBits(asuint(va), asuint((2.0).xxxx))).xyz"
                                   : "va.xyz * 2.0"));
        break;
      }
      Line(std::format("v = cube(float4(({}).zwx, 0.0));", GetOperand(operands[0], 4)));
      break;
    case AluVectorOpcode::kMax4: {
      Line(std::format("float4 va = {};", CompareOperand(GetOperand(operands[0], 4))));
      // The run-time takes the host maximum of each source component once, in component order.
      const char* const maximum = is_exact_ ? "rexMaxNum" : "max";
      std::string largest;
      for (u32 source = 0; source < 4; ++source) {
        for (u32 i = 0; i < 4; ++i) {
          if (static_cast<u32>(operands[0].GetComponent(i)) != source) {
            continue;
          }
          const std::string component = std::format("va.{}", "xyzw"[i]);
          largest =
              largest.empty() ? component : std::format("{}({}, {})", maximum, largest, component);
          break;
        }
      }
      Line(std::format("v = {}.xxxx;", largest));
      break;
    }
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush: {
      Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
      Line(std::format("float4 vb = {};", GetOperand(operands[1], 4)));
      Line(std::format("bool vp = {} == 0.0 && {} {} 0.0;", CompareOperand("va.w"),
                       CompareOperand("vb.w"), op));
      Line(std::format("v = ((({} == 0.0 && {} {} 0.0) ? -1.0 : va.x) + 1.0).xxxx;",
                       CompareOperand("va.x"), CompareOperand("vb.x"), op));
      commit.push_back("p0 = vp;");
      break;
    }
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe:
      Line(std::format("bool vk = any({} {} {});", CompareOperand(GetOperand(operands[0], 4)), op,
                       CompareOperand(GetOperand(operands[1], 4))));
      Line("v = (vk ? 1.0 : 0.0).xxxx;");
      AddKill("vk", commit);
      break;
    case AluVectorOpcode::kDst:
      Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
      Line(std::format("float4 vb = {};", GetOperand(operands[1], 4)));
      Line("v = float4(1.0, rexMul(va.y, vb.y), va.z, vb.w);");
      break;
    case AluVectorOpcode::kMaxA:
      Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
      Line(std::format("float4 vb = {};", GetOperand(operands[1], 4)));
      Line(flushes_compares_ ? "v = select(rexFlush(va) >= rexFlush(vb), va, vb);"
                             : "v = rexMax(va, vb);");
      commit.push_back("a0 = " + AddressFrom("va.w", true) + ";");
      break;
    default:
      Refuse("an unknown ALU vector operation");
      break;
  }
}

void HLSLShaderTranslator::EmitScalarOperation(const ParsedALUInstruction& instr,
                                               std::vector<std::string>& commit) {
  const char* const float_type =
      HasHostArithmetic(instr.scalar_opcode, integer_sums_) ? "precise float" : "float";
  const auto& operands = instr.scalar_operands;
  const char* op = GetCompareOperator(instr.scalar_opcode);
  // The first operand of most scalar operations carries the a and b components. The constant
  // variants carry a in the first operand and b in the second.
  const auto first = [&]() { return GetOperandComponent(operands[0], 0); };
  const auto second = [&]() { return GetOperandComponent(operands[0], 1); };
  const auto first_bits = [&]() { return GetOperandComponentBits(operands[0], 0); };
  const auto second_bits = [&]() { return GetOperandComponentBits(operands[0], 1); };
  const auto constant_bits = [&]() { return GetOperandComponentBits(operands[1], 0); };
  const auto sum = [](const std::string& a, const std::string& b) {
    return std::format("s = asfloat(rexAddBits({}, {}));", a, b);
  };
  const auto product = [](const std::string& a, const std::string& b) {
    return std::format("asfloat(rexMulBits({}, {}))", a, b);
  };
  const auto host_product = [](const std::string& a, const std::string& b) {
    return std::format("rexMul({}, {})", a, b);
  };

  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAddsPrev:
    case AluScalarOpcode::kSubsPrev:
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2:
      NotePreviousScalarRead();
      break;
    default:
      break;
  }

  Line(std::format("{} s;", float_type));
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAdds:
      Line(integer_sums_ ? sum(first_bits(), second_bits())
                         : std::format("s = {} + {};", first(), second()));
      break;
    case AluScalarOpcode::kSubs:
      Line(integer_sums_ ? sum(first_bits(), NegateBits(second_bits()))
                         : std::format("s = {} - {};", first(), second()));
      break;
    case AluScalarOpcode::kAddsPrev:
      Line(integer_sums_ ? sum(first_bits(), "asuint(ps)") : std::format("s = {} + ps;", first()));
      break;
    case AluScalarOpcode::kSubsPrev:
      Line(integer_sums_ ? sum(first_bits(), NegateBits("asuint(ps)"))
                         : std::format("s = {} - ps;", first()));
      break;
    case AluScalarOpcode::kMuls:
      Line(std::format("s = {};", integer_sums_ ? product(first_bits(), second_bits())
                                                : host_product(first(), second())));
      break;
    case AluScalarOpcode::kMulsPrev:
      Line(std::format("s = {};", integer_sums_ ? product(first_bits(), "asuint(ps)")
                                                : host_product(first(), "ps")));
      break;
    case AluScalarOpcode::kMulsPrev2: {
      const std::string b = second();
      Line(std::format(
          "s = (ps > -REX_FLT_MAX && {} > 0.0) ? {} : -REX_FLT_MAX;", CompareOperand(b),
          integer_sums_ ? product(first_bits(), "asuint(ps)") : host_product(first(), "ps")));
      break;
    }
    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
      if (flushes_compares_) {
        Line(std::format("float sa = {};", first()));
        Line(std::format("float sb = {};", second()));
        Line(std::format("s = select(rexFlush(sa) {} rexFlush(sb), sa, sb);",
                         instr.scalar_opcode == AluScalarOpcode::kMaxs ? ">=" : "<"));
        break;
      }
      Line(std::format("s = {}({}, {});",
                       instr.scalar_opcode == AluScalarOpcode::kMaxs ? "rexMax" : "rexMin", first(),
                       second()));
      break;
    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf: {
      const bool adds_half = instr.scalar_opcode == AluScalarOpcode::kMaxAs;
      Line(std::format("float sa = {};", first()));
      if (flushes_compares_) {
        Line(std::format("float sb = {};", second()));
        Line("s = select(rexFlush(sa) >= rexFlush(sb), sa, sb);");
      } else {
        Line(std::format("s = rexMax(sa, {});", second()));
      }
      commit.push_back("a0 = " + AddressFrom(adds_half ? "sa" : CompareOperand("sa"), adds_half) +
                       ";");
      break;
    }
    case AluScalarOpcode::kSeqs:
    case AluScalarOpcode::kSgts:
    case AluScalarOpcode::kSges:
    case AluScalarOpcode::kSnes:
      Line(std::format("s = ({} {} 0.0) ? 1.0 : 0.0;", CompareOperand(first()), op));
      break;
    case AluScalarOpcode::kFrcs:
      Line(std::format("s = frac({});", CompareOperand(first())));
      break;
    case AluScalarOpcode::kTruncs:
      Line(std::format("s = trunc({});", first()));
      break;
    case AluScalarOpcode::kFloors:
      Line(std::format("s = floor({});", CompareOperand(first())));
      break;
    case AluScalarOpcode::kExp:
      Line(std::format("s = rexReduceFloatPrecision(exp2({}));", first()));
      break;
    case AluScalarOpcode::kLogc:
      Line(std::format("s = rexLogc({});", first()));
      break;
    case AluScalarOpcode::kLog:
      Line(std::format("s = rexReduceFloatPrecision(log2({}));", first()));
      break;
    case AluScalarOpcode::kRcpc:
      Line(std::format("s = rexRcpc({});", first()));
      break;
    case AluScalarOpcode::kRcpf:
      Line(std::format("s = rexRcpf({});", first()));
      break;
    case AluScalarOpcode::kRcp:
      Line(std::format("s = rexReduceFloatPrecision(1.0 / {});", first()));
      break;
    case AluScalarOpcode::kRsqc:
      Line(std::format("s = rexRsqc({});", first()));
      break;
    case AluScalarOpcode::kRsqf:
      Line(std::format("s = rexRsqf({});", first()));
      break;
    case AluScalarOpcode::kRsq:
      Line(std::format("s = rexRsq({});", first()));
      break;
    case AluScalarOpcode::kSetpEq:
    case AluScalarOpcode::kSetpNe:
    case AluScalarOpcode::kSetpGt:
    case AluScalarOpcode::kSetpGe:
      Line(std::format("bool sp = {} {} 0.0;", CompareOperand(first()), op));
      Line("s = sp ? 0.0 : 1.0;");
      commit.push_back("p0 = sp;");
      break;
    case AluScalarOpcode::kSetpInv:
      Line(std::format("float sa = {};", first()));
      Line(std::format("bool sp = {} == 1.0;", CompareOperand("sa")));
      Line(std::format("s = sp ? 0.0 : (({} == 0.0) ? 1.0 : sa);", CompareOperand("sa")));
      commit.push_back("p0 = sp;");
      break;
    case AluScalarOpcode::kSetpPop:
      Line(std::format("float st = {} - 1.0;", first()));
      Line("bool sp = st <= 0.0;");
      Line("s = sp ? 0.0 : st;");
      commit.push_back("p0 = sp;");
      break;
    case AluScalarOpcode::kSetpClr:
      Line("s = REX_FLT_MAX;");
      commit.push_back("p0 = false;");
      break;
    case AluScalarOpcode::kSetpRstr:
      Line(std::format("float sa = {};", first()));
      Line(std::format("bool sp = {} == 0.0;", CompareOperand("sa")));
      Line("s = sp ? 0.0 : sa;");
      commit.push_back("p0 = sp;");
      break;
    case AluScalarOpcode::kKillsEq:
    case AluScalarOpcode::kKillsGt:
    case AluScalarOpcode::kKillsGe:
    case AluScalarOpcode::kKillsNe:
    case AluScalarOpcode::kKillsOne:
      Line(std::format("bool sk = {} {} {};", CompareOperand(first()),
                       instr.scalar_opcode == AluScalarOpcode::kKillsOne ? "==" : op,
                       instr.scalar_opcode == AluScalarOpcode::kKillsOne ? "1.0" : "0.0"));
      Line("s = sk ? 1.0 : 0.0;");
      AddKill("sk", commit);
      break;
    case AluScalarOpcode::kSqrt:
      Line(std::format("s = rexReduceFloatPrecision(sqrt({}));", first()));
      break;
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      Line(std::format("s = {};", integer_sums_
                                      ? product(first_bits(), constant_bits())
                                      : host_product(GetOperandComponent(operands[0], 0),
                                                     GetOperandComponent(operands[1], 0))));
      break;
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
      Line(integer_sums_ ? sum(first_bits(), constant_bits())
                         : std::format("s = {} + {};", GetOperandComponent(operands[0], 0),
                                       GetOperandComponent(operands[1], 0)));
      break;
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      Line(integer_sums_ ? sum(first_bits(), NegateBits(constant_bits()))
                         : std::format("s = {} - {};", GetOperandComponent(operands[0], 0),
                                       GetOperandComponent(operands[1], 0)));
      break;
    case AluScalarOpcode::kSin:
      Line(std::format("s = sin({});", first()));
      break;
    case AluScalarOpcode::kCos:
      Line(std::format("s = cos({});", first()));
      break;
    default:
      Refuse("an unknown ALU scalar operation");
      break;
  }
}

}  // namespace rex::gpu
