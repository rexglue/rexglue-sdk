/**
 * @file        shadergen/shadergen_layout.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen_layout.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <toml++/toml.hpp>

#include "codegen/file_io.h"
#include "xenos/shader/texture_fetch_field.h"

namespace rexglue::cli {

namespace {

using rex::codegen::PathToGenericUTF8;

using rex::Err;
using rex::ErrorCategory;
using rex::Result;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::xenos::Accuracy;
using rex::xenos::CompareFetchRule;
using rex::xenos::CompileArguments;
using rex::xenos::ExactTextureRule;
using rex::xenos::FetchConstantTextureRule;
using rex::xenos::GetSharedConstantTypeName;
using rex::xenos::InterpolatorSignature;
using rex::xenos::kTextureValuesName;
using rex::xenos::LiteralComponent;
using rex::xenos::LiteralRule;
using rex::xenos::MetalCompileArguments;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderUsage;
using rex::xenos::SharedConstant;
using rex::xenos::StageConstantBlock;
using rex::xenos::TextureClassRule;
using rex::xenos::VertexInputBinding;
using rex::xenos::VertexInputOverride;

Result<void> Fail(const std::string& message) {
  return Err<void>(ErrorCategory::kConfig, "shader layout: " + message);
}

/** One key of a table of the layout file, with the line the template shows above it. */
struct SubKey {
  SubKey(std::string_view key_name, std::string_view key_comment,
         std::vector<std::string_view> key_placeholders = {})
      : name(key_name), comment(key_comment), placeholders(std::move(key_placeholders)) {}

  std::string_view name;
  std::string_view comment;
  /** The placeholders the value takes, or empty. */
  std::vector<std::string_view> placeholders;
};

using SubKeys = std::vector<SubKey>;

const SubKeys& GetAccuracyKeys() {
  static const SubKeys kKeys = {
      {"vertex_math",
       "The math of vertex shaders. \"fast\" computes with host float operations, \"exact\" "
       "computes as the console does."},
      {"pixel_math",
       "The math of pixel shaders. \"fast\" computes with host float operations, \"exact\" "
       "computes as the console does."},
      {"textures",
       "The texture reads. \"fast\" reads with one host sample instruction, except for the "
       "slots of the exact_texture and fetch_constant_texture tables and the slots that getWeights "
       "reads. \"exact\" reads integer views of the stored bits."},
  };
  return kKeys;
}

const SubKeys& GetConstantBlockKeys() {
  static const SubKeys kKeys = {
      {"push_member",
       "The member of the push constant struct that holds the address of the block (Vulkan)."},
      {"block_name", "The name of the constant buffer (Direct3D 12)."},
      {"cbuffer_register", "The constant buffer register and space (Direct3D 12)."},
  };
  return kKeys;
}

const SubKeys& GetMetalKeys() {
  static const SubKeys kKeys = {
      {"entry",
       "The name of the vertex or fragment function of a shader. The vertex function writes no "
       "point size, so a pipeline of any primitive topology class takes it."},
      {"address_buffer",
       "The buffer index of the three 64 bit addresses of the constant blocks, in the order "
       "vertex, pixel, shared."},
      {"texture_2d_heap",
       "The buffer index of the heap of 2D float views. A heap is an argument buffer that holds "
       "one array."},
      {"texture_3d_heap", "The buffer index of the heap of 3D float views."},
      {"texture_cube_heap", "The buffer index of the heap of cube float views."},
      {"texture_2d_array_heap", "The buffer index of the heap of 2D array float views."},
      {"sampler_heap", "The buffer index of the sampler heap."},
      {"exact_texture_2d_heap",
       "The buffer index of the heap of 2D integer views, which exact slots read."},
      {"exact_texture_3d_heap", "The buffer index of the heap of 3D integer views."},
      {"exact_texture_cube_heap",
       "The buffer index of the heap of cube integer views, each a 2D array of six faces."},
      {"exact_texture_2d_array_heap", "The buffer index of the heap of 2D array integer views."},
      {"point_entry",
       "The name of the second function of a vertex shader, which also writes the point size. A "
       "pipeline that draws points takes it. Empty leaves the function out."},
  };
  return kKeys;
}

/** The buffer index members of the table `[metal]`, in the order of GetMetalKeys after entry. */
constexpr std::array<u32 rex::xenos::MetalBindings::*, 10> kMetalBufferMembers = {
    &rex::xenos::MetalBindings::address_buffer,
    &rex::xenos::MetalBindings::texture_2d_heap,
    &rex::xenos::MetalBindings::texture_3d_heap,
    &rex::xenos::MetalBindings::texture_cube_heap,
    &rex::xenos::MetalBindings::texture_2d_array_heap,
    &rex::xenos::MetalBindings::sampler_heap,
    &rex::xenos::MetalBindings::exact_texture_2d_heap,
    &rex::xenos::MetalBindings::exact_texture_3d_heap,
    &rex::xenos::MetalBindings::exact_texture_cube_heap,
    &rex::xenos::MetalBindings::exact_texture_2d_array_heap,
};

const SubKeys& GetVertexInputKeys() {
  static const SubKeys kKeys = {
      {"usage",
       "The usage of the vertex element: Position, BlendWeight, BlendIndices, Normal, PointSize, "
       "TexCoord, Tangent, Binormal, TessFactor, Color and the other names of the shader "
       "container."},
      {"index", "The usage index of the vertex element."},
      {"format",
       "The vertex format of the element the title declares, the name of the Xenos vertex format "
       "without the k_ prefix, for example 16_16, 8_8_8_8 or 32_32_FLOAT."},
      {"signed", "The element is signed. A float format is never signed."},
      {"integer",
       "The element is an integer. When false it is a normalized fraction. A float format is never "
       "an integer."},
      {"swizzle",
       "Four selectors from x, y, z, w, 0 and 1 that pick what the shader reads for each component "
       "of the element, for a vertex fetch with format 0."},
      {"endian", "The byte order of the element, 8in32 or 8in16."},
      {"location", "The Vulkan location of the host attribute."},
      {"wrapper",
       "An expression that turns the converted element, a float4, into the value the shader reads, "
       "or empty for a plain read.",
       {"value", "input", "index"}},
  };
  return kKeys;
}

const SubKeys& GetSharedConstantKeys() {
  static const SubKeys kKeys = {
      {"name", "The HLSL identifier of the value, which is the member name in the C++ header."},
      {"type",
       "float, float2, float3, float4, uint, uint2, uint3, uint4, int, int2, int3 or int4. For an "
       "array, the type of one row."},
      {"offset", "The offset in bytes from the start of the shared block."},
      {"count", "The number of rows of an array, each 16 bytes. Leave out for a single value."},
  };
  return kKeys;
}

const SubKeys& GetOverrideKeys() {
  static const SubKeys kKeys = {
      {"shader",
       "The one shader the override applies to, as the hash that shadergen info prints or a name "
       "from the shader_names table."},
      {"input",
       "The vertex inputs that replace the entries of the table with the same usage and index, as "
       "[[vertex_input_override.input]] tables."},
  };
  return kKeys;
}

const SubKeys& GetInterpolatorKeys() {
  static const SubKeys kKeys = {
      {"usage", "The usage of the interpolator."},
      {"index", "The usage index of the interpolator."},
      {"centroid", "Declares the pixel shader input with centroid interpolation."},
  };
  return kKeys;
}

const SubKeys& GetCompareFetchKeys() {
  static const SubKeys kKeys = {
      {"shaders",
       "The shaders the rule applies to, as the hashes that shadergen info prints or names from "
       "the shader_names table."},
      {"register", "The index of the register the texture fetch stores its result in."},
      {"function",
       "The expression of one compare, with a float result.",
       {"texture", "uv", "ref", "center"}},
      {"allow_unused", "Accepts a run in which the rule rewrites nothing."},
  };
  return kKeys;
}

const SubKeys& GetLiteralRuleKeys() {
  static const SubKeys kKeys = {
      {"shaders",
       "The shaders the rule applies to, as the hashes that shadergen info prints or names from "
       "the shader_names table."},
      {"literals",
       "The literals the rule rewrites, each a float constant register with one or more "
       "components, such as c7.x or c7.xyz."},
      {"expression", "The HLSL expression that replaces each literal.", {"value"}},
      {"allow_unused", "Accepts a run in which the rule rewrites nothing."},
  };
  return kKeys;
}

const SubKeys& GetTextureRuleKeys() {
  static const SubKeys kKeys = {
      {"shaders",
       "The shaders the rule applies to, as the hashes that shadergen info prints or names from "
       "the shader_names table. Leave out for every shader."},
      {"slots", "The fetch constants the rule applies to. Leave out for every fetch constant."},
      {"allow_unused", "Accepts a run in which no shader reads a texture of the rule."},
  };
  return kKeys;
}

const SubKeys& GetTextureClassKeys() {
  static const SubKeys kKeys = {
      {"words",
       "The six dwords of a texture fetch constant of the class, with 0 in every bit of the "
       "addresses, the size, the exponent bias, the LOD bias, the mip limits, the gradient bias "
       "and the border color."},
      {"shaders",
       "The shaders the class applies to, as the hashes that shadergen info prints or names from "
       "the shader_names table. Leave out for every shader."},
      {"slots", "The fetch constants the class applies to. Leave out for every fetch constant."},
      {"allow_unused", "Accepts a run in which no shader fetches a texture of the class."},
  };
  return kKeys;
}

const SubKeys& GetCompileKeys() {
  static const SubKeys kKeys = {
      {"dxil", "The arguments of the DXIL compile, as a [compile.dxil] table."},
      {"spirv", "The arguments of the SPIR-V compile, as a [compile.spirv] table."},
      {"metal", "The arguments of the Metal compile, as a [compile.metal] table."},
  };
  return kKeys;
}

