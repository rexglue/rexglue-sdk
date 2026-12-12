#include "shadergen_command.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>

#include <rex/string/text.h>

#include "shadergen_build.h"
#include "shadergen_cache.h"
#include "shadergen_layout.h"
#include "xenos/shader/hlsl_translator.h"
#include "xenos/shader/shader.h"
#include "xenos/shader/shader_binding_layout.h"
#include "xenos/shader/shader_container.h"
#include "xenos/shader/translator.h"

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::i32;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::gpu::InstructionOperand;
using rex::gpu::InstructionStorageAddressingMode;
using rex::xenos::ConstantRegisterSet;
using rex::xenos::ShaderContainer;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;

enum class Feature : u8 {
  kFloatConstants,
  kRelativeAddressing,
  kBoolConstants,
  kLoopConstants,
  kTextureBindings,
  kVertexBindings,
  kMiniFetch,
  kMemoryExport,
  kKill,
  kDepthWrite,
  kPointSizeWrite,
  kCallOrReturn,
  kLoops,
  kPredicatedExec,
  kPredicatedBreak,
  kDynamicRegisterIndexing,
  kCount,
};

constexpr size_t kFeatureCount = static_cast<size_t>(Feature::kCount);

constexpr std::array<const char*, kFeatureCount> kFeatureNames = {
    "float constants read",
    "relative addressing",
    "bool constants",
    "loop constants",
    "texture bindings",
    "vertex bindings",
    "mini fetch",
    "memory export",
    "kill",
    "depth write",
    "point size write",
    "call or return",
    "loops",
    "predicated exec",
    "predicated break",
    "dynamic register indexing",
};

constexpr std::array<const char*, 14> kUsageNames = {
    "Position", "BlendWeight", "BlendIndices", "Normal", "PointSize", "TexCoord", "Tangent",
    "Binormal", "TessFactor",  "PositionT",    "Color",  "Fog",       "Depth",    "Sample",
};

const char* GetUsageName(ShaderUsage usage) {
  return kUsageNames[static_cast<size_t>(usage)];
}

const char* GetRegisterSetName(ConstantRegisterSet set) {
  switch (set) {
    case ConstantRegisterSet::kBool:
      return "bool";
    case ConstantRegisterSet::kInt:
      return "int";
    case ConstantRegisterSet::kFloat:
      return "float";
    case ConstantRegisterSet::kSampler:
      return "sampler";
  }
  return "unknown";
}

const char* GetDimensionName(rex::xenos::FetchOpDimension dimension) {
  switch (dimension) {
    case rex::xenos::FetchOpDimension::k1D:
      return "1D";
    case rex::xenos::FetchOpDimension::k2D:
      return "2D";
    case rex::xenos::FetchOpDimension::k3DOrStacked:
      return "3D or stacked";
    case rex::xenos::FetchOpDimension::kCube:
      return "cube";
  }
  return "unknown";
}

std::string GetVertexFormatName(rex::xenos::VertexFormat format) {
  using rex::xenos::VertexFormat;
  switch (format) {
    case VertexFormat::kUndefined:
      return "undefined";
    case VertexFormat::k_8_8_8_8:
      return "8_8_8_8";
    case VertexFormat::k_2_10_10_10:
      return "2_10_10_10";
    case VertexFormat::k_10_11_11:
      return "10_11_11";
    case VertexFormat::k_11_11_10:
      return "11_11_10";
    case VertexFormat::k_16_16:
      return "16_16";
    case VertexFormat::k_16_16_16_16:
      return "16_16_16_16";
    case VertexFormat::k_16_16_FLOAT:
      return "16_16_FLOAT";
    case VertexFormat::k_16_16_16_16_FLOAT:
      return "16_16_16_16_FLOAT";
    case VertexFormat::k_32:
      return "32";
    case VertexFormat::k_32_32:
      return "32_32";
    case VertexFormat::k_32_32_32_32:
      return "32_32_32_32";
    case VertexFormat::k_32_FLOAT:
      return "32_FLOAT";
    case VertexFormat::k_32_32_FLOAT:
      return "32_32_FLOAT";
    case VertexFormat::k_32_32_32_32_FLOAT:
      return "32_32_32_32_FLOAT";
    case VertexFormat::k_32_32_32_FLOAT:
      return "32_32_32_FLOAT";
  }
  return std::format("unknown {}", static_cast<u32>(format));
}

/** The name the container gives the sampler of a fetch constant, or "none". */
std::string GetSamplerConstantName(const ShaderContainer& container, u32 fetch_constant) {
  for (const auto& constant : container.GetConstants()) {
    if (constant.register_set == ConstantRegisterSet::kSampler &&
        constant.register_index == fetch_constant) {
      return std::string(constant.name);
    }
  }
  return "none";
}

/** Gives the report read access to the vertex bindings the analysis found. */
class InfoShader final : public rex::gpu::Shader {
 public:
  using Shader::Shader;

  [[nodiscard]] const std::vector<VertexBinding>& GetVertexBindings() const {
    return vertex_bindings_;
  }
};

/** What a walk over the control flow and instructions of the microcode found. */
struct MicrocodeFeatures {
  u32 relative_operands = 0;
  bool has_call_or_return = false;
  bool has_loop = false;
  bool has_predicated_exec = false;
  bool has_predicated_break = false;
  bool has_mini_fetch = false;
  std::vector<u32> vertex_fetch_addresses;
};

class FeatureTranslator final : public rex::gpu::ShaderTranslator {
 public:
  [[nodiscard]] const MicrocodeFeatures& GetFeatures() const { return features_; }

 private:
  void Reset() override {
    ShaderTranslator::Reset();
    features_ = {};
    instruction_address_ = 0;
  }

