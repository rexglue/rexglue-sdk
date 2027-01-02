#include "shadergen/shadergen_run.h"

#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/xex.h>
#include <rex/kernel/types/xex.h>
#include <rex/memory/endian.h>
#include <rex/string/text.h>

#include "codegen/file_io.h"
#include "shadergen/hlsl_translator.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/shadergen_build.h"
#include "shadergen/shadergen_cache.h"
#include "shadergen/shadergen_layout.h"
#include "shadergen/shadergen_shared.h"
#include "xenos/shader/shader.h"
#include "xenos/shader/shader_container.h"
#include "xenos/shader/translator.h"

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;
using rex::i32;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::codegen::PathToGenericUTF8;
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

std::string GetVertexFormatText(rex::xenos::VertexFormat format) {
  const std::string_view name = rex::xenos::GetVertexFormatName(format);
  return name.empty() ? std::format("unknown {}", static_cast<u32>(format)) : std::string(name);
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
  text += std::format("  bool literals: {}\n", container.GetBoolLiterals().size());
  for (const auto& literal : container.GetBoolLiterals()) {
    text += std::format("    offset {}:", literal.register_index);
    for (const auto& word : literal.words) {
      text += std::format(" and 0x{:08X} or 0x{:08X}", word.mask, word.value);
    }
    text += '\n';
  }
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
  shader.AnalyzeUcode(disassembly_buffer, std::string(), true);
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
                            GetVertexFormatText(attributes.data_format), attributes.offset);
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

/** True when the bytes start with the magic of an XEX1 or XEX2 file. */
bool HasXEXMagic(std::span<const u8> bytes) {
  if (bytes.size() < 4) {
    return false;
  }
  const std::string_view magic(reinterpret_cast<const char*>(bytes.data()), 4);
  return magic == "XEX1" || magic == "XEX2";
}

/** The largest XEX image a run decodes, the size of the guest address range that holds images. */
constexpr size_t kMaxXEXImageSize = 0x20000000;

/**
 * Decodes the image of a XEX that is not a patch, with the size checks of the XEX loader.
 *
 * @param xex The parsed XEX.
 * @param file The whole file the XEX was parsed from.
 * @return The bytes of the image, or the error of a header or of the decode.
 */
[[nodiscard]] rex::Result<std::vector<u8>> DecodeXEXImage(rex::filesystem::IXEXImage& xex,
                                                          std::span<const u8> file) {
  const auto* format =
      xex.GetOptHeader<rex::kernel::XEXOptFileFormatInfo>(rex::kernel::kXEXHeaderFileFormatInfo);
  if (!format) {
    return rex::Err<std::vector<u8>>(rex::ErrorCategory::kFormat, "XEX has no file format header");
  }
  const size_t image_size = xex.GetImageSize();
  const size_t decoded_size =
      static_cast<u16>(format->compression_type) == rex::kernel::kXEXCompressionNone
          ? file.size() - xex.GetHeaderBytes().size()
          : image_size;
  if (image_size > kMaxXEXImageSize || decoded_size > kMaxXEXImageSize) {
    return rex::Err<std::vector<u8>>(
        rex::ErrorCategory::kFormat,
        std::format("the XEX image of {} bytes is too large", std::max(image_size, decoded_size)));
  }
  std::vector<u8> image(decoded_size);
  if (auto decoded = xex.Decode(file, image); !decoded) {
    return rex::Err<std::vector<u8>>(decoded.error());
  }
  image.resize(std::min(decoded_size, image_size));
  return image;
}

/** The data of an input file that a run searches for shaders. */
struct ShaderData {
  std::vector<u8> bytes;
  /** The address of the first byte, 0 for a file that is not a XEX. */
  u32 base = 0;
};

/**
 * Reads an input file. The data of a XEX is its decoded image, and a XEX patch has none.
 *
 * @param path The file to read.
 * @return The data, or the reason the file cannot be read.
 */
[[nodiscard]] rex::Result<ShaderData> ReadShaderData(const fs::path& path) {
  ShaderData data;
  if (!ReadFileBytes(path, data.bytes)) {
    return rex::Err<ShaderData>(rex::ErrorCategory::kIO, "the file cannot be read");
  }
  if (!HasXEXMagic(data.bytes)) {
    return data;
  }
  rex::filesystem::IFileSystemFactory* factory = REX_FILESYSTEM_FACTORY();
  if (!factory) {
    return rex::Err<ShaderData>(rex::ErrorCategory::kModule,
                                "the file system module is not running");
  }
  auto xex = factory->ParseXEX(data.bytes);
  if (!xex) {
    return rex::Err<ShaderData>(xex.error());
  }
  if ((*xex)->IsPatch()) {
    return ShaderData{};
  }
  auto image = DecodeXEXImage(**xex, data.bytes);
  if (!image) {
    return rex::Err<ShaderData>(image.error());
  }
  const u32 base = (*xex)
                       ->GetOptHeaderValue(rex::kernel::kXEXHeaderImageBaseAddress)
                       .value_or((*xex)->GetSecurity().load_address);
  return ShaderData{std::move(*image), base};
}