const SubKeys& GetMetalCompileKeys() {
  static const SubKeys kKeys = {
      {"arguments",
       "Arguments of every shader, one string for each word, for example [\"-D\", \"NAME\"]. The "
       "tool adds the standard, the minimum OS, -fmetal-math-mode=safe, -ffp-contract=off, "
       "-fpreserve-invariance and the include directories first."},
      {"vertex_arguments", "Arguments of vertex shaders only, after the arguments."},
      {"pixel_arguments", "Arguments of pixel shaders only, after the arguments."},
      {"standard", "The language standard, the value of -std. The emitted code requires metal3.0."},
      {"minimum_os",
       "The lowest OS version the libraries run on. Metal 3.0 requires macOS 13.0 or iOS 16.0."},
      {"sdk", "The SDK xcrun selects: macosx, iphoneos or iphonesimulator."},
  };
  return kKeys;
}

const SubKeys& GetCompileArgumentKeys() {
  static const SubKeys kKeys = {
      {"arguments",
       "Arguments of every shader, one string for each word, for example [\"-HV\", \"2021\"]. The "
       "tool adds the entry point, the profile and the include directories first."},
      {"vertex_arguments", "Arguments of vertex shaders only, after the arguments."},
      {"pixel_arguments", "Arguments of pixel shaders only, after the arguments."},
  };
  return kKeys;
}

std::vector<std::string_view> GetNames(const SubKeys& keys) {
  std::vector<std::string_view> names;
  for (const SubKey& key : keys) {
    names.push_back(key.name);
  }
  return names;
}

std::string JoinNames(const std::vector<std::string_view>& names) {
  std::string list;
  for (std::string_view name : names) {
    list += (list.empty() ? "" : ", ");
    list += name;
  }
  return list;
}

const SubKey& FindSubKey(const SubKeys& keys, std::string_view name) {
  return *std::find_if(keys.begin(), keys.end(),
                       [&](const SubKey& key) { return key.name == name; });
}

/** Fails on a key the table is not allowed to have, so a typo is not silently ignored. */
Result<void> CheckKeys(const toml::table& table, const std::string& context,
                       const std::vector<std::string_view>& allowed) {
  for (const auto& [key, value] : table) {
    const std::string_view name = key.str();
    if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) {
      return Fail(std::format("{}the key '{}' is not known; the allowed keys are {}", context, name,
                              JoinNames(allowed)));
    }
  }
  return {};
}

Result<void> CheckKeys(const toml::table& table, const std::string& context, const SubKeys& keys) {
  return CheckKeys(table, context, GetNames(keys));
}

Result<void> ReadString(const toml::table& table, std::string_view key, const std::string& context,
                        std::string& out) {
  const toml::node* node = table.get(key);
  if (!node) {
    return {};
  }
  const auto value = node->value<std::string>();
  if (!value) {
    return Fail(std::format("{}'{}' must be a string", context, key));
  }
  out = *value;
  return {};
}

/**
 * Fails on a `{name}` in an expression that is not in the allowed set, or on a brace that does not
 * close, so a misspelt placeholder is not copied into the shader.
 */
Result<void> CheckPlaceholders(const std::string& expression, const std::string& context,
                               std::string_view key, const std::vector<std::string_view>& allowed) {
  std::string list;
  for (std::string_view name : allowed) {
    list += (list.empty() ? "" : ", ");
    list += "{" + std::string(name) + "}";
  }
  if (list.empty()) {
    list = "none";
  }
  size_t at = 0;
  while ((at = expression.find('{', at)) != std::string::npos) {
    const size_t end = expression.find('}', at);
    if (end == std::string::npos) {
      return Fail(
          std::format("{}'{}' has a '{{' that is never closed; the allowed placeholders are {}",
                      context, key, list));
    }
    const std::string_view name = std::string_view(expression).substr(at + 1, end - at - 1);
    if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) {
      return Fail(
          std::format("{}'{}' has the placeholder '{{{}}}', which is not known; the allowed "
                      "placeholders are {}",
                      context, key, name, list));
    }
    at = end + 1;
  }
  return {};
}

/** Reads a string that the table must have and that must not be empty. */
Result<void> RequireString(const toml::table& table, std::string_view key,
                           const std::string& context, const SubKeys& keys, std::string& out) {
  REX_TRY_VOID(ReadString(table, key, context, out));
  if (out.empty()) {
    return Fail(std::format("{}'{}' is required and must not be empty; the allowed keys are {}",
                            context, key, JoinNames(GetNames(keys))));
  }
  return {};
}

Result<void> ReadBool(const toml::table& table, std::string_view key, const std::string& context,
                      bool& out) {
  const toml::node* node = table.get(key);
  if (!node) {
    return {};
  }
  const auto value = node->value<bool>();
  if (!value) {
    return Fail(std::format("{}'{}' must be true or false", context, key));
  }
  out = *value;
  return {};
}

Result<void> ReadAccuracy(const toml::table& table, std::string_view key,
                          const std::string& context, Accuracy& out) {
  const toml::node* node = table.get(key);
  if (!node) {
    return {};
  }
  const auto value = node->value<std::string>();
  if (value == "fast") {
    out = Accuracy::kFast;
  } else if (value == "exact") {
    out = Accuracy::kExact;
  } else {
    return Fail(std::format("{}'{}' must be \"fast\" or \"exact\"", context, key));
  }
  return {};
}

Result<void> ReadU32(const toml::table& table, std::string_view key, const std::string& context,
                     u32& out) {
  const toml::node* node = table.get(key);
  if (!node) {
    return {};
  }
  const auto value = node->value<int64_t>();
  if (!value || *value < 0 || *value > 0xFFFFFFFFll) {
    return Fail(std::format("{}'{}' must be a whole number from 0 to 4294967295", context, key));
  }
  out = static_cast<u32>(*value);
  return {};
}

Result<ShaderUsage> ParseUsage(const std::string& text, const std::string& context) {
  std::string lower = text;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  for (u32 i = 0; i <= static_cast<u32>(ShaderUsage::kSample); ++i) {
    std::string_view semantic;
    std::string_view stem;
    rex::xenos::GetUsageNames(static_cast<ShaderUsage>(i), semantic, stem);
    std::string stem_lower(stem);
    std::transform(stem_lower.begin(), stem_lower.end(), stem_lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (stem_lower == lower) {
      return static_cast<ShaderUsage>(i);
    }
  }
  return Err<ShaderUsage>(
      ErrorCategory::kConfig,
      std::format("shader layout: {}the usage '{}' is not known", context, text));
}

Result<void> ReadUsageAndIndex(const toml::table& table, const std::string& context,
                               ShaderUsage& usage, u8& index) {
  const toml::node* usage_node = table.get("usage");
  const std::optional<std::string> usage_text =
      usage_node ? usage_node->value<std::string>() : std::nullopt;
  if (!usage_text) {
    return Fail(std::format("{}'usage' is required and must be a string", context));
  }
  auto parsed = ParseUsage(*usage_text, context);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  usage = *parsed;
  u32 value = 0;
  REX_TRY_VOID(ReadU32(table, "index", context, value));
  if (value > 255) {
    return Fail(std::format("{}'index' must be at most 255", context));
  }
  index = static_cast<u8>(value);
  return {};
}

Result<void> ReadConstantBlock(const toml::table& root, std::string_view key,
                               StageConstantBlock& block) {
  const toml::node* node = root.get(key);
  if (!node) {
    return {};
  }
  const toml::table* table = node->as_table();
  const std::string context = std::format("[{}] ", key);
  if (!table) {
    return Fail(std::format("'{}' must be a table", key));
  }
  REX_TRY_VOID(CheckKeys(*table, context, GetConstantBlockKeys()));
  REX_TRY_VOID(ReadString(*table, "push_member", context, block.push_member));
  REX_TRY_VOID(ReadString(*table, "block_name", context, block.block_name));
  REX_TRY_VOID(ReadString(*table, "cbuffer_register", context, block.cbuffer_register));
  return {};
}

Result<void> ReadAccuracyTable(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::node* node = root.get("accuracy");
  if (!node) {
    return {};
  }
  const toml::table* table = node->as_table();
  if (!table) {
    return Fail("'accuracy' must be a table");
  }
  const std::string context = "[accuracy] ";
  REX_TRY_VOID(CheckKeys(*table, context, GetAccuracyKeys()));
  REX_TRY_VOID(ReadAccuracy(*table, "vertex_math", context, layout.accuracy.vertex_math));
  REX_TRY_VOID(ReadAccuracy(*table, "pixel_math", context, layout.accuracy.pixel_math));
  REX_TRY_VOID(ReadAccuracy(*table, "textures", context, layout.accuracy.textures));
  return {};
}

Result<void> ReadStringArray(const toml::table& table, std::string_view key,
                             const std::string& context, std::vector<std::string>& out) {
  const toml::node* node = table.get(key);
  if (!node) {
    return {};
  }
  const toml::array* array = node->as_array();
  if (!array) {
    return Fail(std::format("{}'{}' must be an array of strings", context, key));
  }
  out.clear();
  for (const toml::node& element : *array) {
    const auto value = element.value<std::string>();
    if (!value) {
      return Fail(std::format("{}'{}' must be an array of strings", context, key));
    }
    out.push_back(*value);
  }
  return {};
}

Result<void> ReadCompileArguments(const toml::table& compile, std::string_view key,
                                  CompileArguments& out) {
  const toml::node* node = compile.get(key);
  if (!node) {
    return {};
  }
  const std::string context = std::format("[compile.{}] ", key);
  const toml::table* table = node->as_table();
  if (!table) {
    return Fail(std::format("'compile.{}' must be a table", key));
  }
  REX_TRY_VOID(CheckKeys(*table, context, GetCompileArgumentKeys()));
  REX_TRY_VOID(ReadStringArray(*table, "arguments", context, out.arguments));
  REX_TRY_VOID(ReadStringArray(*table, "vertex_arguments", context, out.vertex_arguments));
  REX_TRY_VOID(ReadStringArray(*table, "pixel_arguments", context, out.pixel_arguments));
  return {};
}

bool IsVersionNumber(std::string_view text) {
  if (text.empty() || text.front() == '.' || text.back() == '.') {
    return false;
  }
  return std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || c == '.'; }) &&
         text.find("..") == std::string_view::npos;
}

