/**
 * @file        tests/unit/gpu/hlsl_metal_run.h
 * @brief       Compiles the shadergen files with the Metal compiler and draws with the libraries on
 *              the Metal device of the machine
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <charconv>
#include <chrono>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "gpu/xenos/texture_border_color.h"
#include "hlsl_device_run.h"
#include "shadergen/metal_tool.h"
#include "shadergen/shadergen_build.h"

namespace rex::test {

/** The first four bytes of a Metal library. */
inline constexpr std::string_view kMetalLibraryMagic = "MTLB";

/** @return True when the bytes start as a Metal library. */
inline bool IsMetalLibrary(std::span<const rex::u8> bytes) {
  return bytes.size() > kMetalLibraryMagic.size() &&
         std::memcmp(bytes.data(), kMetalLibraryMagic.data(), kMetalLibraryMagic.size()) == 0;
}

/** One parameter of the main function of a shader that a test wrote as HLSL. */
struct MetalStageParameter {
  std::string type;
  std::string name;
  std::string semantic;
  bool is_output = false;
  bool is_flat = false;
  /** The number of `[[vk::location]]`, or -1. */
  int location = -1;
};

/**
 * Gives a shader that a test wrote as HLSL the form the Metal compiler reads. The text becomes
 * members of the struct of the reference header, the main function takes its parameters without
 * semantics, and a vertex or fragment function with every heap follows it. A text that has the
 * function of the layout already is returned as it is.
 *
 * @param text The text of the shader file.
 * @param type The stage.
 * @param layout The layout with the function names and the buffer indexes.
 * @return The text for the Metal compiler.
 */