/** A shader container in the data of an input file. */
struct FoundShader {
  size_t offset = 0;
  /** Views the data the shader was found in. */
  ShaderContainer container;
};

/** A place that holds the container magic and no shader. */
struct RejectedPlace {
  size_t offset = 0;
  std::string reason;
};

/**
 * Finds the shader containers in the data of a file at 4 byte alignment.
 *
 * @param bytes The data to search.
 * @param rejected Receives the places that hold the container magic and no shader.
 * @return The shaders in the order of the data.
 */
std::vector<FoundShader> FindShaders(std::span<const u8> bytes,
                                     std::vector<RejectedPlace>& rejected) {
  constexpr size_t kShaderOffsetAt = 0x18;
  std::vector<FoundShader> shaders;
  size_t offset = 0;
  while (offset + sizeof(u32) <= bytes.size()) {
    const std::span<const u8> rest = bytes.subspan(offset);
    if (!ShaderContainer::HasContainerFlags(rest)) {
      offset += 4;
      continue;
    }
    auto parsed = ShaderContainer::Parse(rest);
    if (!parsed || parsed->GetMicrocode().empty() ||
        rex::memory::load_and_swap<u32>(rest.data() + kShaderOffsetAt) == 0) {
      rejected.push_back({offset, parsed ? "it holds no microcode" : parsed.error().message});
      offset += 4;
      continue;
    }
    const size_t size = (size_t{parsed->GetSize()} + 3) & ~size_t{3};
    shaders.push_back({offset, std::move(*parsed)});
    offset += size;
  }
  return shaders;
}

[[nodiscard]] bool WriteTextFile(const fs::path& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.close();
  return static_cast<bool>(out);
}

void PrintSummary(const Summary& summary, const ShaderRunPrinter& print) {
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
  print(text);
}

/** The hash of a shader, with the name the layout file gives it. */
std::string GetShaderLabel(const rex::xenos::ShaderBindingLayout& layout, u64 hash) {
  const auto name = layout.shader_names.find(hash);
  return name == layout.shader_names.end() ? FormatHash(hash)
                                           : std::format("{} ({})", FormatHash(hash), name->second);
}

/** The literals of a rule as the layout file writes them, such as c7.xy. */
std::string FormatLiterals(const std::vector<rex::xenos::LiteralComponent>& literals) {
  std::string text;
  for (size_t i = 0; i < literals.size(); ++i) {
    if (i == 0 || literals[i].register_index != literals[i - 1].register_index) {
      text += std::format("{}c{}.", i ? ", " : "", literals[i].register_index);
    }
    text += "xyzw"[literals[i].component & 3];
  }
  return text;
}

/** How many shaders one rule of the layout applied to and how many rewrites it made. */
struct RuleCount {
  /** How the summary names the rule. */
  std::string name;
  /** The table and position of the rule in the file, for an error. */
  std::string position;
  /** The container hashes the rule lists. */
  std::vector<u64> listed;
  /** The rule has `allow_unused` set. */
  bool allow_unused = false;
  u32 shaders = 0;
  u32 rewrites = 0;
  /** Fetches the rule left as they were because a limit was reached. */
  u32 skipped = 0;
  /** Fetches of a texture class that has no function for them. */
  u32 without_function = 0;
  /** Fetches of a texture class past the limit of their slot. */
  u32 over_limit = 0;

  void Add(u32 count) {
    shaders += count ? 1 : 0;
    rewrites += count;
  }
  [[nodiscard]] bool IsUnused() const {
    return rewrites == 0 && without_function == 0 && over_limit == 0;
  }
};

