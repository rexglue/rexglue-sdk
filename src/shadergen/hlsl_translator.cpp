/**
 * @file        shadergen/hlsl_translator.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen/hlsl_translator.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <format>
#include <memory>

#include <rex/string/numeric.h>
#include <rex/string/text.h>

#include "xenos/shader/texture_fetch_field.h"

namespace rex::gpu {

namespace {

using xenos::ShaderContainerType;

constexpr char kComponentLetters[] = "xyzw";

/** The array a shader with a relative constant read declares for the whole stage constant file. */
constexpr std::string_view kConstantFile = "g_ConstantFile";
/** The function of the emitted file that reads the stage constant file by a run-time index. */
constexpr std::string_view kReadConstantFile = "rexReadConstantFile";
/** The registers of the float constant file of each stage. */
constexpr u32 kConstantFileSize = Shader::ConstantRegisterMap::kOutOfRangeFloatConstant;
/** The vertex constant 0 a pixel shader reads for entry 256 of its constant file on Direct3D 12. */
constexpr std::string_view kVertexConstant0 = "g_VertexConstant0";

/** Returns a cbuffer register without white space, in lowercase, with space0 when it has none. */
std::string GetRegisterKey(std::string_view text) {
  std::string key;
  for (const char c : text) {
    if (!std::isspace(static_cast<unsigned char>(c))) {
      key += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }
  if (key.find(',') == std::string::npos) {
    key += ",space0";
  }
  return key;
}

char GetComponentLetter(SwizzleSource source) {
  return kComponentLetters[static_cast<u32>(source) & 3];
}

bool IsIdentifier(const std::string& text) {
  return !text.empty() &&
         std::all_of(text.begin(), text.end(), [](char c) { return std::isalnum(c) || c == '_'; });
}

/**
 * The names that the emitted code declares in main and in the blocks of its instructions, with the
 * functions that it calls.
 */
// clang-format off
constexpr auto kDeclaredNames = std::to_array<std::string_view>({
    "main", "s", "v", "m", "p", "va", "vb", "vh", "vm", "vp", "vx", "vk", "sa", "sb", "sf", "sh",
    "sk", "sp", "sq", "sr", "st", "ps", "p0", "a0", "pc", "count", "breakLoop", "loopConstant",
    "loopAddress", "loopCount", "pixelKilled", "fetchLOD", "fetchSample", "fetchCoord", "fetchX",
    "fetchY", "fetchZ", "fetchW", "fetchGradients", "iPos", "iFace", "iVertexIndex", "oPos",
    "oDepth", "oPointSize", "size", kConstantFile, kVertexConstant0, "g_PushConstants",
    "g_VertexElements", "g_VertexBufferDescriptorHeap", "abs", "any",
    "asfloat", "asuint", "cube", "exp2", "firstbithigh", "floor", "frac", "getGradients",
    "isfinite", "log2", "max", "min", "saturate", "select", "sqrt", "trunc"});
// clang-format on

/**
 * The parameters and the locals of the functions that follow the constants, which are the vertex
 * element functions, rexReadConstantFile and the class fetch functions.
 */
// clang-format off
constexpr auto kFunctionNames = std::to_array<std::string_view>({
    "input", "raw", "value", "magnitude", "index", "entry", "classNumber", "textureIndex", "word0",
    "word1", "word2", "word3", "word4", "word5", "texCoordX", "texCoordY", "unnormalized",
    "offsetX", "offsetY", "magFilter", "minFilter", "mipFilter", "anisoFilter", "computedLOD",
    "usesQuadGradients", "pixelX", "pixelY", "gradientHX", "gradientHY", "gradientVX",
    "gradientVY", "usesRegisterLOD", "registerLOD", "instructionBias", "row", "offset", "last",
    "base"});
// clang-format on

/** The starts of the names that the emitted code declares or calls with a number after them. */
constexpr auto kNumberedNames =
    std::to_array<std::string_view>({"r", "c", "i", "element", "vertexIndex", "compareUV",
                                     "loopBase", "loopAddress", "loopIndex", "oC"});

/** The starts of the names of the variables and the functions of the shader header. */
constexpr auto kDeclaredPrefixes =
    std::to_array<std::string_view>({"rex", "REX_", "tfetch", "getWeights", "getCompTexLOD"});

// clang-format off
constexpr auto kHLSLKeywords = std::to_array<std::string_view>({
    "asm", "auto", "bool", "break", "case", "catch", "cbuffer", "centroid", "char", "class",
    "column_major", "compile", "const", "const_cast", "continue", "default", "delete", "discard",
    "do", "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "for", "friend",
    "goto", "groupshared", "if", "in", "inline", "inout", "interface", "line", "lineadj", "linear",
    "long", "matrix", "mutable", "namespace", "new", "nointerpolation", "noperspective", "operator",
    "out", "packoffset", "pass", "point", "precise", "private", "protected", "public", "register",
    "reinterpret_cast", "return", "row_major", "sample", "sampler", "shared", "short", "signed",
    "sizeof", "snorm", "static", "static_cast", "string", "struct", "switch", "tbuffer",
    "technique", "template", "texture", "this", "throw", "triangle", "triangleadj", "true", "try",
    "typedef", "typename", "uniform", "union", "unorm", "unsigned", "using", "vector", "virtual",
    "void", "volatile", "while"});
// clang-format on

/** The scalar types, each also the start of its vector and matrix types. */
constexpr auto kHLSLScalarTypes = std::to_array<std::string_view>(
    {"bool",       "int",        "uint",     "dword",     "half",      "float",    "double",
     "min10float", "min16float", "min12int", "min16int",  "min16uint", "int16_t",  "uint16_t",
     "float16_t",  "int32_t",    "uint32_t", "float32_t", "int64_t",   "uint64_t", "float64_t"});

/** True for a scalar, a vector or a matrix type of HLSL. */
bool IsHLSLTypeName(std::string_view name) {
  const auto is_count = [](char c) { return c >= '1' && c <= '4'; };
  return std::ranges::any_of(kHLSLScalarTypes, [&](std::string_view type) {
    if (!name.starts_with(type)) {
      return false;
    }
    const std::string_view shape = name.substr(type.size());
    return shape.empty() || (shape.size() == 1 && is_count(shape[0])) ||
           (shape.size() == 3 && is_count(shape[0]) && shape[1] == 'x' && is_count(shape[2]));
  });
}

/** True when the name is the start and a number. */
bool IsNumberedName(std::string_view name, std::string_view start) {
  return name.size() > start.size() && name.starts_with(start) &&
         std::ranges::all_of(name.substr(start.size()),
                             [](char c) { return c >= '0' && c <= '9'; });
}

/** True for a name that HLSL or the emitted code holds, which no constant can take. */
bool IsReservedName(std::string_view name) {
  if (std::ranges::find(kDeclaredNames, name) != kDeclaredNames.end() ||
      std::ranges::find(kFunctionNames, name) != kFunctionNames.end() ||
      std::ranges::find(kHLSLKeywords, name) != kHLSLKeywords.end() || IsHLSLTypeName(name)) {
    return true;
  }
  if (std::ranges::any_of(kDeclaredPrefixes,
                          [&](std::string_view start) { return name.starts_with(start); }) ||
      std::ranges::any_of(kNumberedNames,
                          [&](std::string_view start) { return IsNumberedName(name, start); })) {
    return true;
  }
  // A macro of this name would replace a swizzle of the emitted code.
  if (!name.empty() && name.size() <= 4 && name.find_first_not_of("xyzw") == name.npos) {
    return true;
  }
  // The names of the class fetches of a slot.
  if (name.size() > 4 && name.starts_with("slot") && name[4] >= '0' && name[4] <= '9') {
    return true;
  }
  // The interpolators and the vertex inputs of main.
  if (name.starts_with('i') || name.starts_with('o')) {
    for (u32 usage = 0; usage <= static_cast<u32>(xenos::ShaderUsage::kSample); ++usage) {
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(static_cast<xenos::ShaderUsage>(usage), semantic, stem);
      if (!stem.empty() && IsNumberedName(name.substr(1), stem)) {
        return true;
      }
    }
  }
  return false;
}

/** Reports whether a swizzle needs parentheses around the expression. */
bool RequiresParentheses(const std::string& text) {
  if (IsIdentifier(text)) {
    return false;
  }
  const size_t open = text.find('(');
  if (open == std::string::npos || open == 0 || !IsIdentifier(text.substr(0, open))) {
    return true;
  }
  u32 depth = 0;
  for (size_t i = open; i < text.size(); ++i) {
    if (text[i] == '(') {
      ++depth;
    } else if (text[i] == ')') {
      --depth;
      if (depth == 0) {
        return i + 1 != text.size();
      }
    }
  }
  return true;
}

std::string Parenthesize(const std::string& text) {
  return RequiresParentheses(text) ? "(" + text + ")" : text;
}

/** Wraps an expression so it is one operand, unless one pair of parentheses holds all of it. */
std::string Group(const std::string& text) {
  if (IsIdentifier(text)) {
    return text;
  }
  if (text.front() == '(') {
    u32 depth = 0;
    for (size_t i = 0; i < text.size(); ++i) {
      depth += text[i] == '(' ? 1 : 0;
      depth -= text[i] == ')' ? 1 : 0;
      if (depth == 0) {
        return i + 1 == text.size() ? text : "(" + text + ")";
      }
    }
  }
  return RequiresParentheses(text) ? "(" + text + ")" : text;
}

/** The statement, with precise on the float local that it declares. */
std::string MakeDeclarationPrecise(const std::string& text) {
  if (text.starts_with("float")) {
    return "precise " + text;
  }
  if (text.starts_with("const float")) {
    return "const precise " + text.substr(std::string_view("const ").size());
  }
  return text;
}

}  // namespace