  void ProcessExecInstructionBegin(const rex::gpu::ParsedExecInstruction& instr) override {
    instruction_address_ = instr.instruction_address;
    if (instr.type == rex::gpu::ParsedExecInstruction::Type::kPredicated) {
      features_.has_predicated_exec = true;
    }
  }

  void ProcessLoopStartInstruction(const rex::gpu::ParsedLoopStartInstruction&) override {
    features_.has_loop = true;
  }

  void ProcessLoopEndInstruction(const rex::gpu::ParsedLoopEndInstruction& instr) override {
    features_.has_loop = true;
    if (instr.is_predicated_break) {
      features_.has_predicated_break = true;
    }
  }

  void ProcessCallInstruction(const rex::gpu::ParsedCallInstruction&) override {
    features_.has_call_or_return = true;
  }

  void ProcessReturnInstruction(const rex::gpu::ParsedReturnInstruction&) override {
    features_.has_call_or_return = true;
  }

  void ProcessVertexFetchInstruction(const rex::gpu::ParsedVertexFetchInstruction& instr) override {
    features_.vertex_fetch_addresses.push_back(instruction_address_++);
    features_.has_mini_fetch |= instr.is_mini_fetch;
    CountRelative(instr.operands, instr.operand_count);
  }

  void ProcessTextureFetchInstruction(
      const rex::gpu::ParsedTextureFetchInstruction& instr) override {
    ++instruction_address_;
    CountRelative(instr.operands, instr.operand_count);
  }

  void ProcessALUInstruction(const rex::gpu::ParsedALUInstruction& instr, u8) override {
    ++instruction_address_;
    CountRelative(instr.vector_operands, instr.vector_operand_count);
    CountRelative(instr.scalar_operands, instr.scalar_operand_count);
  }

  void CountRelative(const InstructionOperand* operands, size_t count) {
    for (size_t i = 0; i < count; ++i) {
      if (operands[i].storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute) {
        ++features_.relative_operands;
      }
    }
  }

  MicrocodeFeatures features_;
  u32 instruction_address_ = 0;
};

/** The text and findings for one shader. */
struct Analysis {
  std::string info;
  std::string disassembly;
  std::array<bool, kFeatureCount> used = {};
  u32 uncovered_float_registers = 0;
  u32 unmapped_vertex_fetches = 0;
  u32 unbound_vertex_fetches = 0;
};

template <typename Word>
std::vector<u32> GetBitmapIndices(const Word* words, size_t word_count) {
  constexpr u32 kBits = sizeof(Word) * 8;
  std::vector<u32> indices;
  for (size_t w = 0; w < word_count; ++w) {
    for (u32 bit = 0; bit < kBits; ++bit) {
      if ((words[w] >> bit) & 1) {
        indices.push_back(static_cast<u32>(w) * kBits + bit);
      }
    }
  }
  return indices;
}

std::string FormatRanges(const std::vector<u32>& indices) {
  std::string text;
  for (size_t i = 0; i < indices.size();) {
    size_t end = i;
    while (end + 1 < indices.size() && indices[end + 1] == indices[end] + 1) {
      ++end;
    }
    if (!text.empty()) {
      text += ", ";
    }
    text += indices[i] == indices[end] ? std::format("{}", indices[i])
                                       : std::format("{}-{}", indices[i], indices[end]);
    i = end + 1;
  }
  return text.empty() ? "none" : text;
}

std::string FormatPixelOutputs(u32 outputs) {
  std::string text = std::format("0x{:02X}", outputs);
  const char* names[] = {"color0", "color1", "color2", "color3", "depth"};
  for (u32 i = 0; i < 5; ++i) {
    if (outputs & (1u << i)) {
      text += std::format(" {}", names[i]);
    }
  }
  return text;
}

std::string FormatHash(u64 hash) {
  return std::format("{:016x}", hash);
}

void AppendContainerTables(const ShaderContainer& container, std::string& text) {
  text += std::format("  container: {} bytes, {} microcode words\n", container.GetSize(),
                      container.GetMicrocode().size());
  text += std::format("  constants: {}\n", container.GetConstants().size());
  for (const auto& constant : container.GetConstants()) {
    text +=
        std::format("    {} register {} count {} {}\n", GetRegisterSetName(constant.register_set),
                    constant.register_index, constant.register_count, constant.name);
  }
  text += std::format("  float literals: {}\n", container.GetFloatLiterals().size());
  for (const auto& literal : container.GetFloatLiterals()) {
    text += std::format("    register {} floats {}:", container.GetFloatLiteralRegister(literal),
                        literal.float_count);
    for (size_t i = 0; i < literal.float_count && i < literal.values.size(); ++i) {
      text +=
          std::format(" {} (0x{:08X})", std::bit_cast<float>(literal.values[i]), literal.values[i]);
    }
    text += '\n';
  }
  text += std::format("  int literals: {}\n", container.GetIntLiterals().size());
  for (const auto& literal : container.GetIntLiterals()) {
    text += std::format("    register {}:", ShaderContainer::GetIntLiteralRegister(literal));
    for (u32 value : literal.values) {
      text += std::format(" 0x{:08X}", value);
    }
    text += '\n';
  }
  text += std::format("  bool literals: {} entries, layout not verified\n",
                      container.GetBoolLiteralWordCount());
  text += std::format("  vertex elements: {}\n", container.GetVertexElements().size());
  for (const auto& element : container.GetVertexElements()) {
    text += std::format("    {} {} address {}\n", GetUsageName(element.usage), element.usage_index,
                        element.address);
  }
  text += std::format("  interpolators: {}\n", container.GetInterpolators().size());
  for (const auto& interpolator : container.GetInterpolators()) {
    text += std::format("    {} {} register {}\n", GetUsageName(interpolator.usage),
                        interpolator.usage_index, interpolator.register_index);
  }
  if (container.GetType() == ShaderContainerType::kPixel) {
    text += std::format("  pixel outputs: {}\n", FormatPixelOutputs(container.GetPixelOutputs()));
  }
}