/** What the hlsl verb wrote and what it refused. */
struct HLSLSummary {
  /** The shaders parsed, with the repeats of a shader counted. */
  u32 read = 0;
  /** The parsed shaders that an earlier one of the run held. */
  u32 repeated = 0;
  /** The distinct shaders written. */
  u32 written = 0;
  u32 refused = 0;
  std::map<std::string, u32> refusals;
  /** One entry for each `compare_fetch` rule of the layout. */
  std::vector<RuleCount> compare_fetch;
  /** One entry for each `literal_rule` of the layout. */
  std::vector<RuleCount> literal_rules;
  /** One entry for each `exact_texture` of the layout. */
  std::vector<RuleCount> exact_textures;
  /** One entry for each `fetch_constant_texture` of the layout. */
  std::vector<RuleCount> fetch_constant_textures;
  /** One entry for each `value_texture` of the layout. */
  std::vector<RuleCount> value_textures;
  /** One entry for each `texture_class` of the layout. */
  std::vector<RuleCount> texture_classes;
  /** The hashes of every shader the run parsed. */
  std::set<u64> hashes;
  /** The vertex elements of every shader the run parsed, by hash, as keys from GetElementKey. */
  std::map<u64, std::set<u32>> vertex_elements;
  /** The lines of the errors one shader caused in a rule, in the order the run found them. */
  std::vector<std::string> shader_errors;

  /** Lines of an error for each rule without `allow_unused` that rewrote nothing in the run. */
  [[nodiscard]] std::vector<std::string> GetUnusedRules() const {
    std::vector<std::string> lines;
    for (const auto* group : {&compare_fetch, &literal_rules, &exact_textures,
                              &fetch_constant_textures, &value_textures, &texture_classes}) {
      for (const RuleCount& rule : *group) {
        if (rule.IsUnused() && !rule.allow_unused) {
          lines.push_back(std::format(
              "{}: the rule rewrote nothing in the run; check its keys, or set allow_unused on a "
              "rule that is meant to match nothing here",
              rule.position));
        }
      }
    }
    return lines;
  }

  /** The listed hashes of rules without `allow_unused` that no shader of the run has, as lines of
   * an error. */
  [[nodiscard]] std::vector<std::string> GetUnknownShaders(
      const rex::xenos::ShaderBindingLayout& layout) const {
    std::vector<std::string> lines;
    for (const auto* group : {&compare_fetch, &literal_rules, &exact_textures,
                              &fetch_constant_textures, &value_textures, &texture_classes}) {
      for (const RuleCount& rule : *group) {
        if (rule.allow_unused) {
          continue;
        }
        for (const u64 hash : rule.listed) {
          if (!hashes.count(hash)) {
            lines.push_back(std::format("{}: the shader {} is in no file of the run", rule.position,
                                        GetShaderLabel(layout, hash)));
          }
        }
      }
    }
    return lines;
  }
};

/** Adds the count of each rule of an array of rules that select texture reads. */
template <typename Rule>
void AddTextureRuleCounts(std::vector<RuleCount>& counts, std::string_view key,
                          const std::vector<Rule>& rules) {
  for (size_t i = 0; i < rules.size(); ++i) {
    RuleCount& count = counts.emplace_back();
    count.position = std::format("[[{}]] number {}", key, i + 1);
    count.name = count.position;
    count.listed = rules[i].shaders;
    count.allow_unused = rules[i].allow_unused;
  }
}

/** True when the rule lists the shader of the container. */
bool ListsShader(const RuleCount& rule, const ShaderContainer& container) {
  return std::find(rule.listed.begin(), rule.listed.end(), container.GetHash()) !=
         rule.listed.end();
}

/** The key of a vertex element or vertex input in a set. */
u32 GetElementKey(ShaderUsage usage, u32 usage_index) {
  return (static_cast<u32>(usage) << 8) | usage_index;
}

/**
 * Checks the vertex input tables of the layout against the vertex elements of the run.
 *
 * @param summary The shaders the run parsed.
 * @param layout The layout of the run.
 * @param is_whole_run True when the run reads a folder or a file with several shaders. Only such a
 * run checks that the run holds the shader of each override and that a shader fetches each entry of
 * a declared `vertex_input` table.
 * @return Lines of an error, one for each problem.
 */