HLSLShaderTranslator::HLSLShaderTranslator(const xenos::ShaderContainer& container,
                                           const xenos::ShaderBindingLayout& layout,
                                           const Usage* hints, bool omits_late_kills,
                                           std::set<u32> looped_fetches)
    : container_(container),
      layout_(layout),
      looped_fetches_(std::move(looped_fetches)),
      hints_(hints),
      omits_late_kills_(omits_late_kills) {
  SetLogErrors(false);
  report_.compare_fetch.assign(layout.compare_fetch.size(), 0);
  report_.compare_fetch_skipped.assign(layout.compare_fetch.size(), 0);
  compare_tap_counts_.assign(layout.compare_fetch.size(), 0);
  report_.literal_rule.resize(layout.literal_rules.size());
  report_.exact_texture.assign(layout.exact_texture_rules.size(), 0);
  report_.fetch_constant_texture.assign(layout.fetch_constant_texture_rules.size(), 0);
  literal_rule_active_.assign(layout.literal_rules.size(), false);
  compare_rule_active_.assign(layout.compare_fetch.size(), false);
  for (std::vector<u32>* const counts :
       {&report_.texture_class, &report_.texture_class_without_function,
        &report_.texture_class_over_limit}) {
    counts->assign(layout.texture_classes.size(), 0);
  }
}

Result<HLSLShaderTranslator::HLSLSource> HLSLShaderTranslator::Translate(
    const xenos::ShaderContainer& container, const xenos::ShaderBindingLayout& layout,
    RuleReport* report) {
  const auto microcode = container.GetMicrocode();
  std::set<u32> looped_fetches;
  std::set<u32> found_looped_fetches;
  const auto run = [&](const Usage* hints, bool omits_late_kills,
                       Usage* collected) -> Result<HLSLSource> {
    Shader shader(container.GetType() == ShaderContainerType::kVertex ? xenos::ShaderType::kVertex
                                                                      : xenos::ShaderType::kPixel,
                  container.GetHash(), microcode.data(), microcode.size());
    string::StringBuffer disassembly_buffer;
    shader.AnalyzeUcode(disassembly_buffer, std::string(), false);

    Shader::Translation* translation = shader.GetOrCreateTranslation(0);
    HLSLShaderTranslator translator(container, layout, hints, omits_late_kills, looped_fetches);
    if (!translator.TranslateAnalyzedShader(*translation)) {
      std::string message = "the shader cannot be translated";
      for (const Shader::Error& error : translation->GetErrors()) {
        if (error.is_fatal) {
          message = error.message;
          break;
        }
      }
      return Err<HLSLSource>(ErrorCategory::kNotImplemented, message);
    }
    if (translator.refused_) {
      return Err<HLSLSource>(ErrorCategory::kNotImplemented, translator.refusal_);
    }
    if (const std::string_view missing = translator.GetMissingSharedConstant(); !missing.empty()) {
      return Err<HLSLSource>(ErrorCategory::kNotImplemented,
                             std::format("the layout has no shared constant {}", missing));
    }
    if (collected) {
      *collected = translator.usage_;
    }
    if (report) {
      *report = translator.report_;
    }
    found_looped_fetches = std::move(translator.found_looped_fetches_);
    const std::vector<u8>& bytes = translation->GetTranslatedBinary();
    return HLSLSource{std::string(bytes.begin(), bytes.end()), translator.vertex_buffer_inputs_,
                      layout.alpha_test_variants && translator.HasAlphaTest(),
                      translator.fetch_constant_textures_, translator.cube_textures_};
  };

  // The first translation finds what the shader reads, in which order it writes its color and
  // which vertex fetches a loop gives another index.
  Usage hints;
  Result<HLSLSource> result = run(nullptr, false, &hints);
  if (result && !found_looped_fetches.empty()) {
    looped_fetches = found_looped_fetches;
    result = run(nullptr, false, &hints);
  }
  if (!result) {
    return result;
  }
  const bool omits_late_kills = !hints.rewrites_color;
  if (!layout.trim_output) {
    return run(nullptr, omits_late_kills, nullptr);
  }
  // Each later translation leaves out what nothing read in the one before, which can leave more
  // unread. It stops when a translation reads what the hints name, or after a few rounds. The
  // output of any round is correct, because the hints only ever name more than the shader reads.
  for (u32 round = 0; result && round < kMaxTrimRounds; ++round) {
    Usage read;
    result = run(&hints, omits_late_kills, &read);
    if (read == hints) {
      break;
    }
    hints = std::move(read);
  }
  return result;
}

void HLSLShaderTranslator::Line(const std::string& text) {
  if (!nodes_.empty()) {
    nodes_.back().lines.push_back(
        {indent_, declares_precise_floats_ ? MakeDeclarationPrecise(text) : text});
  }
}

void HLSLShaderTranslator::OpenBlock(const std::string& header) {
  Line(header);
  Line("{");
  ++indent_;
}

void HLSLShaderTranslator::CloseBlock() {
  --indent_;
  Line("}");
}

void HLSLShaderTranslator::EmitTranslationError(const char* message, bool is_fatal) {
  if (refused_) {
    return;
  }
  refused_ = true;
  refusal_ = message;
  ShaderTranslator::EmitTranslationError(message, is_fatal);
}

void HLSLShaderTranslator::Refuse(const std::string& feature) {
  EmitTranslationError(feature.c_str());
}

std::string HLSLShaderTranslator::ConstantName(std::string_view name, u32 register_index) {
  std::string text(name);
  if (!IsIdentifier(text) || std::isdigit(static_cast<unsigned char>(text[0]))) {
    return std::format("c{}", register_index);
  }
  return text;
}

std::string HLSLShaderTranslator::FloatConstantName(const xenos::ShaderConstant& constant) const {
  if (IsReservedName(constant.name) || layout_.FindSharedConstant(constant.name)) {
    return std::format("c{}", constant.register_index);
  }
  return ConstantName(constant.name, constant.register_index);
}

const xenos::ShaderConstant* HLSLShaderTranslator::FindFloatConstant(u32 register_index) const {
  // Entries can alias, as a single entry inside an array does. The widest entry wins, the first one
  // on a tie, so every register resolves to one name and the narrower alias is never declared.
  const xenos::ShaderConstant* found = nullptr;
  for (const xenos::ShaderConstant& constant : container_.GetConstants()) {
    if (constant.register_set == xenos::ConstantRegisterSet::kFloat &&
        register_index >= constant.register_index &&
        register_index < u32{constant.register_index} + constant.register_count &&
        (!found || constant.register_count > found->register_count)) {
      found = &constant;
    }
  }
  return found;
}

HLSLShaderTranslator::ConstantUse* HLSLShaderTranslator::UseFloatConstant(
    const xenos::ShaderConstant* constant) {
  const u32 first = constant->register_index;
  const u32 end = first + constant->register_count;
  for (const auto& [other_first, other] : constants_used_) {
    if (other_first == first) {
      continue;
    }
    const u32 other_end = other_first + other.constant->register_count;
    if (first < other_end && other_first < end) {
      Refuse(std::format("the constants {} and {} overlap without one holding the other",
                         FloatConstantName(*constant), FloatConstantName(*other.constant)));
      return nullptr;
    }
  }
  ConstantUse& use = constants_used_[first];
  use.constant = constant;
  use.name = FloatConstantName(*constant);
  return &use;
}