Result<void> ReadMetalCompileArguments(const toml::table& compile, MetalCompileArguments& out) {
  const toml::node* node = compile.get("metal");
  if (!node) {
    return {};
  }
  const std::string context = "[compile.metal] ";
  const toml::table* table = node->as_table();
  if (!table) {
    return Fail("'compile.metal' must be a table");
  }
  REX_TRY_VOID(CheckKeys(*table, context, GetMetalCompileKeys()));
  REX_TRY_VOID(ReadStringArray(*table, "arguments", context, out.arguments));
  REX_TRY_VOID(ReadStringArray(*table, "vertex_arguments", context, out.vertex_arguments));
  REX_TRY_VOID(ReadStringArray(*table, "pixel_arguments", context, out.pixel_arguments));
  REX_TRY_VOID(ReadString(*table, "standard", context, out.standard));
  REX_TRY_VOID(ReadString(*table, "minimum_os", context, out.minimum_os));
  REX_TRY_VOID(ReadString(*table, "sdk", context, out.sdk));
  if (out.standard.empty() || out.standard.find_first_of(" \t=") != std::string::npos) {
    return Fail(
        std::format("{}'standard' must be a language standard such as \"metal3.0\"", context));
  }
  if (!IsVersionNumber(out.minimum_os)) {
    return Fail(std::format("{}'minimum_os' must be a version number such as \"13.0\"", context));
  }
  if (out.sdk != "macosx" && out.sdk != "iphoneos" && out.sdk != "iphonesimulator") {
    return Fail(
        std::format("{}'sdk' must be \"macosx\", \"iphoneos\" or \"iphonesimulator\"", context));
  }
  return {};
}

Result<void> ReadCompile(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::node* node = root.get("compile");
  if (!node) {
    return {};
  }
  const toml::table* table = node->as_table();
  if (!table) {
    return Fail("'compile' must be a table");
  }
  REX_TRY_VOID(CheckKeys(*table, "[compile] ", GetCompileKeys()));
  REX_TRY_VOID(ReadCompileArguments(*table, "dxil", layout.dxil));
  REX_TRY_VOID(ReadCompileArguments(*table, "spirv", layout.spirv));
  REX_TRY_VOID(ReadMetalCompileArguments(*table, layout.metal_compile));
  return {};
}

/** The highest buffer index of a Metal function argument. */
constexpr u32 kMetalBufferIndexLimit = 30;

Result<void> ReadMetal(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::node* node = root.get("metal");
  if (!node) {
    return {};
  }
  const toml::table* table = node->as_table();
  if (!table) {
    return Fail("'metal' must be a table");
  }
  const std::string context = "[metal] ";
  const SubKeys& keys = GetMetalKeys();
  REX_TRY_VOID(CheckKeys(*table, context, keys));
  rex::xenos::MetalBindings& metal = layout.metal;
  REX_TRY_VOID(ReadString(*table, "entry", context, metal.entry));
  REX_TRY_VOID(ReadString(*table, "point_entry", context, metal.point_entry));
  const auto is_function_name = [](const std::string& name) {
    return !name.empty() && !std::isdigit(static_cast<unsigned char>(name[0])) && name != "main" &&
           std::all_of(name.begin(), name.end(), [](char c) {
             return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
           });
  };
  if (!is_function_name(metal.entry)) {
    return Fail(std::format("{}'entry' must be an identifier other than main, not '{}'", context,
                            metal.entry));
  }
  if (!metal.point_entry.empty() && !is_function_name(metal.point_entry)) {
    return Fail(
        std::format("{}'point_entry' must be empty or an identifier other than main, not "
                    "'{}'",
                    context, metal.point_entry));
  }
  if (metal.point_entry == metal.entry) {
    return Fail(std::format("{}'entry' and 'point_entry' are both '{}'", context, metal.entry));
  }
  for (size_t i = 0; i < kMetalBufferMembers.size(); ++i) {
    const std::string_view key = keys[i + 1].name;
    REX_TRY_VOID(ReadU32(*table, key, context, metal.*kMetalBufferMembers[i]));
    if (metal.*kMetalBufferMembers[i] > kMetalBufferIndexLimit) {
      return Fail(std::format("{}'{}' must be at most {}, not {}", context, key,
                              kMetalBufferIndexLimit, metal.*kMetalBufferMembers[i]));
    }
    for (size_t j = 0; j < i; ++j) {
      if (metal.*kMetalBufferMembers[j] == metal.*kMetalBufferMembers[i]) {
        return Fail(std::format("{}'{}' and '{}' are both buffer {}", context, keys[j + 1].name,
                                key, metal.*kMetalBufferMembers[i]));
      }
    }
  }
  return {};
}

Result<void> ReadVertexFormats(const toml::table& root, ShaderBindingLayout& layout) {
  std::vector<std::string> names;
  REX_TRY_VOID(ReadStringArray(root, "vertex_formats", std::string(), names));
  for (const std::string& name : names) {
    rex::xenos::VertexFormat format{};
    if (!rex::xenos::FindVertexFormat(name, format)) {
      return Fail(std::format("'vertex_formats' takes the formats {}, not '{}'",
                              rex::xenos::GetVertexFormatNames(), name));
    }
    layout.vertex_formats.push_back(format);
  }
  return {};
}

Result<void> ReadVertexInput(const toml::table& table, const std::string& context,
                             VertexInputBinding& input) {
  REX_TRY_VOID(CheckKeys(table, context, GetVertexInputKeys()));
  REX_TRY_VOID(ReadUsageAndIndex(table, context, input.usage, input.usage_index));
  std::string format = std::string(rex::xenos::GetVertexFormatName(input.format));
  REX_TRY_VOID(ReadString(table, "format", context, format));
  if (!rex::xenos::FindVertexFormat(format, input.format)) {
    return Fail(std::format("{}'format' must be one of {}, not '{}'", context,
                            rex::xenos::GetVertexFormatNames(), format));
  }
  REX_TRY_VOID(ReadBool(table, "signed", context, input.is_signed));
  REX_TRY_VOID(ReadBool(table, "integer", context, input.is_integer));
  REX_TRY_VOID(ReadString(table, "swizzle", context, input.swizzle));
  std::string endian = input.endian == rex::xenos::Endian128::k8in16 ? "8in16" : "8in32";
  REX_TRY_VOID(ReadString(table, "endian", context, endian));
  if (endian == "8in16") {
    input.endian = rex::xenos::Endian128::k8in16;
  } else if (endian == "8in32") {
    input.endian = rex::xenos::Endian128::k8in32;
  } else {
    return Fail(
        std::format("{}'endian' must be \"8in32\" or \"8in16\", not \"{}\"", context, endian));
  }
  REX_TRY_VOID(ReadU32(table, "location", context, input.location));
  REX_TRY_VOID(ReadString(table, "wrapper", context, input.wrapper));
  REX_TRY_VOID(CheckPlaceholders(input.wrapper, context, "wrapper",
                                 FindSubKey(GetVertexInputKeys(), "wrapper").placeholders));
  if (auto checked = rex::xenos::CheckVertexInput(input); !checked) {
    return Fail(context + checked.error().message);
  }
  return {};
}

std::optional<u64> ParseHash(std::string_view text) {
  std::string_view digits = text;
  if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
    digits.remove_prefix(2);
  }
  u64 value = 0;
  const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
  if (digits.empty() || result.ec != std::errc() || result.ptr != digits.data() + digits.size()) {
    return std::nullopt;
  }
  return value;
}

/** Reads a shader of a rule, which is a hash or a name from the shader_names table. */
Result<u64> ReadShader(const std::string& text, const std::string& context, std::string_view key,
                       const ShaderBindingLayout& layout) {
  for (const auto& [hash, name] : layout.shader_names) {
    if (name == text) {
      return hash;
    }
  }
  const auto hash = ParseHash(text);
  if (!hash) {
    return Err<u64>(ErrorCategory::kConfig,
                    std::format("shader layout: {}'{}' has \"{}\", which is neither a hexadecimal "
                                "hash nor a name from [shader_names]",
                                context, key, text));
  }
  return *hash;
}

Result<void> ReadShaderNames(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::node* node = root.get("shader_names");
  if (!node) {
    return {};
  }
  const toml::table* table = node->as_table();
  if (!table) {
    return Fail("'shader_names' must be a table");
  }
  for (const auto& [key, value] : *table) {
    const std::string name(key.str());
    if (name.empty() || ParseHash(name)) {
      return Fail(std::format("[shader_names]: the name \"{}\" is empty or reads as a hash", name));
    }
    const auto text = value.value<std::string>();
    const auto hash = text ? ParseHash(*text) : std::nullopt;
    if (!hash) {
      return Fail(std::format("[shader_names]: '{}' must be a hexadecimal hash", name));
    }
    const auto [entry, is_new] = layout.shader_names.emplace(*hash, name);
    if (!is_new) {
      return Fail(
          std::format("[shader_names]: '{}' and '{}' name the same shader", entry->second, name));
    }
  }
  return {};
}