inline std::string MakeMetalStageText(const std::string& text, rex::xenos::ShaderContainerType type,
                                      const rex::xenos::ShaderBindingLayout& layout) {
  const rex::xenos::MetalBindings& metal = layout.metal;
  if (text.find(metal.entry + "(") != std::string::npos) {
    return text;
  }
  const bool is_vertex = type == rex::xenos::ShaderContainerType::kVertex;
  size_t open = std::string::npos;
  size_t start = std::string::npos;
  std::string result_type;
  for (const std::string_view candidate : {"void", "float4"}) {
    const size_t at = text.find(std::string("\n") + std::string(candidate) + " main(");
    if (at != std::string::npos) {
      start = at + 1;
      open = at + candidate.size() + 6;
      result_type = candidate;
      break;
    }
  }
  REQUIRE(open != std::string::npos);
  size_t close = open + 1;
  for (int depth = 1; depth != 0; ++close) {
    REQUIRE(close < text.size());
    depth += text[close] == '(' ? 1 : text[close] == ')' ? -1 : 0;
  }
  // The end of the declaration, after the semantic of a result.
  const size_t body = text.find('{', close);
  REQUIRE(body != std::string::npos);

  const auto trim = [](std::string_view value) {
    const size_t first = value.find_first_not_of(" \t\r\n");
    const size_t last = value.find_last_not_of(" \t\r\n");
    return first == std::string_view::npos ? std::string()
                                           : std::string(value.substr(first, last + 1 - first));
  };
  std::vector<MetalStageParameter> parameters;
  size_t first = open + 1;
  int depth = 0;
  for (size_t i = open + 1; i < close; ++i) {
    depth += text[i] == '(' ? 1 : text[i] == ')' ? -1 : 0;
    if ((text[i] != ',' || depth != 0) && i + 1 != close) {
      continue;
    }
    std::string declaration = trim(std::string_view(text).substr(first, i - first));
    first = i + 1;
    if (declaration.empty()) {
      continue;
    }
    MetalStageParameter& parameter = parameters.emplace_back();
    constexpr std::string_view kLocation = "[[vk::location(";
    if (declaration.starts_with(kLocation)) {
      const size_t end = declaration.find(")]]");
      REQUIRE(end != std::string::npos);
      std::from_chars(declaration.data() + kLocation.size(), declaration.data() + end,
                      parameter.location);
      declaration = trim(std::string_view(declaration).substr(end + 3));
    }
    const size_t colon = declaration.find(':');
    REQUIRE(colon != std::string::npos);
    parameter.semantic = trim(std::string_view(declaration).substr(colon + 1));
    std::vector<std::string> words;
    for (size_t at = 0; at < colon;) {
      const size_t word = declaration.find_first_not_of(" \t\r\n", at);
      if (word >= colon) {
        break;
      }
      at = std::min(declaration.find_first_of(" \t\r\n", word), colon);
      words.push_back(declaration.substr(word, at - word));
    }
    REQUIRE(words.size() >= 2);
    parameter.name = words.back();
    parameter.type = words[words.size() - 2];
    for (size_t word = 0; word + 2 < words.size(); ++word) {
      parameter.is_output |= words[word] == "out";
      parameter.is_flat |= words[word] == "nointerpolation";
    }
  }
  std::string result_semantic;
  if (result_type != "void") {
    const size_t colon = text.find(':', close);
    REQUIRE(colon < body);
    result_semantic = trim(std::string_view(text).substr(colon + 1, body - colon - 1));
  }

  // The attribute of a semantic, or empty for a value that is a parameter of the function.
  const auto get_attribute = [&](const MetalStageParameter& parameter) -> std::string {
    const std::string& semantic = parameter.semantic;
    if (semantic == "SV_Position") {
      return "position";
    }
    if (semantic == "SV_VertexID") {
      return "vertex_id";
    }
    if (semantic.starts_with("SV_Target")) {
      return std::format("color({})", semantic.substr(9));
    }
    if (is_vertex && !parameter.is_output) {
      REQUIRE(parameter.location >= 0);
      return std::format("attribute({})", parameter.location);
    }
    return std::format("user({}){}", semantic, parameter.is_flat && !is_vertex ? ", flat" : "");
  };

  std::string out = is_vertex ? "#define REX_VERTEX_SHADER\n" : "#define REX_PIXEL_SHADER\n";
  out +=
      "#include \"rexglue_shader_arithmetic.hlsli\"\n"
      "#define NonUniformResourceIndex(index) (index)\n"
      "#define SamplerState sampler\n";
  out += text.substr(0, start);
  out += result_type + " main(";
  for (size_t i = 0; i < parameters.size(); ++i) {
    const MetalStageParameter& parameter = parameters[i];
    out += std::format(
        "{}{} {}", i ? ", " : "",
        parameter.is_output ? std::format("REX_OUT({})", parameter.type) : parameter.type,
        parameter.name);
  }
  out += ")\n";
  out += text.substr(body);

  std::string inputs;
  std::string outputs;
  std::string function_parameters;
  std::string arguments;
  for (const MetalStageParameter& parameter : parameters) {
    const std::string attribute = get_attribute(parameter);
    const std::string member =
        std::format("\t{} {} [[{}]];\n", parameter.type, parameter.name, attribute);
    arguments += arguments.empty() ? "" : ", ";
    if (parameter.is_output) {
      outputs += member;
      arguments += "output." + parameter.name;
    } else if (attribute == "vertex_id") {
      function_parameters += std::format("{} {} [[vertex_id]], ", parameter.type, parameter.name);
      arguments += parameter.name;
    } else {
      inputs += member;
      arguments += "input." + parameter.name;
    }
  }
  if (!result_semantic.empty()) {
    MetalStageParameter result;
    result.semantic = result_semantic;
    result.is_output = true;
    outputs += std::format("\t{} result [[{}]];\n", result_type, get_attribute(result));
  }
  out += "\n};\n";
  if (!inputs.empty()) {
    out += "struct testInput\n{\n" + inputs + "};\n";
    function_parameters = "testInput input [[stage_in]], " + function_parameters;
  }
  out += "struct testOutput\n{\n" + outputs + "};\n";
  if (is_vertex && !metal.point_entry.empty()) {
    out += "struct testPointOutput\n{\n" + outputs + "\tfloat pointSize [[point_size]];\n};\n";
  }
  function_parameters +=
      std::format("constant PushConstants& pushConstants [[buffer({})]]", metal.address_buffer);
  std::string assignments = "\tprogram.g_PushConstants = pushConstants;\n";
  const auto add_heap = [&](std::string_view heap_type, std::string_view name,
                            std::string_view member, rex::u32 buffer) {
    function_parameters +=
        std::format(", const device {}& {} [[buffer({})]]", heap_type, name, buffer);
    assignments += std::format("\tprogram.{}.buffer = &{};\n", member, name);
  };
  add_heap("rexTexture2DHeapBuffer", "texture2DHeap", "g_Texture2DDescriptorHeap",
           metal.texture_2d_heap);
  add_heap("rexTexture3DHeapBuffer", "texture3DHeap", "g_Texture3DDescriptorHeap",
           metal.texture_3d_heap);
  add_heap("rexTextureCubeHeapBuffer", "textureCubeHeap", "g_TextureCubeDescriptorHeap",
           metal.texture_cube_heap);
  add_heap("rexTexture2DArrayHeapBuffer", "texture2DArrayHeap", "g_Texture2DArrayDescriptorHeap",
           metal.texture_2d_array_heap);
  add_heap("rexSamplerHeapBuffer", "samplerHeap", "g_SamplerDescriptorHeap", metal.sampler_heap);
  add_heap("rexExactTexture2DHeapBuffer", "exactTexture2DHeap", "g_ExactTexture2DDescriptorHeap",
           metal.exact_texture_2d_heap);
  add_heap("rexExactTexture3DHeapBuffer", "exactTexture3DHeap", "g_ExactTexture3DDescriptorHeap",
           metal.exact_texture_3d_heap);
  add_heap("rexExactTexture2DArrayHeapBuffer", "exactTextureCubeHeap",
           "g_ExactTextureCubeDescriptorHeap", metal.exact_texture_cube_heap);
  add_heap("rexExactTexture2DArrayHeapBuffer", "exactTexture2DArrayHeap",
           "g_ExactTexture2DArrayDescriptorHeap", metal.exact_texture_2d_array_heap);
  const std::string call = result_semantic.empty()
                               ? std::format("\tprogram.main({});\n", arguments)
                               : std::format("\toutput.result = program.main({});\n", arguments);
  const auto add_function = [&](std::string_view name, std::string_view output_type,
                                std::string_view last) {
    out += std::format(
        "{} {} {}({})\n{{\n\trexProgram program;\n{}\t{} output;\n{}{}"
        "\treturn output;\n}}\n",
        is_vertex ? "vertex" : "fragment", output_type, name, function_parameters, assignments,
        output_type, call, last);
  };
  add_function(metal.entry, "testOutput", "");
  if (is_vertex && !metal.point_entry.empty()) {
    add_function(metal.point_entry, "testPointOutput", "\toutput.pointSize = 1.0;\n");
  }
  return out;
}

/** The name of the vertex function that MakeMetalCaptureText adds. */
inline constexpr std::string_view kMetalCaptureEntry = "testCapture";

/** @return The lowest buffer index that no value of the layout takes, for the captured values. */
inline rex::u32 GetMetalCaptureBuffer(const rex::xenos::ShaderBindingLayout& layout) {
  const rex::xenos::MetalBindings& metal = layout.metal;
  const rex::u32 taken[] = {metal.address_buffer,          metal.texture_2d_heap,
                            metal.texture_3d_heap,         metal.texture_cube_heap,
                            metal.texture_2d_array_heap,   metal.sampler_heap,
                            metal.exact_texture_2d_heap,   metal.exact_texture_3d_heap,
                            metal.exact_texture_cube_heap, metal.exact_texture_2d_array_heap};
  rex::u32 index = 0;
  while (std::ranges::find(taken, index) != std::end(taken)) {
    ++index;
  }
  return index;
}

