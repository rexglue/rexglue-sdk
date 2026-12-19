/**
 * @file        shadergen/shader_binding_layout.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen/shader_binding_layout.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>

#include "shadergen/hlsl_alu_code_emitter.h"

namespace rex::xenos {

namespace {

constexpr std::array<std::string_view, 12> kSharedConstantTypes = {
    "float", "float2", "float3", "float4", "uint", "uint2",
    "uint3", "uint4",  "int",    "int2",   "int3", "int4",
};

struct VertexFormatInfo {
  VertexFormat format;
  std::string_view name;
  u32 component_count;
  /** The bits of one component, or 0 for a packed format. */
  u32 component_bits;
  bool is_float;
};

constexpr std::array<VertexFormatInfo, 15> kVertexFormats = {{
    {VertexFormat::k_8_8_8_8, "8_8_8_8", 4, 8, false},
    {VertexFormat::k_2_10_10_10, "2_10_10_10", 4, 0, false},
    {VertexFormat::k_10_11_11, "10_11_11", 3, 0, false},
    {VertexFormat::k_11_11_10, "11_11_10", 3, 0, false},
    {VertexFormat::k_16_16, "16_16", 2, 16, false},
    {VertexFormat::k_16_16_16_16, "16_16_16_16", 4, 16, false},
    {VertexFormat::k_16_16_FLOAT, "16_16_FLOAT", 2, 16, true},
    {VertexFormat::k_16_16_16_16_FLOAT, "16_16_16_16_FLOAT", 4, 16, true},
    {VertexFormat::k_32, "32", 1, 32, false},
    {VertexFormat::k_32_32, "32_32", 2, 32, false},
    {VertexFormat::k_32_32_32_32, "32_32_32_32", 4, 32, false},
    {VertexFormat::k_32_FLOAT, "32_FLOAT", 1, 32, true},
    {VertexFormat::k_32_32_FLOAT, "32_32_FLOAT", 2, 32, true},
    {VertexFormat::k_32_32_32_32_FLOAT, "32_32_32_32_FLOAT", 4, 32, true},
    {VertexFormat::k_32_32_32_FLOAT, "32_32_32_FLOAT", 3, 32, true},
}};

const VertexFormatInfo* FindVertexFormatInfo(VertexFormat format) {
  for (const VertexFormatInfo& info : kVertexFormats) {
    if (info.format == format) {
      return &info;
    }
  }
  return nullptr;
}

struct UsageNames {
  std::string_view semantic;
  std::string_view stem;
};

constexpr std::array<UsageNames, 14> kUsageNames = {{
    {"POSITION", "Position"},
    {"BLENDWEIGHT", "BlendWeight"},
    {"BLENDINDICES", "BlendIndices"},
    {"NORMAL", "Normal"},
    {"PSIZE", "PointSize"},
    {"TEXCOORD", "TexCoord"},
    {"TANGENT", "Tangent"},
    {"BINORMAL", "Binormal"},
    {"TESSFACTOR", "TessFactor"},
    {"POSITIONT", "PositionT"},
    {"COLOR", "Color"},
    {"FOG", "Fog"},
    {"DEPTH", "Depth"},
    {"SAMPLE", "Sample"},
}};

constexpr std::string_view kReferenceShaderHeader =
#include "reference_shader_header.inc"
    ;

void AddInput(ShaderBindingLayout& layout, ShaderUsage usage, u8 index, u32 location) {
  VertexInputBinding& input = layout.vertex_inputs.emplace_back();
  input.usage = usage;
  input.usage_index = index;
  input.location = location;
}

}  // namespace

bool GetUsageNames(ShaderUsage usage, std::string_view& semantic, std::string_view& stem) {
  const size_t index = static_cast<size_t>(usage);
  if (index >= kUsageNames.size()) {
    semantic = {};
    stem = {};
    return false;
  }
  semantic = kUsageNames[index].semantic;
  stem = kUsageNames[index].stem;
  return true;
}

std::string_view GetSharedConstantTypeName(SharedConstantType type) {
  return kSharedConstantTypes[static_cast<size_t>(type)];
}

bool FindSharedConstantType(std::string_view name, SharedConstantType& type) {
  for (size_t i = 0; i < kSharedConstantTypes.size(); ++i) {
    if (kSharedConstantTypes[i] == name) {
      type = static_cast<SharedConstantType>(i);
      return true;
    }
  }
  return false;
}

u32 GetSharedConstantWidth(SharedConstantType type) {
  const std::string_view name = GetSharedConstantTypeName(type);
  const char last = name.back();
  return (last >= '2' && last <= '4') ? static_cast<u32>(last - '0') : 1;
}