/** Gets the array of tables a key holds, or null when the key is missing, or fails. */
Result<void> GetTableArray(const toml::table& root, std::string_view key,
                           const toml::array*& array) {
  array = nullptr;
  const toml::node* node = root.get(key);
  if (!node) {
    return {};
  }
  array = node->as_array();
  if (!array) {
    return Fail(std::format("'{}' must be an array of tables", key));
  }
  return {};
}

/**
 * Fails when an input repeats the usage and index of an earlier input of the same list, or when
 * check_location is set and the location of an earlier input.
 */
Result<void> CheckNewInput(const std::vector<VertexInputBinding>& earlier,
                           const VertexInputBinding& input, const std::string& context,
                           bool check_location) {
  std::string_view semantic;
  std::string_view stem;
  rex::xenos::GetUsageNames(input.usage, semantic, stem);
  for (size_t i = 0; i < earlier.size(); ++i) {
    if (earlier[i].usage == input.usage && earlier[i].usage_index == input.usage_index) {
      return Fail(std::format("{}the usage {} with index {} repeats number {}", context, semantic,
                              input.usage_index, i + 1));
    }
    if (check_location && earlier[i].location == input.location) {
      return Fail(
          std::format("{}the location {} repeats number {}", context, input.location, i + 1));
    }
  }
  return {};
}

/** True when the tables of the file add to the tables of the XD3D layout. */
bool StartsFromXD3D(const toml::table& root) {
  return root["base"].value<std::string>() == "xd3d";
}

/** Reads a vertex input that replaces the one of the XD3D layout at its location. */
Result<void> ReplaceVertexInput(const toml::table& table, const std::string& context,
                                std::vector<VertexInputBinding>& earlier,
                                std::vector<VertexInputBinding>& inputs) {
  for (const std::string_view key :
       {"format", "signed", "integer", "swizzle", "endian", "wrapper"}) {
    if (table.contains(key)) {
      return Fail(
          std::format("{}'{}' cannot be set with the base xd3d, whose decoder reads every "
                      "format of the vertex declaration",
                      context, key));
    }
  }
  if (!table.contains("location")) {
    return Fail(std::format("{}'location' is required with the base xd3d", context));
  }
  VertexInputBinding input;
  REX_TRY_VOID(ReadVertexInput(table, context, input));
  if (input.location >= inputs.size()) {
    return Fail(std::format("{}the location {} is not one of 0 to {}", context, input.location,
                            inputs.size() - 1));
  }
  REX_TRY_VOID(CheckNewInput(earlier, input, context, true));
  inputs[input.location] =
      rex::xenos::MakeXD3DVertexInput(input.usage, input.usage_index, input.location);
  earlier.push_back(std::move(input));
  return {};
}

Result<void> ReadVertexInputs(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "vertex_input", array));
  if (!array) {
    return {};
  }
  const bool is_xd3d = StartsFromXD3D(root);
  std::vector<VertexInputBinding> replacements;
  if (!is_xd3d) {
    layout.vertex_inputs.clear();
    layout.declares_vertex_inputs = true;
  }
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[vertex_input]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    if (is_xd3d) {
      REX_TRY_VOID(ReplaceVertexInput(*table, context, replacements, layout.vertex_inputs));
      continue;
    }
    VertexInputBinding input;
    REX_TRY_VOID(ReadVertexInput(*table, context, input));
    REX_TRY_VOID(CheckNewInput(layout.vertex_inputs, input, context, true));
    layout.vertex_inputs.push_back(std::move(input));
  }
  for (const VertexInputBinding& input : replacements) {
    for (const VertexInputBinding& other : layout.vertex_inputs) {
      if (other.usage == input.usage && other.usage_index == input.usage_index &&
          other.location != input.location) {
        std::string_view semantic;
        std::string_view stem;
        rex::xenos::GetUsageNames(input.usage, semantic, stem);
        return Fail(std::format(
            "[[vertex_input]]: {}{} is at location {} and also at location {} of the base xd3d. "
            "Give location {} another usage",
            semantic, input.usage_index, input.location, other.location, other.location));
      }
    }
  }
  return {};
}

Result<void> ReadSharedConstants(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "shared_constant", array));
  if (!array) {
    return {};
  }
  const bool is_xd3d = StartsFromXD3D(root);
  if (!is_xd3d) {
    layout.shared_constants.clear();
  }
  const size_t filled_count = layout.shared_constants.size();
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[shared_constant]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, GetSharedConstantKeys()));
    SharedConstant constant;
    std::string type_text;
    REX_TRY_VOID(ReadString(*table, "name", context, constant.name));
    REX_TRY_VOID(ReadString(*table, "type", context, type_text));
    REX_TRY_VOID(ReadU32(*table, "offset", context, constant.offset));
    REX_TRY_VOID(ReadU32(*table, "count", context, constant.count));
    if (constant.name.empty()) {
      return Fail(std::format("{}'name' is required", context));
    }
    const auto filled = std::span(layout.shared_constants).first(filled_count);
    const bool is_value_rows = is_xd3d && constant.name == kTextureValuesName;
    if (is_value_rows ||
        std::ranges::find(filled, constant.name, &SharedConstant::name) != filled.end()) {
      return Fail(
          std::format("{}the renderer of the SDK fills the shared constant '{}'. Remove the entry",
                      context, constant.name));
    }
    if (type_text.empty()) {
      return Fail(std::format("{}'type' is required", context));
    }
    if (!rex::xenos::FindSharedConstantType(type_text, constant.type)) {
      return Fail(
          std::format("{}the type '{}' is not known; the types are float, float2, float3, "
                      "float4, uint, uint2, uint3, uint4, int, int2, int3 and int4",
                      context, type_text));
    }
    if (!table->contains("offset")) {
      return Fail(std::format("{}'offset' is required", context));
    }
    layout.shared_constants.push_back(std::move(constant));
  }
  return {};
}

Result<void> ReadVertexInputOverrides(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "vertex_input_override", array));
  if (!array) {
    return {};
  }
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[vertex_input_override]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, GetOverrideKeys()));
    VertexInputOverride override_entry;
    std::string hash_text;
    REX_TRY_VOID(ReadString(*table, "shader", context, hash_text));
    if (hash_text.empty()) {
      return Fail(std::format("{}'shader' is required", context));
    }
    auto hash = ReadShader(hash_text, context, "shader", layout);
    if (!hash) {
      return std::unexpected(hash.error());
    }
    override_entry.shader_hash = *hash;
    const toml::array* inputs = table->get_as<toml::array>("input");
    if (!inputs || inputs->empty()) {
      return Fail(std::format("{}'input' must be an array of tables", context));
    }
    for (size_t j = 0; j < inputs->size(); ++j) {
      const toml::table* input_table = inputs->get(j)->as_table();
      const std::string input_context = std::format("{}input number {}: ", context, j + 1);
      if (!input_table) {
        return Fail(std::format("{}it must be a table", input_context));
      }
      VertexInputBinding input;
      REX_TRY_VOID(ReadVertexInput(*input_table, input_context, input));
      REX_TRY_VOID(CheckNewInput(override_entry.inputs, input, input_context, false));
      override_entry.inputs.push_back(std::move(input));
    }
    layout.vertex_input_overrides.push_back(std::move(override_entry));
  }
  return {};
}

/** Reads the list of shaders of a rule, which is required and not empty. */
Result<void> ReadShaderHashes(const toml::table& table, const std::string& context,
                              const ShaderBindingLayout& layout, std::vector<u64>& out) {
  const toml::node* node = table.get("shaders");
  const toml::array* array = node ? node->as_array() : nullptr;
  if (!array || array->empty()) {
    return Fail(
        std::format("{}'shaders' must be a list of hashes or names with at least one", context));
  }
  for (const toml::node& element : *array) {
    const auto text = element.value<std::string>();
    if (!text) {
      return Fail(std::format("{}'shaders' must be a list of strings", context));
    }
    auto hash = ReadShader(*text, context, "shaders", layout);
    if (!hash) {
      return std::unexpected(hash.error());
    }
    out.push_back(*hash);
  }
  return {};
}

/** Reads the register index of a rule, which is required. */
Result<void> ReadRegister(const toml::table& table, const std::string& context, u32& out) {
  if (!table.contains("register")) {
    return Fail(std::format("{}'register' is required", context));
  }
  return ReadU32(table, "register", context, out);
}

bool ListsSameShader(const std::vector<u64>& a, const std::vector<u64>& b) {
  return std::any_of(a.begin(), a.end(),
                     [&](u64 hash) { return std::find(b.begin(), b.end(), hash) != b.end(); });
}

Result<void> ReadCompareFetchRules(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "compare_fetch", array));
  if (!array) {
    return {};
  }
  const SubKeys& keys = GetCompareFetchKeys();
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[compare_fetch]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, keys));
    CompareFetchRule rule;
    REX_TRY_VOID(ReadShaderHashes(*table, context, layout, rule.shaders));
    REX_TRY_VOID(ReadRegister(*table, context, rule.register_index));
    REX_TRY_VOID(RequireString(*table, "function", context, keys, rule.function));
    REX_TRY_VOID(CheckPlaceholders(rule.function, context, "function",
                                   FindSubKey(keys, "function").placeholders));
    REX_TRY_VOID(ReadBool(*table, "allow_unused", context, rule.allow_unused));
    for (size_t j = 0; j < layout.compare_fetch.size(); ++j) {
      if (layout.compare_fetch[j].register_index == rule.register_index &&
          ListsSameShader(layout.compare_fetch[j].shaders, rule.shaders)) {
        return Fail(
            std::format("{}the register {} has the rule number {} for a shader this rule "
                        "lists",
                        context, rule.register_index, j + 1));
      }
    }
    layout.compare_fetch.push_back(std::move(rule));
  }
  return {};
}

