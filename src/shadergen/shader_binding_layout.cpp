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
#include <utility>

#include <rex/xenos/fetch.h>
#include <rex/xenos/texture.h>

#include "shadergen/hlsl_alu_code_emitter.h"
#include "shadergen/hlsl_texture_fetch.h"
#include "shadergen/hlsl_texture_host.h"
#include "shadergen/hlsl_texture_lod.h"
#include "shadergen/hlsl_texture_tap.h"
#include "shadergen/hlsl_translator.h"
#include "xenos/shader/texture_format_row.h"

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
  /** The bits of one component, or 0 for a format whose components differ in bits. */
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

constexpr std::string_view kReferenceShaderArithmetic =
#include "reference_shader_arithmetic.inc"
    ;

/**
 * The descriptor heaps of the exact texture file, integer views of the stored bits. A cube is an
 * array of its six faces.
 */
constexpr std::string_view kExactTextureHeaps = R"(
#ifndef REXGLUE_SHADER_EXACT_TEXTURE_HEAPS
#define REXGLUE_SHADER_EXACT_TEXTURE_HEAPS

#ifndef __METAL_VERSION__
#ifdef __spirv__
[[vk::binding(1, 0)]]
#endif
Texture2D<uint4> g_ExactTexture2DDescriptorHeap[] : register(t0, space5);
#ifdef __spirv__
[[vk::binding(2, 1)]]
#endif
Texture3D<uint4> g_ExactTexture3DDescriptorHeap[] : register(t0, space6);
#ifdef __spirv__
[[vk::binding(1, 2)]]
#endif
Texture2DArray<uint4> g_ExactTextureCubeDescriptorHeap[] : register(t0, space7);
#ifdef __spirv__
[[vk::binding(3, 1)]]
#endif
Texture2DArray<uint4> g_ExactTexture2DArrayDescriptorHeap[] : register(t0, space8);
#endif

#endif
)";

constexpr std::string_view kReferenceShaderTexture =
#include "reference_shader_texture.inc"
    ;

constexpr std::string_view kReferenceShaderExactTexture =
#include "reference_shader_exact_texture.inc"
    ;

constexpr std::string_view kReferenceShaderXD3D =
#include "reference_shader_xd3d.inc"
    ;

/** The DXGI_FORMAT and the VkFormat value of one host format. */
struct HostFormat {
  u32 dxgi = 0;
  u32 vk = 0;
};