std::vector<std::string> GetVertexInputErrors(const HLSLSummary& summary,
                                              const rex::xenos::ShaderBindingLayout& layout,
                                              bool is_whole_run) {
  std::vector<std::string> lines;
  const auto name = [](const rex::xenos::VertexInputBinding& input) {
    return std::format("{}{}", GetUsageName(input.usage), input.usage_index);
  };
  for (size_t i = 0; i < layout.vertex_input_overrides.size(); ++i) {
    const rex::xenos::VertexInputOverride& entry = layout.vertex_input_overrides[i];
    const std::string position = std::format("[[vertex_input_override]] number {}", i + 1);
    const auto shader = summary.vertex_elements.find(entry.shader_hash);
    if (shader == summary.vertex_elements.end()) {
      if (!is_whole_run) {
        continue;
      }
      lines.push_back(std::format("{}: the shader {} is in no file of the run", position,
                                  GetShaderLabel(layout, entry.shader_hash)));
      continue;
    }
    for (const rex::xenos::VertexInputBinding& input : entry.inputs) {
      if (!shader->second.count(GetElementKey(input.usage, input.usage_index))) {
        lines.push_back(std::format("{}: the shader {} never fetches the input {}", position,
                                    GetShaderLabel(layout, entry.shader_hash), name(input)));
      }
    }
  }
  if (is_whole_run && layout.declares_vertex_inputs) {
    for (size_t i = 0; i < layout.vertex_inputs.size(); ++i) {
      const rex::xenos::VertexInputBinding& input = layout.vertex_inputs[i];
      const u32 key = GetElementKey(input.usage, input.usage_index);
      const bool fetched =
          std::any_of(summary.vertex_elements.begin(), summary.vertex_elements.end(),
                      [key](const auto& shader) { return shader.second.count(key) != 0; });
      if (!fetched) {
        lines.push_back(std::format("[[vertex_input]] number {}: no shader of the run fetches {}",
                                    i + 1, name(input)));
      }
    }
  }
  return lines;
}

void PrintRuleCount(std::string& text, const RuleCount& rule) {
  text +=
      std::format("  rule {}: {} shaders, {} rewrites{}\n", rule.name, rule.shaders, rule.rewrites,
                  rule.IsUnused() ? (rule.allow_unused ? ", unused (allowed)" : ", unused") : "");
  if (rule.skipped) {
    text += std::format(
        "    {} fetches beyond the limit of {} for this rule in one shader were left as they "
        "were\n",
        rule.skipped, rex::gpu::HLSLShaderTranslator::kMaxCompareTaps);
  }
  if (rule.without_function) {
    text += std::format("    {} fetches have no function for this class\n", rule.without_function);
  }
  if (rule.over_limit) {
    text += std::format("    {} fetches are past the texture_class_limit of their slot\n",
                        rule.over_limit);
  }
}

void PrintHLSLSummary(const HLSLSummary& summary, const ShaderRunPrinter& print) {
  std::string text = "summary:\n";
  text += std::format("  shaders read: {}\n", summary.read);
  text += std::format("  repeated shaders: {}\n", summary.repeated);
  text += std::format("  shaders written: {}\n", summary.written);
  text += std::format("  shaders refused: {}\n", summary.refused);
  for (const auto& [feature, count] : summary.refusals) {
    text += std::format("    {}: {}\n", feature, count);
  }
  for (const RuleCount& rule : summary.compare_fetch) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.literal_rules) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.exact_textures) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.fetch_constant_textures) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.value_textures) {
    PrintRuleCount(text, rule);
  }
  for (const RuleCount& rule : summary.texture_classes) {
    PrintRuleCount(text, rule);
  }
  print(text);
}

}  // namespace

