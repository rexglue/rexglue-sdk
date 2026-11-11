/**
 * @file        rexglue/command/shadergen_layout.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen_layout.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
#include <initializer_list>
#include <optional>
#include <string>

#include <toml++/toml.hpp>

namespace rexglue::cli {

namespace {

using rex::Err;
using rex::ErrorCategory;
using rex::Result;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::xenos::InterpolatorSignature;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderUsage;
using rex::xenos::StageConstantBlock;
using rex::xenos::VertexInputBinding;
using rex::xenos::VertexInputOverride;

Result<void> Fail(const std::string& message) {
  return Err<void>(ErrorCategory::kConfig, "shader layout: " + message);
}

/** Fails on a key the table is not allowed to have, so a typo is not silently ignored. */
Result<void> CheckKeys(const toml::table& table, const std::string& context,
                       std::initializer_list<std::string_view> allowed) {
  for (const auto& [key, value] : table) {
    const std::string_view name = key.str();
    if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) {
      return Fail(std::format("{}the key '{}' is not known", context, name));
    }
  }
  return {};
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
  REX_TRY_VOID(CheckKeys(*table, context, {"push_member", "block_name", "cbuffer_register"}));
  REX_TRY_VOID(ReadString(*table, "push_member", context, block.push_member));
  REX_TRY_VOID(ReadString(*table, "block_name", context, block.block_name));
  REX_TRY_VOID(ReadString(*table, "cbuffer_register", context, block.cbuffer_register));
  return {};
}

Result<void> ReadVertexInput(const toml::table& table, const std::string& context,
                             VertexInputBinding& input) {
  REX_TRY_VOID(CheckKeys(table, context, {"usage", "index", "type", "location", "wrapper"}));
  REX_TRY_VOID(ReadUsageAndIndex(table, context, input.usage, input.usage_index));
  REX_TRY_VOID(ReadString(table, "type", context, input.type));
  REX_TRY_VOID(ReadU32(table, "location", context, input.location));
  REX_TRY_VOID(ReadString(table, "wrapper", context, input.wrapper));
  return {};
}

Result<u64> ParseHash(const std::string& text, const std::string& context) {
  std::string_view digits = text;
  if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
    digits.remove_prefix(2);
  }
  u64 value = 0;
  const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
  if (digits.empty() || result.ec != std::errc() || result.ptr != digits.data() + digits.size()) {
    return Err<u64>(ErrorCategory::kConfig,
                    std::format("shader layout: {}'shader' must be a hexadecimal hash", context));
  }
  return value;
}

}  // namespace

