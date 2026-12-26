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
 * @remarks     Exact mode follows the console rules and fast mode computes with the float
 *              operations of the host, with the zero rule and the console max and min, in each
 *              stage. Parts of this file derive from XenosRecomp (hedge-dev and contributors,
 *              2025, MIT license).
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <string_view>

#include <rex/assert.h>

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

/** Writes a compare. DXC compiles != of floats to a SPIR-V compare that is false for a NaN. */
std::string Compare(std::string_view a, std::string_view op, std::string_view b) {
  return op == "!=" ? std::format("!({} == {})", a, b) : std::format("{} {} {}", a, op, b);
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

/** The forms of a product of the fast mode. Each gives the bits of rexMul for its operands. */
enum class ProductForm : u8 { kSquare, kLiteralSecond, kLiteralFirst, kRule };

ProductForm SelectProductForm(bool is_square, bool is_literal_first, bool is_literal_second) {
  if (is_square) {
    return ProductForm::kSquare;
  }
  if (is_literal_second) {
    return ProductForm::kLiteralSecond;
  }
  return is_literal_first ? ProductForm::kLiteralFirst : ProductForm::kRule;
}

std::string MakeProduct(ProductForm form, const std::string& a, const std::string& b) {
  switch (form) {
    case ProductForm::kSquare:
      return std::format("{} * {}", a, b);
    case ProductForm::kLiteralSecond:
      return std::format("rexMulK({}, {})", a, b);
    case ProductForm::kLiteralFirst:
      return std::format("rexMulK({}, {})", b, a);
    default:
      return std::format("rexMul({}, {})", a, b);
  }
}

/** The operand expression with a swizzle after it. */
std::string Swizzle(const std::string& operand, const std::string& components) {
  const bool is_one_name = operand.find_first_of(" -()") == std::string::npos;
  return (is_one_name ? operand : "(" + operand + ")") + "." + components;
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

bool HLSLShaderTranslator::IsNormalLiteral(const InstructionOperand& operand, u32 component) {
  if (operand.storage_source != InstructionStorageSource::kConstantFloat ||
      operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
    return false;
  }
  const u32 source = static_cast<u32>(operand.GetComponent(component));
  f32 value = 0.0f;
  return source < 4 && GetLiteralComponent(operand.storage_index, source, value) &&
         std::fabs(value) >= std::numeric_limits<f32>::min() &&
         RewriteLiteral(operand.storage_index, source, std::bit_cast<u32>(value)).empty();
}

void HLSLShaderTranslator::EmitFastProduct(std::string_view target, std::string_view type,
                                           const InstructionOperand& a, const InstructionOperand& b,
                                           u32 count, u32 used) {
  const std::string first = GetOperand(a, count);
  const std::string second = GetOperand(b, count);
  const u32 identical = a.GetIdenticalComponents(b);
  std::array<ProductForm, 4> forms = {};
  for (u32 i = 0; i < count; ++i) {
    forms[i] = SelectProductForm((identical & (1u << i)) != 0, IsNormalLiteral(a, i),
                                 IsNormalLiteral(b, i));
  }
  // A component nothing reads takes the form of one that is read.
  for (u32 i = 0; i < count; ++i) {
    if (!(used & (1u << i)) && used) {
      forms[i] = forms[std::countr_zero(used)];
    }
  }
  const std::string declaration =
      type.empty() ? std::string(target) : std::format("{} {}", type, target);
  if (std::all_of(forms.begin(), forms.begin() + count,
                  [&](ProductForm form) { return form == forms[0]; })) {
    Line(std::format("{} = {};", declaration, MakeProduct(forms[0], first, second)));
    return;
  }
  if (!type.empty()) {
    Line(declaration + ";");
  }
  u32 written = 0;
  for (u32 i = 0; i < count; ++i) {
    if (written & (1u << i)) {
      continue;
    }
    std::string components;
    for (u32 k = i; k < count; ++k) {
      if (forms[k] == forms[i]) {
        components += "xyzw"[k];
        written |= 1u << k;
      }
    }
    Line(std::format(
        "{}.{} = {};", target, components,
        MakeProduct(forms[i], Swizzle(first, components), Swizzle(second, components))));
  }
}

void HLSLShaderTranslator::AddKill(const char* condition, std::vector<std::string>& lines) {
  if (!is_pixel_ || IsColorExported()) {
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
  return is_exact_ ? std::format("rexFlush({})", value) : value;
}

std::string HLSLShaderTranslator::AddressFrom(const std::string& value, bool add_half,
                                              std::string_view sum_local) {
  if (!add_half) {
    return std::format("rexAddress(floor({}))", value);
  }
  if (is_exact_) {
    return std::format("rexAddress(floor(asfloat(rexAddBits(asuint({}), 0x3F000000u))))", value);
  }
  // Precise on a declaration does not reach the arguments of a call. The sum takes a local.
  if (declares_precise_floats_) {
    Line(std::format("float {} = {} + 0.5;", sum_local, value));
    return std::format("rexAddress(floor({}))", sum_local);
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

/**
 * True for a vector operation that the host adds or multiplies in the shader text of a stage that
 * declares its floats precise.
 */
bool HasHostArithmetic(AluVectorOpcode opcode, bool declares_precise) {
  switch (opcode) {
    case AluVectorOpcode::kAdd:
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad:
    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add:
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush:
    case AluVectorOpcode::kDst:
      return declares_precise;
    default:
      return false;
  }
}

/**
 * True for a scalar operation that the host adds, multiplies or divides in the shader text of a
 * stage that declares its floats precise.
 */
bool HasHostArithmetic(AluScalarOpcode opcode, bool declares_precise) {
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
    case AluScalarOpcode::kSetpPop:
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
      return declares_precise;
    default:
      return false;
  }
}

/** Removes the predicate writes from the statements of the scalar operation, which start at first.
 */
void RemovePredicateWrites(std::vector<std::string>& commit, std::ptrdiff_t first) {
  const auto removed =
      std::remove_if(commit.begin() + first, commit.end(),
                     [](const std::string& statement) { return statement.starts_with("p0 = "); });
  commit.erase(removed, commit.end());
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
  TrackColorExport(instr);
  ParsedALUInstruction selected = instr;
  selected.SelectScalarOperands(is_pixel_ ? xenos::ShaderType::kPixel : xenos::ShaderType::kVertex);
  EmitALUInstruction(selected);
}

void HLSLShaderTranslator::EmitALUInstruction(const ParsedALUInstruction& instr) {
  const bool keeps_previous_scalar =
      !layout_.trim_output || !hints_ || hints_->reads_previous_scalar;
  // A saturated retain_prev saturates the previous scalar, with an empty write mask too.
  const bool saturates_previous_scalar = instr.scalar_opcode == AluScalarOpcode::kRetainPrev &&
                                         instr.scalar_result.is_clamped && keeps_previous_scalar;
  if (instr.IsNop() && !saturates_previous_scalar) {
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
  const bool vector_active =
      HasSourceComponent(vector_result, vector_live) ||
      !!xenos::ucode::GetAluVectorOpcodeTraits(instr.vector_opcode).changed_state;
  const bool scalar_active = saturates_previous_scalar ||
                             (instr.scalar_opcode != AluScalarOpcode::kRetainPrev &&
                              (!trim || HasSourceComponent(scalar_result, scalar_live) ||
                               HasScalarSideEffect(instr.scalar_opcode) || keeps_previous_scalar));

  if (scalar_active && keeps_previous_scalar && (instr.is_predicated || scalar_result.is_clamped)) {
    EmitWithPreviousScalar(instr, vector_active);
    ForgetWrittenCompareTaps(instr);
    return;
  }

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
    RemovePredicateWrites(commit, vector_commit_count);
  }

  // One half that writes one value through a temporary the result takes straight from the
  // expression. Host arithmetic keeps its precise temporary to prevent a fused multiply and add.
  std::vector<OutputLine>& lines = nodes_.back().lines;
  std::string direct_vector;
  std::string direct_scalar;
  const bool is_precise = vector_active
                              ? HasHostArithmetic(instr.vector_opcode, declares_precise_floats_)
                              : HasHostArithmetic(instr.scalar_opcode, declares_precise_floats_);
  // A literal has no one overload of rexSaturate, so a clamped exact scalar keeps its temporary.
  const bool clamps_scalar = is_exact_ && scalar_result.is_clamped;
  const bool direct = trim && !is_precise && commit.empty() && vector_active != scalar_active &&
                      !clamps_scalar && lines.size() == first_line + 2;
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
    EmitCommit(commit);
    if (block) {
      --indent_;
      Line("}");
    }
  }

  EndInstructionPredicate(instr.is_predicated);
  ForgetWrittenCompareTaps(instr);
}

void HLSLShaderTranslator::EmitWithPreviousScalar(const ParsedALUInstruction& instr,
                                                  bool vector_active) {
  // The previous scalar takes the saturated result, under a predicate that fails too. The scalar
  // operation runs outside the predicate, and the stores and the state changes inside.
  uses_previous_scalar_ = true;
  Line("{");
  ++indent_;
  std::vector<std::string> scalar_commit;
  EmitScalarOperation(instr, scalar_commit);
  InstructionResult scalar_result = instr.scalar_result;
  if (scalar_result.is_clamped) {
    Line(is_exact_ ? "s = rexSaturate(s);" : "s = saturate(s);");
    scalar_result.is_clamped = false;
  }
  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  std::vector<std::string> commit;
  if (vector_active) {
    EmitVectorOperation(instr, commit);
  }
  const auto vector_commit_count = static_cast<std::ptrdiff_t>(commit.size());
  commit.insert(commit.end(), scalar_commit.begin(), scalar_commit.end());
  if (instr.BothOperationsWritePredicate()) {
    RemovePredicateWrites(commit, vector_commit_count);
  }
  StoreResult(instr.vector_and_constant_result, vector_active ? "v" : "");
  StoreResult(scalar_result, "s", true);
  EmitCommit(commit);
  EndInstructionPredicate(instr.is_predicated);
  Line("ps = s;");
  --indent_;
  Line("}");
}

void HLSLShaderTranslator::EmitCommit(const std::vector<std::string>& commit) {
  for (const std::string& statement : commit) {
    Line(statement);
    if (statement.starts_with("p0 = ")) {
      uses_predicate_ = true;
    } else if (statement.starts_with("a0 = ")) {
      uses_address_ = true;
    }
  }
}

void HLSLShaderTranslator::ForgetWrittenCompareTaps(const ParsedALUInstruction& instr) {
  for (const InstructionResult* result :
       {&instr.vector_and_constant_result, &instr.scalar_result}) {
    if (result->storage_target == InstructionStorageTarget::kRegister) {
      ForgetCompareTaps(result->storage_index, result->GetUsedWriteMask());
    }
  }
}

void HLSLShaderTranslator::EmitEstimate(AluScalarOpcode opcode, const std::string& operand) {
  struct Estimate {
    AluScalarOpcode opcode;
    /** The host operation on sf, the flushed operand. */
    std::string_view host;
    /** The function that replaces the results the console gives exactly. */
    std::string_view table;
    /** The infinity rule of the c and f forms. */
    std::string_view limit;
    /** The form of the fast mode. */
    std::string_view fast;
  };
  static constexpr std::string_view kRsqHost = "1.0 / sq";
  static constexpr Estimate kEstimates[] = {
      {AluScalarOpcode::kExp, "exp2(sf)", "rexExpBits", "", "rexExp({})"},
      {AluScalarOpcode::kLogc, "log2(sf)", "rexLogBits", "rexLimitNegativeInfinityBits",
       "rexLog({})"},
      {AluScalarOpcode::kLog, "log2(sf)", "rexLogBits", "", "rexLog({})"},
      {AluScalarOpcode::kRcpc, "1.0 / sf", "rexRcpBits", "rexLimitInfinityBits", "rexRcp({})"},
      {AluScalarOpcode::kRcpf, "1.0 / sf", "rexRcpBits", "rexZeroInfinityBits", "rexRcpf({})"},
      {AluScalarOpcode::kRcp, "1.0 / sf", "rexRcpBits", "", "rexRcp({})"},
      {AluScalarOpcode::kRsqc, kRsqHost, "rexRsqBits", "rexLimitInfinityBits", "rexRsq({})"},
      {AluScalarOpcode::kRsqf, kRsqHost, "rexRsqBits", "rexZeroInfinityBits", "rexRsqf({})"},
      {AluScalarOpcode::kRsq, kRsqHost, "rexRsqBits", "", "rexRsq({})"},
      {AluScalarOpcode::kSqrt, "sqrt(sf)", "rexSqrtBits", "", "sqrt({})"},
  };
  const auto* estimate = std::ranges::find(kEstimates, opcode, &Estimate::opcode);
  REX_ASSERT(estimate != std::end(kEstimates));
  if (!is_exact_) {
    Line(std::format("s = {};", std::vformat(estimate->fast, std::make_format_args(operand))));
    return;
  }
  Line(std::format("float sa = {};", operand));
  Line("float sf = rexFlush(sa);");
  if (estimate->host == kRsqHost) {
    Line("precise float sq = sqrt(sf);");
  }
  Line(std::format("precise float sr = {};", estimate->host));
  const std::string bits = std::format("{}(asuint(sa), asuint(sr))", estimate->table);
  Line(std::format("s = asfloat({});",
                   estimate->limit.empty() ? bits : std::format("{}({})", estimate->limit, bits)));
}

void HLSLShaderTranslator::NotePreviousScalarRead() {
  usage_.reads_previous_scalar = true;
  uses_previous_scalar_ = true;
}

void HLSLShaderTranslator::EmitVectorOperation(const ParsedALUInstruction& instr,
                                               std::vector<std::string>& commit) {
  const char* const float4_type = HasHostArithmetic(instr.vector_opcode, declares_precise_floats_)
                                      ? "precise float4"
                                      : "float4";
  const auto& operands = instr.vector_operands;
  const char* op = GetCompareOperator(instr.vector_opcode);

  // The components of v that the result takes.
  u32 used = 0;
  const InstructionResult& result = instr.vector_and_constant_result;
  const u32 live = layout_.trim_output ? GetLiveMask(result) : result.GetUsedWriteMask();
  for (u32 i = 0; i < 4; ++i) {
    if ((live & (1u << i)) && result.components[i] >= SwizzleSource::kX &&
        result.components[i] <= SwizzleSource::kW) {
      used |= 1u << static_cast<u32>(result.components[i]);
    }
  }

  Line(std::format("{} v;", float4_type));
  switch (instr.vector_opcode) {
    case AluVectorOpcode::kAdd:
      if (is_exact_) {
        Line(std::format("v = asfloat(rexAddBits({}, {}));", GetOperandBits(operands[0], 4),
                         GetOperandBits(operands[1], 4)));
      } else {
        Line(std::format("v = {} + {};", GetOperand(operands[0], 4), GetOperand(operands[1], 4)));
      }
      break;
    case AluVectorOpcode::kMul:
      if (is_exact_) {
        Line(std::format("v = asfloat(rexMulBits({}, {}));", GetOperandBits(operands[0], 4),
                         GetOperandBits(operands[1], 4)));
      } else {
        EmitFastProduct("v", "", operands[0], operands[1], 4, used);
      }
      break;
    case AluVectorOpcode::kMax:
    case AluVectorOpcode::kMin:
      if (is_exact_) {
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
      Line(std::format("v = float4({});", Compare(CompareOperand(GetOperand(operands[0], 4)), op,
                                                  CompareOperand(GetOperand(operands[1], 4)))));
      break;
    case AluVectorOpcode::kFrc:
      Line(is_exact_ ? std::format("v = asfloat(rexFrcBits({}));", GetOperandBits(operands[0], 4))
                     : std::format("v = frac({});", GetOperand(operands[0], 4)));
      break;
    case AluVectorOpcode::kTrunc:
      Line(std::format("v = trunc({});", GetOperand(operands[0], 4)));
      break;
    case AluVectorOpcode::kFloor:
      Line(std::format("v = floor({});", CompareOperand(GetOperand(operands[0], 4))));
      break;
    case AluVectorOpcode::kMad: {
      if (is_exact_) {
        Line(std::format("v = asfloat(rexMadBits({}, {}, {}));", GetOperandBits(operands[0], 4),
                         GetOperandBits(operands[1], 4), GetOperandBits(operands[2], 4)));
        break;
      }
      const std::string c = GetOperand(operands[2], 4);
      EmitFastProduct("m", "float4", operands[0], operands[1], 4, used);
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
      if (is_exact_) {
        const std::string addend = instr.vector_opcode == AluVectorOpcode::kDp2Add
                                       ? ", " + GetOperandBits(operands[2], 1)
                                       : std::string();
        Line(std::format("v = asfloat(rexDot{}Bits({}, {}{})).xxxx;", count,
                         GetOperandBits(operands[0], count), GetOperandBits(operands[1], count),
                         addend));
        break;
      }
      const std::string c = instr.vector_opcode == AluVectorOpcode::kDp2Add
                                ? GetOperand(operands[2], 1)
                                : std::string();
      EmitFastProduct("p", std::format("float{}", count), operands[0], operands[1], count,
                      (1u << count) - 1);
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
      if (is_exact_) {
        // The compares read the flushed components and the results the components as they are.
        Line(std::format("float4 va = float4(({}).zwx, 0.0);", GetOperand(operands[0], 4)));
        Line(
            "v = cube(va, asfloat(asuint(va) ^ 0x80000000u), rexFlush(va), "
            "asfloat(rexMulBits(asuint(va), asuint((2.0).xxxx))).xyz);");
        break;
      }
      Line(std::format("v = cube(float4(({}).zwx, 0.0));", GetOperand(operands[0], 4)));
      break;
    case AluVectorOpcode::kMax4: {
      Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
      if (is_exact_) {
        // From w to x, a component that compares greater or equal replaces the result. The compare
        // reads the flushed bits in y, and the result is the operand bits in x.
        Line("float4 vb = rexFlush(va);");
        Line("float2 vm = float2(va.w, vb.w);");
        for (u32 i = 3; i-- > 0;) {
          if (operands[0].GetComponent(i) == operands[0].GetComponent(i + 1)) {
            continue;
          }
          const char component = "xyzw"[i];
          Line(std::format("vm = (vb.{0} >= vm.y) ? float2(va.{0}, vb.{0}) : vm;", component));
        }
        Line("v = vm.xxxx;");
        break;
      }
      // The run-time takes the host maximum of each source component once, in component order.
      std::string largest;
      for (u32 source = 0; source < 4; ++source) {
        for (u32 i = 0; i < 4; ++i) {
          if (static_cast<u32>(operands[0].GetComponent(i)) != source) {
            continue;
          }
          const std::string component = std::format("va.{}", "xyzw"[i]);
          largest = largest.empty() ? component : std::format("max({}, {})", largest, component);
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
      Line(std::format("bool vp = {} == 0.0 && {};", CompareOperand("va.w"),
                       Compare(CompareOperand("vb.w"), op, "0.0")));
      Line(std::format("float vx = ({} == 0.0 && {}) ? -1.0 : va.x;", CompareOperand("va.x"),
                       Compare(CompareOperand("vb.x"), op, "0.0")));
      Line(is_exact_ ? "v = asfloat(rexAddBits(asuint(vx), 0x3F800000u)).xxxx;"
                     : "v = (vx + 1.0).xxxx;");
      commit.push_back("p0 = vp;");
      break;
    }
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe:
      Line(std::format("bool vk = any({});", Compare(CompareOperand(GetOperand(operands[0], 4)), op,
                                                     CompareOperand(GetOperand(operands[1], 4)))));
      Line("v = (vk ? 1.0 : 0.0).xxxx;");
      AddKill("vk", commit);
      break;
    case AluVectorOpcode::kDst:
      Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
      Line(std::format("float4 vb = {};", GetOperand(operands[1], 4)));
      Line(is_exact_
               ? "v = float4(1.0, asfloat(rexMulBits(asuint(va.y), asuint(vb.y))), va.z, vb.w);"
               : "v = float4(1.0, rexMul(va.y, vb.y), va.z, vb.w);");
      break;
    case AluVectorOpcode::kMaxA:
      Line(std::format("float4 va = {};", GetOperand(operands[0], 4)));
      Line(std::format("float4 vb = {};", GetOperand(operands[1], 4)));
      Line(is_exact_ ? "v = select(rexFlush(va) >= rexFlush(vb), va, vb);" : "v = rexMax(va, vb);");
      commit.push_back("a0 = " + AddressFrom("va.w", true, "vh") + ";");
      break;
    default:
      Refuse("an unknown ALU vector operation");
      break;
  }
}

void HLSLShaderTranslator::EmitScalarOperation(const ParsedALUInstruction& instr,
                                               std::vector<std::string>& commit) {
  const char* const float_type =
      HasHostArithmetic(instr.scalar_opcode, declares_precise_floats_) ? "precise float" : "float";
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
  const auto fast_product = [](const std::string& a, const std::string& b, bool is_literal_a,
                               bool is_literal_b) {
    return MakeProduct(SelectProductForm(a == b, is_literal_a, is_literal_b), a, b);
  };
  const auto is_first_literal = [&]() { return IsNormalLiteral(operands[0], 0); };

  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAddsPrev:
    case AluScalarOpcode::kSubsPrev:
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2:
    case AluScalarOpcode::kRetainPrev:
      NotePreviousScalarRead();
      break;
    default:
      break;
  }

  Line(std::format("{} s;", float_type));
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAdds:
      Line(is_exact_ ? sum(first_bits(), second_bits())
                     : std::format("s = {} + {};", first(), second()));
      break;
    case AluScalarOpcode::kSubs:
      Line(is_exact_ ? sum(first_bits(), NegateBits(second_bits()))
                     : std::format("s = {} - {};", first(), second()));
      break;
    case AluScalarOpcode::kAddsPrev:
      Line(is_exact_ ? sum(first_bits(), "asuint(ps)") : std::format("s = {} + ps;", first()));
      break;
    case AluScalarOpcode::kSubsPrev:
      Line(is_exact_ ? sum(first_bits(), NegateBits("asuint(ps)"))
                     : std::format("s = {} - ps;", first()));
      break;
    case AluScalarOpcode::kMuls:
      Line(std::format("s = {};", is_exact_ ? product(first_bits(), second_bits())
                                            : fast_product(first(), second(), is_first_literal(),
                                                           IsNormalLiteral(operands[0], 1))));
      break;
    case AluScalarOpcode::kMulsPrev:
      Line(std::format("s = {};", is_exact_
                                      ? product(first_bits(), "asuint(ps)")
                                      : fast_product(first(), "ps", is_first_literal(), false)));
      break;
    case AluScalarOpcode::kMulsPrev2: {
      const std::string b = second();
      Line(std::format("s = (ps > -REX_FLT_MAX && {} > 0.0) ? {} : -REX_FLT_MAX;",
                       CompareOperand(b),
                       is_exact_ ? product(first_bits(), "asuint(ps)")
                                 : fast_product(first(), "ps", is_first_literal(), false)));
      break;
    }
    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
      if (is_exact_) {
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
      if (is_exact_) {
        Line(std::format("float sb = {};", second()));
        Line("s = select(rexFlush(sa) >= rexFlush(sb), sa, sb);");
      } else {
        Line(std::format("s = rexMax(sa, {});", second()));
      }
      commit.push_back(
          "a0 = " + AddressFrom(adds_half ? "sa" : CompareOperand("sa"), adds_half, "sh") + ";");
      break;
    }
    case AluScalarOpcode::kSeqs:
    case AluScalarOpcode::kSgts:
    case AluScalarOpcode::kSges:
    case AluScalarOpcode::kSnes:
      Line(std::format("s = ({}) ? 1.0 : 0.0;", Compare(CompareOperand(first()), op, "0.0")));
      break;
    case AluScalarOpcode::kFrcs:
      Line(is_exact_ ? std::format("s = asfloat(rexFrcBits({}));", first_bits())
                     : std::format("s = frac({});", first()));
      break;
    case AluScalarOpcode::kTruncs:
      Line(std::format("s = trunc({});", first()));
      break;
    case AluScalarOpcode::kFloors:
      Line(std::format("s = floor({});", CompareOperand(first())));
      break;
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
      EmitEstimate(instr.scalar_opcode, first());
      break;
    case AluScalarOpcode::kSetpEq:
    case AluScalarOpcode::kSetpNe:
    case AluScalarOpcode::kSetpGt:
    case AluScalarOpcode::kSetpGe:
      Line(std::format("bool sp = {};", Compare(CompareOperand(first()), op, "0.0")));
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
      Line(is_exact_ ? std::format("float st = asfloat(rexAddBits({}, 0xBF800000u));", first_bits())
                     : std::format("float st = {} - 1.0;", first()));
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
      Line(std::format("bool sk = {};", instr.scalar_opcode == AluScalarOpcode::kKillsOne
                                            ? Compare(CompareOperand(first()), "==", "1.0")
                                            : Compare(CompareOperand(first()), op, "0.0")));
      Line("s = sk ? 1.0 : 0.0;");
      AddKill("sk", commit);
      break;
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      Line(std::format("s = {};", is_exact_ ? product(first_bits(), constant_bits())
                                            : fast_product(GetOperandComponent(operands[0], 0),
                                                           GetOperandComponent(operands[1], 0),
                                                           is_first_literal(),
                                                           IsNormalLiteral(operands[1], 0))));
      break;
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
      Line(is_exact_ ? sum(first_bits(), constant_bits())
                     : std::format("s = {} + {};", GetOperandComponent(operands[0], 0),
                                   GetOperandComponent(operands[1], 0)));
      break;
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      Line(is_exact_ ? sum(first_bits(), NegateBits(constant_bits()))
                     : std::format("s = {} - {};", GetOperandComponent(operands[0], 0),
                                   GetOperandComponent(operands[1], 0)));
      break;
    case AluScalarOpcode::kRetainPrev:
      Line("s = ps;");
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