/** Reads the literals of a rule, each a register and its components, such as "c7.xy". */
Result<void> ReadLiterals(const toml::table& table, const std::string& context,
                          std::vector<LiteralComponent>& out) {
  constexpr u32 kFloatConstantCount = 256;
  const toml::node* node = table.get("literals");
  const toml::array* array = node ? node->as_array() : nullptr;
  if (!array || array->empty()) {
    return Fail(std::format("{}'literals' must be a list with at least one literal", context));
  }
  for (const toml::node& element : *array) {
    const auto text = element.value<std::string>();
    if (!text) {
      return Fail(std::format("{}'literals' must be a list of strings", context));
    }
    const size_t dot = text->find('.');
    u32 register_index = 0;
    bool is_valid = text->starts_with('c') && dot != std::string::npos && dot + 1 < text->size();
    if (is_valid) {
      const char* const end = text->data() + dot;
      const auto result = std::from_chars(text->data() + 1, end, register_index);
      is_valid = result.ec == std::errc() && result.ptr == end &&
                 register_index < kFloatConstantCount &&
                 text->find_first_not_of("xyzw", dot + 1) == std::string::npos;
    }
    if (!is_valid) {
      return Fail(
          std::format("{}'literals' has \"{}\", which is not a register from c0 to c255 with "
                      "components from x, y, z and w, such as \"c7.xy\"",
                      context, *text));
    }
    for (const char name : std::string_view(*text).substr(dot + 1)) {
      const LiteralComponent literal = {register_index,
                                        static_cast<u32>(std::string_view("xyzw").find(name))};
      if (std::find(out.begin(), out.end(), literal) != out.end()) {
        return Fail(
            std::format("{}'literals' has c{}.{} more than once", context, register_index, name));
      }
      out.push_back(literal);
    }
  }
  return {};
}

Result<void> ReadLiteralRules(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "literal_rule", array));
  if (!array) {
    return {};
  }
  const SubKeys& keys = GetLiteralRuleKeys();
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[literal_rule]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, keys));
    LiteralRule rule;
    REX_TRY_VOID(ReadShaderHashes(*table, context, layout, rule.shaders));
    REX_TRY_VOID(ReadLiterals(*table, context, rule.literals));
    REX_TRY_VOID(RequireString(*table, "expression", context, keys, rule.expression));
    REX_TRY_VOID(CheckPlaceholders(rule.expression, context, "expression",
                                   FindSubKey(keys, "expression").placeholders));
    REX_TRY_VOID(ReadBool(*table, "allow_unused", context, rule.allow_unused));
    for (size_t j = 0; j < layout.literal_rules.size(); ++j) {
      const LiteralRule& earlier = layout.literal_rules[j];
      const auto shared = std::find_first_of(rule.literals.begin(), rule.literals.end(),
                                             earlier.literals.begin(), earlier.literals.end());
      if (shared != rule.literals.end() && ListsSameShader(earlier.shaders, rule.shaders)) {
        return Fail(
            std::format("{}the literal c{}.{} has the rule number {} for a shader this rule lists",
                        context, shared->register_index, "xyzw"[shared->component], j + 1));
      }
    }
    layout.literal_rules.push_back(std::move(rule));
  }
  return {};
}

/** Reads the six dwords of a texture class, which hold no bit outside the class. */
Result<void> ReadClassWords(const toml::table& table, const std::string& context,
                            std::array<u32, 6>& out) {
  const toml::node* node = table.get("words");
  const toml::array* array = node ? node->as_array() : nullptr;
  if (!array || array->size() != out.size()) {
    return Fail(std::format("{}'words' must be a list of six whole numbers", context));
  }
  for (size_t i = 0; i < out.size(); ++i) {
    const auto value = array->get(i)->value<int64_t>();
    if (!value || *value < 0 || *value > 0xFFFFFFFFll) {
      return Fail(std::format("{}'words' must hold whole numbers from 0 to 4294967295", context));
    }
    out[i] = static_cast<u32>(*value);
    const u32 mask = rex::gpu::fetch::kTextureClassMasks[i];
    if (out[i] & ~mask) {
      return Fail(
          std::format("{}word {} of 'words' has the bits 0x{:08X}, which are not part of a class; "
                      "the class bits of the word are 0x{:08X}",
                      context, i, out[i] & ~mask, mask));
    }
  }
  return {};
}

/** Reads the list of fetch constants of a rule, which is empty when it is left out. */
Result<void> ReadSlots(const toml::table& table, const std::string& context,
                       std::vector<u32>& out) {
  constexpr u32 kFetchConstantCount = 32;
  const toml::node* node = table.get("slots");
  if (!node) {
    return {};
  }
  const toml::array* array = node->as_array();
  if (!array || array->empty()) {
    return Fail(
        std::format("{}'slots' must be a list of fetch constants with at least one", context));
  }
  for (const toml::node& element : *array) {
    const auto value = element.value<int64_t>();
    if (!value || *value < 0 || *value >= kFetchConstantCount) {
      return Fail(std::format("{}'slots' must hold whole numbers from 0 to {}", context,
                              kFetchConstantCount - 1));
    }
    out.push_back(static_cast<u32>(*value));
  }
  return {};
}

/** True when two lists share an entry. An empty list holds every entry. */
template <typename T>
bool Overlaps(const std::vector<T>& a, const std::vector<T>& b) {
  return a.empty() || b.empty() || std::ranges::find_first_of(a, b) != a.end();
}

/** Reads the tables of one array of rules that select texture reads for slots of shaders. */
template <typename Rule>
Result<void> ReadTextureRules(const toml::table& root, std::string_view key,
                              ShaderBindingLayout& layout, std::vector<Rule>& rules) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, key, array));
  if (!array) {
    return {};
  }
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[{}]] number {}: ", key, i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, GetTextureRuleKeys()));
    Rule rule;
    if (table->contains("shaders")) {
      REX_TRY_VOID(ReadShaderHashes(*table, context, layout, rule.shaders));
    }
    REX_TRY_VOID(ReadSlots(*table, context, rule.slots));
    REX_TRY_VOID(ReadBool(*table, "allow_unused", context, rule.allow_unused));
    rules.push_back(std::move(rule));
  }
  return {};
}

Result<void> ReadExactTextureRules(const toml::table& root, ShaderBindingLayout& layout) {
  return ReadTextureRules(root, "exact_texture", layout, layout.exact_texture_rules);
}

Result<void> ReadFetchConstantTextureRules(const toml::table& root, ShaderBindingLayout& layout) {
  return ReadTextureRules(root, "fetch_constant_texture", layout,
                          layout.fetch_constant_texture_rules);
}

Result<void> ReadValueTextureRules(const toml::table& root, ShaderBindingLayout& layout) {
  return ReadTextureRules(root, "value_texture", layout, layout.value_texture_rules);
}

/** Gives a layout with value texture rules the shared constant of the rows, or checks it. */
Result<void> PrepareTextureValues(const toml::table& root, ShaderBindingLayout& layout) {
  if (layout.value_texture_rules.empty()) {
    return {};
  }
  if (StartsFromXD3D(root)) {
    rex::xenos::AddTextureValueConstant(layout);
    return {};
  }
  const SharedConstant* rows = layout.FindSharedConstant(kTextureValuesName);
  if (!rows || rows->type != rex::xenos::SharedConstantType::kFloat4 || rows->count == 0 ||
      rows->count % rex::xenos::kTextureValueRows != 0) {
    return Fail(
        std::format("[[value_texture]] needs the shared constant {} of type float4 with "
                    "{} rows for each slot",
                    kTextureValuesName, rex::xenos::kTextureValueRows));
  }
  return {};
}

Result<void> ReadTextureClasses(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "texture_class", array));
  if (!array) {
    return {};
  }
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[texture_class]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, GetTextureClassKeys()));
    TextureClassRule rule;
    REX_TRY_VOID(ReadClassWords(*table, context, rule.words));
    if (table->contains("shaders")) {
      REX_TRY_VOID(ReadShaderHashes(*table, context, layout, rule.shaders));
    }
    REX_TRY_VOID(ReadSlots(*table, context, rule.slots));
    REX_TRY_VOID(ReadBool(*table, "allow_unused", context, rule.allow_unused));
    for (size_t j = 0; j < layout.texture_classes.size(); ++j) {
      const TextureClassRule& earlier = layout.texture_classes[j];
      if (earlier.words == rule.words && Overlaps(earlier.shaders, rule.shaders) &&
          Overlaps(earlier.slots, rule.slots)) {
        return Fail(std::format("{}the class repeats number {} for the same shader and slot",
                                context, j + 1));
      }
    }
    layout.texture_classes.push_back(std::move(rule));
  }
  return {};
}

Result<void> ReadInterpolators(const toml::table& root, ShaderBindingLayout& layout) {
  const toml::array* array = nullptr;
  REX_TRY_VOID(GetTableArray(root, "interpolator", array));
  if (!array) {
    return {};
  }
  layout.interpolators.clear();
  for (size_t i = 0; i < array->size(); ++i) {
    const toml::table* table = array->get(i)->as_table();
    const std::string context = std::format("[[interpolator]] number {}: ", i + 1);
    if (!table) {
      return Fail(std::format("{}it must be a table", context));
    }
    REX_TRY_VOID(CheckKeys(*table, context, GetInterpolatorKeys()));
    InterpolatorSignature signature;
    REX_TRY_VOID(ReadUsageAndIndex(*table, context, signature.usage, signature.usage_index));
    REX_TRY_VOID(ReadBool(*table, "centroid", context, signature.centroid));
    for (size_t j = 0; j < layout.interpolators.size(); ++j) {
      if (layout.interpolators[j].usage == signature.usage &&
          layout.interpolators[j].usage_index == signature.usage_index) {
        std::string_view semantic;
        std::string_view stem;
        rex::xenos::GetUsageNames(signature.usage, semantic, stem);
        return Fail(std::format("{}the usage {} with index {} repeats number {}", context, semantic,
                                signature.usage_index, j + 1));
      }
    }
    layout.interpolators.push_back(signature);
  }
  return {};
}