Analysis Analyze(const ShaderContainer& container) {
  Analysis analysis;
  const auto microcode = container.GetMicrocode();
  InfoShader shader(container.GetType() == ShaderContainerType::kVertex
                        ? rex::xenos::ShaderType::kVertex
                        : rex::xenos::ShaderType::kPixel,
                    container.GetHash(), microcode.data(), microcode.size());
  rex::string::StringBuffer disassembly_buffer;
  shader.AnalyzeUcode(disassembly_buffer, std::string());
  analysis.disassembly = shader.GetUcodeDisassembly();

  FeatureTranslator translator;
  if (auto* translation = shader.GetOrCreateTranslation(0)) {
    translator.TranslateAnalyzedShader(*translation);
  }
  const MicrocodeFeatures& features = translator.GetFeatures();
  const auto& map = shader.GetConstantRegisterMap();

  std::string& text = analysis.info;
  AppendContainerTables(container, text);
  text += "  analysis:\n";

  const std::vector<u32> float_read = GetBitmapIndices(map.float_bitmap, 4);
  if (map.float_dynamic_addressing) {
    text += "    float constants read: dynamic addressing, all 256\n";
  } else {
    text += std::format("    float constants read: {}, registers {}\n", map.float_count,
                        FormatRanges(float_read));
  }
  text += std::format("    relative addressing: {}, {} operands\n",
                      features.relative_operands ? "used" : "not used", features.relative_operands);
  const std::vector<u32> bool_used = GetBitmapIndices(map.bool_bitmap, 8);
  const std::vector<u32> loop_used = GetBitmapIndices(&map.loop_bitmap, 1);
  text += std::format("    bool constants: {}\n", FormatRanges(bool_used));
  text += std::format("    loop constants: {}\n", FormatRanges(loop_used));

  const auto& textures = shader.GetTextureBindings();
  text += std::format("    texture bindings: {}\n", textures.size());
  for (const auto& binding : textures) {
    text += std::format("      fetch slot {} sampler {} dimension {}\n", binding.fetch_constant,
                        GetSamplerConstantName(container, binding.fetch_constant),
                        GetDimensionName(binding.fetch_instr.dimension));
  }
  const auto& vertex_bindings = shader.GetVertexBindings();
  text += std::format("    vertex bindings: {}\n", vertex_bindings.size());
  u32 vertex_fetch_total = 0;
  for (const auto& binding : vertex_bindings) {
    text += std::format("      fetch slot {} stride {} words\n", binding.fetch_constant,
                        binding.stride_words);
    for (const auto& attribute : binding.attributes) {
      const auto& attributes = attribute.fetch_instr.attributes;
      ++vertex_fetch_total;
      if (!attributes.has_data_format) {
        ++analysis.unbound_vertex_fetches;
        text += "        format not set\n";
      } else {
        text += std::format("        format {} offset {}\n",
                            GetVertexFormatName(attributes.data_format), attributes.offset);
      }
    }
  }
  text += std::format("    vertex fetches not bound to a declaration: {} of {}\n",
                      analysis.unbound_vertex_fetches, vertex_fetch_total);

  const auto yes_no = [](bool value) { return value ? "yes" : "no"; };
  const bool memory_export = shader.GetMemExportEMWritten() != 0;
  const bool point_size = (shader.GetWritesPointSizeEdgeFlagKillVertex() & 0b001) != 0;
  text += std::format("    mini fetch: {}\n", yes_no(features.has_mini_fetch));
  text += std::format("    memory export: {}\n", yes_no(memory_export));
  text += std::format("    kill: {}\n", yes_no(shader.DoesKillPixels()));
  text += std::format("    depth write: {}\n", yes_no(shader.IsDepthWritten()));
  text += std::format("    point size write: {}\n", yes_no(point_size));
  text += std::format("    call or return: {}\n", yes_no(features.has_call_or_return));
  text += std::format("    loops: {}\n", yes_no(features.has_loop));
  text += std::format("    predicated exec: {}\n", yes_no(features.has_predicated_exec));
  text += std::format("    predicated break: {}\n", yes_no(features.has_predicated_break));
  text += std::format("    dynamic register indexing: {}\n",
                      yes_no(shader.HasRegisterDynamicAddressing()));

  auto use = [&](Feature feature, bool value) {
    analysis.used[static_cast<size_t>(feature)] = value;
  };
  use(Feature::kFloatConstants, map.float_count != 0);
  use(Feature::kRelativeAddressing, features.relative_operands != 0);
  use(Feature::kBoolConstants, !bool_used.empty());
  use(Feature::kLoopConstants, !loop_used.empty());
  use(Feature::kTextureBindings, !textures.empty());
  use(Feature::kVertexBindings, !vertex_bindings.empty());
  use(Feature::kMiniFetch, features.has_mini_fetch);
  use(Feature::kMemoryExport, memory_export);
  use(Feature::kKill, shader.DoesKillPixels());
  use(Feature::kDepthWrite, shader.IsDepthWritten());
  use(Feature::kPointSizeWrite, point_size);
  use(Feature::kCallOrReturn, features.has_call_or_return);
  use(Feature::kLoops, features.has_loop);
  use(Feature::kPredicatedExec, features.has_predicated_exec);
  use(Feature::kPredicatedBreak, features.has_predicated_break);
  use(Feature::kDynamicRegisterIndexing, shader.HasRegisterDynamicAddressing());

  text += "  cross checks:\n";
  if (map.float_dynamic_addressing) {
    text += "    float registers read without a constant or literal: not checked\n";
  } else {
    std::vector<u32> uncovered;
    std::copy_if(float_read.begin(), float_read.end(), std::back_inserter(uncovered),
                 [&](u32 index) { return !container.CoversFloatRegister(index); });
    analysis.uncovered_float_registers = static_cast<u32>(uncovered.size());
    text += std::format("    float registers read without a constant or literal: {}{}\n",
                        uncovered.size(),
                        uncovered.empty() ? "" : ", registers " + FormatRanges(uncovered));
  }
  std::vector<u32> unmapped;
  for (u32 address : features.vertex_fetch_addresses) {
    const auto elements = container.GetVertexElements();
    const bool found = std::any_of(elements.begin(), elements.end(),
                                   [&](const auto& element) { return element.address == address; });
    if (!found) {
      unmapped.push_back(address);
    }
  }
  analysis.unmapped_vertex_fetches = static_cast<u32>(unmapped.size());
  text += std::format("    vertex fetches without a vertex element: {}{}\n", unmapped.size(),
                      unmapped.empty() ? "" : ", addresses " + FormatRanges(unmapped));
  return analysis;
}