const xenos::ShaderFloatLiteral* HLSLShaderTranslator::FindFloatLiteral(u32 register_index) const {
  for (const xenos::ShaderFloatLiteral& literal : container_.GetFloatLiterals()) {
    const i32 first = container_.GetFloatLiteralRegister(literal);
    const i32 count = static_cast<i32>(literal.values.size() / 4);
    if (static_cast<i32>(register_index) >= first &&
        static_cast<i32>(register_index) < first + count) {
      return &literal;
    }
  }
  return nullptr;
}

std::string HLSLShaderTranslator::GetSamplerName(u32 fetch_constant) {
  SamplerUse& use = samplers_used_[fetch_constant];
  if (use.name.empty()) {
    use.name = std::format("s{}", fetch_constant);
    for (const xenos::ShaderConstant& constant : container_.GetConstants()) {
      if (constant.register_set == xenos::ConstantRegisterSet::kSampler &&
          constant.register_index == fetch_constant) {
        use.name = ConstantName(constant.name, fetch_constant);
        break;
      }
    }
  }
  return use.name;
}

std::string HLSLShaderTranslator::GetPredicateTest(bool condition) {
  uses_predicate_ = true;
  return condition ? "p0" : "!p0";
}

std::string HLSLShaderTranslator::GetBoolTest(u32 bool_index, bool condition) const {
  return std::format("{}{}({})", condition ? "" : "!", layout_.bool_macro, bool_index);
}

std::string HLSLShaderTranslator::GetLoopConstant(u32 loop_index) {
  for (const xenos::ShaderIntLiteral& literal : container_.GetIntLiterals()) {
    const i32 first = xenos::ShaderContainer::GetIntLiteralRegister(literal);
    if (static_cast<i32>(loop_index) >= first &&
        static_cast<i32>(loop_index) < first + static_cast<i32>(literal.values.size())) {
      loop_constants_used_.insert(loop_index);
      return std::format("i{}", loop_index);
    }
  }
  if (layout_.loop_constant_expression.empty()) {
    Refuse(
        std::format("loop constant {} has no literal and the layout has no loop constant "
                    "expression",
                    loop_index));
    return "int4(0, 0, 0, 0)";
  }
  return ReplaceAll(layout_.loop_constant_expression, "{index}", std::to_string(loop_index));
}

std::string HLSLShaderTranslator::ReplaceAll(std::string text, std::string_view from,
                                             const std::string& to) {
  size_t position = 0;
  while ((position = text.find(from, position)) != std::string::npos) {
    text.replace(position, from.size(), to);
    position += to.size();
  }
  return text;
}

std::string HLSLShaderTranslator::FormatFloat(f32 value) {
  std::string text = std::format("{}", value);
  if (text.find_first_of(".en") == std::string::npos) {
    text += ".0";
  }
  return text;
}

bool HLSLShaderTranslator::GetOperandBase(const InstructionOperand& operand, std::string& base) {
  switch (operand.storage_source) {
    case InstructionStorageSource::kRegister:
      if (operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
        Refuse("dynamic register indexing");
        return false;
      }
      base = std::format("r{}", operand.storage_index);
      return true;
    case InstructionStorageSource::kConstantFloat: {
      const u32 index = operand.storage_index;
      if (operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
        if (FindFloatLiteral(index)) {
          literal_registers_used_.insert(index);
          base = std::format("c{}", index);
          return true;
        }
        if (const xenos::ShaderConstant* constant = FindFloatConstant(index)) {
          ConstantUse* use = UseFloatConstant(constant);
          if (!use) {
            return false;
          }
          if (constant->register_count > 1) {
            use->is_indexed = true;
            base = std::format("{}({})", use->name, index - constant->register_index);
          } else {
            base = use->name;
          }
          return true;
        }
        raw_constants_used_.insert(index);
        base = std::format("c{}", index);
        return true;
      }
      std::string register_text = "a0";
      if (operand.storage_addressing_mode == InstructionStorageAddressingMode::kLoopRelative) {
        register_text = "loopAddress.x";
        reads_loop_address_ = true;
      } else {
        uses_address_ = true;
      }
      if (index) {
        register_text += std::format(" + {}", index);
      }
      if (is_pixel_ && GetRegisterKey(layout_.vertex_constants.cbuffer_register) ==
                           GetRegisterKey(layout_.pixel_constants.cbuffer_register)) {
        Refuse(std::format(
            "a relative constant read in a pixel shader needs the vertex block {} and the pixel "
            "block {} at different registers",
            layout_.vertex_constants.block_name, layout_.pixel_constants.block_name));
        return false;
      }
      if (is_pixel_ && layout_.vertex_constants.block_name == layout_.pixel_constants.block_name) {
        Refuse(std::format(
            "a relative constant read in a pixel shader needs the vertex block {} and the pixel "
            "block {} to have different names",
            layout_.vertex_constants.block_name, layout_.pixel_constants.block_name));
        return false;
      }
      reads_constant_file_ = true;
      base = std::format("{}({})", kReadConstantFile, register_text);
      return true;
    }
    default:
      Refuse("an ALU operand from a fetch constant");
      return false;
  }
}

bool HLSLShaderTranslator::GetLiteralComponent(u32 register_index, u32 component,
                                               f32& value) const {
  const xenos::ShaderFloatLiteral* literal = FindFloatLiteral(register_index);
  if (!literal) {
    return false;
  }
  const i32 first = container_.GetFloatLiteralRegister(*literal);
  const size_t at = (size_t{register_index} - static_cast<size_t>(first)) * 4 + component;
  if (at >= literal->values.size()) {
    return false;
  }
  value = std::bit_cast<f32>(literal->values[at]);
  return std::isfinite(value);
}

std::string HLSLShaderTranslator::RewriteLiteral(u32 register_index, u32 component, u32 bits) {
  for (size_t i = 0; i < layout_.literal_rules.size(); ++i) {
    const xenos::LiteralRule& rule = layout_.literal_rules[i];
    if (!literal_rule_active_[i] ||
        std::find(rule.literals.begin(), rule.literals.end(),
                  xenos::LiteralComponent{register_index, component}) == rule.literals.end()) {
      continue;
    }
    report_.literal_rule[i].insert(register_index * 4 + component);
    return ReplaceAll(rule.expression, "{value}", std::format("asfloat(0x{:X}u)", bits));
  }
  return {};
}

std::string HLSLShaderTranslator::WithModifiers(std::string expression,
                                                const InstructionOperand& operand) const {
  if (is_exact_) {
    if (operand.is_absolute_value) {
      return std::format("asfloat(asuint({}) {} 0x{:08X}u)", expression,
                         operand.is_negated ? "|" : "&",
                         operand.is_negated ? 0x80000000u : 0x7FFFFFFFu);
    }
    return operand.is_negated ? std::format("asfloat(asuint({}) ^ 0x80000000u)", expression)
                              : expression;
  }
  if (operand.is_absolute_value) {
    expression = "abs(" + expression + ")";
  }
  return operand.is_negated ? "-" + expression : expression;
}

std::string HLSLShaderTranslator::FormatLiteralComponent(const InstructionOperand& operand,
                                                         u32 component, bool& folded) {
  folded = false;
  if (!layout_.trim_output || operand.storage_source != InstructionStorageSource::kConstantFloat ||
      operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
    return {};
  }
  const SwizzleSource source = operand.GetComponent(component);
  f32 value = 0.0f;
  if (static_cast<u32>(source) > 3 ||
      !GetLiteralComponent(operand.storage_index, static_cast<u32>(source), value)) {
    return {};
  }
  const std::string rewritten =
      RewriteLiteral(operand.storage_index, static_cast<u32>(source), std::bit_cast<u32>(value));
  if (!rewritten.empty()) {
    folded = true;
    return WithModifiers(Group(rewritten), operand);
  }
  if (operand.is_absolute_value) {
    value = std::fabs(value);
  }
  if (operand.is_negated) {
    value = -value;
  }
  folded = true;
  std::string text = FormatFloat(value);
  // The text has to read back as the same float whether the compiler rounds it once or twice.
  const f64 parsed = string::from_string<f64>(text);
  if (static_cast<f32>(parsed) != value || std::signbit(parsed) != std::signbit(value)) {
    return std::format("asfloat(0x{:X}u)", std::bit_cast<u32>(value));
  }
  // The suffix makes it a 32 bit float. A bare number is a literal of unspecified precision, which
  // the compiler folds at its own precision.
  return text + "f";
}