// ---- Writing the template.

std::string EscapeString(std::string_view text) {
  std::string out;
  for (char c : text) {
    if (c == '\\' || c == '"') {
      out += '\\';
    }
    out += c;
  }
  return out;
}

void AddComment(std::string& out, std::string_view comment, std::string_view prefix = "# ") {
  out += prefix;
  out += comment;
  out += '\n';
}

/** The comment of a key, with the placeholders its value takes. */
std::string GetComment(std::string_view comment,
                       const std::vector<std::string_view>& placeholders) {
  std::string text(comment);
  if (!placeholders.empty() && text.find("Placeholders") == std::string::npos) {
    text += " Placeholders:";
    for (size_t i = 0; i < placeholders.size(); ++i) {
      text += std::format("{} {{{}}}", i ? "," : "", placeholders[i]);
    }
    text += '.';
  }
  return text;
}

/**
 * Adds one table with the comments of its keys above them, for the first entry only. A commented
 * table starts its lines with "# " and its key comments with "#   ", as an example does.
 */
void AddEntry(std::string& out, std::string_view header, const SubKeys& keys,
              const std::vector<std::string>& values, bool with_comments, bool commented = false) {
  const std::string_view prefix = commented ? "# " : "";
  out += std::format("{}{}\n", prefix, header);
  for (size_t i = 0; i < keys.size() && i < values.size(); ++i) {
    if (values[i].empty()) {
      continue;
    }
    if (with_comments) {
      AddComment(out, GetComment(keys[i].comment, keys[i].placeholders), commented ? "#   " : "# ");
    }
    out += std::format("{}{} = {}\n", prefix, keys[i].name, values[i]);
  }
}

std::string Quote(std::string_view text) {
  return std::format("\"{}\"", EscapeString(text));
}

std::string UsageStem(ShaderUsage usage) {
  std::string_view semantic;
  std::string_view stem;
  rex::xenos::GetUsageNames(usage, semantic, stem);
  return std::string(stem);
}

/** A key of the top level of the layout file. */
struct LayoutKey {
  std::string name;
  std::string comment;
  std::vector<std::string_view> placeholders;
  /** Reads the key from the root table into the layout. */
  std::function<Result<void>(const toml::table&, ShaderBindingLayout&)> read;
  /** Adds the key at the value it has in the reference layout, with its comment. */
  std::function<void(const ShaderBindingLayout&, std::string&)> render;
  /** A table, which the template writes after all the plain keys. */
  bool is_table = false;
};

LayoutKey StringKey(const std::string& name, const std::string& comment,
                    std::string ShaderBindingLayout::* member,
                    const std::vector<std::string_view>& placeholders = {}) {
  LayoutKey key;
  key.name = name;
  key.comment = comment;
  key.placeholders = placeholders;
  key.read = [name, member, placeholders](const toml::table& root,
                                          ShaderBindingLayout& layout) -> Result<void> {
    REX_TRY_VOID(ReadString(root, name, std::string(), layout.*member));
    if (!placeholders.empty()) {
      REX_TRY_VOID(CheckPlaceholders(layout.*member, std::string(), name, placeholders));
    }
    return {};
  };
  key.render = [name, comment, member, placeholders](const ShaderBindingLayout& reference,
                                                     std::string& out) {
    AddComment(out, GetComment(comment, placeholders));
    out += std::format("{} = {}\n\n", name, Quote(reference.*member));
  };
  return key;
}

LayoutKey BoolKey(const std::string& name, const std::string& comment,
                  bool ShaderBindingLayout::* member) {
  LayoutKey key;
  key.name = name;
  key.comment = comment;
  key.read = [name, member](const toml::table& root, ShaderBindingLayout& layout) {
    return ReadBool(root, name, std::string(), layout.*member);
  };
  key.render = [name, comment, member](const ShaderBindingLayout& reference, std::string& out) {
    AddComment(out, comment);
    out += std::format("{} = {}\n\n", name, reference.*member ? "true" : "false");
  };
  return key;
}

LayoutKey U32Key(const std::string& name, const std::string& comment,
                 u32 ShaderBindingLayout::* member) {
  LayoutKey key;
  key.name = name;
  key.comment = comment;
  key.read = [name, member](const toml::table& root, ShaderBindingLayout& layout) {
    return ReadU32(root, name, std::string(), layout.*member);
  };
  key.render = [name, comment, member](const ShaderBindingLayout& reference, std::string& out) {
    AddComment(out, comment);
    out += std::format("{} = {}\n\n", name, reference.*member);
  };
  return key;
}

LayoutKey ConstantBlockKey(const std::string& name, const std::string& comment,
                           StageConstantBlock ShaderBindingLayout::* member) {
  LayoutKey key;
  key.name = name;
  key.comment = comment;
  key.is_table = true;
  key.read = [name, member](const toml::table& root, ShaderBindingLayout& layout) {
    return ReadConstantBlock(root, name, layout.*member);
  };
  key.render = [name, comment, member](const ShaderBindingLayout& reference, std::string& out) {
    const StageConstantBlock& block = reference.*member;
    AddComment(out, comment);
    AddEntry(out, std::format("[{}]", name), GetConstantBlockKeys(),
             {Quote(block.push_member), Quote(block.block_name), Quote(block.cbuffer_register)},
             true);
    out += '\n';
  };
  return key;
}

/** Adds the lines of an example as comments, with the comment of each key above it. */
void AddExample(std::string& out, const SubKeys& keys, std::string_view header,
                const std::vector<std::pair<std::string_view, std::string>>& lines) {
  out += std::format("# {}\n", header);
  for (const auto& [name, value] : lines) {
    const auto found =
        std::find_if(keys.begin(), keys.end(), [&](const SubKey& key) { return key.name == name; });
    if (found != keys.end()) {
      AddComment(out, GetComment(found->comment, found->placeholders), "#   ");
    }
    out += std::format("# {} = {}\n", name, value);
  }
}

std::string QuoteList(const std::vector<std::string>& values) {
  std::string text = "[";
  for (size_t i = 0; i < values.size(); ++i) {
    text += (i ? ", " : "") + Quote(values[i]);
  }
  return text + "]";
}

void RenderCompileArguments(std::string& out, std::string_view name,
                            const CompileArguments& arguments) {
  const SubKeys& keys = GetCompileArgumentKeys();
  out += std::format("[compile.{}]\n", name);
  const std::vector<const std::vector<std::string>*> lists = {
      &arguments.arguments, &arguments.vertex_arguments, &arguments.pixel_arguments};
  for (size_t i = 0; i < keys.size(); ++i) {
    AddComment(out, GetComment(keys[i].comment, keys[i].placeholders));
    out += std::format("{} = {}\n", keys[i].name, QuoteList(*lists[i]));
  }
  out += '\n';
}

/** The layout a file starts from. The key is read before all others. */
LayoutKey BaseKey() {
  LayoutKey key;
  key.name = "base";
  key.comment =
      "The layout this file starts from, reference or xd3d. The keys of the file replace the "
      "values of that layout. With xd3d, the layout of an XD3D renderer, [[shared_constant]] "
      "entries are added to its table, and a [[vertex_input]] entry replaces the one at its "
      "location.";
  key.read = [](const toml::table& root, ShaderBindingLayout& layout) -> Result<void> {
    std::string base = "reference";
    REX_TRY_VOID(ReadString(root, "base", std::string(), base));
    if (base == "xd3d") {
      layout = rex::xenos::MakeXD3DLayout();
    } else if (base != "reference") {
      return Err<void>(ErrorCategory::kConfig,
                       std::format("shader layout: base '{}' is not reference or xd3d", base));
    }
    return {};
  };
  key.render = [comment = key.comment](const ShaderBindingLayout&, std::string& out) {
    AddComment(out, comment);
    out += "base = \"reference\"\n\n";
  };
  return key;
}