struct Options {
  std::string path;
  std::string output;
  std::string layout;
  bool force = false;
  std::vector<std::string> include_directories;
  std::vector<std::string> targets;
  std::string dxc_directory;
  std::string emit_hlsl;
};

struct Summary {
  u32 shaders = 0;
  u32 vertex = 0;
  u32 pixel = 0;
  u32 skipped = 0;
  u32 failed = 0;
  std::array<u32, kFeatureCount> used = {};
  u32 shaders_with_uncovered_floats = 0;
  u32 uncovered_float_registers = 0;
  u32 shaders_with_unmapped_fetches = 0;
  u32 shaders_with_unbound_fetches = 0;
  u32 unbound_vertex_fetches = 0;
  u32 unmapped_vertex_fetches = 0;
};

void Print(const std::string& text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
}

[[nodiscard]] bool ReadFileBytes(const fs::path& path, std::vector<u8>& bytes) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  in.seekg(0, std::ios::end);
  const std::streamoff size = in.tellg();
  if (size < 0) {
    return false;
  }
  in.seekg(0, std::ios::beg);
  bytes.resize(static_cast<size_t>(size));
  in.read(reinterpret_cast<char*>(bytes.data()), size);
  return static_cast<bool>(in) || size == 0;
}

[[nodiscard]] bool WriteTextFile(const fs::path& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return static_cast<bool>(out);
}

void PrintSummary(const Summary& summary) {
  std::string text = "summary:\n";
  text += std::format("  shaders: {} (vertex {}, pixel {})\n", summary.shaders, summary.vertex,
                      summary.pixel);
  text += std::format("  skipped files: {}\n", summary.skipped);
  text += std::format("  failed files: {}\n", summary.failed);
  for (size_t i = 0; i < kFeatureCount; ++i) {
    text += std::format("  {}: {}\n", kFeatureNames[i], summary.used[i]);
  }
  text += std::format(
      "  float registers read without a constant or literal: {} registers in {} "
      "shaders\n",
      summary.uncovered_float_registers, summary.shaders_with_uncovered_floats);
  text += std::format("  vertex fetches without a vertex element: {} fetches in {} shaders\n",
                      summary.unmapped_vertex_fetches, summary.shaders_with_unmapped_fetches);
  text += std::format("  vertex fetches not bound to a declaration: {} fetches in {} shaders\n",
                      summary.unbound_vertex_fetches, summary.shaders_with_unbound_fetches);
  Print(text);
}

enum class Mode : u8 {
  kInfo,
  kDisasm,
  kHlsl,
  kBuild,
};

/** How many shaders one rule of the layout applied to and how many rewrites it made. */
struct RuleCount {
  /** How the summary names the rule. */
  std::string name;
  /** The table and position of the rule in the file, for an error. */
  std::string position;
  /** The sampler the rule names, or empty. */
  std::string sampler;
  /** The rule has `allow_unused` set. */
  bool allow_unused = false;
  u32 shaders = 0;
  u32 rewrites = 0;
  /** Fetches the rule left as they were because a limit was reached. */
  u32 skipped = 0;

  void Add(u32 count) {
    shaders += count ? 1 : 0;
    rewrites += count;
  }
  [[nodiscard]] bool IsUnused() const { return rewrites == 0; }
};

/** A hook of the layout and the count of its rewrites in a translation report. */
struct HookKey {
  const char* name;
  std::string rex::xenos::ShaderBindingLayout::* expression;
  u32 rex::gpu::HlslShaderTranslator::RuleReport::* count;
};

constexpr HookKey kHookKeys[] = {
    {"fetch_result_expression", &rex::xenos::ShaderBindingLayout::fetch_result_expression,
     &rex::gpu::HlslShaderTranslator::RuleReport::fetch_result_expression},
    {"color_output_expression", &rex::xenos::ShaderBindingLayout::color_output_expression,
     &rex::gpu::HlslShaderTranslator::RuleReport::color_output_expression},
    {"position_output_expression", &rex::xenos::ShaderBindingLayout::position_output_expression,
     &rex::gpu::HlslShaderTranslator::RuleReport::position_output_expression},
};