/** @return The values of one captured vertex: the position, every interpolator, the point size. */
inline rex::u32 GetMetalCaptureValueCount(const rex::xenos::ShaderBindingLayout& layout) {
  return static_cast<rex::u32>(layout.interpolators.size()) + 2;
}

/**
 * Adds a vertex function that stores what the point function of a vertex shader returns. It is the
 * point function with one more buffer and no result. The buffer takes four words for each value of
 * each vertex at the vertex index: the position, every interpolator in layout order and the point
 * size.
 *
 * @param text The Metal text of a vertex shader.
 * @param layout The layout with the function names, the interpolators and the buffer indexes.
 * @return The text with the function, or the text as it is when it has no point function or its
 *     point function lacks a value of the layout.
 */
inline std::string MakeMetalCaptureText(const std::string& text,
                                        const rex::xenos::ShaderBindingLayout& layout) {
  const rex::xenos::MetalBindings& metal = layout.metal;
  if (metal.point_entry.empty()) {
    return text;
  }
  const std::string name = " " + metal.point_entry + "(";
  const size_t name_at = text.find(name);
  if (name_at == std::string::npos) {
    return text;
  }
  constexpr std::string_view kStage = "vertex ";
  const size_t line = text.rfind('\n', name_at) + 1;
  REQUIRE(text.compare(line, kStage.size(), kStage) == 0);
  const std::string output_type = text.substr(line + kStage.size(), name_at - line - kStage.size());
  constexpr std::string_view kEnd = "\treturn output;\n}";
  const size_t end = text.find(kEnd, name_at);
  REQUIRE(end != std::string::npos);
  const std::string rest = text.substr(name_at + name.size(), end - name_at - name.size());

  std::string index_name = "testVertexIndex";
  std::string index_parameter = "uint testVertexIndex [[vertex_id]], ";
  constexpr std::string_view kIndex = " [[vertex_id]]";
  if (const size_t index_at = rest.find(kIndex); index_at != std::string::npos) {
    const size_t first = rest.find_last_of(" \t\n(", index_at - 1) + 1;
    index_name = rest.substr(first, index_at - first);
    index_parameter.clear();
  }

  const std::string struct_head = "struct " + output_type + "\n{\n";
  const size_t struct_at = text.find(struct_head);
  REQUIRE(struct_at != std::string::npos);
  const size_t struct_end = text.find("};", struct_at);
  REQUIRE(struct_end != std::string::npos);
  const rex::u32 value_count = GetMetalCaptureValueCount(layout);
  std::string stores;
  std::vector<bool> is_stored(value_count);
  for (size_t at = struct_at + struct_head.size(); at < struct_end;) {
    const size_t line_end = text.find('\n', at);
    const std::string_view member = std::string_view(text).substr(at, line_end - at);
    at = line_end + 1;
    const size_t attribute_at = member.find(" [[");
    const size_t type_at = member.find_first_not_of(" \t");
    if (attribute_at == std::string_view::npos || type_at == std::string_view::npos) {
      continue;
    }
    const size_t type_end = member.find(' ', type_at);
    const std::string_view type = member.substr(type_at, type_end - type_at);
    const std::string_view member_name = member.substr(type_end + 1, attribute_at - type_end - 1);
    const std::string_view attribute = member.substr(attribute_at + 3);
    rex::u32 value = value_count;
    if (attribute.starts_with("position")) {
      value = 0;
    } else if (attribute.starts_with("point_size")) {
      value = value_count - 1;
    } else {
      for (rex::u32 i = 0; i < layout.interpolators.size(); ++i) {
        std::string_view semantic;
        std::string_view stem;
        REQUIRE(rex::xenos::GetUsageNames(layout.interpolators[i].usage, semantic, stem));
        if (attribute.starts_with(
                std::format("user({}{})", semantic, layout.interpolators[i].usage_index))) {
          value = 1 + i;
        }
      }
    }
    if (value == value_count) {
      continue;
    }
    static constexpr std::string_view kTypes[] = {"float", "float2", "float3", "float4"};
    const auto found = std::ranges::find(kTypes, type);
    REQUIRE(found != std::end(kTypes));
    const size_t width = static_cast<size_t>(found - std::begin(kTypes)) + 1;
    std::string words = std::format(
        "as_type<{}>(output.{})", width == 1 ? "uint" : std::format("uint{}", width), member_name);
    if (width != 4) {
      words = std::format("uint4({}{})", words,
                          std::string_view(", 0u, 0u, 0u").substr(0, 4 * (4 - width)));
    }
    stores +=
        std::format("\ttestValues[{} * {}u + {}u] = {};\n", index_name, value_count, value, words);
    is_stored[value] = true;
  }
  if (std::ranges::find(is_stored, false) != is_stored.end()) {
    return text;
  }
  return std::format("{}\nvertex void {}(device uint4* testValues [[buffer({})]], {}{}{}}}\n", text,
                     kMetalCaptureEntry, GetMetalCaptureBuffer(layout), index_parameter, rest,
                     stores);
}

/**
 * Compiles shader text with the Metal compiler of the machine, in a temporary folder that holds the
 * reference header, the shared constant include of a layout and the stage constant include. A
 * machine without the compiler skips the test. It has the interface of the dxc compiler of the
 * other devices.
 */