const std::vector<LayoutKey>& GetLayoutKeys() {
  static const std::vector<LayoutKey> kKeys = [] {
    std::vector<LayoutKey> list;
    list.push_back(BaseKey());
    list.push_back(StringKey("header",
                             "The header of the emitted shaders. The default is the reference "
                             "header, which the command serves as several files. A project header "
                             "includes the reference header or defines the names the emitted "
                             "files use.",
                             &ShaderBindingLayout::header));
    list.push_back(BoolKey("trim_output",
                           "Leaves out registers, components and constants nothing reads. False "
                           "emits every instruction as the hardware executes it.",
                           &ShaderBindingLayout::trim_output));
    list.push_back(StringKey(
        "bool_macro",
        "The macro that tests a bool constant by its index in the unified file of 256 bools.",
        &ShaderBindingLayout::bool_macro));
    list.push_back(StringKey("loop_constant_expression",
                             "The int4 expression for a loop constant the shader does not define "
                             "as a literal. Empty refuses such a shader.",
                             &ShaderBindingLayout::loop_constant_expression, {"index"}));
    list.push_back(BoolKey(
        "alpha_test",
        "Adds the alpha test at the end of a pixel shader, as a call of rexAlphaTest with the "
        "alpha of the first color output.",
        &ShaderBindingLayout::alpha_test));
    list.push_back(BoolKey("alpha_test_variants",
                           "Builds each pixel shader with the alpha test a second time without "
                           "it. The shader cache then holds both objects.",
                           &ShaderBindingLayout::alpha_test_variants));
    list.push_back(BoolKey(
        "half_pixel_offset",
        "Adds the half pixel offset at the end of a vertex shader. The offset reads the shared "
        "constant g_HalfPixelOffset.",
        &ShaderBindingLayout::half_pixel_offset));
    list.push_back(
        StringKey("pixel_position_expression",
                  "The float4 expression for the register the shader header names for the pixel "
                  "position. iPos and iFace are the position and front face inputs.",
                  &ShaderBindingLayout::pixel_position_expression));
    list.push_back(StringKey("shared_push_member",
                             "The member of the push constant struct that holds the address of the "
                             "shared block (Vulkan).",
                             &ShaderBindingLayout::shared_push_member));
    list.push_back(StringKey("shared_block_name",
                             "The name of the shared constant buffer (Direct3D 12).",
                             &ShaderBindingLayout::shared_block_name));
    list.push_back(
        StringKey("shared_cbuffer_register",
                  "The constant buffer register and space of the shared block (Direct3D 12).",
                  &ShaderBindingLayout::shared_cbuffer_register));
    list.push_back(
        U32Key("descriptor_table_bytes",
               "The size in bytes of one table of texture or sampler indexes in the shared block.",
               &ShaderBindingLayout::descriptor_table_bytes));
    list.push_back(U32Key("texture_class_limit",
                          "The highest number of texture classes that one fetch constant of one "
                          "shader gets functions for, in the order of the file.",
                          &ShaderBindingLayout::texture_class_limit));

    LayoutKey vertex_formats;
    vertex_formats.name = "vertex_formats";
    vertex_formats.comment =
        "The vertex formats that rexDecodeVertexInput converts, with the names that the format of "
        "a [[vertex_input]] entry takes. A shorter list makes the vertex shaders smaller. An "
        "empty list converts every format.";
    vertex_formats.read = ReadVertexFormats;
    vertex_formats.render = [comment = vertex_formats.comment](const ShaderBindingLayout&,
                                                               std::string& out) {
      AddComment(out, comment);
      out += "vertex_formats = []\n\n";
    };
    list.push_back(std::move(vertex_formats));

    list.push_back(StringKey("vertex_profile", "The DXC profile of a vertex shader.",
                             &ShaderBindingLayout::vertex_profile));
    list.push_back(StringKey("pixel_profile", "The DXC profile of a pixel shader.",
                             &ShaderBindingLayout::pixel_profile));

    LayoutKey shader_names;
    shader_names.name = "shader_names";
    shader_names.comment =
        "Names for shaders. A key that takes the hash of a shader takes its name too.";
    shader_names.is_table = true;
    shader_names.read = ReadShaderNames;
    shader_names.render = [comment = shader_names.comment](const ShaderBindingLayout&,
                                                           std::string& out) {
      AddComment(out, comment);
      out += std::format("# [shader_names]\n# sun_shadow = {}\n\n", Quote("0x00112233AABBCCDD"));
    };
    list.push_back(std::move(shader_names));

    LayoutKey accuracy;
    accuracy.name = "accuracy";
    accuracy.comment = "The accuracy of the emitted shaders. Each key is \"fast\" or \"exact\".";
    accuracy.is_table = true;
    accuracy.read = ReadAccuracyTable;
    accuracy.render = [comment = accuracy.comment](const ShaderBindingLayout& reference,
                                                   std::string& out) {
      const auto value = [](Accuracy mode) {
        return Quote(mode == Accuracy::kExact ? "exact" : "fast");
      };
      AddComment(out, comment);
      AddEntry(out, "[accuracy]", GetAccuracyKeys(),
               {value(reference.accuracy.vertex_math), value(reference.accuracy.pixel_math),
                value(reference.accuracy.textures)},
               true);
      out += '\n';
    };
    list.push_back(std::move(accuracy));

    list.push_back(ConstantBlockKey("vertex_constants", "The float constants of the vertex stage.",
                                    &ShaderBindingLayout::vertex_constants));
    list.push_back(ConstantBlockKey("pixel_constants", "The float constants of the pixel stage.",
                                    &ShaderBindingLayout::pixel_constants));

    LayoutKey vertex_input;
    vertex_input.name = "vertex_input";
    vertex_input.comment =
        "The vertex declaration all shaders share, from usage and usage index to host attribute. "
        "With the base reference a table here replaces the whole reference table, and a run over a "
        "folder fails when no shader fetches one of its entries. With the base xd3d an entry has "
        "a usage, an index and a location, and replaces the entry at that location. The lines "
        "below are the reference table.";
    vertex_input.is_table = true;
    vertex_input.read = ReadVertexInputs;
    vertex_input.render = [comment = vertex_input.comment](const ShaderBindingLayout& reference,
                                                           std::string& out) {
      AddComment(out, comment);
      bool first = true;
      for (const VertexInputBinding& input : reference.vertex_inputs) {
        AddEntry(out, "[[vertex_input]]", GetVertexInputKeys(),
                 {Quote(UsageStem(input.usage)), std::to_string(input.usage_index),
                  Quote(rex::xenos::GetVertexFormatName(input.format)),
                  input.is_signed ? "true" : "false", input.is_integer ? "true" : "false",
                  Quote(input.swizzle),
                  Quote(input.endian == rex::xenos::Endian128::k8in16 ? "8in16" : "8in32"),
                  std::to_string(input.location), Quote(input.wrapper)},
                 first, true);
        first = false;
        out += '\n';
      }
    };
    list.push_back(std::move(vertex_input));

    LayoutKey interpolator;
    interpolator.name = "interpolator";
    interpolator.comment =
        "The interpolators every vertex shader writes and every pixel shader can read. A table "
        "here replaces the whole reference table.";
    interpolator.is_table = true;
    interpolator.read = ReadInterpolators;
    interpolator.render = [comment = interpolator.comment](const ShaderBindingLayout& reference,
                                                           std::string& out) {
      AddComment(out, comment);
      bool first = true;
      for (const InterpolatorSignature& signature : reference.interpolators) {
        AddEntry(out, "[[interpolator]]", GetInterpolatorKeys(),
                 {Quote(UsageStem(signature.usage)), std::to_string(signature.usage_index),
                  signature.centroid ? "true" : "false"},
                 first);
        first = false;
        out += '\n';
      }
    };
    list.push_back(std::move(interpolator));

    LayoutKey shared_constant;
    shared_constant.name = "shared_constant";
    shared_constant.comment =
        "The values of the shared block that follow the descriptor index tables. shadergen writes "
        "an HLSL include and a C++ header from this table. With the base reference a table here "
        "replaces the whole reference table. With the base xd3d its entries are added to the table "
        "of that layout.";
    shared_constant.is_table = true;
    shared_constant.read = ReadSharedConstants;
    shared_constant.render = [comment = shared_constant.comment](
                                 const ShaderBindingLayout& reference, std::string& out) {
      AddComment(out, comment);
      bool first = true;
      for (const SharedConstant& constant : reference.shared_constants) {
        AddEntry(
            out, "[[shared_constant]]", GetSharedConstantKeys(),
            {Quote(constant.name), Quote(std::string(GetSharedConstantTypeName(constant.type))),
             std::to_string(constant.offset),
             constant.count ? std::to_string(constant.count) : std::string()},
            first);
        first = false;
        out += '\n';
      }
    };
    list.push_back(std::move(shared_constant));

    LayoutKey override_key;
    override_key.name = "vertex_input_override";
    override_key.comment = "Vertex inputs for one shader, replacing the table entries they name.";
    override_key.is_table = true;
    override_key.read = ReadVertexInputOverrides;
    override_key.render = [comment = override_key.comment](const ShaderBindingLayout&,
                                                           std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetOverrideKeys(), "[[vertex_input_override]]",
                 {{"shader", Quote("0x00112233AABBCCDD")}});
      AddExample(out, GetVertexInputKeys(), "[[vertex_input_override.input]]",
                 {{"usage", Quote("Position")},
                  {"index", "0"},
                  {"format", Quote("8_8_8_8")},
                  {"signed", "false"},
                  {"integer", "true"},
                  {"swizzle", Quote("xyzw")},
                  {"endian", Quote("8in32")},
                  {"location", "4"},
                  {"wrapper", Quote("")}});
      out += '\n';
    };
    list.push_back(std::move(override_key));

    LayoutKey compare;
    compare.name = "compare_fetch";
    compare.comment =
        "Rewrites the texture fetches of listed shaders that store into one register and feed a "
        "compare into a call of a function of the project.";
    compare.is_table = true;
    compare.read = ReadCompareFetchRules;
    compare.render = [comment = compare.comment](const ShaderBindingLayout&, std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetCompareFetchKeys(), "[[compare_fetch]]",
                 {{"shaders", "[\"0x00112233AABBCCDD\"]"},
                  {"register", "1"},
                  {"function", Quote("shadowCompare({texture}, {uv}, {ref})")},
                  {"allow_unused", "false"}});
      out += '\n';
    };
    list.push_back(std::move(compare));

    LayoutKey literal;
    literal.name = "literal_rule";
    literal.comment = "Rewrites float literals of listed shaders through an expression.";
    literal.is_table = true;
    literal.read = ReadLiteralRules;
    literal.render = [comment = literal.comment](const ShaderBindingLayout&, std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetLiteralRuleKeys(), "[[literal_rule]]",
                 {{"shaders", "[\"0x00112233AABBCCDD\", \"0x44556677CCDDEEFF\"]"},
                  {"literals", "[\"c7.x\", \"c8.zw\"]"},
                  {"expression", Quote("({value} * g_ShadowScale)")},
                  {"allow_unused", "false"}});
      out += '\n';
      AddExample(out, GetLiteralRuleKeys(), "[[literal_rule]]",
                 {{"shaders", "[\"0x00112233AABBCCDD\"]"},
                  {"literals", "[\"c7.y\"]"},
                  {"expression", Quote("({value} + g_ShadowScale)")}});
      out += '\n';
    };
    list.push_back(std::move(literal));

    LayoutKey exact_texture;
    exact_texture.name = "exact_texture";
    exact_texture.comment =
        "Selects exact texture reads for fetch constants of shaders when textures is \"fast\".";
    exact_texture.is_table = true;
    exact_texture.read = ReadExactTextureRules;
    exact_texture.render = [comment = exact_texture.comment](const ShaderBindingLayout&,
                                                             std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetTextureRuleKeys(), "[[exact_texture]]",
                 {{"shaders", "[\"0x00112233AABBCCDD\"]"},
                  {"slots", "[0, 3]"},
                  {"allow_unused", "false"}});
      out += '\n';
    };
    list.push_back(std::move(exact_texture));

    LayoutKey fetch_constant_texture;
    fetch_constant_texture.name = "fetch_constant_texture";
    fetch_constant_texture.comment =
        "Selects slots whose fetch constant the shader applies after a host sample when textures "
        "is \"fast\".";
    fetch_constant_texture.is_table = true;
    fetch_constant_texture.read = ReadFetchConstantTextureRules;
    fetch_constant_texture.render = [comment = fetch_constant_texture.comment](
                                        const ShaderBindingLayout&, std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetTextureRuleKeys(), "[[fetch_constant_texture]]",
                 {{"shaders", "[\"0x00112233AABBCCDD\"]"},
                  {"slots", "[0, 3]"},
                  {"allow_unused", "false"}});
      out += '\n';
    };
    list.push_back(std::move(fetch_constant_texture));

    LayoutKey value_texture;
    value_texture.name = "value_texture";
    value_texture.comment =
        "Selects slots whose fetches scale the host sample by the rows of the shared constant "
        "g_TextureValues. A base other than xd3d declares the constant in [[shared_constant]] as "
        "float4 with 3 rows for each slot.";
    value_texture.is_table = true;
    value_texture.read = ReadValueTextureRules;
    value_texture.render = [comment = value_texture.comment](const ShaderBindingLayout&,
                                                             std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetTextureRuleKeys(), "[[value_texture]]",
                 {{"shaders", "[\"0x00112233AABBCCDD\"]"},
                  {"slots", "[0, 3]"},
                  {"allow_unused", "false"}});
      out += '\n';
    };
    list.push_back(std::move(value_texture));

    LayoutKey texture_class;
    texture_class.name = "texture_class";
    texture_class.comment =
        "Adds functions for the textures of one class to the shaders that fetch them. The results "
        "are the same.";
    texture_class.is_table = true;
    texture_class.read = ReadTextureClasses;
    texture_class.render = [comment = texture_class.comment](const ShaderBindingLayout&,
                                                             std::string& out) {
      AddComment(out, comment);
      AddExample(out, GetTextureClassKeys(), "[[texture_class]]",
                 {{"words", "[0x0, 0x6, 0x0, 0x00A80D10, 0x0, 0x200]"},
                  {"shaders", "[\"0x00112233AABBCCDD\"]"},
                  {"slots", "[0, 3]"},
                  {"allow_unused", "false"}});
      out += '\n';
    };
    list.push_back(std::move(texture_class));

    LayoutKey metal;
    metal.name = "metal";
    metal.comment =
        "Where the Metal entry point of a shader finds its inputs. Apple's compiler reads the "
        "emitted file as Metal Shading Language. The vertex inputs are the attributes at the "
        "locations of the vertex_input table.";
    metal.is_table = true;
    metal.read = ReadMetal;
    metal.render = [comment = metal.comment](const ShaderBindingLayout& reference,
                                             std::string& out) {
      AddComment(out, comment);
      std::vector<std::string> values = {Quote(reference.metal.entry)};
      for (const auto member : kMetalBufferMembers) {
        values.push_back(std::to_string(reference.metal.*member));
      }
      values.push_back(Quote(reference.metal.point_entry));
      AddEntry(out, "[metal]", GetMetalKeys(), values, true);
      out += '\n';
    };
    list.push_back(std::move(metal));

    LayoutKey compile;
    compile.name = "compile";
    compile.comment =
        "The arguments rexglue shadergen build gives the compiler for each target. For DXC the "
        "tool fixes the entry point main, the profile, an include directory argument for each "
        "include directory and, for SPIR-V, -spirv. The Metal target runs Apple's Metal compiler, "
        "which xcrun finds.";
    compile.is_table = true;
    compile.read = ReadCompile;
    compile.render = [comment = compile.comment](const ShaderBindingLayout& reference,
                                                 std::string& out) {
      AddComment(out, comment);
      out += "[compile]\n\n";
      RenderCompileArguments(out, "dxil", reference.dxil);
      RenderCompileArguments(out, "spirv", reference.spirv);
      const MetalCompileArguments& metal = reference.metal_compile;
      AddEntry(out, "[compile.metal]", GetMetalCompileKeys(),
               {QuoteList(metal.arguments), QuoteList(metal.vertex_arguments),
                QuoteList(metal.pixel_arguments), Quote(metal.standard), Quote(metal.minimum_os),
                Quote(metal.sdk)},
               true);
      out += '\n';
    };
    list.push_back(std::move(compile));
    return list;
  }();
  return kKeys;
}

}  // namespace