namespace {

u32 GetComponentBit(SwizzleSource source) {
  return static_cast<u32>(source) < 4 ? 1u << static_cast<u32>(source) : 0u;
}

}  // namespace

std::string HLSLShaderTranslator::GetOperand(const InstructionOperand& operand,
                                             u32 component_count) {
  if (layout_.trim_output) {
    std::vector<std::string> parts;
    for (u32 i = 0; i < component_count; ++i) {
      bool folded = false;
      parts.push_back(FormatLiteralComponent(operand, i, folded));
      if (!folded) {
        parts.clear();
        break;
      }
    }
    if (!parts.empty()) {
      if (component_count == 1) {
        return parts[0];
      }
      std::string joined = std::format("float{}(", component_count);
      for (u32 i = 0; i < component_count; ++i) {
        joined += (i ? ", " : "") + parts[i];
      }
      return joined + ")";
    }
  }
  std::string base;
  if (!GetOperandBase(operand, base)) {
    return "float4(0.0, 0.0, 0.0, 0.0)";
  }
  if (operand.storage_source == InstructionStorageSource::kRegister) {
    u32 read = 0;
    for (u32 i = 0; i < component_count; ++i) {
      read |= GetComponentBit(operand.GetComponent(i));
    }
    usage_.register_reads[operand.storage_index] |= read;
    registers_used_.insert(operand.storage_index);
  }
  std::string expression = base;
  if (!(component_count == 4 && operand.IsStandardSwizzle())) {
    expression = Parenthesize(base) + ".";
    for (u32 i = 0; i < component_count; ++i) {
      expression += GetComponentLetter(operand.GetComponent(i));
    }
  }
  return WithModifiers(std::move(expression), operand);
}

std::string HLSLShaderTranslator::GetOperandComponent(const InstructionOperand& operand,
                                                      u32 index) {
  bool folded = false;
  std::string literal = FormatLiteralComponent(operand, index, folded);
  if (folded) {
    return literal;
  }
  std::string base;
  if (!GetOperandBase(operand, base)) {
    return "0.0";
  }
  if (operand.storage_source == InstructionStorageSource::kRegister) {
    usage_.register_reads[operand.storage_index] |= GetComponentBit(operand.GetComponent(index));
    registers_used_.insert(operand.storage_index);
  }
  std::string expression =
      Parenthesize(base) + "." + GetComponentLetter(operand.GetComponent(index));
  return WithModifiers(std::move(expression), operand);
}

u32 HLSLShaderTranslator::GetLiveMask(const InstructionResult& result) const {
  u32 mask = result.GetUsedWriteMask();
  if (hints_ && result.storage_target == InstructionStorageTarget::kRegister) {
    const auto found = hints_->register_reads.find(result.storage_index);
    mask &= found == hints_->register_reads.end() ? 0u : found->second;
  }
  return mask;
}

bool HLSLShaderTranslator::GetResultTarget(const InstructionResult& result, std::string& target,
                                           bool& is_scalar) {
  is_scalar = false;
  switch (result.storage_target) {
    case InstructionStorageTarget::kRegister:
      if (result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
        Refuse("dynamic register indexing");
        return false;
      }
      target = std::format("r{}", result.storage_index);
      return true;
    case InstructionStorageTarget::kInterpolator: {
      const auto interpolators = container_.GetInterpolators();
      if (result.storage_index >= interpolators.size()) {
        Refuse(std::format("interpolator {} is missing from the container", result.storage_index));
        return false;
      }
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(interpolators[result.storage_index].usage, semantic, stem);
      target = std::format("o{}{}", stem, interpolators[result.storage_index].usage_index);
      return true;
    }
    case InstructionStorageTarget::kPosition:
      target = "oPos";
      return true;
    case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex:
      target = "oPointSize.size";
      is_scalar = true;
      writes_point_size_ = true;
      return true;
    case InstructionStorageTarget::kColor:
      target = std::format("oC{}", result.storage_index);
      color_outputs_ |= 1u << result.storage_index;
      return true;
    case InstructionStorageTarget::kDepth:
      target = "oDepth";
      is_scalar = true;
      writes_depth_ = true;
      return true;
    case InstructionStorageTarget::kExportAddress:
    case InstructionStorageTarget::kExportData:
      Refuse("memory export");
      return false;
    default:
      return false;
  }
}

void HLSLShaderTranslator::StoreResult(const InstructionResult& result, const std::string& value,
                                       bool value_is_scalar) {
  u32 mask = GetLiveMask(result);
  if (!mask) {
    return;
  }
  std::string target;
  bool is_scalar = false;
  if (!GetResultTarget(result, target, is_scalar)) {
    return;
  }
  if (result.storage_target == InstructionStorageTarget::kRegister) {
    registers_used_.insert(result.storage_index);
  }
  const bool clamps_source = result.is_clamped && is_exact_;
  const std::string source = clamps_source ? "rexSaturate(" + value + ")" : Parenthesize(value);
  // A written point size is limited. The shader holds it in pixels.
  const auto limit_point_size = [&result](const std::string& size) {
    if (result.storage_target != InstructionStorageTarget::kPointSizeEdgeFlagKillVertex) {
      return size;
    }
    return std::format("(float)rexPointSizeEighths(asuint({}), {}, {}) * 0.125", size,
                       kPointSizeMin, kPointSizeMax);
  };
  if (is_scalar) {
    if (!(mask & 1)) {
      return;
    }
    const SwizzleSource component = result.components[0];
    if (component == SwizzleSource::k0 || component == SwizzleSource::k1) {
      const std::string constant = component == SwizzleSource::k1 ? "1.0" : "0.0";
      Line(std::format("{} = {};", target, limit_point_size(constant)));
      return;
    }
    std::string expression = value_is_scalar
                                 ? (clamps_source ? source : value)
                                 : std::format("{}.{}", source, GetComponentLetter(component));
    if (result.is_clamped && !clamps_source) {
      expression = "saturate(" + expression + ")";
    }
    Line(std::format("{} = {};", target, limit_point_size(expression)));
    return;
  }

  std::string destination_mask;
  std::string source_swizzle;
  std::string zero_mask;
  std::string one_mask;
  for (u32 i = 0; i < 4; ++i) {
    if (!(mask & (1u << i))) {
      continue;
    }
    const SwizzleSource component = result.components[i];
    if (component == SwizzleSource::k0) {
      zero_mask += kComponentLetters[i];
    } else if (component == SwizzleSource::k1) {
      one_mask += kComponentLetters[i];
    } else {
      destination_mask += kComponentLetters[i];
      source_swizzle += GetComponentLetter(component);
    }
  }
  if (!destination_mask.empty()) {
    std::string expression =
        (value_is_scalar || (destination_mask == "xyzw" && source_swizzle == "xyzw"))
            ? (clamps_source ? source : value)
            : std::format("{}.{}", source, source_swizzle);
    if (result.is_clamped && !clamps_source) {
      expression = "saturate(" + expression + ")";
    }
    Line(std::format("{}.{} = {};", target, destination_mask, expression));
  }
  if (!zero_mask.empty()) {
    Line(std::format("{}.{} = 0.0;", target, zero_mask));
  }
  if (!one_mask.empty()) {
    Line(std::format("{}.{} = 1.0;", target, one_mask));
  }
}

void HLSLShaderTranslator::BeginInstructionPredicate(bool is_predicated, bool condition) {
  if (is_predicated) {
    OpenBlock(std::format("if ({})", GetPredicateTest(condition)));
  }
}

void HLSLShaderTranslator::EndInstructionPredicate(bool is_predicated) {
  if (is_predicated) {
    CloseBlock();
  }
}