Result<ShaderBindingLayout> ParseShaderBindingLayout(std::string_view text) {
  toml::table root;
  try {
    root = toml::parse(text);
  } catch (const toml::parse_error& error) {
    return Err<ShaderBindingLayout>(ErrorCategory::kConfig,
                                    std::format("shader layout: {}", error.what()));
  }

  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  const auto fail = [](const rex::Error& error) { return Err<ShaderBindingLayout>(error); };

  const std::string top;
  if (auto status = CheckKeys(root, top,
                              {"header",
                               "exact_arithmetic",
                               "trim_output",
                               "bool_macro",
                               "spec_constants_function",
                               "loop_constant_expression",
                               "alpha_test",
                               "alpha_test_spec_mask",
                               "alpha_threshold",
                               "half_pixel_offset",
                               "half_pixel_offset_value",
                               "pixel_position_expression",
                               "shared_push_member",
                               "shared_block_name",
                               "shared_cbuffer_register",
                               "shared_constants_macro",
                               "descriptor_table_bytes",
                               "vertex_constants",
                               "pixel_constants",
                               "vertex_input",
                               "vertex_input_override",
                               "interpolator"});
      !status) {
    return fail(status.error());
  }

  const auto run = [&]() -> Result<void> {
    REX_TRY_VOID(ReadString(root, "header", top, layout.header));
    REX_TRY_VOID(ReadBool(root, "exact_arithmetic", top, layout.exact_arithmetic));
    REX_TRY_VOID(ReadBool(root, "trim_output", top, layout.trim_output));
    REX_TRY_VOID(ReadString(root, "bool_macro", top, layout.bool_macro));
    REX_TRY_VOID(ReadString(root, "spec_constants_function", top, layout.spec_constants_function));
    REX_TRY_VOID(
        ReadString(root, "loop_constant_expression", top, layout.loop_constant_expression));
    REX_TRY_VOID(ReadBool(root, "alpha_test", top, layout.alpha_test));
    REX_TRY_VOID(ReadU32(root, "alpha_test_spec_mask", top, layout.alpha_test_spec_mask));
    REX_TRY_VOID(ReadString(root, "alpha_threshold", top, layout.alpha_threshold));
    REX_TRY_VOID(ReadBool(root, "half_pixel_offset", top, layout.half_pixel_offset));
    REX_TRY_VOID(ReadString(root, "half_pixel_offset_value", top, layout.half_pixel_offset_value));
    REX_TRY_VOID(
        ReadString(root, "pixel_position_expression", top, layout.pixel_position_expression));
    REX_TRY_VOID(ReadString(root, "shared_push_member", top, layout.shared_push_member));
    REX_TRY_VOID(ReadString(root, "shared_block_name", top, layout.shared_block_name));
    REX_TRY_VOID(ReadString(root, "shared_cbuffer_register", top, layout.shared_cbuffer_register));
    REX_TRY_VOID(ReadString(root, "shared_constants_macro", top, layout.shared_constants_macro));
    REX_TRY_VOID(ReadU32(root, "descriptor_table_bytes", top, layout.descriptor_table_bytes));
    REX_TRY_VOID(ReadConstantBlock(root, "vertex_constants", layout.vertex_constants));
    REX_TRY_VOID(ReadConstantBlock(root, "pixel_constants", layout.pixel_constants));

    if (const toml::node* node = root.get("vertex_input")) {
      const toml::array* array = node->as_array();
      if (!array) {
        return Fail("'vertex_input' must be an array of tables");
      }
      layout.vertex_inputs.clear();
      for (size_t i = 0; i < array->size(); ++i) {
        const toml::table* table = array->get(i)->as_table();
        const std::string context = std::format("[[vertex_input]] number {}: ", i + 1);
        if (!table) {
          return Fail(std::format("{}it must be a table", context));
        }
        VertexInputBinding input;
        REX_TRY_VOID(ReadVertexInput(*table, context, input));
        layout.vertex_inputs.push_back(std::move(input));
      }
    }

    if (const toml::node* node = root.get("vertex_input_override")) {
      const toml::array* array = node->as_array();
      if (!array) {
        return Fail("'vertex_input_override' must be an array of tables");
      }
      for (size_t i = 0; i < array->size(); ++i) {
        const toml::table* table = array->get(i)->as_table();
        const std::string context = std::format("[[vertex_input_override]] number {}: ", i + 1);
        if (!table) {
          return Fail(std::format("{}it must be a table", context));
        }
        REX_TRY_VOID(CheckKeys(*table, context, {"shader", "input"}));
        VertexInputOverride override_entry;
        std::string hash_text;
        REX_TRY_VOID(ReadString(*table, "shader", context, hash_text));
        if (hash_text.empty()) {
          return Fail(std::format("{}'shader' is required", context));
        }
        auto hash = ParseHash(hash_text, context);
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
          override_entry.inputs.push_back(std::move(input));
        }
        layout.vertex_input_overrides.push_back(std::move(override_entry));
      }
    }

    if (const toml::node* node = root.get("interpolator")) {
      const toml::array* array = node->as_array();
      if (!array) {
        return Fail("'interpolator' must be an array of tables");
      }
      layout.interpolators.clear();
      for (size_t i = 0; i < array->size(); ++i) {
        const toml::table* table = array->get(i)->as_table();
        const std::string context = std::format("[[interpolator]] number {}: ", i + 1);
        if (!table) {
          return Fail(std::format("{}it must be a table", context));
        }
        REX_TRY_VOID(CheckKeys(*table, context, {"usage", "index", "centroid"}));
        InterpolatorSignature signature;
        REX_TRY_VOID(ReadUsageAndIndex(*table, context, signature.usage, signature.usage_index));
        REX_TRY_VOID(ReadBool(*table, "centroid", context, signature.centroid));
        layout.interpolators.push_back(signature);
      }
    }
    return {};
  };

  if (auto status = run(); !status) {
    return fail(status.error());
  }
  return layout;
}

Result<ShaderBindingLayout> LoadShaderBindingLayout(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return Err<ShaderBindingLayout>(
        ErrorCategory::kIO, std::format("shader layout {} cannot be read", path.generic_string()));
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto layout = ParseShaderBindingLayout(text);
  if (!layout) {
    return Err<ShaderBindingLayout>(
        layout.error().category,
        std::format("{} in {}", layout.error().message, path.generic_string()));
  }
  return layout;
}

}  // namespace rexglue::cli