/** What the hlsl verb wrote and what it refused. */
struct HlslSummary {
  /** The shader files parsed, with the repeats of a shader counted. */
  u32 read = 0;
  /** The parsed files that hold a shader an earlier file held. */
  u32 repeated = 0;
  /** The distinct shaders written. */
  u32 written = 0;
  u32 refused = 0;
  std::map<std::string, u32> refusals;
  RuleCount fetch_offset_scale;
  bool has_fetch_offset_scale = false;
  /**
   * One entry for each hook of the layout that is not empty, in the order fetch_result_expression,
   * color_output_expression, position_output_expression.
   */
  std::vector<RuleCount> hooks;
  /** One entry for each `compare_fetch` rule of the layout. */
  std::vector<RuleCount> compare_fetch;
  /** One entry for each `literal_rule` of the layout. */
  std::vector<RuleCount> literal_rules;
  /** The sampler names of every shader the run parsed. */
  std::set<std::string> samplers;

  [[nodiscard]] u32 CountUnusedRules() const {
    u32 unused = (has_fetch_offset_scale && fetch_offset_scale.IsUnused() &&
                  !fetch_offset_scale.allow_unused)
                     ? 1
                     : 0;
    for (const auto* group : {&hooks, &compare_fetch, &literal_rules}) {
      for (const RuleCount& rule : *group) {
        unused += (rule.IsUnused() && !rule.allow_unused) ? 1 : 0;
      }
    }
    return unused;
  }

  /** The rules that name a sampler no shader of the run has, as lines of an error. */
  [[nodiscard]] std::vector<std::string> GetUnknownSamplers() const {
    std::string found;
    for (const std::string& name : samplers) {
      found += (found.empty() ? "" : ", ") + name;
    }
    if (found.empty()) {
      found = "none";
    }
    std::vector<std::string> lines;
    for (const auto* group : {&compare_fetch, &literal_rules}) {
      for (const RuleCount& rule : *group) {
        if (!rule.sampler.empty() && !samplers.count(rule.sampler)) {
          lines.push_back(std::format(
              "{}: the sampler '{}' is in no shader of the run; the samplers the run found are {}",
              rule.position, rule.sampler, found));
        }
      }
    }
    return lines;
  }
};

void PrintRuleCount(std::string& text, const RuleCount& rule) {
  text +=
      std::format("  rule {}: {} shaders, {} rewrites{}\n", rule.name, rule.shaders, rule.rewrites,
                  rule.IsUnused() ? (rule.allow_unused ? ", unused (allowed)" : ", unused") : "");
  if (rule.skipped) {
    text += std::format(
        "    {} fetches beyond the limit of {} for this rule in one shader were left as they "
        "were\n",
        rule.skipped, rex::gpu::HlslShaderTranslator::kMaxCompareTaps);
  }
}

void PrintHlslSummary(const HlslSummary& summary) {
  std::string text = "summary:\n";
  text += std::format("  files read: {}\n", summary.read);
  text += std::format("  files repeating a shader: {}\n", summary.repeated);
  text += std::format("  shaders written: {}\n", summary.written);
  text += std::format("  shaders refused: {}\n", summary.refused);
  for (const auto& [feature, count] : summary.refusals) {
    text += std::format("    {}: {}\n", feature, count);
  }
  if (summary.has_fetch_offset_scale) {
    PrintRuleCount(text, summary.fetch_offset_scale);
  }
  for (const RuleCount& rule : summary.hooks) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.compare_fetch) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.literal_rules) {
    PrintRuleCount(text, rule);
  }
  Print(text);
}