void HLSLShaderTranslator::StartTranslation() {
  is_pixel_ = IsPixelShader();
  is_exact_ = (is_pixel_ ? layout_.accuracy.pixel_math : layout_.accuracy.vertex_math) ==
              xenos::Accuracy::kExact;
  declares_precise_floats_ = !is_pixel_ && !is_exact_;
  hash_ = container_.GetHash();

  const auto lists_shader = [this](const std::vector<u64>& shaders) {
    return std::find(shaders.begin(), shaders.end(), hash_) != shaders.end();
  };
  for (size_t i = 0; i < layout_.literal_rules.size(); ++i) {
    literal_rule_active_[i] = lists_shader(layout_.literal_rules[i].shaders);
  }
  for (size_t i = 0; i < layout_.compare_fetch.size(); ++i) {
    compare_rule_active_[i] = lists_shader(layout_.compare_fetch[i].shaders);
  }

  SelectWeightsSlots();
  SelectTextureClasses();

  if (GetCurrentShader().HasRegisterDynamicAddressing()) {
    Refuse("dynamic register indexing");
  }
  if (GetCurrentShader().GetMemExportEMWritten()) {
    Refuse("memory export");
  }
  if (!is_pixel_) {
    const u32 exports = GetCurrentShader().GetWritesPointSizeEdgeFlagKillVertex();
    if (exports & 0b010) {
      Refuse("a write to the edge flag export");
    }
    if (exports & 0b100) {
      Refuse("a write to the kill vertex export");
    }
  }

  const auto check_usage = [this](xenos::ShaderUsage usage, std::string_view owner) {
    std::string_view semantic;
    std::string_view stem;
    if (!xenos::GetUsageNames(usage, semantic, stem)) {
      Refuse(
          std::format("the usage {} of {} is not a known usage", static_cast<u32>(usage), owner));
    }
  };
  for (const xenos::ShaderVertexElement& element : container_.GetVertexElements()) {
    check_usage(element.usage, "a vertex element");
  }
  for (const xenos::ShaderInterpolator& interpolator : container_.GetInterpolators()) {
    check_usage(interpolator.usage, "an interpolator");
  }
  for (const xenos::InterpolatorSignature& signature : layout_.interpolators) {
    check_usage(signature.usage, "an interpolator of the layout");
  }

  for (const xenos::ShaderInterpolator& interpolator : container_.GetInterpolators()) {
    const bool found = std::any_of(layout_.interpolators.begin(), layout_.interpolators.end(),
                                   [&](const xenos::InterpolatorSignature& signature) {
                                     return signature.usage == interpolator.usage &&
                                            signature.usage_index == interpolator.usage_index;
                                   });
    if (!found) {
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(interpolator.usage, semantic, stem);
      Refuse(std::format("the layout has no interpolator {}{}", stem, interpolator.usage_index));
    }
  }
}

std::vector<u8> HLSLShaderTranslator::CompleteTranslation() {
  FindLoopedVertexFetches();
  StructurePlan plan;
  if (Structure(plan)) {
    body_ = RenderStructured(plan);
  } else {
    body_ = RenderSwitch();
    declare_loop_state_ =
        reads_loop_address_ || std::any_of(nodes_.begin(), nodes_.end(), [](const CfNode& node) {
          return node.kind == CfNode::Kind::kLoopStart;
        });
  }
  const std::string text = BuildFile();
  return std::vector<u8>(text.begin(), text.end());
}