std::vector<std::string> GetShaderBindingLayoutKeyNames() {
  std::vector<std::string> names;
  for (const LayoutKey& key : GetLayoutKeys()) {
    names.push_back(key.name);
  }
  return names;
}

std::string MakeShaderBindingLayoutTemplate() {
  const ShaderBindingLayout reference = rex::xenos::MakeReferenceLayout();
  std::string out =
      "# Shader binding layout for rexglue shadergen hlsl --layout.\n"
      "# Every key is at its reference value, so this file gives the reference layout. Edit the\n"
      "# values you require and delete the keys you do not change. A key that is not here is an "
      "error.\n"
      "# Lines that start with # and then a table name are examples for tables that are empty by\n"
      "# default. Remove the leading # of a whole example to turn it on.\n\n";
  for (const bool tables : {false, true}) {
    for (const LayoutKey& key : GetLayoutKeys()) {
      if (key.is_table == tables) {
        key.render(reference, out);
      }
    }
  }
  return out;
}

Result<ShaderBindingLayout> ParseShaderBindingLayout(std::string_view text, bool has_xd3d_driver) {
  toml::table root;
  try {
    root = toml::parse(text);
  } catch (const toml::parse_error& error) {
    return Err<ShaderBindingLayout>(ErrorCategory::kConfig,
                                    std::format("shader layout: {}", error.what()));
  }

  if (has_xd3d_driver) {
    if (root["base"].value<std::string>() == "reference") {
      return Err<ShaderBindingLayout>(
          ErrorCategory::kConfig,
          "shader layout: base 'reference' does not fit the driver rexgpu-xd3d");
    }
    root.insert("base", "xd3d");
  }

  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  std::vector<std::string_view> allowed;
  for (const LayoutKey& key : GetLayoutKeys()) {
    allowed.push_back(key.name);
  }
  if (auto status = CheckKeys(root, std::string(), allowed); !status) {
    return Err<ShaderBindingLayout>(status.error());
  }
  for (const LayoutKey& key : GetLayoutKeys()) {
    if (auto status = key.read(root, layout); !status) {
      return Err<ShaderBindingLayout>(status.error());
    }
  }
  if (layout.alpha_test_variants && !layout.alpha_test) {
    return Err<ShaderBindingLayout>(ErrorCategory::kConfig,
                                    "shader layout: alpha_test_variants requires alpha_test");
  }
  if (auto status = PrepareTextureValues(root, layout); !status) {
    return Err<ShaderBindingLayout>(status.error());
  }
  if (auto status = rex::xenos::CheckSharedConstants(layout); !status) {
    return Err<ShaderBindingLayout>(status.error().category,
                                    std::format("shader layout: {}", status.error().message));
  }
  return layout;
}

Result<ShaderBindingLayout> LoadShaderBindingLayout(const std::filesystem::path& path,
                                                    bool has_xd3d_driver) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return Err<ShaderBindingLayout>(
        ErrorCategory::kIO,
        std::format("shader layout {} cannot be read", PathToGenericUTF8(path)));
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto layout = ParseShaderBindingLayout(text, has_xd3d_driver);
  if (!layout) {
    return Err<ShaderBindingLayout>(
        layout.error().category,
        std::format("{} in {}", layout.error().message, PathToGenericUTF8(path)));
  }
  return layout;
}

Result<void> WriteShaderBindingLayoutTemplate(const std::filesystem::path& path, bool force) {
  std::error_code error;
  if (!force && std::filesystem::exists(path, error)) {
    return Err<void>(
        ErrorCategory::kIO,
        std::format("the file {} exists; pass --force to overwrite it", PathToGenericUTF8(path)));
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  const std::string text = MakeShaderBindingLayoutTemplate();
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.close();
  if (!out) {
    return Err<void>(ErrorCategory::kIO,
                     std::format("the file {} cannot be written", PathToGenericUTF8(path)));
  }
  return {};
}

}  // namespace rexglue::cli