[[nodiscard]] rex::Result<void> Run(Mode mode, const Options& options,
                                    ShaderBuildReport* build_report = nullptr) {
  const fs::path root(options.path);
  const bool is_folder = fs::is_directory(root);

  std::vector<fs::path> files;
  if (is_folder) {
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
      if (entry.is_regular_file()) {
        files.push_back(entry.path());
      }
    }
    std::sort(files.begin(), files.end());
  } else {
    files.push_back(root);
  }

  const bool translates = mode == Mode::kHlsl || mode == Mode::kBuild;
  const bool writes_hlsl =
      mode == Mode::kHlsl || (mode == Mode::kBuild && !options.emit_hlsl.empty());
  const fs::path hlsl_folder =
      mode == Mode::kHlsl ? fs::path(options.output) : fs::path(options.emit_hlsl);
  const fs::path output(options.output);
  if (mode == Mode::kDisasm && !options.output.empty()) {
    std::error_code error;
    fs::create_directories(is_folder ? output : output.parent_path(), error);
  }

  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  HlslSummary hlsl_summary;
  BuildInput build_input;
  if (mode == Mode::kBuild) {
    auto targets = ParseShaderTargets(options.targets);
    if (!targets) {
      return rex::Err<void>(targets.error());
    }
    build_input.targets = std::move(*targets);
    for (const std::string& directory : options.include_directories) {
      build_input.include_directories.emplace_back(directory);
    }
    build_input.dxc_directory = options.dxc_directory;
    build_input.work_directory = output;
  }
  if ((translates || mode == Mode::kInfo) && !options.layout.empty()) {
    auto loaded = LoadShaderBindingLayout(options.layout);
    if (!loaded) {
      return rex::Err<void>(loaded.error());
    }
    layout = std::move(*loaded);
  }
  if (translates) {
    hlsl_summary.has_fetch_offset_scale = !layout.fetch_offset_scale.empty();
    hlsl_summary.fetch_offset_scale.name = "fetch_offset_scale";
    hlsl_summary.fetch_offset_scale.allow_unused = layout.fetch_offset_scale_allow_unused;
    for (const HookKey& hook : kHookKeys) {
      if (!(layout.*hook.expression).empty()) {
        hlsl_summary.hooks.emplace_back().name = hook.name;
      }
    }
    for (size_t i = 0; i < layout.compare_fetch.size(); ++i) {
      RuleCount& rule = hlsl_summary.compare_fetch.emplace_back();
      rule.position = std::format("[[compare_fetch]] number {}", i + 1);
      rule.name = std::format("{} ({})", rule.position, layout.compare_fetch[i].sampler);
      rule.sampler = layout.compare_fetch[i].sampler;
      rule.allow_unused = layout.compare_fetch[i].allow_unused;
    }
    for (size_t i = 0; i < layout.literal_rules.size(); ++i) {
      const rex::xenos::LiteralRule& literal = layout.literal_rules[i];
      RuleCount& rule = hlsl_summary.literal_rules.emplace_back();
      rule.position = std::format("[[literal_rule]] number {}", i + 1);
      std::string match;
      if (literal.has_equals) {
        match = std::format("equals 0x{:08X}", literal.equals);
      } else {
        match = "near";
        for (size_t k = 0; k < literal.anchors.size(); ++k) {
          match += std::format("{} {}", k ? "," : "", literal.anchors[k]);
        }
        match += std::format(" within {}", literal.within);
      }
      if (!literal.when_sampler.empty()) {
        match += ", sampler " + literal.when_sampler;
      }
      rule.name = std::format("{} ({})", rule.position, match);
      rule.sampler = literal.when_sampler;
      rule.allow_unused = literal.allow_unused;
    }
    std::error_code error;
    fs::create_directories(output, error);
    if (error) {
      return rex::Err<void>(rex::ErrorCategory::kIO, std::format("the folder {} cannot be created",
                                                                 output.generic_string()));
    }
    if (writes_hlsl) {
      fs::create_directories(hlsl_folder, error);
      if (error) {
        return rex::Err<void>(
            rex::ErrorCategory::kIO,
            std::format("the folder {} cannot be created", hlsl_folder.generic_string()));
      }
    }
    const fs::path header_path = hlsl_folder / std::string(rex::xenos::kReferenceShaderHeaderName);
    if (writes_hlsl &&
        !WriteTextFile(header_path, std::string(rex::xenos::GetReferenceShaderHeader()))) {
      return rex::Err<void>(
          rex::ErrorCategory::kIO,
          std::format("the header cannot be written to {}", header_path.generic_string()));
    }
    build_input.layout = layout;
  }

  Summary summary;
  ShaderInputs inputs;
  for (const fs::path& file : files) {
    const std::string display =
        is_folder ? fs::relative(file, root).generic_string() : file.filename().generic_string();
    std::vector<u8> bytes;
    if (!ReadFileBytes(file, bytes)) {
      Print(std::format("failed {}: the file cannot be read\n", display));
      ++summary.failed;
      continue;
    }
    if (!ShaderContainer::HasContainerFlags(bytes)) {
      if (is_folder) {
        ++summary.skipped;
      } else {
        Print(std::format("failed {}: the file is not a shader container\n", display));
        ++summary.failed;
      }
      continue;
    }
    auto parsed = ShaderContainer::Parse(bytes);
    if (!parsed) {
      Print(std::format("failed {}: {}\n", display, parsed.error().message));
      ++summary.failed;
      continue;
    }
    const ShaderContainer& container = *parsed;
    const std::string hash = FormatHash(container.GetHash());
    if (translates) {
      for (const auto& constant : container.GetConstants()) {
        if (constant.register_set == ConstantRegisterSet::kSampler) {
          hlsl_summary.samplers.insert(std::string(constant.name));
        }
      }
      rex::gpu::HlslShaderTranslator::RuleReport report;
      auto text = rex::gpu::HlslShaderTranslator::Translate(container, layout, &report);
      ++hlsl_summary.read;
      auto added = inputs.Add(container.GetHash(), display,
                              text ? *text : "refused: " + text.error().message);
      if (!added) {
        Print(std::format("failed {}: {}\n", display, added.error().message));
        ++summary.failed;
        continue;
      }
      if (!*added) {
        ++hlsl_summary.repeated;
        continue;
      }
      if (!text) {
        Print(std::format("refused {} {}: {}\n", hash, display, text.error().message));
        ++hlsl_summary.refused;
        ++hlsl_summary.refusals[text.error().message];
      } else if (writes_hlsl && !WriteTextFile(hlsl_folder / (hash + ".hlsl"), *text)) {
        Print(std::format("failed {}: the shader cannot be written to {}\n", display,
                          (hlsl_folder / (hash + ".hlsl")).generic_string()));
        ++summary.failed;
      } else {
        if (mode == Mode::kBuild) {
          build_input.shaders.push_back(
              {container.GetHash(), hash, container.GetType(), report.spec_mask, std::move(*text)});
        }
        ++hlsl_summary.written;
        hlsl_summary.fetch_offset_scale.Add(report.fetch_offset_scale);
        size_t next_hook = 0;
        for (const HookKey& hook : kHookKeys) {
          if (!(layout.*hook.expression).empty()) {
            hlsl_summary.hooks[next_hook++].Add(report.*hook.count);
          }
        }
        for (size_t i = 0; i < hlsl_summary.compare_fetch.size(); ++i) {
          hlsl_summary.compare_fetch[i].Add(report.compare_fetch[i]);
          hlsl_summary.compare_fetch[i].skipped += report.compare_fetch_skipped[i];
        }
        for (size_t i = 0; i < hlsl_summary.literal_rules.size(); ++i) {
          hlsl_summary.literal_rules[i].Add(report.literal_rule[i]);
        }
      }
      continue;
    }
    const Analysis analysis = Analyze(container);
    std::string mask_line;
    if (mode == Mode::kInfo) {
      rex::gpu::HlslShaderTranslator::RuleReport report;
      auto text = rex::gpu::HlslShaderTranslator::Translate(container, layout, &report);
      mask_line = text ? std::format("specialization mask: 0x{:X}\n", report.spec_mask)
                       : std::format("specialization mask: unknown, {}\n", text.error().message);
    }

    ++summary.shaders;
    ++(container.GetType() == ShaderContainerType::kVertex ? summary.vertex : summary.pixel);
    for (size_t i = 0; i < kFeatureCount; ++i) {
      summary.used[i] += analysis.used[i] ? 1 : 0;
    }
    summary.uncovered_float_registers += analysis.uncovered_float_registers;
    summary.shaders_with_uncovered_floats += analysis.uncovered_float_registers ? 1 : 0;
    summary.unbound_vertex_fetches += analysis.unbound_vertex_fetches;
    summary.shaders_with_unbound_fetches += analysis.unbound_vertex_fetches ? 1 : 0;
    summary.unmapped_vertex_fetches += analysis.unmapped_vertex_fetches;
    summary.shaders_with_unmapped_fetches += analysis.unmapped_vertex_fetches ? 1 : 0;

    if (mode == Mode::kInfo) {
      Print(std::format("shader {} {} {}\n{}", hash,
                        container.GetType() == ShaderContainerType::kVertex ? "vertex" : "pixel",
                        display, analysis.info + mask_line));
    } else if (options.output.empty()) {
      Print(std::format("// shader {} {}\n{}\n", hash, display, analysis.disassembly));
    } else {
      const fs::path target = is_folder ? output / (hash + ".txt") : output;
      if (!WriteTextFile(target, analysis.disassembly)) {
        Print(std::format("failed {}: the disassembly cannot be written to {}\n", display,
                          target.generic_string()));
        ++summary.failed;
      }
    }
  }

  if (mode == Mode::kInfo && is_folder) {
    PrintSummary(summary);
  }
  if (translates) {
    PrintHlslSummary(hlsl_summary);
  }
  u32 compile_failures = 0;
  if (mode == Mode::kBuild) {
    BuildOutput build_output;
    auto built = CompileShaders(build_input, build_output);
    if (!built) {
      return rex::Err<void>(built.error());
    }
    std::string text = "compile:\n";
    text += std::format("  dxc: {}\n  dxc path: {}\n", build_output.dxc_version,
                        build_output.dxc_path.generic_string());
    std::string target_names;
    for (ShaderTarget target : build_input.targets) {
      target_names += (target_names.empty() ? "" : ", ");
      target_names += GetShaderTargetName(target);
    }
    text += std::format("  targets: {}\n", target_names);
    text += std::format("  shaders compiled: {} of {}\n", build_output.shaders.size(),
                        build_input.shaders.size());
    std::vector<const BuildShader*> by_hash;
    by_hash.reserve(build_input.shaders.size());
    for (const BuildShader& shader : build_input.shaders) {
      by_hash.push_back(&shader);
    }
    std::sort(by_hash.begin(), by_hash.end(),
              [](const BuildShader* a, const BuildShader* b) { return a->hash < b->hash; });
    for (const BuildShader* shader : by_hash) {
      text += std::format("  shader {} {}: specialization mask 0x{:X}\n", shader->name,
                          shader->type == ShaderContainerType::kVertex ? "vertex" : "pixel",
                          shader->spec_mask);
    }
    for (const std::string& failure : build_output.failures) {
      text += std::format("error: {}\n", failure);
    }
    Print(text);
    if (build_report) {
      build_report->dxc_version = build_output.dxc_version;
      build_report->includes = build_output.includes;
    }
    compile_failures = static_cast<u32>(build_output.failures.size());
    std::error_code error;
    fs::create_directories(output, error);
    if (!compile_failures) {
      const rex::Result<ShaderCacheFiles> cache =
          RenderShaderCache(build_output.shaders, build_input.targets);
      if (!cache) {
        return rex::Err<void>(cache.error());
      }
      // An object file of a target that was not built is written empty, so no stale objects stay.
      const std::pair<fs::path, std::string_view> writes[] = {
          {output / kShaderCacheDXILFileName,
           {reinterpret_cast<const char*>(cache->dxil.data()), cache->dxil.size()}},
          {output / kShaderCacheSPIRVFileName,
           {reinterpret_cast<const char*>(cache->spirv.data()), cache->spirv.size()}},
          {output / kShaderCacheFileName, cache->source},
      };
      for (const auto& [path, bytes] : writes) {
        if (!WriteTextFile(path, std::string(bytes))) {
          return rex::Err<void>(
              rex::ErrorCategory::kIO,
              std::format("the shader cache cannot be written to {}", path.generic_string()));
        }
      }
    }
  }
  if (summary.failed || hlsl_summary.refused) {
    return rex::Err<void>(rex::ErrorCategory::kFormat,
                          std::format("{} of {} files failed or were refused",
                                      summary.failed + hlsl_summary.refused, files.size()));
  }
  if (translates) {
    const std::vector<std::string> unknown = hlsl_summary.GetUnknownSamplers();
    if (!unknown.empty()) {
      std::string text;
      for (const std::string& line : unknown) {
        text += std::format("error: {}\n", line);
      }
      Print(text);
      return rex::Err<void>(
          rex::ErrorCategory::kConfig,
          std::format("{} layout rules name a sampler no shader has", unknown.size()));
    }
  }
  if (const u32 unused = hlsl_summary.CountUnusedRules()) {
    return rex::Err<void>(
        rex::ErrorCategory::kConfig,
        std::format("{} layout rules matched nothing in the run; check their names, or set "
                    "allow_unused on a rule that is meant to match nothing here",
                    unused));
  }
  if (compile_failures) {
    return rex::Err<void>(
        rex::ErrorCategory::kFormat,
        std::format("{} shaders failed to compile for a target", compile_failures));
  }
  return {};
}

}  // namespace