std::string HLSLShaderTranslator::BuildFile() {
  std::string out;
  const auto add = [&out](const std::string& text) {
    out += text;
    out += '\n';
  };

  add(std::format("// {} shader hash=0x{:016X} arithmetic={}", is_pixel_ ? "pixel" : "vertex",
                  hash_, is_exact_ ? "exact" : "fast"));
  // A shader with no call of a texture function reads nothing of the texture files, and one with
  // no exact slot reads nothing of the exact file, the largest one.
  std::string_view header = layout_.header;
  if (header == xenos::kReferenceShaderHeaderName) {
    if (!uses_texture_functions_) {
      header = xenos::kReferenceShaderArithmeticName;
    } else if (!uses_exact_textures_) {
      header = xenos::kReferenceShaderTextureName;
    }
  }
  // Apple's compiler has no macro for the stage, so the file names it for the header.
  add("#ifdef __METAL_VERSION__");
  add(is_pixel_ ? "#define REX_PIXEL_SHADER" : "#define REX_VERTEX_SHADER");
  if (layout_.metal.table_offset != 0) {
    add(std::format("#define REX_METAL_TABLE_OFFSET {}", layout_.metal.table_offset));
  }
  add("#endif");
  add(std::format("#include \"{}\"", header));
  out += xenos::kShaderMacroDefaults;
  add("");

  // Stage float constants.
  const xenos::StageConstantBlock& stage =
      is_pixel_ ? layout_.pixel_constants : layout_.vertex_constants;
  if (!constants_used_.empty() || !raw_constants_used_.empty() || reads_constant_file_) {
    add("#ifdef __spirv__");
    for (const auto& [first, use] : constants_used_) {
      if (use.is_indexed) {
        add(
            std::format("#define {}(INDEX) vk::RawBufferLoad<float4>(g_PushConstants.{} + ({} + "
                        "(INDEX)) * 16, 0x10)",
                        use.name, stage.push_member, first));
      } else if (!layout_.trim_output) {
        add(std::format("#define {} vk::RawBufferLoad<float4>(g_PushConstants.{} + {}, 0x10)",
                        use.name, stage.push_member, first * 16));
      }
    }
    for (u32 index : raw_constants_used_) {
      if (!layout_.trim_output) {
        add(std::format("#define c{} vk::RawBufferLoad<float4>(g_PushConstants.{} + {}, 0x10)",
                        index, stage.push_member, index * 16));
      }
    }
    add("#else");
    add(std::format("cbuffer {} : register({})", stage.block_name, stage.cbuffer_register));
    add("{");
    if (reads_constant_file_) {
      add(std::format("\tfloat4 {}[{}] : packoffset(c0);", kConstantFile, kConstantFileSize));
    } else {
      for (const auto& [first, use] : constants_used_) {
        if (use.is_indexed) {
          add(std::format("\tfloat4 {}[{}] : packoffset(c{});", use.name,
                          use.constant->register_count, first));
        } else {
          add(std::format("\tfloat4 {} : packoffset(c{});", use.name, first));
        }
      }
      for (u32 index : raw_constants_used_) {
        add(std::format("\tfloat4 c{} : packoffset(c{});", index, index));
      }
    }
    add("};");
    if (reads_constant_file_ && is_pixel_) {
      add(std::format("cbuffer {} : register({})", layout_.vertex_constants.block_name,
                      layout_.vertex_constants.cbuffer_register));
      add("{");
      add(std::format("\tfloat4 {} : packoffset(c0);", kVertexConstant0));
      add("};");
    }
    for (const auto& [first, use] : constants_used_) {
      if (reads_constant_file_ && use.is_indexed) {
        add(std::format("#define {}(INDEX) {}[{} + (INDEX)]", use.name, kConstantFile, first));
      } else if (reads_constant_file_) {
        add(std::format("#define {} {}[{}]", use.name, kConstantFile, first));
      } else if (use.is_indexed) {
        add(std::format("#define {0}(INDEX) {0}[INDEX]", use.name));
      }
    }
    if (reads_constant_file_) {
      for (u32 index : raw_constants_used_) {
        add(std::format("#define c{0} {1}[{0}]", index, kConstantFile));
      }
    }
    add("#endif");
    add("");
  }
  if (reads_constant_file_) {
    add(std::format("float4 {}(int index)", kReadConstantFile));
    add("{");
    add(std::format("\tuint entry = min((uint)index, {}u);", kConstantFileSize));
    if (is_pixel_) {
      add(std::format("\tif (entry == {}u)", kConstantFileSize));
      add("\t{");
      add("#ifdef __spirv__");
      add(std::format("\t\treturn vk::RawBufferLoad<float4>(g_PushConstants.{}, 0x10);",
                      layout_.vertex_constants.push_member));
      add("#else");
      add(std::format("\t\treturn {};", kVertexConstant0));
      add("#endif");
      add("\t}");
    } else {
      add(std::format("\tentry = entry == {}u ? 0u : entry;", kConstantFileSize));
    }
    add("#ifdef __spirv__");
    add(std::format("\treturn vk::RawBufferLoad<float4>(g_PushConstants.{} + entry * 16, 0x10);",
                    stage.push_member));
    add("#else");
    add(std::format("\treturn {}[entry];", kConstantFile));
    add("#endif");
    add("}");
    add("");
  }

  // Shared block with the descriptor indexes.
  static constexpr const char* kTableNames[4] = {
      "Texture2DDescriptorIndex", "Texture3DDescriptorIndex", "TextureCubeDescriptorIndex",
      "SamplerDescriptorIndex"};
  // The texture indexes of an exact slot come from the shared constant of the exact indexes.
  const xenos::SharedConstant* exact_indexes =
      layout_.FindSharedConstant(xenos::kExactTextureIndexesName);
  const u32 table_slot_count = layout_.descriptor_table_bytes / 4;
  const auto is_exact_index = [&](u32 table, u32 fetch_constant) {
    return table < 3 && exact_indexes && IsExactSlot(fetch_constant);
  };
  add("#ifdef __spirv__");
  for (const auto& [fetch_constant, use] : samplers_used_) {
    for (u32 table = 0; table < 4; ++table) {
      if (table < 3 && !use.dimensions[table]) {
        continue;
      }
      const u32 offset =
          is_exact_index(table, fetch_constant)
              ? exact_indexes->offset + (table * table_slot_count + fetch_constant) * 4
              : table * layout_.descriptor_table_bytes + fetch_constant * 4;
      add(std::format("#define {}_{} vk::RawBufferLoad<uint>(g_PushConstants.{} + {})", use.name,
                      kTableNames[table], layout_.shared_push_member, offset));
    }
  }
  add("#else");
  add(std::format("cbuffer {} : register({})", layout_.shared_block_name,
                  layout_.shared_cbuffer_register));
  add("{");
  for (const auto& [fetch_constant, use] : samplers_used_) {
    for (u32 table = 0; table < 4; ++table) {
      if ((table < 3 && !use.dimensions[table]) || is_exact_index(table, fetch_constant)) {
        continue;
      }
      const u32 offset = table * layout_.descriptor_table_bytes + fetch_constant * 4;
      add(std::format("\tuint {}_{} : packoffset(c{}.{});", use.name, kTableNames[table],
                      offset / 16, kComponentLetters[(offset % 16) / 4]));
    }
  }
  add("\tREX_SHARED_CONSTANT_MEMBERS");
  add("};");
  for (const auto& [fetch_constant, use] : samplers_used_) {
    for (u32 table = 0; table < 3; ++table) {
      if (use.dimensions[table] && is_exact_index(table, fetch_constant)) {
        const u32 element = table * table_slot_count + fetch_constant;
        add(std::format("#define {}_{} {}[{}][{}]", use.name, kTableNames[table],
                        xenos::kExactTextureIndexesName, element / 4, element % 4));
      }
    }
  }
  add("#endif");
  add("");
  out += vertex_buffer_functions_;
  out += vertex_functions_;
  if (!class_functions_.empty()) {
    add("#ifdef REX_TEXTURE_CLASSES");
    for (u32 i = 0; i < class_functions_.size(); ++i) {
      out += RenderTextureClassFunction(i, class_functions_[i].words, class_functions_[i].form);
    }
    out += RenderTextureClassSwitch(class_functions_);
    add("#endif");
  }

  // Signature.
  const std::string_view precise = declares_precise_floats_ ? "precise " : "";
  std::vector<std::string> parameters;
  // The same parameters for the Metal entry point, which passes them to main.
  std::vector<MetalStageValue> metal_values;
  const auto interpolator_parameters = [&](bool is_output) {
    for (const xenos::InterpolatorSignature& signature : layout_.interpolators) {
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(signature.usage, semantic, stem);
      metal_values.push_back(
          {"float4", std::format("{}{}{}", is_output ? 'o' : 'i', stem, signature.usage_index),
           std::format("user({}{}){}", semantic, signature.usage_index,
                       (!is_output && signature.centroid) ? ", centroid_perspective" : ""),
           is_output, true, false});
      parameters.push_back(std::format("\t{}{}{} float4 {}{}{} : {}{}", is_output ? "out" : "in",
                                       is_output && declares_precise_floats_ ? " precise" : "",
                                       (!is_output && signature.centroid) ? " centroid" : "",
                                       is_output ? 'o' : 'i', stem, signature.usage_index, semantic,
                                       signature.usage_index));
    }
  };

  if (!is_pixel_) {
    std::vector<const InputUse*> inputs;
    inputs.reserve(inputs_used_.size());
    for (const auto& [key, use] : inputs_used_) {
      inputs.push_back(&use);
    }
    std::sort(inputs.begin(), inputs.end(), [](const InputUse* a, const InputUse* b) {
      return a->binding->location < b->binding->location;
    });
    for (const InputUse* use : inputs) {
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(use->binding->usage, semantic, stem);
      parameters.push_back(std::format("\t[[vk::location({})]] in {} {} : {}{}",
                                       use->binding->location,
                                       xenos::GetVertexInputType(*use->binding), use->name,
                                       semantic, use->binding->usage_index));
      metal_values.push_back({xenos::GetVertexInputType(*use->binding), use->name,
                              std::format("attribute({})", use->binding->location), false, true,
                              xenos::IsVertexInputMetalWord(*use->binding)});
    }
    if (DeclaresVertexIndex()) {
      parameters.push_back("\tin uint iVertexIndex : SV_VertexID");
      metal_values.push_back({"uint", "iVertexIndex", "vertex_id", false, false, false});
    }
    // Two passes with the same steps give the same position. In SPIR-V precise on the position does
    // not reach every operation that feeds it, and fast vertex math declares its floats precise
    // too.
    parameters.push_back("\tout precise float4 oPos : SV_Position");
    metal_values.push_back({"float4", "oPos", "position, invariant", true, true, false});
    interpolator_parameters(true);
    // Direct3D 12 matches the pixel shader inputs register for register, so this output is last.
    parameters.push_back(std::format("\tout {}rexPointSizeOutput oPointSize", precise));
    metal_values.push_back({"float", "oPointSize", "point_size", true, true, false});
  } else {
    // The inputs of a pixel shader take registers in declaration order and must match the outputs
    // of the vertex shader register for register. These are the position, then the interpolators
    // in layout order. The front face input comes after them, so it takes the next register and
    // moves none.
    parameters.push_back("\tin float4 iPos : SV_Position");
    metal_values.push_back({"float4", "iPos", "position", false, true, false});
    interpolator_parameters(false);
    metal_values.push_back({"bool", "iFace", "front_facing", false, false, false});
    parameters.push_back(
        "#ifdef __spirv__\n\tin bool iFace : SV_IsFrontFace\n#else\n\tin uint iFace : "
        "SV_IsFrontFace\n#endif");
    const u32 colors = (container_.GetPixelOutputs() & 0xFu) | color_outputs_;
    for (u32 i = 0; i < 4; ++i) {
      if (colors & (1u << i)) {
        parameters.push_back(std::format("\tout float4 oC{} : SV_Target{}", i, i));
        metal_values.push_back(
            {"float4", std::format("oC{}", i), std::format("color({})", i), true, true, false});
      }
    }
    if ((container_.GetPixelOutputs() & xenos::kPixelOutputDepth) || writes_depth_) {
      parameters.push_back("\tout float oDepth : SV_Depth");
      metal_values.push_back({"float", "oDepth", "depth(any)", true, true, false});
    }
  }

  if (!is_pixel_) {
    // DXC takes the PointSize builtin on a struct member and refuses it on an out parameter.
    add("struct rexPointSizeOutput");
    add("{");
    add("#ifdef __METAL_VERSION__");
    add("\tfloat size;");
    add("#else");
    add("\t[[vk::builtin(\"PointSize\")]] float size : PSIZE;");
    add("#endif");
    add("};");
    add("");
  }

  add("#ifdef __METAL_VERSION__");
  // The library then holds the stage function alone, with main inside it.
  add("[[clang::always_inline]] void main(");
  for (size_t i = 0; i < metal_values.size(); ++i) {
    const MetalStageValue& value = metal_values[i];
    const std::string_view type =
        value.name == "oPointSize" ? std::string_view("rexPointSizeOutput") : value.type;
    const std::string_view comma = i + 1 == metal_values.size() ? "" : ",";
    add(value.is_output ? std::format("\tREX_OUT({}) {}{}", type, value.name, comma)
                        : std::format("\t{} {}{}", type, value.name, comma));
  }
  add(")");
  add("#else");
  add("#ifndef __spirv__");
  add(is_pixel_ ? "[shader(\"pixel\")]" : "[shader(\"vertex\")]");
  add("#endif");
  add("void main(");
  for (size_t i = 0; i < parameters.size(); ++i) {
    // A parameter with preprocessor lines takes its comma before the closing directive.
    std::string text = parameters[i];
    const bool last = i + 1 == parameters.size();
    if (!last) {
      if (text.find('#', 1) != std::string::npos) {
        // The iFace block takes a comma after each declaration line.
        std::string with_commas;
        size_t start = 0;
        while (start < text.size()) {
          size_t end = text.find('\n', start);
          if (end == std::string::npos) {
            end = text.size();
          }
          std::string line = text.substr(start, end - start);
          if (!line.empty() && line[0] != '#') {
            line += ',';
          }
          with_commas += line;
          if (end < text.size()) {
            with_commas += '\n';
          }
          start = end + 1;
        }
        text = with_commas;
      } else {
        text += ',';
      }
    }
    add(text);
  }
  add(")");
  add("#endif");
  add("{");

  // Literals.
  for (const xenos::ShaderFloatLiteral& literal : container_.GetFloatLiterals()) {
    const i32 first = container_.GetFloatLiteralRegister(literal);
    for (size_t i = 0; i + 3 < literal.values.size(); i += 4) {
      if (layout_.trim_output &&
          !literal_registers_used_.count(static_cast<u32>(first + static_cast<i32>(i / 4)))) {
        continue;
      }
      const u32 literal_register = static_cast<u32>(first + static_cast<i32>(i / 4));
      std::string components[4];
      bool rewritten = false;
      for (u32 k = 0; k < 4; ++k) {
        components[k] = RewriteLiteral(literal_register, k, literal.values[i + k]);
        rewritten |= !components[k].empty();
      }
      if (rewritten) {
        for (u32 k = 0; k < 4; ++k) {
          if (components[k].empty()) {
            components[k] = std::format("asfloat(0x{:X}u)", literal.values[i + k]);
          }
        }
        add(std::format("\tfloat4 c{} = float4({}, {}, {}, {});", literal_register, components[0],
                        components[1], components[2], components[3]));
        continue;
      }
      add(std::format("\tfloat4 c{} = asfloat(uint4(0x{:X}u, 0x{:X}u, 0x{:X}u, 0x{:X}u));",
                      literal_register, literal.values[i], literal.values[i + 1],
                      literal.values[i + 2], literal.values[i + 3]));
    }
  }
  for (const xenos::ShaderIntLiteral& literal : container_.GetIntLiterals()) {
    const i32 first = xenos::ShaderContainer::GetIntLiteralRegister(literal);
    for (size_t i = 0; i < literal.values.size(); ++i) {
      if (layout_.trim_output && !loop_constants_used_.count(static_cast<u32>(first) + i)) {
        continue;
      }
      const u32 word = literal.values[i];
      add(std::format("\tint4 i{} = int4({}, {}, {}, {});", first + static_cast<i32>(i),
                      static_cast<i8>(word & 0xFF), static_cast<i8>((word >> 8) & 0xFF),
                      static_cast<i8>((word >> 16) & 0xFF), static_cast<i8>((word >> 24) & 0xFF)));
    }
  }

  // Outputs.
  if (!is_pixel_) {
    add("\toPos = 0.0;");
    for (const xenos::InterpolatorSignature& signature : layout_.interpolators) {
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(signature.usage, semantic, stem);
      add(std::format("\to{}{} = 0.0;", stem, signature.usage_index));
    }
    add(std::format("\toPointSize.size = (float){} * 0.125;", kPointSize));
  } else {
    const u32 colors = (container_.GetPixelOutputs() & 0xFu) | color_outputs_;
    for (u32 i = 0; i < 4; ++i) {
      if (colors & (1u << i)) {
        add(std::format("\toC{} = 0.0;", i));
      }
    }
    if ((container_.GetPixelOutputs() & xenos::kPixelOutputDepth) || writes_depth_) {
      add("\toDepth = 0.0;");
    }
  }
  add("");

  // On Vulkan each constant is loaded once here, not at every use.
  if (layout_.trim_output) {
    std::vector<std::string> loads;
    for (const auto& [first, use] : constants_used_) {
      if (!use.is_indexed) {
        loads.push_back(
            std::format("\tfloat4 {} = vk::RawBufferLoad<float4>(g_PushConstants.{} + {}, 0x10);",
                        use.name, stage.push_member, first * 16));
      }
    }
    for (u32 index : raw_constants_used_) {
      loads.push_back(
          std::format("\tfloat4 c{} = vk::RawBufferLoad<float4>(g_PushConstants.{} + {}, 0x10);",
                      index, stage.push_member, index * 16));
    }
    if (!loads.empty()) {
      add("#ifdef __spirv__");
      for (const std::string& load : loads) {
        add(load);
      }
      add("#endif");
      add("");
    }
  }

  // Registers.
  std::set<u32> interpolator_registers;
  if (is_pixel_) {
    for (const xenos::ShaderInterpolator& interpolator : container_.GetInterpolators()) {
      interpolator_registers.insert(interpolator.register_index);
    }
  }
  u32 register_total = GetRegisterCount();
  if (!interpolator_registers.empty()) {
    register_total = std::max(register_total, *interpolator_registers.rbegin() + 1);
  }
  for (u32 i = 0; i < register_total; ++i) {
    if (is_pixel_ && interpolator_registers.count(i)) {
      continue;
    }
    if (layout_.trim_output && !registers_used_.count(i)) {
      continue;
    }
    if (is_pixel_ && i == container_.GetPixelPositionRegister()) {
      add(std::format("\tfloat4 r{} = {};", i, layout_.pixel_position_expression));
    } else {
      add(std::format("\t{}float4 r{} = 0.0;", precise, i));
    }
  }
  for (const u32 address : vertex_index_locals_) {
    add(std::format("\tuint vertexIndex{} = 0u;", address));
  }
  if (DeclaresVertexIndex()) {
    add(std::format("\tr0.x = (float)min(max((uint)((int)iVertexIndex + {}) & 0x{:08X}u, {}), {});",
                    kVertexIndexOffset, xenos::kVertexIndexMask, kVertexIndexMin, kVertexIndexMax));
  }
  if (is_pixel_) {
    for (const xenos::ShaderInterpolator& interpolator : container_.GetInterpolators()) {
      if (layout_.trim_output && !registers_used_.count(interpolator.register_index)) {
        continue;
      }
      std::string_view semantic;
      std::string_view stem;
      xenos::GetUsageNames(interpolator.usage, semantic, stem);
      add(std::format("\tfloat4 r{} = i{}{};", interpolator.register_index, stem,
                      interpolator.usage_index));
    }
  }
  if (!layout_.trim_output || uses_address_) {
    add("\tint a0 = 0;");
  }
  if (declare_loop_state_) {
    add("\tint4 loopAddress = 0;");
    add("\tuint4 loopCount = 0;");
  }
  if (!layout_.trim_output || uses_predicate_) {
    add("\tbool p0 = false;");
  }
  if (!layout_.trim_output || uses_previous_scalar_) {
    add(std::format("\t{}float ps = 0.0;", precise));
  }
  if (kills_pixel_) {
    add("#ifdef __spirv__");
    add("\tbool pixelKilled = false;");
    add("#endif");
  }
  if (uses_register_lod_) {
    add("\tuint tfetchLOD = 0u;");
  }
  if (uses_register_gradients_) {
    // The largest gradient, which reads the highest mip level.
    add("\tuint3 tfetchGradientH = uint3(0x47FFE000u, 0x47FFE000u, 0x47FFE000u);");
    add("\tuint3 tfetchGradientV = uint3(0x47FFE000u, 0x47FFE000u, 0x47FFE000u);");
  }
  for (size_t rule = 0; rule < compare_tap_counts_.size(); ++rule) {
    if (compare_tap_counts_[rule]) {
      add("#ifdef __METAL_VERSION__");
      add(std::format("\tfloat2 compareUV{}[{}] = {{}};", rule, kMaxCompareTaps));
      add("#else");
      add(std::format("\tfloat2 compareUV{}[{}] = (float2[{}])0;", rule, kMaxCompareTaps,
                      kMaxCompareTaps));
      add("#endif");
    }
  }
  if (!class_tests_.empty()) {
    add("#ifdef REX_TEXTURE_CLASSES");
    for (const auto& [slot, resource] : class_resources_) {
      add(std::format("\tuint {} = {};", GetClassTextureName(slot), resource));
      for (size_t word = 0; word < fetch::kTextureClassMasks.size(); ++word) {
        add(std::format("\tuint {} = REX_TEXTURE_FETCH_WORD({}, {}u);",
                        GetClassWordName(slot, word), slot, word));
      }
    }
    for (const auto& [slot, place] : class_tests_) {
      add("\t" + GetClassTest(slot, place));
    }
    add("#endif");
  }
  add("");

  out += body_;

  // Epilogue.
  for (const std::string& line : GetEpilogue(1)) {
    add(line);
  }
  add("}");
  out += RenderMetalEntry(metal_values);
  return out;
}