class HLSLMetalCompiler {
 public:
  /** @param layout The layout of every shader the object compiles. It must outlive the object. */
  explicit HLSLMetalCompiler(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {
    auto tool = rexglue::cli::FindMetal(layout.metal_compile.sdk);
    if (!tool) {
      SKIP(tool.error().message);
    }
    tool_ = std::move(*tool);
    rex::test::WriteReferenceShaderFiles(folder_.path);
    auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
    REQUIRE(shared);
    WriteText(folder_.path / rex::xenos::kSharedConstantsShaderName, *shared);
    WriteText(folder_.path / kStageConstantsShaderName, kStageConstantsShader);
  }

  /**
   * Compiles one shader with the arguments a build of the layout uses. A shader that a test wrote
   * as HLSL gets its Metal form first, and a vertex shader gets the function that RunVertices
   * draws with. An object format other than a Metal library comes from dxc,
   * and a machine without dxc skips the test.
   *
   * @param text The text of the shader file.
   * @param type The stage.
   * @param target The object format.
   * @param more_arguments Arguments after the ones of the build.
   * @return The object. A failed compile fails the test with the text and the diagnostics.
   */
  std::vector<rex::u8> Compile(
      const std::string& text, rex::xenos::ShaderContainerType type,
      rexglue::cli::ShaderTarget target = rexglue::cli::ShaderTarget::kMetal,
      const std::vector<std::string>& more_arguments = {}) {
    if (target != rexglue::cli::ShaderTarget::kMetal) {
      return GetDxcCompiler().Compile(text, type, target, more_arguments);
    }
    std::string metal_text = MakeMetalStageText(text, type, layout_);
    if (type == rex::xenos::ShaderContainerType::kVertex) {
      metal_text = MakeMetalCaptureText(metal_text, layout_);
    }
    const std::string name = std::format("shader{}", count_++);
    rexglue::cli::MetalRequest request;
    request.source = folder_.path / (name + ".hlsl");
    WriteText(request.source, metal_text);
    request.arguments = rexglue::cli::MakeCompileArguments(
        layout_, rexglue::cli::ShaderTarget::kMetal, type, {folder_.path});
    request.arguments.insert(request.arguments.end(), more_arguments.begin(), more_arguments.end());
    request.object = folder_.path / (name + ".air");
    request.library = folder_.path / (name + ".metallib");
    request.dependencies = folder_.path / (name + ".d");
    rexglue::cli::MetalOutput output =
        rexglue::cli::RunMetal(tool_, request, std::chrono::minutes(5));
    diagnostics_ = output.diagnostics;
    if (!output.ok) {
      FAIL("the Metal compiler failed, " << output.diagnostics << "\n" << metal_text);
    }
    return std::move(output.library);
  }

  /** Compiles one shader to DXIL with dxc and returns its text form. */
  std::string Disassemble(const std::string& text, rex::xenos::ShaderContainerType type) {
    return GetDxcCompiler().Disassemble(text, type);
  }

  /** @return What the compiler printed for the last Metal compile. */
  const std::string& GetDiagnostics() const { return diagnostics_; }

 private:
  /** @return The dxc compiler of the layout. A machine without dxc skips the test. */
  HLSLDxcCompiler& GetDxcCompiler() {
    if (!dxc_) {
      auto tool = rexglue::cli::FindDxc({});
      if (!tool) {
        SKIP("this part of the test reads an object of dxc, " << tool.error().message);
      }
      dxc_.emplace(layout_);
    }
    return *dxc_;
  }

  const rex::xenos::ShaderBindingLayout& layout_;
  TempFolder folder_;
  rexglue::cli::MetalTool tool_;
  std::optional<HLSLDxcCompiler> dxc_;
  std::string diagnostics_;
  rex::u32 count_ = 0;
};

/** One vertex buffer of a Metal run and the attribute that reads it. */
struct MetalVertexStream {
  /** The attribute index, which is the location of the vertex input in the layout. */
  rex::u32 location = 0;
  /** The MTLVertexFormat value of the attribute. */
  rex::u32 format = 0;
  rex::u32 stride = 16;
  std::span<const rex::u8> bytes;
};

/** One buffer that a vertex shader reads by its address. */
struct MetalAddressedBuffer {
  std::span<const rex::u32> words;
  /** The byte offset of the address from the start of the buffer. */
  rex::u32 offset = 0;
  /** The byte offset in the constants of each draw of the two words that take the address. */
  rex::u32 address_offset = 0;
};

/** The pixel formats of the textures of a Metal run. */
enum class MetalTextureFormat : rex::u8 {
  kR8Uint,
  kR16Uint,
  kR32Uint,
  kRG32Uint,
  kRGBA32Uint,
  kRGBA8Uint,
  kRGBA8Unorm,
  kRGBA8Snorm,
  kB5G6R5Unorm,
  kRGBA16Float,
  kR32Float,
};

/** One texture of a Metal run and the view that the heaps hold. */
struct MetalTexture {
  /** The element of each heap that holds views of the dimension. */
  rex::u32 descriptor_index = 0;
  MetalTextureFormat format = MetalTextureFormat::kRGBA8Uint;
  /** The bytes of one texel. */
  rex::u32 texel_size = 4;
  HLSLViewDimension view_dimension = HLSLViewDimension::k2D;
  /** The view goes to the float heaps, otherwise to the integer heaps. */
  bool is_float = false;
  /** The source of each component of the view. 0 to 3 are x to w, 4 is zero and 5 is one. */
  std::array<rex::u8, 4> swizzle = {0, 1, 2, 3};
  rex::u32 view_mip_count = 1;
  rex::u32 width = 1;
  rex::u32 height = 1;
  rex::u32 depth_or_array_size = 1;
  rex::u32 mip_count = 1;
  /** Every mip of layer 0, then every mip of layer 1, as in an HLSLTexture. */
  std::span<const std::vector<rex::u8>> subresources;
};

enum class MetalAddressMode : rex::u8 {
  kRepeat,
  kMirrorRepeat,
  kClampToEdge,
  kMirrorClampToEdge,
  kClampToBorder,
};

/** The border colors that a Metal sampler has. */
enum class MetalBorderColor : rex::u8 {
  kTransparentBlack,
  kOpaqueBlack,
  kOpaqueWhite,
};

/** One sampler of a Metal run. */
struct MetalSampler {
  /** The element of the sampler heap. */
  rex::u32 descriptor_index = 0;
  std::array<MetalAddressMode, 3> address_modes = {};
  bool mag_linear = false;
  bool min_linear = false;
  bool mip_linear = false;
  rex::u32 max_anisotropy = 1;
  rex::f32 lod_min = 0.0f;
  rex::f32 lod_max = FLT_MAX;
  MetalBorderColor border_color = MetalBorderColor::kTransparentBlack;
};

/** The buffer index of each heap in both stages. */
struct MetalHeapIndexes {
  rex::u32 texture_2d = 1;
  rex::u32 texture_3d = 2;
  rex::u32 texture_cube = 3;
  rex::u32 texture_2d_array = 4;
  rex::u32 sampler = 5;
  rex::u32 exact_texture_2d = 6;
  rex::u32 exact_texture_3d = 7;
  rex::u32 exact_texture_cube = 8;
  rex::u32 exact_texture_2d_array = 9;
  /** The elements of a texture heap and of the sampler heap, as the reference header has them. */
  rex::u32 texture_count = 65536;
  rex::u32 sampler_count = 2048;
};

/** One draw of a Metal run. */
struct MetalDraw {
  rex::u32 first_vertex = 0;
  rex::u32 vertex_count = 1;
};

/** What RunMetalDraws draws. */
struct MetalDrawRun {
  std::span<const rex::u8> vertex_library;
  std::span<const rex::u8> pixel_library;
  /** The name of the function in each library. */
  std::string vertex_entry;
  std::string pixel_entry;
  /** The buffer index of the three addresses in both stages. */
  rex::u32 address_buffer = 0;
  MetalHeapIndexes heaps;
  bool is_triangle_list = false;
  std::vector<MetalVertexStream> streams;
  std::vector<MetalAddressedBuffer> addressed_buffers;
  std::vector<MetalTexture> textures;
  std::vector<MetalSampler> samplers;
  /**
   * The constants of every draw, one block after the other. A block holds the vertex constants, the
   * pixel constants and the shared block, each from a multiple of `stage_constants_size`.
   */
  std::span<const rex::u8> constants;
  rex::u32 stage_constants_size = 0;
  rex::u32 draw_constants_size = 0;
  std::vector<MetalDraw> draws;
  rex::u32 width = 1;
  rex::u32 height = 1;
  /** The value of every component of a pixel that no draw wrote. */
  rex::f32 clear_value = 0.0f;
  /** The RGBA32Float targets, 1 to 4, which take the color outputs from 0. */
  rex::u32 color_target_count = 1;
  /** The run has a Depth32Float target, which takes the depth of every pixel a draw writes. */
  bool has_depth = false;
  /** The depth of a pixel that no draw wrote. */
  rex::f32 clear_depth = 1.0f;
  /**
   * The words that the vertex function stores for each vertex at its index, or 0. A run with them
   * has no pixel library and does not rasterize.
   */
  rex::u32 capture_vertex_size = 0;
  /** The buffer index of the stored words in the vertex stage. */
  rex::u32 capture_buffer = 0;
};

/** What RunMetalDraws read back. */
struct MetalDrawResult {
  /** The machine has no Metal device, or the device cannot load a buffer by its address. */
  bool is_unsupported = false;
  /** What failed, or empty. */
  std::string error;
  /** For each color target, the four floats of every pixel, by y and then x. */
  std::vector<std::vector<rex::f32>> colors;
  /** The depth of every pixel of a run with a depth target, by y and then x. */
  std::vector<rex::f32> depth;
  /** The stored words of every vertex of every draw, in draw order. */
  std::vector<rex::u32> captured;
};

/**
 * Draws every draw of a run into its targets on the default Metal device and reads the targets
 * back. The pipeline names the primitive topology class of its draws. Vertex buffers take
 * the buffer indexes from 30 down. A buffer that a shader reads by its address gets the address in
 * the constants of every draw. A run that stores vertex words draws points without rasterizing.
 * Each heap is a buffer with every element of its array, which holds the resource id of a view or
 * of a sampler at its descriptor index and is bound at its index in both stages. On a host other
 * than an Apple one the result is unsupported.
 */
#ifdef __APPLE__
MetalDrawResult RunMetalDraws(const MetalDrawRun& run);
#else
inline MetalDrawResult RunMetalDraws(const MetalDrawRun&) {
  return {true, "a Metal device needs an Apple host", {}, {}, {}};
}
#endif

/** @return The name of the default Metal device, or empty on a machine without one. */
#ifdef __APPLE__
std::string GetMetalDeviceName();
#else
inline std::string GetMetalDeviceName() {
  return {};
}
#endif

/** The filter weights that the default Metal device tells apart. */
struct MetalFilterPrecision {
  /** The results of 65,536 weights between two texels, or 0 when the measurement failed. */
  rex::u32 subtexel_weight_count = 0;
  /** The results of 65,536 weights between two mip levels, or 0. */
  rex::u32 mip_weight_count = 0;
};

/**
 * Measures the filter precision of the default Metal device, which Metal does not report. It draws
 * 65,536 linear samples between two texels and between two mip levels and counts their results.
 */
#ifdef __APPLE__
MetalFilterPrecision MeasureMetalFilterPrecision();
#else
inline MetalFilterPrecision MeasureMetalFilterPrecision() {
  return {};
}
#endif

/** The targets of a run of HLSLMetalDevice::RunTargets. */
struct HLSLMetalTargets {
  /** Each color target, by y and then x. A pixel no draw wrote holds kHLSLClearValue. */
  std::vector<std::vector<Float4>> colors;
  /** The depth target, or empty. A pixel no draw wrote holds kMetalClearDepth. */
  std::vector<rex::f32> depth;
};

/** The depth of a pixel of a depth target that no draw wrote. */
inline constexpr rex::f32 kMetalClearDepth = 0.75f;

/**
 * The Metal device of the machine with the bindings of the reference shader header. It draws pixel
 * runs and stores the results of vertex runs, with vertex inputs, vertex buffers that a shader
 * reads, textures and samplers.
 */
class HLSLMetalDevice {
 public:
  /** @param layout The layout of every shader the device draws. It must outlive the device. */
  explicit HLSLMetalDevice(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {}

  /** @return The name of the device and its measured filter precision in one line. */
  std::string GetDescription() const {
    const MetalFilterPrecision& precision = GetPrecision();
    return std::format(
        "Metal device {} with {} results of 65536 weights of two texels and {} of two mip levels",
        GetMetalDeviceName(), precision.subtexel_weight_count, precision.mip_weight_count);
  }

  /** @return The fraction bits of a texel coordinate in a linear filter, as measured. */
  rex::u32 GetSubtexelPrecisionBits() const { return GetPrecisionBits(false); }

  /** @return The fraction bits of a mip level in a linear mip filter, as measured. */
  rex::u32 GetMipPrecisionBits() const { return GetPrecisionBits(true); }

  /**
   * Runs the vertex shader for every vertex of every draw, without a pixel shader. The library has
   * the function that MakeMetalCaptureText adds, which stores the results in a buffer.
   *
   * @param run The Metal library of the vertex shader, the vertex inputs, the textures and the
   *     draws.
   * @return For every vertex of every draw, in draw order, the position and then every interpolator
   *     of the layout in layout order. A run that captures the point size adds an entry with it in
   *     component x.
   */
  std::vector<std::vector<Float4>> RunVertices(const HLSLRun& run) {
    REQUIRE(IsMetalLibrary(run.vertex_shader));
    std::vector<rex::u8> constants;
    MetalDrawRun metal = MakeRun(run, constants);
    metal.vertex_entry = kMetalCaptureEntry;
    const rex::u32 value_count = GetMetalCaptureValueCount(layout_);
    metal.capture_vertex_size = 4 * value_count;
    metal.capture_buffer = GetMetalCaptureBuffer(layout_);
    size_t vertex_count = 0;
    for (const HLSLDraw& draw : run.draws) {
      vertex_count += draw.vertex_count;
    }

    MetalDrawResult result = RunMetalDraws(metal);
    if (result.is_unsupported) {
      SKIP(result.error);
    }
    INFO(result.error);
    REQUIRE(result.error.empty());
    REQUIRE(result.captured.size() == vertex_count * metal.capture_vertex_size);
    const rex::u32 kept_count = value_count - (run.capture_point_size ? 0 : 1);
    std::vector<std::vector<Float4>> vertices(vertex_count);
    for (size_t i = 0; i < vertex_count; ++i) {
      vertices[i].resize(kept_count);
      std::memcpy(vertices[i].data(), result.captured.data() + i * metal.capture_vertex_size,
                  sizeof(Float4) * kept_count);
    }
    return vertices;
  }

  /**
   * Draws every draw into one RGBA32Float target of width by height pixels. A machine without a
   * Metal 3 device skips the test, and so does a run that needs what the device does not have.
   *
   * @param run The Metal libraries of both stages, the vertex inputs, the textures and the draws.
   * @return The first color output of every pixel, by y and then x. A pixel no draw wrote holds
   *     kHLSLClearValue.
   */
  std::vector<Float4> RunPixels(const HLSLRun& run, rex::u32 width, rex::u32 height) {
    return std::move(RunTargets(run, width, height, 1, false).colors[0]);
  }

  /**
   * Draws every draw into color targets and a depth target of width by height pixels, as RunPixels
   * does into one target.
   *
   * @param run The Metal libraries of both stages, the vertex inputs, the textures and the draws.
   * @param color_target_count The RGBA32Float targets, 1 to 4.
   * @param has_depth True for a Depth32Float target that every written pixel replaces.
   * @return Every target.
   */
  HLSLMetalTargets RunTargets(const HLSLRun& run, rex::u32 width, rex::u32 height,
                              rex::u32 color_target_count, bool has_depth) {
    REQUIRE(color_target_count >= 1);
    REQUIRE(color_target_count <= 4);
    REQUIRE(IsMetalLibrary(run.vertex_shader));
    REQUIRE(IsMetalLibrary(run.pixel_shader));
    std::vector<rex::u8> constants;
    MetalDrawRun metal = MakeRun(run, constants);
    metal.pixel_library = run.pixel_shader;
    // Only the point function of a vertex shader writes the point size.
    metal.vertex_entry = metal.is_triangle_list ? layout_.metal.entry : layout_.metal.point_entry;
    REQUIRE(!metal.vertex_entry.empty());
    metal.pixel_entry = layout_.metal.entry;
    metal.width = width;
    metal.height = height;
    metal.clear_value = kHLSLClearValue;
    metal.color_target_count = color_target_count;
    metal.has_depth = has_depth;
    metal.clear_depth = kMetalClearDepth;

    MetalDrawResult result = RunMetalDraws(metal);
    if (result.is_unsupported) {
      SKIP(result.error);
    }
    INFO(result.error);
    REQUIRE(result.error.empty());
    REQUIRE(result.colors.size() == color_target_count);
    REQUIRE(result.depth.size() == (has_depth ? size_t{width} * height : 0));
    HLSLMetalTargets targets;
    for (const std::vector<rex::f32>& color : result.colors) {
      REQUIRE(color.size() == size_t{4} * width * height);
      std::vector<Float4>& pixels = targets.colors.emplace_back(size_t{width} * height);
      std::memcpy(pixels.data(), color.data(), sizeof(Float4) * pixels.size());
    }
    targets.depth = std::move(result.depth);
    return targets;
  }

 private:
  static constexpr rex::u32 kStageConstantsSize = 4096;
  static constexpr rex::u32 kDrawConstantsSize = 3 * kStageConstantsSize;

  /** @return The filter precision, measured at the first call. */
  const MetalFilterPrecision& GetPrecision() const {
    if (!precision_) {
      precision_ = MeasureMetalFilterPrecision();
    }
    return *precision_;
  }

  /** @return The bits of the weights that the device tells apart, which are 2^bits + 1 results. */
  rex::u32 GetPrecisionBits(bool is_mip) const {
    const MetalFilterPrecision& precision = GetPrecision();
    const rex::u32 count = is_mip ? precision.mip_weight_count : precision.subtexel_weight_count;
    if (count < 2) {
      SKIP("the filter precision of the Metal device could not be measured");
    }
    return static_cast<rex::u32>(std::bit_width(count - 1)) - 1;
  }

  /**
   * The Metal form of a run without its functions and its targets.
   *
   * @param run The run.
   * @param constants Receives the constants of every draw, which the result refers to.
   */
  MetalDrawRun MakeRun(const HLSLRun& run, std::vector<rex::u8>& constants) const {
    REQUIRE(!run.draws.empty());
    MetalDrawRun metal;
    metal.vertex_library = run.vertex_shader;
    metal.is_triangle_list = run.topology == HLSLTopology::kTriangleList;
    metal.address_buffer = layout_.metal.address_buffer;
    metal.heaps.texture_2d = layout_.metal.texture_2d_heap;
    metal.heaps.texture_3d = layout_.metal.texture_3d_heap;
    metal.heaps.texture_cube = layout_.metal.texture_cube_heap;
    metal.heaps.texture_2d_array = layout_.metal.texture_2d_array_heap;
    metal.heaps.sampler = layout_.metal.sampler_heap;
    metal.heaps.exact_texture_2d = layout_.metal.exact_texture_2d_heap;
    metal.heaps.exact_texture_3d = layout_.metal.exact_texture_3d_heap;
    metal.heaps.exact_texture_cube = layout_.metal.exact_texture_cube_heap;
    metal.heaps.exact_texture_2d_array = layout_.metal.exact_texture_2d_array_heap;
    for (const HLSLVertexInput& input : run.vertex_inputs) {
      const rex::xenos::VertexInputBinding* binding =
          layout_.FindVertexInput(0, input.usage, input.usage_index);
      REQUIRE(binding != nullptr);
      MetalVertexStream& stream = metal.streams.emplace_back();
      stream.location = binding->location;
      stream.format = rex::xenos::GetVertexInputMetalFormat(*binding);
      REQUIRE(stream.format != 0);
      REQUIRE(input.stride != 0);
      for (const HLSLDraw& draw : run.draws) {
        REQUIRE(rex::u64{input.stride} * (draw.first_vertex + draw.vertex_count) <=
                input.bytes.size());
      }
      stream.stride = input.stride;
      stream.bytes = input.bytes;
    }
    for (const HLSLTexture& texture : run.textures) {
      metal.textures.push_back(MakeTexture(texture));
    }
    for (const HLSLSampler& sampler : run.samplers) {
      metal.samplers.push_back(MakeSampler(sampler));
    }

    constants.assign(size_t{kDrawConstantsSize} * run.draws.size(), 0);
    for (size_t i = 0; i < run.draws.size(); ++i) {
      const HLSLDraw& draw = run.draws[i];
      rex::u8* const block = constants.data() + size_t{kDrawConstantsSize} * i;
      REQUIRE(sizeof(Float4) * draw.vertex_constants.size() <= kStageConstantsSize);
      REQUIRE(sizeof(Float4) * draw.pixel_constants.size() <= kStageConstantsSize);
      REQUIRE(draw.shared_constants.size() <= kStageConstantsSize);
      std::memcpy(block, draw.vertex_constants.data(),
                  sizeof(Float4) * draw.vertex_constants.size());
      std::memcpy(block + kStageConstantsSize, draw.pixel_constants.data(),
                  sizeof(Float4) * draw.pixel_constants.size());
      std::memcpy(block + 2 * size_t{kStageConstantsSize}, draw.shared_constants.data(),
                  draw.shared_constants.size());
      metal.draws.push_back({draw.first_vertex, draw.vertex_count});
    }
    const rex::u32 shared_offset = 2 * kStageConstantsSize;
    for (const HLSLVertexBuffer& buffer : run.vertex_buffers) {
      REQUIRE(!buffer.words.empty());
      REQUIRE(buffer.offset % 4 == 0);
      const rex::xenos::SharedConstant* rows =
          layout_.FindSharedConstant(rex::xenos::kVertexElementsName);
      REQUIRE(rows != nullptr);
      for (size_t i = 0; i < run.draws.size(); ++i) {
        WriteVertexElementRow(layout_, buffer, {0, 0},
                              constants.data() + size_t{kDrawConstantsSize} * i + shared_offset);
      }
      metal.addressed_buffers.push_back(
          {buffer.words, buffer.offset, shared_offset + rows->offset + 16 * buffer.location});
    }
    metal.constants = constants;
    metal.stage_constants_size = kStageConstantsSize;
    metal.draw_constants_size = kDrawConstantsSize;
    return metal;
  }

  /** The Metal form of a texture. The format of a view is the format of its texture. */
  static MetalTexture MakeTexture(const HLSLTexture& texture) {
    struct Format {
      HLSLHostFormat host;
      MetalTextureFormat metal;
      rex::u32 texel_size;
    };
    static constexpr Format kFormats[] = {
        {kHLSLR8Uint, MetalTextureFormat::kR8Uint, 1},
        {kHLSLR16Uint, MetalTextureFormat::kR16Uint, 2},
        {kHLSLR32Uint, MetalTextureFormat::kR32Uint, 4},
        {kHLSLR32G32Uint, MetalTextureFormat::kRG32Uint, 8},
        {kHLSLR32G32B32A32Uint, MetalTextureFormat::kRGBA32Uint, 16},
        {kHLSLR8G8B8A8Uint, MetalTextureFormat::kRGBA8Uint, 4},
        {kHLSLR8G8B8A8Unorm, MetalTextureFormat::kRGBA8Unorm, 4},
        {kHLSLR8G8B8A8Snorm, MetalTextureFormat::kRGBA8Snorm, 4},
        {kHLSLB5G6R5Unorm, MetalTextureFormat::kB5G6R5Unorm, 2},
        {kHLSLR16G16B16A16Float, MetalTextureFormat::kRGBA16Float, 8},
        {kHLSLR32Float, MetalTextureFormat::kR32Float, 4},
    };
    // A texture without a type takes the type of its view, as on Vulkan.
    const rex::u32 format = texture.format.vulkan;
    const rex::u32 view_format =
        texture.view_format == HLSLHostFormat{} ? format : texture.view_format.vulkan;
    REQUIRE(view_format == format);
    MetalTexture metal;
    bool is_found = false;
    for (const Format& entry : kFormats) {
      if (entry.host.vulkan == format) {
        metal.format = entry.metal;
        metal.texel_size = entry.texel_size;
        is_found = true;
        break;
      }
    }
    INFO("texture format " << format);
    REQUIRE(is_found);
    const bool is_cube = texture.view_dimension == HLSLViewDimension::kCube;
    REQUIRE((!is_cube || (texture.is_float && texture.depth_or_array_size == 6)));
    const bool is_3d = texture.view_dimension == HLSLViewDimension::k3D;
    const rex::u32 layer_count = is_3d ? 1 : texture.depth_or_array_size;
    REQUIRE(texture.subresources.size() == size_t{texture.mip_count} * layer_count);
    for (rex::u32 layer = 0; layer < layer_count; ++layer) {
      for (rex::u32 mip = 0; mip < texture.mip_count; ++mip) {
        const size_t texels =
            size_t{std::max(texture.width >> mip, rex::u32{1})} *
            std::max(texture.height >> mip, rex::u32{1}) *
            (is_3d ? std::max(texture.depth_or_array_size >> mip, rex::u32{1}) : 1);
        REQUIRE(texture.subresources[size_t{layer} * texture.mip_count + mip].size() ==
                texels * metal.texel_size);
      }
    }
    metal.descriptor_index = texture.descriptor_index;
    metal.view_dimension = texture.view_dimension;
    metal.is_float = texture.is_float;
    for (rex::u32 i = 0; i < 4; ++i) {
      metal.swizzle[i] = static_cast<rex::u8>(texture.swizzle >> (3 * i) & 0b111);
      REQUIRE(metal.swizzle[i] <= 5);
    }
    metal.view_mip_count = texture.GetViewMipCount();
    metal.width = texture.width;
    metal.height = texture.height;
    metal.depth_or_array_size = texture.depth_or_array_size;
    metal.mip_count = texture.mip_count;
    metal.subresources = texture.subresources;
    return metal;
  }

  /**
   * The Metal form of a sampler, with the rules of the Vulkan texture cache. A sampler that reads a
   * border color that Metal does not have skips the test.
   */
  static MetalSampler MakeSampler(const HLSLSampler& sampler) {
    // By ClampMode. The halfway modes and mirror clamp to border are the border mode in the cache.
    static constexpr MetalAddressMode kAddressModes[] = {
        MetalAddressMode::kRepeat,        MetalAddressMode::kMirrorRepeat,
        MetalAddressMode::kClampToEdge,   MetalAddressMode::kMirrorClampToEdge,
        MetalAddressMode::kClampToEdge,   MetalAddressMode::kMirrorClampToEdge,
        MetalAddressMode::kClampToBorder, MetalAddressMode::kClampToBorder};
    MetalSampler metal;
    metal.descriptor_index = sampler.descriptor_index;
    metal.address_modes = {kAddressModes[static_cast<rex::u32>(sampler.clamp_x)],
                           kAddressModes[static_cast<rex::u32>(sampler.clamp_y)],
                           kAddressModes[static_cast<rex::u32>(sampler.clamp_z)]};
    metal.mag_linear = sampler.mag_linear;
    metal.min_linear = sampler.min_linear;
    metal.mip_linear = sampler.mip_linear;
    if (sampler.aniso_filter != rex::xenos::AnisoFilter::kDisabled) {
      metal.max_anisotropy = 1u << (static_cast<rex::u32>(sampler.aniso_filter) -
                                    static_cast<rex::u32>(rex::xenos::AnisoFilter::kMax11));
    }
    metal.lod_min = static_cast<rex::f32>(sampler.mip_min_level);
    metal.lod_max = sampler.is_base_map ? metal.lod_min + 0.25f : FLT_MAX;
    switch (rex::gpu::GetBuiltinTextureBorderColor(sampler.border_color, sampler.force_w_to_max)) {
      case rex::gpu::BuiltinTextureBorderColor::kTransparentBlack:
        metal.border_color = MetalBorderColor::kTransparentBlack;
        break;
      case rex::gpu::BuiltinTextureBorderColor::kOpaqueBlack:
        metal.border_color = MetalBorderColor::kOpaqueBlack;
        break;
      case rex::gpu::BuiltinTextureBorderColor::kOpaqueWhite:
        metal.border_color = MetalBorderColor::kOpaqueWhite;
        break;
      case rex::gpu::BuiltinTextureBorderColor::kNone:
        if (std::ranges::find(metal.address_modes, MetalAddressMode::kClampToBorder) !=
            metal.address_modes.end()) {
          const std::array<rex::f32, 4> color =
              rex::gpu::GetTextureBorderColor(sampler.border_color, sampler.force_w_to_max);
          SKIP(
              "a Metal sampler has the border colors transparent black, opaque black and opaque "
              "white only, and the run reads the border color "
              << color[0] << " " << color[1] << " " << color[2] << " " << color[3]);
        }
        break;
    }
    return metal;
  }

  const rex::xenos::ShaderBindingLayout& layout_;
  mutable std::optional<MetalFilterPrecision> precision_;
};

}  // namespace rex::test