rex::Result<void> BuildShaderCache(const ShaderBuildJob& job, ShaderBuildReport& report) {
  Options options;
  options.path = job.input.generic_string();
  options.output = job.output.generic_string();
  options.layout = job.layout.generic_string();
  for (const fs::path& directory : job.include_directories) {
    options.include_directories.push_back(directory.generic_string());
  }
  options.targets = job.targets;
  options.dxc_directory = job.dxc_directory.generic_string();
  return Run(Mode::kBuild, options, &report);
}

void RegisterShadergen(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending) {
  (void)ctx;
  auto* shadergen =
      parent.add_subcommand("shadergen", "Inspect and translate compiled shader files")
          ->fallthrough();
  shadergen->require_subcommand(1);

  auto info_options = std::make_shared<Options>();
  auto* info = shadergen
                   ->add_subcommand("info",
                                    "Print what the compiled shaders in a file or folder "
                                    "hold and what their microcode uses")
                   ->fallthrough();
  info->add_option("path", info_options->path, "A shader file or a folder searched recursively")
      ->required()
      ->check(CLI::ExistingPath);
  info->add_option("--layout", info_options->layout,
                   "A TOML file that lists where the shader finds its inputs. It decides the "
                   "specialization mask each shader reads. Without it the reference layout is used")
      ->check(CLI::ExistingFile)
      ->type_name("FILE");
  info->callback([info_options, &pending]() {
    pending = [info_options]() { return Run(Mode::kInfo, *info_options); };
  });

  auto disasm_options = std::make_shared<Options>();
  auto* disasm = shadergen
                     ->add_subcommand("disasm",
                                      "Print the microcode disassembly of the compiled shaders in "
                                      "a file or folder")
                     ->fallthrough();
  disasm->add_option("path", disasm_options->path, "A shader file or a folder searched recursively")
      ->required()
      ->check(CLI::ExistingPath);
  disasm
      ->add_option("--output", disasm_options->output,
                   "Write the disassembly here. A file receives one shader and a folder receives "
                   "one text file per shader named by hash")
      ->type_name("PATH");
  disasm->callback([disasm_options, &pending]() {
    pending = [disasm_options]() { return Run(Mode::kDisasm, *disasm_options); };
  });

  auto layout_options = std::make_shared<Options>();
  auto* layout_command =
      shadergen
          ->add_subcommand("layout",
                           "Write a commented shader layout file that holds every key at its "
                           "reference value")
          ->fallthrough();
  layout_command
      ->add_option("--output", layout_options->output,
                   "The layout file to write. An existing file is an error without --force")
      ->required()
      ->type_name("FILE");
  layout_command->add_flag("--force", layout_options->force, "Overwrite the file if it exists");
  layout_command->callback([layout_options, &pending]() {
    pending = [layout_options]() {
      return WriteShaderBindingLayoutTemplate(layout_options->output, layout_options->force);
    };
  });

  auto hlsl_options = std::make_shared<Options>();
  auto* hlsl =
      shadergen
          ->add_subcommand("hlsl", "Translate the compiled shaders in a file or folder to HLSL")
          ->fallthrough();
  hlsl->add_option("path", hlsl_options->path, "A shader file or a folder searched recursively")
      ->required()
      ->check(CLI::ExistingPath);
  hlsl->add_option("--output", hlsl_options->output,
                   "The folder that receives one .hlsl file per shader named by hash, and the "
                   "reference header")
      ->required()
      ->type_name("FOLDER");
  hlsl->add_option("--layout", hlsl_options->layout,
                   "A TOML file that names where the shader finds its inputs. Without it the "
                   "reference layout is used")
      ->check(CLI::ExistingFile)
      ->type_name("FILE");
  hlsl->callback([hlsl_options, &pending]() {
    pending = [hlsl_options]() { return Run(Mode::kHlsl, *hlsl_options); };
  });

  auto build_options = std::make_shared<Options>();
  auto* build =
      shadergen
          ->add_subcommand("build",
                           "Translate the compiled shaders in a file or folder to HLSL and compile "
                           "them with DXC")
          ->fallthrough();
  build->add_option("path", build_options->path, "A shader file or a folder searched recursively")
      ->required()
      ->check(CLI::ExistingPath);
  build
      ->add_option("--output", build_options->output,
                   "The folder that receives shader_cache.cpp, shader_cache_dxil.bin, "
                   "shader_cache_spirv.bin and shared_constants.h")
      ->required()
      ->type_name("FOLDER");
  build
      ->add_option("--emit-hlsl", build_options->emit_hlsl,
                   "Keep the .hlsl files, rexglue_shader.hlsli and shared_constants.hlsli in this "
                   "folder")
      ->type_name("FOLDER");
  build
      ->add_option("--layout", build_options->layout,
                   "A TOML file that lists where the shader finds its inputs and how DXC is "
                   "called. Without it the reference layout is used")
      ->check(CLI::ExistingFile)
      ->type_name("FILE");
  build
      ->add_option("--include-directory", build_options->include_directories,
                   "A folder DXC searches for #include files. Repeat the option for more folders")
      ->type_name("DIR");
  build
      ->add_option("--target", build_options->targets,
                   "A target to compile for: dxil or spirv. Repeat the option for both. Without it "
                   "both are built")
      ->type_name("TARGET");
  build
      ->add_option("--dxc-directory", build_options->dxc_directory,
                   "The folder searched first for the dxc executable")
      ->type_name("DIR");
  build->callback([build_options, &pending]() {
    pending = [build_options]() { return Run(Mode::kBuild, *build_options); };
  });
}

}  // namespace rexglue::cli