constexpr HostFormat kR32G32B32A32Float = {2, 109};
constexpr HostFormat kR32G32B32A32Uint = {3, 107};
constexpr HostFormat kR32G32B32A32Sint = {4, 108};
constexpr HostFormat kR32G32B32Float = {6, 106};
constexpr HostFormat kR16G16B16A16Uint = {12, 95};
constexpr HostFormat kR16G16B16A16Sint = {14, 96};
constexpr HostFormat kR32G32Float = {16, 103};
constexpr HostFormat kR32G32Uint = {17, 101};
constexpr HostFormat kR32G32Sint = {18, 102};
constexpr HostFormat kR10G10B10A2Uint = {25, 68};
constexpr HostFormat kR8G8B8A8Uint = {30, 41};
constexpr HostFormat kR8G8B8A8Sint = {32, 42};
constexpr HostFormat kR16G16Uint = {36, 81};
constexpr HostFormat kR16G16Sint = {38, 82};
constexpr HostFormat kR32Float = {41, 100};
constexpr HostFormat kR32Uint = {42, 98};
constexpr HostFormat kR32Sint = {43, 99};
constexpr HostFormat kR16Uint = {57, 74};
constexpr HostFormat kR8Uint = {62, 13};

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
  if (layout.descriptor_table_bytes == 0 || layout.descriptor_table_bytes % 16 != 0) {
    return Err<void>(
        ErrorCategory::kConfig,
        std::format("descriptor_table_bytes must be at least 16 and a multiple of 16, not {}",
                    layout.descriptor_table_bytes));
  }
  const u64 tables_end = u64{layout.descriptor_table_bytes} * 4;
  const ShaderBindingLayout reference = MakeReferenceLayout();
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
    if (const SharedConstant* expected = reference.FindSharedConstant(name);
        expected && expected->type != constant.type) {
      return fail(std::format("'{}' is read by the generated code as {}, not {}", name,
                              GetSharedConstantTypeName(expected->type),
                              GetSharedConstantTypeName(constant.type)));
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

bool IsVertexInputMetalWord(const VertexInputBinding& input) {
  return input.format == VertexFormat::k_2_10_10_10 && !input.is_signed;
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

namespace {

HostFormat GetHostVertexFormat(const VertexInputBinding& input) {
  if (IsVertexInputPacked(input)) {
    return kR32Uint;
  }
  const VertexInputClass type = GetVertexInputClass(input);
  const bool is_signed =
      type == VertexInputClass::kSignedInteger || type == VertexInputClass::kSignedNormalized;
  switch (input.format) {
    case VertexFormat::k_8_8_8_8:
      return is_signed ? kR8G8B8A8Sint : kR8G8B8A8Uint;
    case VertexFormat::k_2_10_10_10:
      return kR10G10B10A2Uint;
    case VertexFormat::k_16_16:
      return is_signed ? kR16G16Sint : kR16G16Uint;
    case VertexFormat::k_16_16_16_16:
      return is_signed ? kR16G16B16A16Sint : kR16G16B16A16Uint;
    case VertexFormat::k_16_16_FLOAT:
      return kR16G16Uint;
    case VertexFormat::k_16_16_16_16_FLOAT:
      return kR16G16B16A16Uint;
    case VertexFormat::k_32:
      return is_signed ? kR32Sint : kR32Uint;
    case VertexFormat::k_32_32:
      return is_signed ? kR32G32Sint : kR32G32Uint;
    case VertexFormat::k_32_32_32_32:
      return is_signed ? kR32G32B32A32Sint : kR32G32B32A32Uint;
    case VertexFormat::k_32_FLOAT:
      return kR32Float;
    case VertexFormat::k_32_32_FLOAT:
      return kR32G32Float;
    case VertexFormat::k_32_32_32_FLOAT:
      return kR32G32B32Float;
    case VertexFormat::k_32_32_32_32_FLOAT:
      return kR32G32B32A32Float;
    default:
      return {};
  }
}

}  // namespace

u32 GetVertexInputDXGIFormat(const VertexInputBinding& input) {
  return GetHostVertexFormat(input).dxgi;
}

u32 GetVertexInputVulkanFormat(const VertexInputBinding& input) {
  return GetHostVertexFormat(input).vk;
}

u32 GetVertexInputMetalFormat(const VertexInputBinding& input) {
  // The MTLVertexFormat values.
  constexpr u32 kUChar4 = 3;
  constexpr u32 kChar4 = 6;
  constexpr u32 kUShort2 = 13;
  constexpr u32 kUShort4 = 15;
  constexpr u32 kShort2 = 16;
  constexpr u32 kShort4 = 18;
  constexpr u32 kFloat = 28;
  constexpr u32 kInt = 32;
  constexpr u32 kUInt = 36;
  if (IsVertexInputMetalWord(input)) {
    return kUInt;
  }
  struct Row {
    HostFormat host;
    u32 metal;
  };
  // A format of two, three or four components follows the one of one component.
  constexpr Row kRows[] = {
      {kR8G8B8A8Uint, kUChar4},
      {kR8G8B8A8Sint, kChar4},
      {kR16G16Uint, kUShort2},
      {kR16G16Sint, kShort2},
      {kR16G16B16A16Uint, kUShort4},
      {kR16G16B16A16Sint, kShort4},
      {kR32Uint, kUInt},
      {kR32G32Uint, kUInt + 1},
      {kR32G32B32A32Uint, kUInt + 3},
      {kR32Sint, kInt},
      {kR32G32Sint, kInt + 1},
      {kR32G32B32A32Sint, kInt + 3},
      {kR32Float, kFloat},
      {kR32G32Float, kFloat + 1},
      {kR32G32B32Float, kFloat + 2},
      {kR32G32B32A32Float, kFloat + 3},
  };
  const HostFormat host = GetHostVertexFormat(input);
  for (const Row& row : kRows) {
    if (row.host.vk == host.vk) {
      return row.metal;
    }
  }
  return 0;
}

TextureViewFormat GetTextureViewFormat(TextureFormat format) {
  const gpu::fetch::TextureFormatRow& row =
      gpu::fetch::kTextureFormatRows[static_cast<u32>(format)];
  TextureViewFormat view;
  view.unit_width = static_cast<u8>(1 << row.unit_shift_x);
  view.unit_height = static_cast<u8>(1 << row.unit_shift_y);
  const u32 unit_bytes = FormatInfo::Get(format)->GetBytesPerBlock();
  HostFormat host;
  switch (unit_bytes) {
    case 1:
      host = kR8Uint;
      break;
    case 2:
      host = kR16Uint;
      break;
    case 4:
      host = kR32Uint;
      break;
    case 8:
      host = kR32G32Uint;
      break;
    default:
      host = kR32G32B32A32Uint;
      break;
  }
  view.dxgi_format = host.dxgi;
  view.vulkan_format = host.vk;
  view.view_bytes = static_cast<u8>(unit_bytes > 8 ? 16 : unit_bytes);
  const bool is_edram = format == TextureFormat::k_16_16_EDRAM ||
                        format == TextureFormat::k_16_16_16_16_EDRAM ||
                        format == TextureFormat::k_8_8_8_8_GAMMA_EDRAM ||
                        format == TextureFormat::k_2_10_10_10_FLOAT_EDRAM;
  view.stored_bytes = static_cast<u8>(is_edram ? 0 : unit_bytes);
  return view;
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

u32 GetTextureFetchSlotCount(const ShaderBindingLayout& layout) {
  const SharedConstant* constants = layout.FindSharedConstant(kTextureFetchConstantsName);
  constexpr u32 kWordsPerSlot = sizeof(TextureFetch) / sizeof(u32);
  return constants ? constants->count * 4 / kWordsPerSlot : 0;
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
      {"g_VertexIndexOffset", SharedConstantType::kInt, 308, 0},
      {"g_VertexIndexMin", SharedConstantType::kUint, 312, 0},
      {"g_VertexIndexMax", SharedConstantType::kUint, 316, 0},
      {std::string(kTextureFetchConstantsName), SharedConstantType::kUint4, 320, 24},
      {"g_PointSize", SharedConstantType::kUint, 704, 0},
      {"g_PointSizeMin", SharedConstantType::kUint, 708, 0},
      {"g_PointSizeMax", SharedConstantType::kUint, 712, 0},
      {std::string(kExactTextureIndexesName), SharedConstantType::kUint4, 720, 12},
      {std::string(kVertexElementsName), SharedConstantType::kUint4, 912, 16},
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

VertexInputBinding MakeXD3DVertexInput(ShaderUsage usage, u8 index, u32 location) {
  VertexInputBinding input;
  input.usage = usage;
  input.usage_index = index;
  input.location = location;
  input.format = VertexFormat::k_32_32_32_32;
  input.is_integer = true;
  std::string_view semantic;
  std::string_view stem;
  GetUsageNames(usage, semantic, stem);
  input.wrapper = std::format("{}(rexVertexInputType({}), i{}{}, {})", kVertexInputDecoderName,
                              location, stem, index, usage == ShaderUsage::kColor ? "1.0" : "0.0");
  return input;
}

ShaderBindingLayout MakeXD3DLayout() {
  ShaderBindingLayout layout;
  layout.header = std::string(kReferenceShaderXD3DName);
  layout.geometry_shaders = true;
  layout.vertex_constants = {"VertexShaderConstants", "VertexShaderConstants", "b0, space10"};
  layout.pixel_constants = {"PixelShaderConstants", "PixelShaderConstants", "b1, space10"};
  layout.shared_cbuffer_register = "b2, space10";
  layout.descriptor_table_bytes = 128;
  layout.pixel_position_expression =
      "float4((iPos.xy * g_PixelScaleInv - 0.5) * float2(iFace ? 1.0 : -1.0, 1.0), "
      "iTexCoord15.xy)";
  layout.loop_constant_expression = "rexLoopConstant({index})";
  layout.dxil.arguments = {
      "-HV",          "2021", "-all-resources-bound", "-Wno-ignored-attributes", "-Qstrip_reflect",
      "-Qstrip_debug"};
  layout.spirv.arguments = {"-HV", "2021", "-all-resources-bound", "-fvk-use-dx-layout",
                            "-Qstrip_debug"};
  layout.spirv.vertex_arguments = {"-fvk-invert-y"};
  layout.shared_constants = {
      {"g_BooleansArray", SharedConstantType::kUint4, 512, 2},
      {"g_HalfPixelOffset", SharedConstantType::kFloat2, 544, 0},
      {"g_AlphaTestReference", SharedConstantType::kFloat, 552, 0},
      {"g_AlphaTestFunction", SharedConstantType::kUint, 556, 0},
      {"g_VertexIndexOffset", SharedConstantType::kInt, 564, 0},
      {"g_VertexIndexMin", SharedConstantType::kUint, 568, 0},
      {"g_VertexIndexMax", SharedConstantType::kUint, 572, 0},
      {std::string(kTextureFetchConstantsName), SharedConstantType::kUint4, 576, 48},
      {"g_PointSize", SharedConstantType::kUint, 1344, 0},
      {"g_PointSizeMin", SharedConstantType::kUint, 1348, 0},
      {"g_PointSizeMax", SharedConstantType::kUint, 1352, 0},
      {std::string(kExactTextureIndexesName), SharedConstantType::kUint4, 1360, 12},
      {"g_LoopConstants", SharedConstantType::kInt4, 1552, 32},
      {"g_PositionScale", SharedConstantType::kFloat2, 2064, 0},
      {"g_PositionOffset", SharedConstantType::kFloat2, 2072, 0},
      {std::string(kVertexElementsName), SharedConstantType::kUint4, 2080, 16},
      {"g_VertexInputTypes", SharedConstantType::kUint4, 2336, 4},
      {"g_PixelScaleInv", SharedConstantType::kFloat2, 2400, 0},
      {"g_AlphaToCoverage", SharedConstantType::kUint, 2408, 0},
      {"g_ClipPlanes", SharedConstantType::kFloat4, 2416, 6},
  };

  const auto add = [&layout](ShaderUsage usage, u8 index) {
    layout.vertex_inputs.push_back(
        MakeXD3DVertexInput(usage, index, static_cast<u32>(layout.vertex_inputs.size())));
  };
  add(ShaderUsage::kPosition, 0);
  add(ShaderUsage::kBlendWeight, 0);
  add(ShaderUsage::kBlendIndices, 0);
  add(ShaderUsage::kNormal, 0);
  add(ShaderUsage::kTangent, 0);
  for (u8 i = 0; i < 8; ++i) {
    add(ShaderUsage::kTexCoord, i);
  }
  add(ShaderUsage::kColor, 0);
  add(ShaderUsage::kColor, 1);
  add(ShaderUsage::kBinormal, 0);

  for (u8 i = 0; i < 16; ++i) {
    layout.interpolators.push_back({ShaderUsage::kTexCoord, i, false});
  }
  layout.interpolators.push_back({ShaderUsage::kColor, 0, true});
  layout.interpolators.push_back({ShaderUsage::kColor, 1, true});
  layout.interpolators.push_back({ShaderUsage::kFog, 0, false});
  return layout;
}

std::string RenderGeometryShader(const ShaderBindingLayout& layout, GeometryShaderType type) {
  std::string out = std::format("#define REX_GEOMETRY_SHADER {}\n\n", std::to_underlying(type));
  out += std::format(
      "#ifdef __spirv__\n"
      "struct PushConstants\n{{\n"
      "\tuint64_t {};\n\tuint64_t {};\n\tuint64_t {};\n"
      "}};\n"
      "[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;\n"
      "#endif\n\n"
      "#include \"{}\"\n\n"
      "#ifndef __spirv__\n"
      "cbuffer {} : register({})\n{{\n\tREX_SHARED_CONSTANT_MEMBERS\n}};\n"
      "#endif\n\n",
      layout.vertex_constants.push_member, layout.pixel_constants.push_member,
      layout.shared_push_member, kSharedConstantsShaderName, layout.shared_block_name,
      layout.shared_cbuffer_register);

  std::string members;
  std::string extrapolation;
  std::string point_coord;
  for (const InterpolatorSignature& signature : layout.interpolators) {
    std::string_view semantic;
    std::string_view stem;
    GetUsageNames(signature.usage, semantic, stem);
    const std::string name = std::format("{}{}", stem, signature.usage_index);
    members += std::format("\t{}float4 {} : {}{};\n", signature.centroid ? "centroid " : "", name,
                           semantic, signature.usage_index);
    extrapolation += std::format("\tr.{0} = b.{0} + c.{0} - a.{0};\n", name);
    if (signature.usage == ShaderUsage::kTexCoord && signature.usage_index == 15) {
      point_coord = std::format("#define REX_POINT_COORD {}\n\n", name);
    }
  }
  out += std::format("struct rexInterpolators\n{{\n{}}};\n\n", members);
  out +=
      "struct rexGeometryInput\n{\n"
      "\tfloat4 position : SV_Position;\n"
      "\trexInterpolators interpolators;\n"
      "\t[[vk::builtin(\"PointSize\")]] float pointSize : PSIZE;\n"
      "};\n\n"
      "struct rexGeometryOutput\n{\n"
      "\tfloat4 position : SV_Position;\n"
      "\trexInterpolators interpolators;\n"
      "};\n\n";
  out += std::format(
      "rexInterpolators rexExtrapolate(rexInterpolators a, rexInterpolators b, rexInterpolators "
      "c)\n"
      "{{\n\trexInterpolators r;\n{}\treturn r;\n}}\n\n",
      extrapolation);
  out += point_coord;
  out += std::format("#include \"{}\"\n", kReferenceShaderXD3DName);
  return out;
}

std::span<const ReferenceShaderFile> GetReferenceShaderFiles() {
  static const std::string kHeader = std::format(
      "#include \"{}\"\n#include \"{}\"\n#include \"{}\"\n", kReferenceShaderArithmeticName,
      kReferenceShaderTextureName, kReferenceShaderExactTextureName);
  static const std::string kArithmetic = std::string(kReferenceShaderArithmetic) +
                                         gpu::RenderALUFunctions() +
                                         gpu::RenderTextureFetchFunctions();
  static const std::string kTexture =
      std::format("#include \"{}\"\n", kReferenceShaderArithmeticName) +
      std::string(kShaderMacroDefaults) + gpu::RenderTextureLODFunctions() +
      gpu::RenderTextureHostFunctions() + std::string(kReferenceShaderTexture);
  static const std::string kExactTexture =
      std::format("#include \"{}\"\n", kReferenceShaderTextureName) +
      std::string(kShaderMacroDefaults) + std::string(kExactTextureHeaps) +
      gpu::RenderTextureTapFunctions() + std::string(kReferenceShaderExactTexture);
  static const std::string kXD3D =
      std::string(kReferenceShaderXD3D) +
      "#if !defined(REX_GEOMETRY_SHADER) && !defined(REX_FULLSCREEN_CONSTANTS)\n" +
      gpu::BuildVertexInputDecoder() + "#endif\n";
  static const std::array<ReferenceShaderFile, 5> kFiles = {{
      {kReferenceShaderHeaderName, kHeader},
      {kReferenceShaderArithmeticName, kArithmetic},
      {kReferenceShaderTextureName, kTexture},
      {kReferenceShaderExactTextureName, kExactTexture},
      {kReferenceShaderXD3DName, kXD3D},
  }};
  return kFiles;
}

}  // namespace rex::xenos