std::string HLSLShaderTranslator::RenderMetalEntry(
    const std::vector<MetalStageValue>& values) const {
  const xenos::MetalBindings& metal = layout_.metal;
  std::string out;
  const auto add = [&out](const std::string& text) {
    out += text;
    out += '\n';
  };
  const std::string_view input_struct = is_pixel_ ? "rexPixelInput" : "rexVertexInput";
  const std::string_view output_struct = is_pixel_ ? "rexPixelOutput" : "rexVertexOutput";
  const std::string_view point_output_struct = "rexVertexPointOutput";
  const std::string_view point_size_name = "oPointSize";
  bool has_inputs = false;
  bool has_outputs = false;
  bool has_point_size = false;
  for (const MetalStageValue& value : values) {
    if (value.name == point_size_name) {
      has_point_size = true;
      continue;
    }
    has_inputs |= value.is_member && !value.is_output;
    has_outputs |= value.is_member && value.is_output;
  }
  const bool has_point_entry = has_point_size && !metal.point_entry.empty();
  const bool has_tables = metal.table_offset != 0;
  // The pipeline of a table layout passes its sample mask as a function constant.
  const bool has_sample_mask = is_pixel_ && has_tables;
  has_outputs |= has_sample_mask;
  std::string position_name;
  for (const MetalStageValue& value : values) {
    if (value.is_member && value.is_output && value.attribute.starts_with("position")) {
      position_name = value.name;
    }
  }
  const bool has_clip_distances = !is_pixel_ && !position_name.empty() &&
                                  layout_.FindSharedConstant("g_ClipPlanes") != nullptr &&
                                  layout_.FindSharedConstant("g_ClipPlaneCullOnly") != nullptr;

  add("");
  add("#ifdef __METAL_VERSION__");
  // The end of the struct rexProgram, which the header opens.
  add("};");
  const auto add_struct = [&](std::string_view name, bool is_output, bool with_point_size) {
    add("");
    add(std::format("struct {}", name));
    add("{");
    for (const MetalStageValue& value : values) {
      if (value.is_member && value.is_output == is_output &&
          (with_point_size || value.name != point_size_name)) {
        add(std::format("\t{} {} [[{}]];", value.is_word ? std::string_view("uint") : value.type,
                        value.name, value.attribute));
      }
    }
    if (is_output && has_sample_mask) {
      add("\tuint rexSampleMask [[sample_mask]];");
    }
    if (is_output && has_clip_distances) {
      add("\tfloat rexClipDistances [[clip_distance]] [6];");
    }
    add("};");
  };
  if (has_inputs) {
    add_struct(input_struct, false, false);
  }
  if (has_outputs) {
    add_struct(output_struct, true, false);
  }
  if (has_point_entry) {
    add_struct(point_output_struct, true, true);
  }

  std::vector<std::string> parameters;
  std::vector<std::string> assignments;
  if (has_inputs) {
    parameters.push_back(std::format("{} input [[stage_in]]", input_struct));
  }
  for (const MetalStageValue& value : values) {
    if (!value.is_member) {
      parameters.push_back(std::format("{} {} [[{}]]", value.type, value.name, value.attribute));
    }
  }
  if (has_tables) {
    parameters.push_back(
        std::format("constant rexRootData& root [[buffer({})]]", metal.address_buffer));
    assignments.push_back("program.g_PushConstants = root.constants;");
    if (uses_texture_functions_) {
      for (const auto& [member, table] :
           {std::pair{"g_Texture2DDescriptorHeap", "texture2D"},
            std::pair{"g_Texture3DDescriptorHeap", "texture3D"},
            std::pair{"g_TextureCubeDescriptorHeap", "textureCube"},
            std::pair{"g_Texture2DArrayDescriptorHeap", "texture2DArray"},
            std::pair{"g_SamplerDescriptorHeap", "samplers"}}) {
        assignments.push_back(std::format("program.{}.buffer = root.{};", member, table));
      }
    }
  } else {
    parameters.push_back(
        std::format("constant PushConstants& pushConstants [[buffer({})]]", metal.address_buffer));
    assignments.push_back("program.g_PushConstants = pushConstants;");
  }
  const auto add_heap = [&](std::string_view type, std::string_view name, std::string_view member,
                            u32 buffer) {
    parameters.push_back(std::format("const device {}& {} [[buffer({})]]", type, name, buffer));
    assignments.push_back(std::format("program.{}.buffer = &{};", member, name));
  };
  if (uses_texture_functions_ && !has_tables) {
    add_heap("rexTexture2DHeapBuffer", "texture2DHeap", "g_Texture2DDescriptorHeap",
             metal.texture_2d_heap);
    add_heap("rexTexture3DHeapBuffer", "texture3DHeap", "g_Texture3DDescriptorHeap",
             metal.texture_3d_heap);
    add_heap("rexTextureCubeHeapBuffer", "textureCubeHeap", "g_TextureCubeDescriptorHeap",
             metal.texture_cube_heap);
    add_heap("rexTexture2DArrayHeapBuffer", "texture2DArrayHeap", "g_Texture2DArrayDescriptorHeap",
             metal.texture_2d_array_heap);
    add_heap("rexSamplerHeapBuffer", "samplerHeap", "g_SamplerDescriptorHeap", metal.sampler_heap);
  }
  if (uses_exact_textures_ && !has_tables) {
    add_heap("rexExactTexture2DHeapBuffer", "exactTexture2DHeap", "g_ExactTexture2DDescriptorHeap",
             metal.exact_texture_2d_heap);
    add_heap("rexExactTexture3DHeapBuffer", "exactTexture3DHeap", "g_ExactTexture3DDescriptorHeap",
             metal.exact_texture_3d_heap);
    add_heap("rexExactTexture2DArrayHeapBuffer", "exactTextureCubeHeap",
             "g_ExactTextureCubeDescriptorHeap", metal.exact_texture_cube_heap);
    add_heap("rexExactTexture2DArrayHeapBuffer", "exactTexture2DArrayHeap",
             "g_ExactTexture2DArrayDescriptorHeap", metal.exact_texture_2d_array_heap);
  }

  std::string arguments;
  for (const MetalStageValue& value : values) {
    arguments += arguments.empty() ? "" : ", ";
    if (value.name == point_size_name) {
      arguments += "pointSize";
    } else if (value.is_word) {
      arguments += std::format(
          "uint4(input.{0} & 0x3FFu, (input.{0} >> 10u) & 0x3FFu, (input.{0} >> 20u) & 0x3FFu, "
          "input.{0} >> 30u)",
          value.name);
    } else if (value.is_member) {
      arguments += std::format("{}.{}", value.is_output ? "output" : "input", value.name);
    } else {
      arguments += value.name;
    }
  }
  const auto add_function = [&](std::string_view name, std::string_view result,
                                bool with_point_size) {
    add("");
    add(std::format("{} {} {}(", is_pixel_ ? "fragment" : "vertex",
                    result.empty() ? std::string_view("void") : result, name));
    for (size_t i = 0; i < parameters.size(); ++i) {
      add(std::format("\t{}{}", parameters[i], i + 1 == parameters.size() ? "" : ","));
    }
    add(")");
    add("{");
    add("\trexProgram program;");
    for (const std::string& assignment : assignments) {
      add("\t" + assignment);
    }
    if (!result.empty()) {
      add(std::format("\t{} output;", result));
    }
    if (has_point_size) {
      add("\trexProgram::rexPointSizeOutput pointSize;");
    }
    add(std::format("\tprogram.main({});", arguments));
    if (with_point_size) {
      add(std::format("\toutput.{} = pointSize.size;", point_size_name));
    }
    if (has_sample_mask) {
      add("\toutput.rexSampleMask = NriPipelineSampleMask;");
    }
    if (has_clip_distances) {
      add("\tfor (uint i = 0u; i < 6u; ++i)");
      add("\t{");
      add(std::format("\t\toutput.rexClipDistances[i] = program.rexGetClipDistance(output.{}, i);",
                      position_name));
      add("\t}");
    }
    if (!result.empty()) {
      add("\treturn output;");
    }
    add("}");
  };
  add_function(metal.entry, has_outputs ? output_struct : std::string_view(), false);
  if (has_point_entry) {
    add_function(metal.point_entry, point_output_struct, true);
  }
  add("#endif");
  return out;
}

}  // namespace rex::gpu