rex::Result<void> RunShadergen(ShaderRunMode mode, const ShaderRunOptions& options,
                               const ShaderRunPrinter& print, ShaderBuildReport* build_report) {
  const fs::path root = rex::string::to_path(options.path);
  const bool is_folder = fs::is_directory(root);
  bool is_whole_run = is_folder;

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

  const bool translates = mode == ShaderRunMode::kHLSL || mode == ShaderRunMode::kBuild;
  const bool writes_hlsl =
      mode == ShaderRunMode::kHLSL || (mode == ShaderRunMode::kBuild && !options.emit_hlsl.empty());
  const fs::path hlsl_folder =
      rex::string::to_path(mode == ShaderRunMode::kHLSL ? options.output : options.emit_hlsl);
  const fs::path output = rex::string::to_path(options.output);

  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  HLSLSummary hlsl_summary;
  BuildInput build_input;
  if (mode == ShaderRunMode::kBuild) {
    auto targets = ParseShaderTargets(options.targets);
    if (!targets) {
      return rex::Err<void>(targets.error());
    }
    build_input.targets = std::move(*targets);
    if (options.skip_metal) {
      std::erase(build_input.targets, ShaderTarget::kMetal);
    }
    for (const std::string& directory : options.include_directories) {
      build_input.include_directories.push_back(rex::string::to_path(directory));
    }
    build_input.dxc_directory = rex::string::to_path(options.dxc_directory);
    build_input.work_directory = output;
  }
  if (translates && !options.layout.empty()) {
    auto loaded =
        LoadShaderBindingLayout(rex::string::to_path(options.layout), options.has_xd3d_driver);
    if (!loaded) {
      return rex::Err<void>(loaded.error());
    }
    layout = std::move(*loaded);
  } else if (options.has_xd3d_driver) {
    layout = rex::xenos::MakeXD3DLayout();
  }
  if (layout.geometry_shaders && std::ranges::contains(build_input.targets, ShaderTarget::kMetal)) {
    return rex::Err<void>(rex::ErrorCategory::kConfig,
                          "a layout with base = \"xd3d\" does not support the metal target");
  }
  if (translates) {
    for (size_t i = 0; i < layout.compare_fetch.size(); ++i) {
      RuleCount& rule = hlsl_summary.compare_fetch.emplace_back();
      rule.position = std::format("[[compare_fetch]] number {}", i + 1);
      rule.name =
          std::format("{} (register r{})", rule.position, layout.compare_fetch[i].register_index);
      rule.listed = layout.compare_fetch[i].shaders;
      rule.allow_unused = layout.compare_fetch[i].allow_unused;
    }
    for (size_t i = 0; i < layout.literal_rules.size(); ++i) {
      const rex::xenos::LiteralRule& literal = layout.literal_rules[i];
      RuleCount& rule = hlsl_summary.literal_rules.emplace_back();
      rule.position = std::format("[[literal_rule]] number {}", i + 1);
      rule.name = std::format("{} ({})", rule.position, FormatLiterals(literal.literals));
      rule.listed = literal.shaders;
      rule.allow_unused = literal.allow_unused;
    }
    AddTextureRuleCounts(hlsl_summary.exact_textures, "exact_texture", layout.exact_texture_rules);
    AddTextureRuleCounts(hlsl_summary.fetch_constant_textures, "fetch_constant_texture",
                         layout.fetch_constant_texture_rules);
    AddTextureRuleCounts(hlsl_summary.value_textures, "value_texture", layout.value_texture_rules);
    for (size_t i = 0; i < layout.texture_classes.size(); ++i) {
      const rex::xenos::TextureClassRule& texture_class = layout.texture_classes[i];
      RuleCount& rule = hlsl_summary.texture_classes.emplace_back();
      rule.position = std::format("[[texture_class]] number {}", i + 1);
      const std::array<u32, 6>& words = texture_class.words;
      rule.name = std::format("{} (words {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})", rule.position,
                              words[0], words[1], words[2], words[3], words[4], words[5]);
      rule.listed = texture_class.shaders;
      rule.allow_unused = texture_class.allow_unused;
    }
    std::error_code error;
    fs::create_directories(output, error);
    if (error) {
      return rex::Err<void>(rex::ErrorCategory::kIO, std::format("the folder {} cannot be created",
                                                                 PathToGenericUTF8(output)));
    }
    if (writes_hlsl) {
      fs::create_directories(hlsl_folder, error);
      if (error) {
        return rex::Err<void>(
            rex::ErrorCategory::kIO,
            std::format("the folder {} cannot be created", PathToGenericUTF8(hlsl_folder)));
      }
    }
    if (writes_hlsl) {
      for (const rex::xenos::ReferenceShaderFile& file : rex::xenos::GetReferenceShaderFiles()) {
        const fs::path header_path = hlsl_folder / std::string(file.name);
        if (!WriteTextFile(header_path, std::string(file.text))) {
          return rex::Err<void>(
              rex::ErrorCategory::kIO,
              std::format("the header cannot be written to {}", PathToGenericUTF8(header_path)));
        }
      }
      auto shared = RenderSharedConstantsShader(layout);
      if (!shared) {
        return rex::Err<void>(shared.error());
      }
      const fs::path shared_path =
          hlsl_folder / std::string(rex::xenos::kSharedConstantsShaderName);
      if (!WriteTextFile(shared_path, *shared)) {
        return rex::Err<void>(rex::ErrorCategory::kIO,
                              std::format("the shared constants cannot be written to {}",
                                          PathToGenericUTF8(shared_path)));
      }
    }
    build_input.layout = layout;
  }

  Summary summary;
  ShaderInputs inputs;
  const auto run_shader = [&](const ShaderContainer& container, const std::string& display) {
    const std::string hash = FormatHash(container.GetHash());
    const std::string label = GetShaderLabel(layout, container.GetHash());
    if (translates) {
      hlsl_summary.hashes.insert(container.GetHash());
      for (const auto& element : container.GetVertexElements()) {
        hlsl_summary.vertex_elements[container.GetHash()].insert(
            GetElementKey(element.usage, element.usage_index));
      }
      rex::gpu::HLSLShaderTranslator::RuleReport report;
      auto text = rex::gpu::HLSLShaderTranslator::Translate(container, layout, &report);
      ++hlsl_summary.read;
      auto added = inputs.Add(container.GetHash(), display,
                              text ? text->text : "refused: " + text.error().message);
      if (!added) {
        print(std::format("failed {}: {}\n", display, added.error().message));
        ++summary.failed;
        return;
      }
      if (!*added) {
        ++hlsl_summary.repeated;
        return;
      }
      if (!text) {
        print(std::format("warning: refused {} {}: {}\n", hash, display, text.error().message));
        ++hlsl_summary.refused;
        ++hlsl_summary.refusals[text.error().message];
      } else if (writes_hlsl && !WriteTextFile(hlsl_folder / (hash + ".hlsl"), text->text)) {
        print(std::format("failed {}: the shader cannot be written to {}\n", display,
                          PathToGenericUTF8(hlsl_folder / (hash + ".hlsl"))));
        ++summary.failed;
      } else {
        if (mode == ShaderRunMode::kBuild) {
          build_input.shaders.push_back({.hash = container.GetHash(),
                                         .name = hash,
                                         .type = container.GetType(),
                                         .text = std::move(text->text),
                                         .vertex_buffer_inputs = text->vertex_buffer_inputs,
                                         .alpha_test_variants = text->alpha_test_variants,
                                         .fetch_constant_textures = text->fetch_constant_textures,
                                         .cube_textures = text->cube_textures});
        }
        ++hlsl_summary.written;
        for (size_t i = 0; i < hlsl_summary.compare_fetch.size(); ++i) {
          RuleCount& rule = hlsl_summary.compare_fetch[i];
          rule.Add(report.compare_fetch[i]);
          rule.skipped += report.compare_fetch_skipped[i];
          if (report.compare_fetch_skipped[i]) {
            hlsl_summary.shader_errors.push_back(std::format(
                "{}: the shader {} has {} fetches beyond the limit of {} for one rule in one "
                "shader",
                rule.position, label, report.compare_fetch_skipped[i],
                rex::gpu::HLSLShaderTranslator::kMaxCompareTaps));
          }
          if (!report.compare_fetch[i] && !rule.allow_unused && ListsShader(rule, container)) {
            hlsl_summary.shader_errors.push_back(
                std::format("{}: the rule rewrote nothing in the shader {}", rule.position, label));
          }
        }
        for (size_t i = 0; i < hlsl_summary.literal_rules.size(); ++i) {
          RuleCount& rule = hlsl_summary.literal_rules[i];
          rule.Add(static_cast<u32>(report.literal_rule[i].size()));
          if (rule.allow_unused || !ListsShader(rule, container)) {
            continue;
          }
          std::vector<rex::xenos::LiteralComponent> unused = layout.literal_rules[i].literals;
          std::erase_if(unused, [&](const rex::xenos::LiteralComponent& literal) {
            return report.literal_rule[i].contains(literal.register_index * 4 + literal.component);
          });
          if (!unused.empty()) {
            hlsl_summary.shader_errors.push_back(
                std::format("{}: the rule rewrote no literal {} in the shader {}", rule.position,
                            FormatLiterals(unused), label));
          }
        }
        const auto count_texture_rules = [&](std::vector<RuleCount>& rules,
                                             const std::vector<u32>& counts,
                                             std::string_view missing) {
          for (size_t i = 0; i < rules.size(); ++i) {
            RuleCount& rule = rules[i];
            rule.Add(counts[i]);
            if (!counts[i] && !rule.allow_unused && ListsShader(rule, container)) {
              hlsl_summary.shader_errors.push_back(
                  std::format("{}: the shader {} {}", rule.position, label, missing));
            }
          }
        };
        constexpr std::string_view kNoRead = "reads no texture from a slot of the rule";
        count_texture_rules(hlsl_summary.exact_textures, report.exact_texture, kNoRead);
        count_texture_rules(hlsl_summary.fetch_constant_textures, report.fetch_constant_texture,
                            kNoRead);
        count_texture_rules(hlsl_summary.value_textures, report.value_texture,
                            "scales no fetch from a slot of the rule");
        for (size_t i = 0; i < hlsl_summary.texture_classes.size(); ++i) {
          RuleCount& rule = hlsl_summary.texture_classes[i];
          const u32 without_function = report.texture_class_without_function[i];
          const u32 over_limit = report.texture_class_over_limit[i];
          rule.Add(report.texture_class[i]);
          rule.without_function += without_function;
          rule.over_limit += over_limit;
          if (!report.texture_class[i] && !without_function && !over_limit && !rule.allow_unused &&
              ListsShader(rule, container)) {
            hlsl_summary.shader_errors.push_back(
                std::format("{}: the shader {} fetches no 2D texture from a slot of the class",
                            rule.position, label));
          }
        }
      }
      return;
    }
    const Analysis analysis = Analyze(container);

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

    if (mode == ShaderRunMode::kInfo) {
      print(std::format("shader {} {} {}\n{}", hash,
                        container.GetType() == ShaderContainerType::kVertex ? "vertex" : "pixel",
                        display, analysis.info));
    } else if (options.output.empty()) {
      print(std::format("// shader {} {}\n{}\n", hash, display, analysis.disassembly));
    } else {
      const fs::path target = is_whole_run ? output / (hash + ".txt") : output;
      std::error_code error;
      fs::create_directories(target.parent_path(), error);
      if (!WriteTextFile(target, analysis.disassembly)) {
        print(std::format("failed {}: the disassembly cannot be written to {}\n", display,
                          PathToGenericUTF8(target)));
        ++summary.failed;
      }
    }
  };

  for (const fs::path& file : files) {
    const std::string display = is_folder ? PathToGenericUTF8(fs::relative(file, root))
                                          : PathToGenericUTF8(file.filename());
    const auto data = ReadShaderData(file);
    if (!data) {
      print(std::format("failed {}: {}\n", display, data.error().message));
      ++summary.failed;
      continue;
    }
    const auto get_place = [&](size_t offset) {
      return std::format("{}@0x{:08X}", display, data->base + offset);
    };
    std::vector<RejectedPlace> rejected;
    const std::vector<FoundShader> shaders = FindShaders(data->bytes, rejected);
    for (const RejectedPlace& place : rejected) {
      print(std::format("warning: {} starts as a shader does and cannot be read: {}\n",
                        get_place(place.offset), place.reason));
    }
    if (shaders.empty()) {
      if (is_folder) {
        ++summary.skipped;
      } else {
        print(std::format("failed {}: the file holds no shader\n", display));
        ++summary.failed;
      }
      continue;
    }
    if (shaders.size() > 1) {
      is_whole_run = true;
      print(std::format("{}: {} shaders\n", display, shaders.size()));
    }
    const bool is_shader_file = shaders.size() == 1 && shaders.front().offset == 0;
    for (const FoundShader& shader : shaders) {
      run_shader(shader.container, is_shader_file ? display : get_place(shader.offset));
    }
  }

  if (mode == ShaderRunMode::kInfo && is_whole_run) {
    PrintSummary(summary, print);
  }
  if (translates) {
    PrintHLSLSummary(hlsl_summary, print);
  }
  std::vector<std::string> problems;
  if (translates) {
    problems = hlsl_summary.shader_errors;
    const auto append = [&problems](const std::vector<std::string>& lines) {
      problems.insert(problems.end(), lines.begin(), lines.end());
    };
    if (is_whole_run) {
      append(hlsl_summary.GetUnknownShaders(layout));
      append(hlsl_summary.GetUnusedRules());
    }
    append(GetVertexInputErrors(hlsl_summary, layout, is_whole_run));
    if (!problems.empty()) {
      std::string text;
      for (const std::string& line : problems) {
        text += std::format("error: {}\n", line);
      }
      print(text);
    }
  }
  if (summary.failed) {
    return rex::Err<void>(rex::ErrorCategory::kFormat,
                          std::format("{} files or shaders failed", summary.failed));
  }
  if (!problems.empty()) {
    return rex::Err<void>(rex::ErrorCategory::kConfig,
                          std::format("{} problems with the rules of the layout", problems.size()));
  }
  if (mode != ShaderRunMode::kBuild) {
    return {};
  }

  if (build_input.layout.geometry_shaders) {
    using rex::xenos::GeometryShaderType;
    struct GeometryShader {
      GeometryShaderType type;
      u64 hash;
      const char* name;
    };
    constexpr GeometryShader kGeometryShaders[] = {
        {GeometryShaderType::kPoint, rex::xenos::kPointGeometryShaderHash, "point_geometry"},
        {GeometryShaderType::kRectangle, rex::xenos::kRectangleGeometryShaderHash,
         "rectangle_geometry"},
        {GeometryShaderType::kClipPlane, rex::xenos::kClipPlaneGeometryShaderHash,
         "clip_plane_geometry"},
        {GeometryShaderType::kClipPlaneLine, rex::xenos::kClipPlaneLineGeometryShaderHash,
         "clip_plane_line_geometry"},
        {GeometryShaderType::kClipPlanePoint, rex::xenos::kClipPlanePointGeometryShaderHash,
         "clip_plane_point_geometry"},
    };
    for (const GeometryShader& geometry : kGeometryShaders) {
      BuildShader& shader = build_input.shaders.emplace_back();
      shader.hash = geometry.hash;
      shader.name = geometry.name;
      shader.text = rex::xenos::RenderGeometryShader(build_input.layout, geometry.type);
      shader.is_geometry_shader = true;
    }
  }

  BuildOutput build_output;
  auto built = CompileShaders(build_input, build_output);
  if (!built) {
    return rex::Err<void>(built.error());
  }
  std::string text = "compile:\n";
  if (!build_output.dxc_path.empty()) {
    text += std::format("  dxc: {}\n  dxc path: {}\n", build_output.dxc_version,
                        PathToGenericUTF8(build_output.dxc_path));
  }
  if (!build_output.metal_path.empty()) {
    text += std::format("  metal: {}\n  metal path: {}\n", build_output.metal_version,
                        PathToGenericUTF8(build_output.metal_path));
  }
  std::string target_names;
  for (ShaderTarget target : build_input.targets) {
    target_names += (target_names.empty() ? "" : ", ");
    target_names += GetShaderTargetName(target);
  }
  text += std::format("  targets: {}\n", target_names);
  text += std::format("  shaders compiled: {} of {}\n", build_output.shaders.size(),
                      build_input.shaders.size());
  const auto variants = static_cast<size_t>(
      std::ranges::count_if(build_output.shaders, [](const CompiledShader& shader) {
        return !shader.dxil_no_alpha_test.empty() || !shader.spirv_no_alpha_test.empty() ||
               !shader.metal_no_alpha_test.empty();
      }));
  text += std::format("  objects per target: {}\n", build_output.shaders.size() + variants);
  if (build_input.layout.alpha_test_variants) {
    text += std::format("  shaders with and without the alpha test: {}\n", variants);
  }
  std::vector<const BuildShader*> by_hash;
  by_hash.reserve(build_input.shaders.size());
  for (const BuildShader& shader : build_input.shaders) {
    by_hash.push_back(&shader);
  }
  std::sort(by_hash.begin(), by_hash.end(),
            [](const BuildShader* a, const BuildShader* b) { return a->hash < b->hash; });
  for (const BuildShader* shader : by_hash) {
    const char* stage = shader->type == ShaderContainerType::kVertex ? "vertex" : "pixel";
    text += std::format("  shader {} {}\n", shader->name,
                        shader->is_geometry_shader ? "geometry" : stage);
  }
  for (const std::string& failure : build_output.failures) {
    text += std::format("error: {}\n", failure);
  }
  print(text);
  if (build_report) {
    build_report->dxc_version = build_output.dxc_version;
    build_report->metal_version = build_output.metal_version;
    build_report->includes = build_output.includes;
  }
  if (!build_output.failures.empty()) {
    return rex::Err<void>(rex::ErrorCategory::kFormat, std::format("{} objects failed to compile",
                                                                   build_output.failures.size()));
  }

  const rex::Result<ShaderCacheFiles> cache =
      RenderShaderCache(build_output.shaders, build_input.targets, &layout);
  if (!cache) {
    return rex::Err<void>(cache.error());
  }
  auto shared_header = RenderSharedConstantsHeader(layout);
  if (!shared_header) {
    return rex::Err<void>(shared_header.error());
  }
  std::error_code error;
  fs::create_directories(output, error);
  // An object file of a target that was not built is written empty, so no stale objects stay.
  const std::pair<fs::path, std::string_view> writes[] = {
      {output / kShaderCacheDXILFileName,
       {reinterpret_cast<const char*>(cache->dxil.data()), cache->dxil.size()}},
      {output / kShaderCacheSPIRVFileName,
       {reinterpret_cast<const char*>(cache->spirv.data()), cache->spirv.size()}},
      {output / kShaderCacheMetalFileName,
       {reinterpret_cast<const char*>(cache->metal.data()), cache->metal.size()}},
      {output / kShaderCacheFileName, cache->source},
      {output / kSharedConstantsHeaderFileName, *shared_header},
  };
  for (const auto& [path, bytes] : writes) {
    if (!WriteTextFile(path, std::string(bytes))) {
      return rex::Err<void>(
          rex::ErrorCategory::kIO,
          std::format("the shader cache cannot be written to {}", PathToGenericUTF8(path)));
    }
  }
  return {};
}

}  // namespace rexglue::cli