u32 GetSharedConstantSize(const SharedConstant& constant) {
  return constant.count ? constant.count * 16 : GetSharedConstantWidth(constant.type) * 4;
}

const SharedConstant* ShaderBindingLayout::FindSharedConstant(std::string_view name) const {
  for (const SharedConstant& constant : shared_constants) {
    if (constant.name == name) {
      return &constant;
    }
  }
  return nullptr;
}

Result<void> CheckSharedConstants(const ShaderBindingLayout& layout) {
  const auto fail = [](const std::string& message) {
    return Err<void>(ErrorCategory::kConfig, "shared constant " + message);
  };
  const u64 tables_end = u64{layout.descriptor_table_bytes} * 4;
  for (size_t i = 0; i < layout.shared_constants.size(); ++i) {
    const SharedConstant& constant = layout.shared_constants[i];
    const std::string& name = constant.name;
    const bool is_identifier =
        !name.empty() && !std::isdigit(static_cast<unsigned char>(name[0])) &&
        std::all_of(name.begin(), name.end(),
                    [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
    if (!is_identifier) {
      return fail(std::format("'{}' is not an HLSL identifier", name));
    }
    for (size_t j = 0; j < i; ++j) {
      if (layout.shared_constants[j].name == name) {
        return fail(std::format("'{}' is declared twice", name));
      }
    }
    if (constant.offset % 4 != 0) {
      return fail(
          std::format("'{}' is at offset {}, which is not a multiple of 4", name, constant.offset));
    }
    if (constant.count && constant.offset % 16 != 0) {
      return fail(std::format("'{}' is an array at offset {}, which is not a multiple of 16", name,
                              constant.offset));
    }
    const u32 size = GetSharedConstantSize(constant);
    if (!constant.count && constant.offset % 16 + size > 16) {
      return fail(std::format("'{}' at offset {} with {} bytes crosses a 16 byte row", name,
                              constant.offset, size));
    }
    if (constant.offset < tables_end) {
      return fail(std::format("'{}' at offset {} overlaps the descriptor tables, which end at {}",
                              name, constant.offset, tables_end));
    }
    for (size_t j = 0; j < i; ++j) {
      const SharedConstant& other = layout.shared_constants[j];
      const u64 other_end = u64{other.offset} + GetSharedConstantSize(other);
      if (constant.offset < other_end && other.offset < u64{constant.offset} + size) {
        return fail(
            std::format("'{}' at offset {} overlaps '{}'", name, constant.offset, other.name));
      }
    }
  }
  return {};
}

bool FindVertexFormat(std::string_view name, VertexFormat& format) {
  for (const VertexFormatInfo& info : kVertexFormats) {
    if (info.name == name) {
      format = info.format;
      return true;
    }
  }
  return false;
}

std::string_view GetVertexFormatName(VertexFormat format) {
  const VertexFormatInfo* info = FindVertexFormatInfo(format);
  return info ? info->name : std::string_view();
}

std::string GetVertexFormatNames() {
  std::string names;
  for (const VertexFormatInfo& info : kVertexFormats) {
    names += (names.empty() ? "" : ", ");
    names += info.name;
  }
  return names;
}

VertexInputClass GetVertexInputClass(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  if (!info || info->is_float) {
    return VertexInputClass::kFloat;
  }
  if (input.is_integer) {
    return input.is_signed ? VertexInputClass::kSignedInteger : VertexInputClass::kUnsignedInteger;
  }
  return input.is_signed ? VertexInputClass::kSignedNormalized
                         : VertexInputClass::kUnsignedNormalized;
}

u32 GetVertexInputComponentCount(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  return info ? info->component_count : 4;
}

u32 GetVertexInputComponentBits(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  return info ? info->component_bits : 0;
}

bool IsVertexInputPacked(const VertexInputBinding& input) {
  return input.format == VertexFormat::k_10_11_11 || input.format == VertexFormat::k_11_11_10 ||
         (input.format == VertexFormat::k_2_10_10_10 && input.is_signed);
}

std::string GetVertexInputType(const VertexInputBinding& input) {
  if (IsVertexInputPacked(input)) {
    return "uint";
  }
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  const u32 count = info ? info->component_count : 4;
  std::string_view base = "float";
  switch (GetVertexInputClass(input)) {
    case VertexInputClass::kFloat:
      base = info && info->component_bits == 16 ? "uint" : "float";
      break;
    case VertexInputClass::kUnsignedInteger:
    case VertexInputClass::kUnsignedNormalized:
      base = "uint";
      break;
    case VertexInputClass::kSignedInteger:
    case VertexInputClass::kSignedNormalized:
      base = "int";
      break;
  }
  return count == 1 ? std::string(base) : std::format("{}{}", base, count);
}

std::string GetVertexInputSelectors(const VertexInputBinding& input) {
  std::string selectors = input.swizzle;
  if (input.endian == Endian128::k8in16) {
    for (char& selector : selectors) {
      const size_t index = std::string_view("xyzw").find(selector);
      if (index != std::string_view::npos) {
        selector = "xyzw"[index ^ 1];
      }
    }
  }
  return selectors;
}

Result<void> CheckVertexInput(const VertexInputBinding& input) {
  const auto fail = [](const std::string& message) {
    return Err<void>(ErrorCategory::kConfig, message);
  };
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  if (!info) {
    return fail(std::format("the vertex format is not one of {}", GetVertexFormatNames()));
  }
  const std::string_view name = info->name;
  if (info->is_float && (input.is_signed || input.is_integer)) {
    return fail(std::format("the float format {} is neither signed nor integer", name));
  }
  if (input.swizzle.size() != 4 || input.swizzle.find_first_not_of("xyzw01") != std::string::npos) {
    return fail(std::format("the swizzle '{}' must be four characters from x, y, z, w, 0 and 1",
                            input.swizzle));
  }
  if (input.endian != Endian128::k8in32 && input.endian != Endian128::k8in16) {
    return fail("the endian must be 8in32 or 8in16");
  }
  if (input.endian == Endian128::k8in16 && info->component_bits != 16) {
    return fail(std::format(
        "the endian 8in16 takes a format with 16 bit components, and the format is {}", name));
  }
  const std::string selectors = GetVertexInputSelectors(input);
  for (const char selector : selectors) {
    const size_t index = std::string_view("xyzw").find(selector);
    if (index != std::string_view::npos && index >= info->component_count) {
      return fail(std::format(
          "the swizzle '{}' selects {} after the byte order, and the format {} has {} components",
          input.swizzle, selector, name, info->component_count));
    }
  }
  return {};
}

const VertexInputBinding* ShaderBindingLayout::FindVertexInput(u64 shader_hash, ShaderUsage usage,
                                                               u8 usage_index) const {
  for (const VertexInputOverride& override_entry : vertex_input_overrides) {
    if (override_entry.shader_hash != shader_hash) {
      continue;
    }
    for (const VertexInputBinding& input : override_entry.inputs) {
      if (input.usage == usage && input.usage_index == usage_index) {
        return &input;
      }
    }
  }
  for (const VertexInputBinding& input : vertex_inputs) {
    if (input.usage == usage && input.usage_index == usage_index) {
      return &input;
    }
  }
  return nullptr;
}

ShaderBindingLayout MakeReferenceLayout() {
  ShaderBindingLayout layout;
  layout.vertex_constants = {"VertexShaderConstants", "VertexShaderConstants", "b0, space4"};
  layout.pixel_constants = {"PixelShaderConstants", "PixelShaderConstants", "b1, space4"};
  layout.shared_constants = {
      {"g_BooleansArray", SharedConstantType::kUint4, 256, 2},
      {"g_HalfPixelOffset", SharedConstantType::kFloat2, 288, 0},
      {"g_AlphaTestReference", SharedConstantType::kFloat, 296, 0},
      {"g_AlphaTestFunction", SharedConstantType::kUint, 300, 0},
      {"g_StackedTextureMask", SharedConstantType::kUint, 304, 0},
  };

  u32 location = 0;
  AddInput(layout, ShaderUsage::kPosition, 0, location++);
  AddInput(layout, ShaderUsage::kPosition, 1, location++);
  AddInput(layout, ShaderUsage::kBlendWeight, 0, location++);
  AddInput(layout, ShaderUsage::kBlendIndices, 0, location++);
  AddInput(layout, ShaderUsage::kNormal, 0, location++);
  AddInput(layout, ShaderUsage::kTangent, 0, location++);
  AddInput(layout, ShaderUsage::kBinormal, 0, location++);
  for (u8 i = 0; i < 4; ++i) {
    AddInput(layout, ShaderUsage::kTexCoord, i, location++);
  }
  AddInput(layout, ShaderUsage::kColor, 0, location++);
  AddInput(layout, ShaderUsage::kColor, 1, location++);

  for (u8 i = 0; i < 16; ++i) {
    layout.interpolators.push_back({ShaderUsage::kTexCoord, i, false});
  }
  layout.interpolators.push_back({ShaderUsage::kColor, 0, true});
  layout.interpolators.push_back({ShaderUsage::kColor, 1, true});
  return layout;
}

std::string_view GetReferenceShaderHeader() {
  static const std::string kHeader =
      std::string(kReferenceShaderHeader) + gpu::RenderALUFunctions();
  return kHeader;
}

}  // namespace rex::xenos
